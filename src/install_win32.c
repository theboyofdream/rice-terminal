/* Per-user install for rice.
 *
 * Everything lives under one root (%LOCALAPPDATA%\rice by default):
 *
 *   <root>\bin     rice.exe and rice-gui.exe, on the user PATH
 *   <root>\cache   scratch data
 *   <root>\config  settings
 *
 * install also writes Start menu shortcuts and an uninstall entry under
 * HKEY_CURRENT_USER, so no administrator rights are needed anywhere. */

#include "rice/install.h"

#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define RICE_ROOT_NAME L"rice"
#define RICE_UNINSTALL_KEY \
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\rice-terminal"
#define RICE_ENV_KEY L"Environment"

/* ---------------------------------------------------------------- */
/* paths and text                                                    */
/* ---------------------------------------------------------------- */

static bool utf8_to_wide(const char *text, wchar_t *out, size_t cap)
{
    int need = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);

    if (need <= 0 || (size_t)need > cap)
        return false;
    MultiByteToWideChar(CP_UTF8, 0, text, -1, out, need);
    return true;
}

static void wide_to_utf8(const wchar_t *text, char *out, size_t cap)
{
    int need = WideCharToMultiByte(CP_UTF8, 0, text, -1, NULL, 0, NULL, NULL);

    if (need <= 0 || (size_t)need > cap) {
        if (cap)
            out[0] = 0;
        return;
    }
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out, need, NULL, NULL);
}

static void join(wchar_t *out, size_t cap, const wchar_t *base,
                 const wchar_t *name)
{
    size_t len = wcslen(base);

    if (len && base[len - 1] == L'\\')
        _snwprintf(out, cap, L"%s%s", base, name);
    else
        _snwprintf(out, cap, L"%s\\%s", base, name);
    out[cap - 1] = 0;
}

static void parent_dir(wchar_t *path)
{
    wchar_t *slash = wcsrchr(path, L'\\');

    if (slash && slash != path)
        *slash = 0;
}

static bool ensure_dir(const wchar_t *path)
{
    int status = SHCreateDirectoryExW(NULL, path, NULL);

    return status == ERROR_SUCCESS || status == ERROR_ALREADY_EXISTS;
}

static bool profile_dir(const wchar_t *name, wchar_t *out, size_t cap)
{
    DWORD got = GetEnvironmentVariableW(name, out, (DWORD)cap);

    return got > 0 && got < cap;
}

static void show(const char *label, const wchar_t *path)
{
    char utf8[1024];

    wide_to_utf8(path, utf8, sizeof(utf8));
    printf("  %-10s %s\n", label, utf8);
}

/* ---------------------------------------------------------------- */
/* registry                                                          */
/* ---------------------------------------------------------------- */

static bool reg_read(HKEY root, const wchar_t *key, const wchar_t *name,
                     wchar_t *out, size_t cap, DWORD *type)
{
    DWORD bytes = (DWORD)(cap * sizeof(*out));
    DWORD kind = 0;

    /* RRF_NOEXPAND: an expanded PATH would be written back expanded,
     * losing the %VARIABLES% the user set up. path_contains() expands a
     * segment at a time instead. */
    if (RegGetValueW(root, key, name,
                     RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND,
                     &kind, out, &bytes) != ERROR_SUCCESS)
        return false;
    out[cap - 1] = 0;
    if (type)
        *type = kind;
    return true;
}

static bool reg_write(HKEY root, const wchar_t *key, const wchar_t *name,
                      DWORD type, const wchar_t *value)
{
    return RegSetKeyValueW(root, key, name, type, value,
                           (DWORD)((wcslen(value) + 1) *
                                   sizeof(*value))) == ERROR_SUCCESS;
}

static bool reg_write_dword(HKEY root, const wchar_t *key,
                            const wchar_t *name, DWORD value)
{
    return RegSetKeyValueW(root, key, name, REG_DWORD, &value, sizeof(value)) ==
           ERROR_SUCCESS;
}

/* One ';'-separated PATH entry equals `dir` after expanding variables,
   ignoring case, surrounding blanks and trailing backslashes. */
static bool segment_matches(const wchar_t *text, size_t len,
                            const wchar_t *dir)
{
    wchar_t token[1024];
    wchar_t expanded[32768];
    size_t used;

    while (len && (text[0] == L' ' || text[0] == L'\t')) {
        text++;
        len--;
    }
    while (len && (text[len - 1] == L' ' || text[len - 1] == L'\t'))
        len--;
    if (len == 0 || len >= RICE_ARRAY_LEN(token))
        return false;
    memcpy(token, text, len * sizeof(*token));
    token[len] = 0;
    if (!ExpandEnvironmentStringsW(token, expanded, RICE_ARRAY_LEN(expanded)))
        wcscpy(expanded, token);
    used = wcslen(expanded);
    while (used && expanded[used - 1] == L'\\')
        expanded[--used] = 0;
    used = wcslen(dir);
    while (used && dir[used - 1] == L'\\')
        used--;
    return _wcsnicmp(expanded, dir, used) == 0 && expanded[used] == 0;
}

static bool path_contains(const wchar_t *value, const wchar_t *dir)
{
    size_t i = 0;

    for (;;) {
        size_t end = i;

        while (value[end] && value[end] != L';')
            end++;
        if (segment_matches(value + i, end - i, dir))
            return true;
        if (!value[end])
            return false;
        i = end + 1;
    }
}

/* Drops every entry equal to `dir`, keeping the rest byte for byte. */
static bool path_remove(wchar_t *value, const wchar_t *dir)
{
    static wchar_t out[32768];
    size_t used = 0;
    size_t i = 0;
    bool removed = false;

    for (;;) {
        size_t end = i;

        while (value[end] && value[end] != L';')
            end++;
        if (segment_matches(value + i, end - i, dir)) {
            removed = true;
        } else {
            if (used)
                out[used++] = L';';
            memcpy(out + used, value + i, (end - i) * sizeof(*out));
            used += end - i;
        }
        if (!value[end])
            break;
        i = end + 1;
    }
    out[used] = 0;
    if (removed)
        wcscpy(value, out);
    return removed;
}

static bool path_add(const wchar_t *dir)
{
    wchar_t value[32768];
    DWORD type = REG_EXPAND_SZ;
    size_t len;
    size_t dir_len = wcslen(dir);

    if (!reg_read(HKEY_CURRENT_USER, RICE_ENV_KEY, L"Path", value,
                  RICE_ARRAY_LEN(value), &type))
        value[0] = 0;
    if (path_contains(value, dir))
        return true;
    len = wcslen(value);
    if (len && value[len - 1] != L';')
        value[len++] = L';';
    if (len + dir_len + 1 > RICE_ARRAY_LEN(value))
        return false;
    memcpy(value + len, dir, (dir_len + 1) * sizeof(*value));
    return reg_write(HKEY_CURRENT_USER, RICE_ENV_KEY, L"Path", type, value);
}

static bool path_drop(const wchar_t *dir)
{
    wchar_t value[32768];
    DWORD type = REG_SZ;

    if (!reg_read(HKEY_CURRENT_USER, RICE_ENV_KEY, L"Path", value,
                  RICE_ARRAY_LEN(value), &type))
        return true;
    if (!path_remove(value, dir))
        return true;
    return reg_write(HKEY_CURRENT_USER, RICE_ENV_KEY, L"Path", type, value);
}

/* New shells pick the PATH up from this; running ones do not. */
static void notify_environment(void)
{
    SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                        (LPARAM)L"Environment", SMTO_ABORTIFHUNG, 5000, NULL);
}

/* ---------------------------------------------------------------- */
/* shortcuts                                                         */
/* ---------------------------------------------------------------- */

static bool make_shortcut(const wchar_t *lnk, const wchar_t *target,
                          const wchar_t *arguments,
                          const wchar_t *description,
                          const wchar_t *workdir)
{
    IShellLinkW *link = NULL;
    IPersistFile *file = NULL;
    bool ok = false;

    if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER,
                                &IID_IShellLinkW, (void **)&link)))
        return false;
    link->lpVtbl->SetPath(link, target);
    if (arguments)
        link->lpVtbl->SetArguments(link, arguments);
    link->lpVtbl->SetDescription(link, description);
    link->lpVtbl->SetWorkingDirectory(link, workdir);
    link->lpVtbl->SetIconLocation(link, target, 0);
    if (SUCCEEDED(link->lpVtbl->QueryInterface(link, &IID_IPersistFile,
                                              (void **)&file))) {
        ok = SUCCEEDED(file->lpVtbl->Save(file, lnk, TRUE));
        file->lpVtbl->Release(file);
    }
    link->lpVtbl->Release(link);
    return ok;
}

/* The Start menu folder of this user, where search looks. */
static bool start_menu_dir(wchar_t *out, size_t cap)
{
    wchar_t roaming[1024];

    if (!profile_dir(L"APPDATA", roaming, RICE_ARRAY_LEN(roaming)))
        return false;
    join(out, cap, roaming, L"Microsoft\\Windows\\Start Menu\\Programs");
    return true;
}

/* ---------------------------------------------------------------- */
/* files                                                             */
/* ---------------------------------------------------------------- */

/* Another name for the same binary: a hard link, or a copy when the file
 * system refuses one. Recreated on every install so an update reaches all
 * names. */
static bool alias_binary(const wchar_t *bin, const wchar_t *name)
{
    wchar_t target[1024];
    wchar_t link[1024];

    join(target, RICE_ARRAY_LEN(target), bin, L"rice.exe");
    join(link, RICE_ARRAY_LEN(link), bin, name);
    DeleteFileW(link);
    if (CreateHardLinkW(link, target, NULL))
        return true;
    return CopyFileW(target, link, FALSE) != 0;
}

static bool remove_tree(const wchar_t *path)
{
    WIN32_FIND_DATAW data;
    wchar_t pattern[1024];
    HANDLE find;
    bool ok = true;

    join(pattern, RICE_ARRAY_LEN(pattern), path, L"*");
    find = FindFirstFileW(pattern, &data);
    if (find == INVALID_HANDLE_VALUE)
        return RemoveDirectoryW(path) != 0 ||
               GetLastError() == ERROR_FILE_NOT_FOUND;
    do {
        wchar_t child[1024];

        if (wcscmp(data.cFileName, L".") == 0 ||
            wcscmp(data.cFileName, L"..") == 0)
            continue;
        join(child, RICE_ARRAY_LEN(child), path, data.cFileName);
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!remove_tree(child))
                ok = false;
        } else {
            SetFileAttributesW(child, FILE_ATTRIBUTE_NORMAL);
            if (!DeleteFileW(child))
                ok = false;
        }
    } while (FindNextFileW(find, &data));
    FindClose(find);
    if (!RemoveDirectoryW(path))
        ok = false;
    return ok;
}

/* A running exe cannot delete itself: leave a detached cmd that removes
 * it (and its now empty directory) once rice has exited. */
static void remove_self_later(const wchar_t *self)
{
    wchar_t command[4096];
    wchar_t dir[1024];
    STARTUPINFOW startup;
    PROCESS_INFORMATION process;

    wcscpy(dir, self);
    parent_dir(dir);
    _snwprintf(command, RICE_ARRAY_LEN(command) - 1,
               L"cmd.exe /d /c timeout /t 2 >nul & del /f /q \"%s\" 2>nul & "
               L"rmdir \"%s\" 2>nul",
               self, dir);
    command[RICE_ARRAY_LEN(command) - 1] = 0;
    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    if (CreateProcessW(NULL, command, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                       NULL, NULL, &startup, &process)) {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
}

/* ---------------------------------------------------------------- */
/* install                                                           */
/* ---------------------------------------------------------------- */

int rice_install(const char *dir, bool no_path)
{
    wchar_t local[1024];
    wchar_t root[1024];
    wchar_t bin[1024];
    wchar_t cache[1024];
    wchar_t config[1024];
    wchar_t self[1024];
    wchar_t exe_dir[1024];
    wchar_t target[1024];
    wchar_t gui[1024];
    wchar_t programs[1024];
    wchar_t lnk[1024];
    bool gui_exists = false;
    bool ok = true;
    int code = 0;

    if (!profile_dir(L"LOCALAPPDATA", local, RICE_ARRAY_LEN(local))) {
        fprintf(stderr, "rice: LOCALAPPDATA is not set\n");
        return 1;
    }
    if (dir && dir[0]) {
        if (!utf8_to_wide(dir, root, RICE_ARRAY_LEN(root))) {
            fprintf(stderr, "rice: cannot use install directory '%s'\n", dir);
            return 1;
        }
    } else {
        join(root, RICE_ARRAY_LEN(root), local, RICE_ROOT_NAME);
    }
    join(bin, RICE_ARRAY_LEN(bin), root, L"bin");
    join(cache, RICE_ARRAY_LEN(cache), root, L"cache");
    join(config, RICE_ARRAY_LEN(config), root, L"config");

    if (!ensure_dir(bin) || !ensure_dir(cache) || !ensure_dir(config)) {
        fprintf(stderr, "rice: cannot create the install directories\n");
        return 1;
    }

    if (!GetModuleFileNameW(NULL, self, RICE_ARRAY_LEN(self))) {
        fprintf(stderr, "rice: cannot find the running binary\n");
        return 1;
    }
    wcscpy(exe_dir, self);
    parent_dir(exe_dir);

    join(target, RICE_ARRAY_LEN(target), bin, L"rice.exe");
    if (_wcsicmp(self, target) != 0 && !CopyFileW(self, target, FALSE)) {
        fprintf(stderr, "rice: cannot copy rice.exe (is it running from "
                        "the install directory?)\n");
        ok = false;
    }
    join(gui, RICE_ARRAY_LEN(gui), exe_dir, L"rice-gui.exe");
    gui_exists = GetFileAttributesW(gui) != INVALID_FILE_ATTRIBUTES;
    if (gui_exists) {
        join(target, RICE_ARRAY_LEN(target), bin, L"rice-gui.exe");
        if (_wcsicmp(gui, target) != 0 && !CopyFileW(gui, target, FALSE))
            ok = false;
    }

    /* Short names for the same terminal. `cmd` is deliberately not one:
     * a cmd.exe in this directory would shadow or recurse into the real
     * command shell (rice's router runs cmd itself). */
    if (!alias_binary(bin, L"rt.exe") ||
        !alias_binary(bin, L"rice-terminal.exe"))
        ok = false;

    if (!no_path && !path_add(bin)) {
        fprintf(stderr, "rice: cannot update the user PATH\n");
        ok = false;
    }
    notify_environment();

    {
        wchar_t uninstall[1024];
        wchar_t icon[1024];
        wchar_t version[32];
        HANDLE file;
        WIN32_FIND_DATAW data;
        unsigned long long bytes = 0;
        wchar_t pattern[1024];

        join(icon, RICE_ARRAY_LEN(icon), bin, L"rice.exe");
        _snwprintf(uninstall, RICE_ARRAY_LEN(uninstall), L"\"%s\" uninstall",
                   icon);
        uninstall[RICE_ARRAY_LEN(uninstall) - 1] = 0;
        _snwprintf(version, RICE_ARRAY_LEN(version), L"%d.%d.%d",
                   RICE_VERSION_MAJOR, RICE_VERSION_MINOR, RICE_VERSION_PATCH);
        version[RICE_ARRAY_LEN(version) - 1] = 0;
        join(pattern, RICE_ARRAY_LEN(pattern), bin, L"*");
        file = FindFirstFileW(pattern, &data);
        if (file != INVALID_HANDLE_VALUE) {
            do {
                bytes += ((unsigned long long)data.nFileSizeHigh << 32) |
                         data.nFileSizeLow;
            } while (FindNextFileW(file, &data));
            FindClose(file);
        }
        reg_write(HKEY_CURRENT_USER, RICE_UNINSTALL_KEY, L"DisplayName",
                  REG_SZ, L"rice terminal");
        reg_write(HKEY_CURRENT_USER, RICE_UNINSTALL_KEY, L"DisplayVersion",
                  REG_SZ, version);
        reg_write(HKEY_CURRENT_USER, RICE_UNINSTALL_KEY, L"Publisher",
                  REG_SZ, L"rice");
        reg_write(HKEY_CURRENT_USER, RICE_UNINSTALL_KEY, L"InstallLocation",
                  REG_SZ, bin);
        reg_write(HKEY_CURRENT_USER, RICE_UNINSTALL_KEY, L"DisplayIcon",
                  REG_SZ, icon);
        reg_write(HKEY_CURRENT_USER, RICE_UNINSTALL_KEY, L"UninstallString",
                  REG_SZ, uninstall);
        reg_write_dword(HKEY_CURRENT_USER, RICE_UNINSTALL_KEY,
                        L"EstimatedSize", (DWORD)(bytes / 1024 + 1));
        reg_write_dword(HKEY_CURRENT_USER, RICE_UNINSTALL_KEY, L"NoModify", 1);
        reg_write_dword(HKEY_CURRENT_USER, RICE_UNINSTALL_KEY, L"NoRepair", 1);
    }

    /* Start menu: two entries so "rice" finds both front ends. COM is only
     * needed here, for IShellLink. */
    {
        HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

        if (start_menu_dir(programs, RICE_ARRAY_LEN(programs)) &&
            ensure_dir(programs)) {
            join(target, RICE_ARRAY_LEN(target), bin, L"rice.exe");
            join(lnk, RICE_ARRAY_LEN(lnk), programs, L"rice terminal.lnk");
            if (!make_shortcut(lnk, target, NULL, L"rice terminal router",
                               bin))
                ok = false;
            if (gui_exists) {
                join(target, RICE_ARRAY_LEN(target), bin, L"rice-gui.exe");
                join(lnk, RICE_ARRAY_LEN(lnk), programs,
                     L"rice terminal (window).lnk");
                if (!make_shortcut(lnk, target, NULL,
                                   L"rice terminal window", bin))
                    ok = false;
            }
        }
        if (SUCCEEDED(com))
            CoUninitialize();
    }

    if (ok) {
        printf("rice %s installed\n", RICE_VERSION_STRING);
        show("binaries", bin);
        show("cache", cache);
        show("config", config);
        if (no_path)
            printf("  %-10s left unchanged (--no-path)\n", "path");
        else
            printf("  %-10s added to the user PATH; open a new terminal\n",
                   "path");
        printf("  %-10s Start menu: search for rice\n", "shortcut");
        printf("  %-10s rice, rt, rice-terminal\n", "commands");
    } else {
        fprintf(stderr, "rice: install finished with errors\n");
        code = 1;
    }
    return code;
}

/* ---------------------------------------------------------------- */
/* uninstall                                                         */
/* ---------------------------------------------------------------- */

int rice_uninstall(bool purge)
{
    wchar_t local[1024];
    wchar_t root[1024];
    wchar_t bin[1024];
    wchar_t cache[1024];
    wchar_t config[1024];
    wchar_t self[1024];
    wchar_t value[1024];
    wchar_t programs[1024];
    wchar_t lnk[1024];
    bool installed;

    if (!profile_dir(L"LOCALAPPDATA", local, RICE_ARRAY_LEN(local))) {
        fprintf(stderr, "rice: LOCALAPPDATA is not set\n");
        return 1;
    }
    join(root, RICE_ARRAY_LEN(root), local, RICE_ROOT_NAME);
    join(bin, RICE_ARRAY_LEN(bin), root, L"bin");
    installed = reg_read(HKEY_CURRENT_USER, RICE_UNINSTALL_KEY,
                         L"InstallLocation", value, RICE_ARRAY_LEN(value),
                         NULL);
    if (installed) {
        wcscpy(bin, value);
        wcscpy(root, bin);
        parent_dir(root);
    }
    join(cache, RICE_ARRAY_LEN(cache), root, L"cache");
    join(config, RICE_ARRAY_LEN(config), root, L"config");

    if (!installed && GetFileAttributesW(bin) == INVALID_FILE_ATTRIBUTES) {
        printf("rice is not installed\n");
        return 0;
    }

    path_drop(bin);
    notify_environment();
    RegDeleteTreeW(HKEY_CURRENT_USER, RICE_UNINSTALL_KEY);

    if (start_menu_dir(programs, RICE_ARRAY_LEN(programs))) {
        join(lnk, RICE_ARRAY_LEN(lnk), programs, L"rice terminal.lnk");
        DeleteFileW(lnk);
        join(lnk, RICE_ARRAY_LEN(lnk), programs,
             L"rice terminal (window).lnk");
        DeleteFileW(lnk);
    }

    GetModuleFileNameW(NULL, self, RICE_ARRAY_LEN(self));
    if (_wcsnicmp(self, bin, wcslen(bin)) == 0 &&
        self[wcslen(bin)] == L'\\') {
        /* Uninstalling from the installed copy: every other name goes now,
         * a detached cmd removes the running exe and the directory. */
        WIN32_FIND_DATAW data;
        wchar_t pattern[1024];
        HANDLE find;

        join(pattern, RICE_ARRAY_LEN(pattern), bin, L"*");
        find = FindFirstFileW(pattern, &data);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                wchar_t child[1024];

                if (wcscmp(data.cFileName, L".") == 0 ||
                    wcscmp(data.cFileName, L"..") == 0)
                    continue;
                if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                    continue;
                join(child, RICE_ARRAY_LEN(child), bin, data.cFileName);
                if (_wcsicmp(child, self) != 0)
                    DeleteFileW(child);
            } while (FindNextFileW(find, &data));
            FindClose(find);
        }
        remove_self_later(self);
    } else {
        remove_tree(bin);
    }
    if (purge) {
        remove_tree(cache);
        remove_tree(config);
        RemoveDirectoryW(root);
    }

    printf("rice uninstalled\n");
    show("removed", bin);
    if (purge) {
        show("removed", cache);
        show("removed", config);
    } else {
        show("kept", cache);
        show("kept", config);
        printf("  %-10s use 'rice uninstall --purge' to delete them\n",
               "");
    }
    return 0;
}
