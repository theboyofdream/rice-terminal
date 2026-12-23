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
#include "rice/path.h"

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

/* Puts `dir` first on the user PATH: cmd resolves rice.cmd from the shell
 * directory before rice.exe from the bin directory. */
static bool path_first(const wchar_t *dir)
{
    wchar_t value[32768];
    DWORD type = REG_EXPAND_SZ;
    wchar_t out[32768];

    if (!reg_read(HKEY_CURRENT_USER, RICE_ENV_KEY, L"Path", value,
                  RICE_ARRAY_LEN(value), &type))
        value[0] = 0;
    path_remove(value, dir);
    if (value[0])
        _snwprintf(out, RICE_ARRAY_LEN(out), L"%s;%s", dir, value);
    else
        wcscpy(out, dir);
    out[RICE_ARRAY_LEN(out) - 1] = 0;
    return reg_write(HKEY_CURRENT_USER, RICE_ENV_KEY, L"Path", type, out);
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
    rice_path_join(out, cap, roaming, L"Microsoft\\Windows\\Start Menu\\Programs");
    return true;
}

/* ---------------------------------------------------------------- */
/* shell integration                                                 */
/* ---------------------------------------------------------------- */

/* A child process cannot change its parent's directory, so the wrappers run
 * rice and then cd in the caller's own shell. rice reports where it ended
 * through RICE_CWD_FILE. The scripts are pure ASCII and find the exe
 * relative to themselves (%~dp0 / $PSScriptRoot), so the install path never
 * has to be embedded in them. */
static const char rice_cmd_text[] =
    "@echo off\r\n"
    "setlocal\r\n"
    "set \"RICE_CWD_FILE=%TEMP%\\rice-cwd-%RANDOM%%RANDOM%.txt\"\r\n"
    "\"%~dp0..\\bin\\rice.exe\" %*\r\n"
    "set \"RICE_CODE=%ERRORLEVEL%\"\r\n"
    "set \"RICE_CWD=\"\r\n"
    "if exist \"%RICE_CWD_FILE%\" (\r\n"
    "    set /p RICE_CWD=<\"%RICE_CWD_FILE%\"\r\n"
    "    del \"%RICE_CWD_FILE%\" >nul 2>nul\r\n"
    ")\r\n"
    "endlocal & if not \"%RICE_CWD%\"==\"\" cd /d \"%RICE_CWD%\" & "
    "exit /b %RICE_CODE%\r\n";

static const char rice_ps1_text[] =
    "# rice shell integration, loaded from the PowerShell profile.\r\n"
    "# Defines a rice function that moves this shell to where rice ended\r\n"
    "# (a child process cannot change its parent's directory).\r\n"
    "$riceExe = Join-Path $PSScriptRoot '..\\bin\\rice.exe'\r\n"
    "\r\n"
    "function rice {\r\n"
    "    $riceCwdFile = Join-Path ([IO.Path]::GetTempPath()) "
    "('rice-cwd-' + $PID + '-' + [IO.Path]::GetRandomFileName())\r\n"
    "    $env:RICE_CWD_FILE = $riceCwdFile\r\n"
    "    try {\r\n"
    "        & $riceExe @args\r\n"
    "    } finally {\r\n"
    "        Remove-Item Env:\\RICE_CWD_FILE -ErrorAction SilentlyContinue\r\n"
    "        if (Test-Path -LiteralPath $riceCwdFile) {\r\n"
    "            $riceTarget = (Get-Content -LiteralPath $riceCwdFile -Raw)"
    ".Trim()\r\n"
    "            Remove-Item -LiteralPath $riceCwdFile -Force "
    "-ErrorAction SilentlyContinue\r\n"
    "            if ($riceTarget) { Set-Location -LiteralPath $riceTarget }\r\n"
    "        }\r\n"
    "    }\r\n"
    "}\r\n";

#define RICE_PROFILE_BEGIN "# >>> rice shell integration >>>"
#define RICE_PROFILE_END "# <<< rice shell integration <<<"

static bool write_text(const wchar_t *path, const char *text)
{
    FILE *file = _wfopen(path, L"wb");

    if (!file)
        return false;
    fputs(text, file);
    fclose(file);
    return true;
}

static bool profile_has_block(const wchar_t *profile)
{
    FILE *file = _wfopen(profile, L"rb");
    char line[4096];
    bool found = false;

    if (!file)
        return false;
    while (fgets(line, sizeof(line), file))
        if (strstr(line, RICE_PROFILE_BEGIN)) {
            found = true;
            break;
        }
    fclose(file);
    return found;
}

/* Appends the marked block that loads rice.ps1. A UTF-16 profile is left
   alone: appending ASCII bytes would corrupt it. */
static bool profile_add(const wchar_t *profile, const wchar_t *shell_dir)
{
    FILE *file;
    unsigned char head[2] = { 0, 0 };
    char shell_utf8[1024];
    wchar_t parent[1024];

    if (profile_has_block(profile))
        return true;
    wcscpy(parent, profile);
    parent_dir(parent);
    SHCreateDirectoryExW(NULL, parent, NULL);
    file = _wfopen(profile, L"ab+");
    if (!file)
        return false;
    if (fread(head, 1, sizeof(head), file) == sizeof(head) &&
        ((head[0] == 0xFF && head[1] == 0xFE) ||
         (head[0] == 0xFE && head[1] == 0xFF))) {
        fclose(file);
        return false;
    }
    fseek(file, 0, SEEK_END);
    wide_to_utf8(shell_dir, shell_utf8, sizeof(shell_utf8));
    /* Guarded, so a stale block after an uninstall is harmless: it must not
     * error on every shell start. */
    fprintf(file,
            "\r\n%s\r\n"
            "if (Test-Path -LiteralPath \"%s\\rice.ps1\") "
            "{ . \"%s\\rice.ps1\" }\r\n%s\r\n",
            RICE_PROFILE_BEGIN, shell_utf8, shell_utf8, RICE_PROFILE_END);
    fclose(file);
    return true;
}

static bool profile_remove(const wchar_t *profile)
{
    FILE *file = _wfopen(profile, L"rb");
    FILE *out;
    wchar_t temp[1024];
    char line[4096];
    bool inside = false;
    bool removed = false;

    if (!file)
        return true;
    _snwprintf(temp, RICE_ARRAY_LEN(temp), L"%s.rice-tmp", profile);
    temp[RICE_ARRAY_LEN(temp) - 1] = 0;
    out = _wfopen(temp, L"wb");
    if (!out) {
        fclose(file);
        return false;
    }
    while (fgets(line, sizeof(line), file)) {
        if (strstr(line, RICE_PROFILE_BEGIN)) {
            inside = true;
            removed = true;
            continue;
        }
        if (inside && strstr(line, RICE_PROFILE_END)) {
            inside = false;
            continue;
        }
        if (!inside)
            fputs(line, out);
    }
    fclose(file);
    fclose(out);
    if (!removed) {
        DeleteFileW(temp);
        return true;
    }
    return MoveFileExW(temp, profile, MOVEFILE_REPLACE_EXISTING) != 0;
}

/* The profiles PowerShell 5.1 and pwsh load by default. */
static bool profile_paths(wchar_t *ps5, size_t cap5, wchar_t *ps7, size_t cap7)
{
    PWSTR documents = NULL;
    bool ok = false;

    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Documents, 0, NULL,
                                       &documents))) {
        _snwprintf(ps5, cap5,
                   L"%s\\WindowsPowerShell\\Microsoft.PowerShell_profile.ps1",
                   documents);
        ps5[cap5 - 1] = 0;
        _snwprintf(ps7, cap7,
                   L"%s\\PowerShell\\Microsoft.PowerShell_profile.ps1",
                   documents);
        ps7[cap7 - 1] = 0;
        ok = true;
        CoTaskMemFree(documents);
    }
    return ok;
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

    rice_path_join(target, RICE_ARRAY_LEN(target), bin, L"rice.exe");
    rice_path_join(link, RICE_ARRAY_LEN(link), bin, name);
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

    rice_path_join(pattern, RICE_ARRAY_LEN(pattern), path, L"*");
    find = FindFirstFileW(pattern, &data);
    if (find == INVALID_HANDLE_VALUE)
        return RemoveDirectoryW(path) != 0 ||
               GetLastError() == ERROR_FILE_NOT_FOUND;
    do {
        wchar_t child[1024];

        if (wcscmp(data.cFileName, L".") == 0 ||
            wcscmp(data.cFileName, L"..") == 0)
            continue;
        rice_path_join(child, RICE_ARRAY_LEN(child), path, data.cFileName);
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
    wchar_t shell_dir[1024];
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
        rice_path_join(root, RICE_ARRAY_LEN(root), local, RICE_ROOT_NAME);
    }
    rice_path_join(bin, RICE_ARRAY_LEN(bin), root, L"bin");
    rice_path_join(cache, RICE_ARRAY_LEN(cache), root, L"cache");
    rice_path_join(config, RICE_ARRAY_LEN(config), root, L"config");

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

    rice_path_join(target, RICE_ARRAY_LEN(target), bin, L"rice.exe");
    if (_wcsicmp(self, target) != 0 && !CopyFileW(self, target, FALSE)) {
        fprintf(stderr, "rice: cannot copy rice.exe (is it running from "
                        "the install directory?)\n");
        ok = false;
    }
    rice_path_join(gui, RICE_ARRAY_LEN(gui), exe_dir, L"rice-gui.exe");
    gui_exists = GetFileAttributesW(gui) != INVALID_FILE_ATTRIBUTES;
    if (gui_exists) {
        rice_path_join(target, RICE_ARRAY_LEN(target), bin, L"rice-gui.exe");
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

        rice_path_join(icon, RICE_ARRAY_LEN(icon), bin, L"rice.exe");
        _snwprintf(uninstall, RICE_ARRAY_LEN(uninstall), L"\"%s\" uninstall",
                   icon);
        uninstall[RICE_ARRAY_LEN(uninstall) - 1] = 0;
        _snwprintf(version, RICE_ARRAY_LEN(version), L"%d.%d.%d",
                   RICE_VERSION_MAJOR, RICE_VERSION_MINOR, RICE_VERSION_PATCH);
        version[RICE_ARRAY_LEN(version) - 1] = 0;
        rice_path_join(pattern, RICE_ARRAY_LEN(pattern), bin, L"*");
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
            rice_path_join(target, RICE_ARRAY_LEN(target), bin, L"rice.exe");
            rice_path_join(lnk, RICE_ARRAY_LEN(lnk), programs, L"rice terminal.lnk");
            if (!make_shortcut(lnk, target, NULL, L"rice terminal router",
                               bin))
                ok = false;
            if (gui_exists) {
                rice_path_join(target, RICE_ARRAY_LEN(target), bin, L"rice-gui.exe");
                rice_path_join(lnk, RICE_ARRAY_LEN(lnk), programs,
                     L"rice terminal (window).lnk");
                if (!make_shortcut(lnk, target, NULL,
                                   L"rice terminal window", bin))
                    ok = false;
            }
        }
        if (SUCCEEDED(com))
            CoUninitialize();
    }

    /* Shell integration: wrappers that keep the caller's shell in rice's
     * last directory, plus the profile hook that loads the PowerShell one.
     * The shell directory goes first on PATH so cmd picks rice.cmd over
     * rice.exe. */
    rice_path_join(shell_dir, RICE_ARRAY_LEN(shell_dir), root, L"shell");
    if (!ensure_dir(shell_dir)) {
        ok = false;
    } else {
        static const wchar_t *const wrappers[] = {
            L"rice.cmd", L"rt.cmd", L"rice-terminal.cmd"
        };
        size_t w;

        for (w = 0; w < RICE_ARRAY_LEN(wrappers); w++) {
            rice_path_join(lnk, RICE_ARRAY_LEN(lnk), shell_dir, wrappers[w]);
            if (!write_text(lnk, rice_cmd_text))
                ok = false;
        }
        rice_path_join(lnk, RICE_ARRAY_LEN(lnk), shell_dir, L"rice.ps1");
        if (!write_text(lnk, rice_ps1_text))
            ok = false;
        if (!no_path && !path_first(shell_dir)) {
            fprintf(stderr, "rice: cannot update the user PATH\n");
            ok = false;
        }
        notify_environment();
        {
            wchar_t ps5[1024];
            wchar_t ps7[1024];

            if (profile_paths(ps5, RICE_ARRAY_LEN(ps5), ps7,
                              RICE_ARRAY_LEN(ps7))) {
                profile_add(ps5, shell_dir);
                profile_add(ps7, shell_dir);
            }
        }
    }

    if (ok) {
        printf("rice %s installed\n", RICE_VERSION_STRING);
        show("binaries", bin);
        show("cache", cache);
        show("config", config);
        show("shell", shell_dir);
        if (no_path)
            printf("  %-10s left unchanged (--no-path)\n", "path");
        else
            printf("  %-10s shell dir first, binaries after; open a new "
                   "terminal\n", "path");
        printf("  %-10s Start menu: search for rice\n", "shortcut");
        printf("  %-10s rice, rt, rice-terminal (cwd kept on exit)\n",
               "commands");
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
    wchar_t shell_dir[1024];
    bool installed;

    if (!profile_dir(L"LOCALAPPDATA", local, RICE_ARRAY_LEN(local))) {
        fprintf(stderr, "rice: LOCALAPPDATA is not set\n");
        return 1;
    }
    rice_path_join(root, RICE_ARRAY_LEN(root), local, RICE_ROOT_NAME);
    rice_path_join(bin, RICE_ARRAY_LEN(bin), root, L"bin");
    installed = reg_read(HKEY_CURRENT_USER, RICE_UNINSTALL_KEY,
                         L"InstallLocation", value, RICE_ARRAY_LEN(value),
                         NULL);
    if (installed) {
        wcscpy(bin, value);
        wcscpy(root, bin);
        parent_dir(root);
    }
    rice_path_join(cache, RICE_ARRAY_LEN(cache), root, L"cache");
    rice_path_join(config, RICE_ARRAY_LEN(config), root, L"config");

    if (!installed && GetFileAttributesW(bin) == INVALID_FILE_ATTRIBUTES) {
        printf("rice is not installed\n");
        return 0;
    }

    path_drop(bin);
    rice_path_join(shell_dir, RICE_ARRAY_LEN(shell_dir), root, L"shell");
    path_drop(shell_dir);
    notify_environment();
    RegDeleteTreeW(HKEY_CURRENT_USER, RICE_UNINSTALL_KEY);
    {
        wchar_t ps5[1024];
        wchar_t ps7[1024];

        if (profile_paths(ps5, RICE_ARRAY_LEN(ps5), ps7, RICE_ARRAY_LEN(ps7))) {
            profile_remove(ps5);
            profile_remove(ps7);
        }
    }
    remove_tree(shell_dir);

    if (start_menu_dir(programs, RICE_ARRAY_LEN(programs))) {
        rice_path_join(lnk, RICE_ARRAY_LEN(lnk), programs, L"rice terminal.lnk");
        DeleteFileW(lnk);
        rice_path_join(lnk, RICE_ARRAY_LEN(lnk), programs,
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

        rice_path_join(pattern, RICE_ARRAY_LEN(pattern), bin, L"*");
        find = FindFirstFileW(pattern, &data);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                wchar_t child[1024];

                if (wcscmp(data.cFileName, L".") == 0 ||
                    wcscmp(data.cFileName, L"..") == 0)
                    continue;
                if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                    continue;
                rice_path_join(child, RICE_ARRAY_LEN(child), bin, data.cFileName);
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
