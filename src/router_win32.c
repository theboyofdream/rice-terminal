#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN

#include "rice/router.h"

#include "rice/pty.h"

#include <windows.h>

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

typedef enum {
    SHELL_CMD = 0,
    SHELL_PWSH = 1,
} shell_kind;

typedef struct {
    rice_console *console;
    const rice_router_io *io;
    char last; /* last byte written, 0 when nothing yet */
    bool tty;  /* interactive session: children may take the terminal */
} sink;

/* ------------------------------------------------------------------ */
/* helpers                                                            */
/* ------------------------------------------------------------------ */

static const char *skip_space(const char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    return s;
}

static size_t token_length(const char *s)
{
    size_t len = 0;

    while (s[len] && s[len] != ' ' && s[len] != '\t')
        len++;
    return len;
}

static bool starts_with_ci(const char *s, const char *prefix)
{
    while (*prefix) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix))
            return false;
        s++;
        prefix++;
    }
    return true;
}

static bool contains_ci(const char *hay, const char *needle)
{
    size_t n = strlen(needle);

    if (n == 0)
        return false;
    for (; *hay; hay++)
        if (_strnicmp(hay, needle, n) == 0)
            return true;
    return false;
}

static wchar_t *wide_from_utf8(const char *text)
{
    int len = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
    wchar_t *wide;

    if (len <= 0)
        return NULL;
    wide = malloc((size_t)len * sizeof(*wide));
    if (!wide)
        return NULL;
    MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, len);
    return wide;
}

static void wide_from_utf8_buf(const char *text, wchar_t *dst, size_t cap)
{
    if (MultiByteToWideChar(CP_UTF8, 0, text, -1, dst, (int)cap) <= 0)
        dst[0] = 0;
}

static bool utf8_from_wide_buf(const wchar_t *text, char *dst, size_t cap)
{
    return WideCharToMultiByte(CP_UTF8, 0, text, -1, dst, (int)cap, NULL, NULL) > 0;
}

/* ------------------------------------------------------------------ */
/* output                                                             */
/* ------------------------------------------------------------------ */

static void sink_raw(sink *out, const char *data, size_t len)
{
    if (len == 0)
        return;
    if (out->console)
        rice_console_write(out->console, data, len);
    else if (out->io && out->io->write)
        out->io->write(out->io->user, data, len);
    else {
        fwrite(data, 1, len, stdout);
        fflush(stdout);
    }
    out->last = data[len - 1];
}

static void sink_write(sink *out, const char *text)
{
    sink_raw(out, text, strlen(text));
}

static void sink_printf(sink *out, const char *fmt, ...)
{
    char stack[1024];
    va_list args;
    int len;

    va_start(args, fmt);
    len = vsnprintf(stack, sizeof(stack), fmt, args);
    va_end(args);
    if (len < 0)
        return;
    if ((size_t)len < sizeof(stack)) {
        sink_raw(out, stack, (size_t)len);
        return;
    }

    {
        char *heap = malloc((size_t)len + 1);

        if (!heap)
            return;
        va_start(args, fmt);
        vsnprintf(heap, (size_t)len + 1, fmt, args);
        va_end(args);
        sink_raw(out, heap, (size_t)len);
        free(heap);
    }
}

/* Child output arrives in UTF-8 (pwsh) or the console codepage (cmd). */
static void sink_write_cp(sink *out, const char *data, size_t len, UINT codepage)
{
    wchar_t wide[2048];
    char utf8[8192];

    if (codepage == CP_UTF8 || codepage == 0) {
        sink_raw(out, data, len);
        return;
    }

    while (len > 0) {
        int chunk = len < 1024 ? (int)len : 1024;
        int wlen = MultiByteToWideChar(codepage, 0, data, chunk, wide, 2048);

        if (wlen > 0) {
            int ulen = WideCharToMultiByte(CP_UTF8, 0, wide, wlen, utf8,
                                           (int)sizeof(utf8), NULL, NULL);
            if (ulen > 0)
                sink_raw(out, utf8, (size_t)ulen);
        }
        data += chunk;
        len -= (size_t)chunk;
    }
}

/* ------------------------------------------------------------------ */
/* classifiers                                                        */
/* ------------------------------------------------------------------ */

/* Get-ChildItem, Write-Host, ... */
static bool is_verb_noun(const char *token, size_t len)
{
    size_t i, dash = len;

    for (i = 0; i < len; i++) {
        if (token[i] == '-') {
            dash = i;
            break;
        }
    }
    if (dash == 0 || dash == len || dash + 1 >= len)
        return false;
    for (i = 0; i < dash; i++) {
        if (!isalpha((unsigned char)token[i]))
            return false;
    }
    if (!isalpha((unsigned char)token[dash + 1]))
        return false;
    for (i = dash + 1; i < len; i++) {
        if (!isalnum((unsigned char)token[i]) && token[i] != '_')
            return false;
    }
    return true;
}

static bool token_matches(const char *token, size_t len, const char *word)
{
    return strlen(word) == len && _strnicmp(token, word, len) == 0;
}

static const char *const cmd_words[] = {
    "dir", "copy", "move", "del", "erase", "ren", "rename", "md", "mkdir",
    "rd", "rmdir", "type", "more", "find", "findstr", "fc", "comp", "xcopy",
    "robocopy", "attrib", "icacls", "cacls", "takeown", "net", "ping", "tracert",
    "ipconfig", "tasklist", "taskkill", "sc", "reg", "whoami", "ver", "vol",
    "title", "color", "prompt", "assoc", "ftype", "call", "goto", "if", "for",
    "start", "echo", "cls", "set", "setx", "path", "subst", "tree", "where",
    "format", "wmic", "gpupdate", "gpresult", "shutdown", "logoff", "chkdsk",
    "sfc", "systeminfo", "driverquery", "schtasks", "certutil", "chcp", "date",
    "time", "break", "pause", "popd", "pushd", "shift", "verify", "label",
    "mode", "print", "recover", "replace", "findstr", "openfiles", "diskpart",
};

/* Unix habits that PowerShell aliases and cmd does not. */
static const char *const ps_alias_words[] = {
    "ls", "cat", "pwd", "rm", "cp", "mv", "ps", "kill",
};

static bool has_ps_pipeline(const char *line)
{
    const char *pipe = strchr(line, '|');

    while (pipe) {
        const char *next = skip_space(pipe + 1);
        size_t len = token_length(next);

        if (len && (is_verb_noun(next, len) || token_matches(next, len, "select") ||
                    token_matches(next, len, "where") || token_matches(next, len, "foreach") ||
                    token_matches(next, len, "sort") || token_matches(next, len, "measure") ||
                    token_matches(next, len, "group") || token_matches(next, len, "format")))
            return true;
        pipe = strchr(pipe + 1, '|');
    }
    return false;
}

static bool has_ps_operator(const char *line)
{
    static const char *const ops[] = {
        " -eq ", " -ne ", " -like ", " -match ", " -contains ", " -gt ", " -lt ",
        " -ge ", " -le ", " -and ", " -or ", " -not ", " -replace ", " -split ",
        " -join ", " -is ", " -as ",
    };
    size_t i;

    for (i = 0; i < RICE_ARRAY_LEN(ops); i++)
        if (contains_ci(line, ops[i]))
            return true;
    return false;
}

static shell_kind classify(const char *line)
{
    const char *token = skip_space(line);
    size_t len = token_length(token);
    size_t i;

    if (is_verb_noun(token, len))
        return SHELL_PWSH;
    if (strchr(line, '$') || strstr(line, "::") || strchr(line, '`') ||
        strstr(line, "@{") || strstr(line, "@("))
        return SHELL_PWSH;
    if (has_ps_operator(line))
        return SHELL_PWSH;
    if (has_ps_pipeline(line))
        return SHELL_PWSH;

    for (i = 0; i < RICE_ARRAY_LEN(ps_alias_words); i++)
        if (token_matches(token, len, ps_alias_words[i]))
            return SHELL_PWSH;

    for (i = 0; i < RICE_ARRAY_LEN(cmd_words); i++)
        if (token_matches(token, len, cmd_words[i]))
            return SHELL_CMD;

    return SHELL_CMD;
}

/* ------------------------------------------------------------------ */
/* process execution                                                  */
/* ------------------------------------------------------------------ */

static const wchar_t *cmd_shell(void)
{
    static wchar_t path[MAX_PATH];

    if (!path[0]) {
        DWORD len = GetEnvironmentVariableW(L"COMSPEC", path, MAX_PATH);
        if (len == 0 || len >= MAX_PATH)
            wcscpy(path, L"cmd.exe");
    }
    return path;
}

static const wchar_t *pwsh_shell(void)
{
    static wchar_t path[MAX_PATH];

    if (!path[0]) {
        if (SearchPathW(NULL, L"pwsh.exe", NULL, MAX_PATH, path, NULL) == 0 &&
            SearchPathW(NULL, L"powershell.exe", NULL, MAX_PATH, path, NULL) == 0)
            return NULL;
    }
    return path;
}

/* Length of text as a quoted argv element (CommandLineToArgvW rules). */
static size_t quoted_length(const wchar_t *text)
{
    size_t len = 2; /* the surrounding quotes */
    size_t run = 0;

    for (; *text; text++) {
        if (*text == L'\\') {
            run++;
            len++;
        } else if (*text == L'"') {
            len += run + 2; /* double the run, then \" */
            run = 0;
        } else {
            run = 0;
            len++;
        }
    }
    return len + run; /* trailing run is doubled before the closing quote */
}

static wchar_t *append_quoted(wchar_t *out, const wchar_t *text)
{
    size_t run = 0;

    *out++ = L'"';
    for (; *text; text++) {
        if (*text == L'\\') {
            run++;
            *out++ = L'\\';
        } else if (*text == L'"') {
            while (run--)
                *out++ = L'\\';
            *out++ = L'\\';
            *out++ = L'"';
            run = 0;
        } else {
            run = 0;
            *out++ = *text;
        }
    }
    while (run--)
        *out++ = L'\\';
    *out++ = L'"';
    *out = 0;
    return out;
}

static wchar_t *build_command_line(const char *line, shell_kind kind)
{
    wchar_t *text = wide_from_utf8(line);
    wchar_t *result = NULL;
    size_t cap;

    if (!text)
        return NULL;

    if (kind == SHELL_CMD) {
        const wchar_t *shell = cmd_shell();

        cap = wcslen(shell) + wcslen(text) + 32;
        result = malloc(cap * sizeof(*result));
        if (result)
            swprintf(result, cap, L"\"%ls\" /d /c %ls", shell, text);
    } else {
        const wchar_t *shell = pwsh_shell();
        const wchar_t *prefix =
            L"try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8; "
            L"$OutputEncoding = [System.Text.Encoding]::UTF8 } catch { }; ";
        const wchar_t *options = L" -NoLogo -NoProfile -NonInteractive -Command ";
        wchar_t *script;
        wchar_t *out;
        size_t script_len;

        if (!shell) {
            free(text);
            return NULL;
        }
        script_len = wcslen(prefix) + wcslen(text);
        script = malloc((script_len + 1) * sizeof(*script));
        if (!script) {
            free(text);
            return NULL;
        }
        wcscpy(script, prefix);
        wcscat(script, text);
        free(text);

        /* -EncodedCommand makes pwsh serialize redirected errors as CLIXML;
         * a plain quoted -Command keeps them readable. */
        cap = wcslen(shell) + wcslen(options) + quoted_length(script) + 8;
        out = malloc(cap * sizeof(*out));
        if (!out) {
            free(script);
            return NULL;
        }
        result = out;
        *out++ = L'"';
        wcscpy(out, shell);
        out += wcslen(shell);
        *out++ = L'"';
        wcscpy(out, options);
        out += wcslen(options);
        append_quoted(out, script);
        free(script);
        return result;
    }

    free(text);
    return result;
}

static int run_program(sink *out, const wchar_t *command_line, UINT codepage)
{
    SECURITY_ATTRIBUTES inherit = { sizeof(inherit), NULL, TRUE };
    STARTUPINFOW startup;
    PROCESS_INFORMATION process;
    HANDLE read_end = NULL, write_end = NULL, null_in = NULL;
    HANDLE job = NULL;
    bool null_in_owned = false;
    char buf[8192];
    DWORD code = 0;
    BOOL started;
    /* A child may call chcp (or pwsh may retune the console); put the
     * codepages back so later children and rice's own input stay correct. */
    UINT saved_in_cp = GetConsoleCP();
    UINT saved_out_cp = GetConsoleOutputCP();

    if (!CreatePipe(&read_end, &write_end, &inherit, 0))
        return -1;
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);

    null_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                          &inherit, OPEN_EXISTING, 0, NULL);
    if (null_in == INVALID_HANDLE_VALUE)
        null_in = NULL;
    else
        null_in_owned = true;
    if (!null_in)
        null_in = GetStdHandle(STD_INPUT_HANDLE);

    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = null_in;
    startup.hStdOutput = write_end;
    startup.hStdError = write_end;

    ZeroMemory(&process, sizeof(process));
    started = CreateProcessW(NULL, (wchar_t *)command_line, NULL, NULL, TRUE, 0,
                             NULL, NULL, &startup, &process);
    CloseHandle(write_end);
    if (!started) {
        DWORD error = GetLastError();

        sink_printf(out, "rice: cannot start command (error %lu)\r\n",
                    (unsigned long)error);
        CloseHandle(read_end);
        if (null_in_owned)
            CloseHandle(null_in);
        return -1;
    }

    /* A job groups the shell with anything it spawns, so the host can stop
     * a pipeline (or a slow program) as a whole. Closing the job at the end
     * does not kill survivors, so `start` still detaches cleanly. */
    job = CreateJobObjectW(NULL, NULL);
    if (job && !AssignProcessToJobObject(job, process.hProcess)) {
        CloseHandle(job);
        job = NULL;
    }
    if (out->io && out->io->child)
        out->io->child(out->io->user, job);

    for (;;) {
        DWORD got = 0;

        if (!ReadFile(read_end, buf, sizeof(buf), &got, NULL) || got == 0)
            break;
        sink_write_cp(out, buf, got, codepage);
    }

    WaitForSingleObject(process.hProcess, INFINITE);
    GetExitCodeProcess(process.hProcess, &code);
    if (out->io && out->io->child)
        out->io->child(out->io->user, NULL);
    if (job)
        CloseHandle(job);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(read_end);
    if (null_in_owned)
        CloseHandle(null_in);
    if (saved_out_cp)
        SetConsoleOutputCP(saved_out_cp);
    if (saved_in_cp)
        SetConsoleCP(saved_in_cp);
    return (int)code;
}

/* Programs that only work with the real terminal: REPLs, pagers, shells and
 * full-screen tools. With a NUL stdin they see EOF and exit silently, which
 * is what made `node` look like it did nothing. */
static const char *const interactive_programs[] = {
    "node", "nodejs", "deno", "bun",
    "python", "python3", "py", "ipython",
    "ruby", "irb", "perl", "php", "lua", "luajit", "julia",
    "sqlite3", "mysql", "psql", "mongosh", "redis-cli",
    "ssh", "telnet", "ftp", "sftp",
    "vim", "vi", "nvim", "nano", "emacs", "less", "more",
    "top", "htop", "btop", "gdb", "lldb",
    "cmd", "pwsh", "powershell", "bash", "sh", "zsh", "wsl",
    "tmux", "screen",
};

/* First word of the line, minus quotes, directories and a trailing .exe. */
static bool is_interactive_program(const char *line)
{
    const char *start = skip_space(line);
    const char *end;
    const char *base = start;
    const char *p;
    size_t len;
    size_t i;

    if (*start == '"') {
        start++;
        end = strchr(start, '"');
        if (!end)
            end = start + strlen(start);
    } else {
        end = start + token_length(start);
    }

    for (p = start; p < end; p++)
        if (*p == '\\' || *p == '/')
            base = p + 1;

    len = (size_t)(end - base);
    if (len > 4 && _strnicmp(base + len - 4, ".exe", 4) == 0)
        len -= 4;
    if (len == 0)
        return false;

    for (i = 0; i < RICE_ARRAY_LEN(interactive_programs); i++)
        if (token_matches(base, len, interactive_programs[i]))
            return true;
    return false;
}

/* Runs a command with the console attached instead of pipes, so the program
 * gets a TTY: echo, line editing, Ctrl+C and its own screen handling. */
static int run_attached(sink *out, const wchar_t *command_line)
{
    STARTUPINFOW startup;
    PROCESS_INFORMATION process;
    DWORD code = 0;
    HANDLE handles[3];
    size_t i;
    UINT saved_in_cp = GetConsoleCP();
    UINT saved_out_cp = GetConsoleOutputCP();

    rice_console_suspend(out->console);

    /* The child inherits our standard handles, so they must be inheritable;
     * otherwise it starts without a stdin/stdout and exits at once. */
    handles[0] = GetStdHandle(STD_INPUT_HANDLE);
    handles[1] = GetStdHandle(STD_OUTPUT_HANDLE);
    handles[2] = GetStdHandle(STD_ERROR_HANDLE);
    for (i = 0; i < RICE_ARRAY_LEN(handles); i++)
        if (handles[i] && handles[i] != INVALID_HANDLE_VALUE)
            SetHandleInformation(handles[i], HANDLE_FLAG_INHERIT,
                                 HANDLE_FLAG_INHERIT);

    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);

    ZeroMemory(&process, sizeof(process));
    if (!CreateProcessW(NULL, (wchar_t *)command_line, NULL, NULL, TRUE, 0,
                        NULL, NULL, &startup, &process)) {
        DWORD error = GetLastError();

        rice_console_resume(out->console);
        sink_printf(out, "rice: cannot start command (error %lu)\r\n",
                    (unsigned long)error);
        return -1;
    }

    WaitForSingleObject(process.hProcess, INFINITE);
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);

    rice_console_resume(out->console);
    if (saved_out_cp)
        SetConsoleOutputCP(saved_out_cp);
    if (saved_in_cp)
        SetConsoleCP(saved_in_cp);
    if (rice_console_column(out->console) > 0)
        sink_write(out, "\r\n");
    out->last = '\n';
    return (int)code;
}

/* PTY output is already UTF-8; hand it straight to the host. */
static void pty_output(void *user, const char *data, size_t len)
{
    const rice_router_io *io = user;

    if (len && io->write)
        io->write(io->user, data, len);
}

/* Runs an interactive command under ConPTY for a host that has no console
 * of its own (the GUI). Keyboard bytes come from io->read. */
static int run_pty(sink *out, const wchar_t *command_line)
{
    const rice_router_io *io = out->io;
    rice_pty_options options;
    rice_pty *pty;
    int cols = 80, rows = 24;
    int code = 0;
    char buf[4096];

    if (!io || !io->write || !io->read)
        return -1;

    if (io->size && (!io->size(io->user, &cols, &rows) || cols < 1 || rows < 1)) {
        cols = 80;
        rows = 24;
    }

    memset(&options, 0, sizeof(options));
    options.command_line = command_line;
    options.cols = cols;
    options.rows = rows;
    options.on_output = pty_output;
    options.user = (void *)io;

    if (io->tty)
        io->tty(io->user, true);
    pty = rice_pty_spawn(&options);
    if (!pty) {
        if (io->tty)
            io->tty(io->user, false);
        sink_printf(out, "rice: cannot start command\r\n");
        return -1;
    }
    if (io->attach)
        io->attach(io->user, pty);

    for (;;) {
        int got = io->read(io->user, buf, sizeof(buf), 30);

        if (got < 0)
            break;
        if (got > 0)
            rice_pty_write(pty, buf, (size_t)got);
        if (rice_pty_wait(pty, &code, 0))
            break;
    }

    if (io->attach)
        io->attach(io->user, NULL);
    rice_pty_wait(pty, &code, 2000);
    rice_pty_free(pty);
    if (io->tty)
        io->tty(io->user, false);
    out->last = '\n';
    return code;
}

static int execute(sink *out, const char *line, shell_kind kind, bool force_tty)
{
    wchar_t *command_line = build_command_line(line, kind);
    UINT codepage;
    int code;

    if (!command_line) {
        sink_printf(out, "rice: %s is not available\r\n",
                    kind == SHELL_PWSH ? "PowerShell" : "cmd");
        return 127;
    }

    /* pwsh writes UTF-8; cmd writes in the console's active output codepage,
     * which may differ from the OEM default if something ran chcp. */
    codepage = kind == SHELL_PWSH ? CP_UTF8 : GetConsoleOutputCP();
    if (codepage == 0)
        codepage = GetOEMCP();

    if (out->tty && (force_tty || is_interactive_program(line))) {
        if (out->console)
            code = run_attached(out, command_line);
        else if (out->io)
            code = run_pty(out, command_line);
        else
            code = run_program(out, command_line, codepage);
        if (code == (int)0xC000013A) /* Ctrl+C killed the child */
            code = 130;
    } else {
        code = run_program(out, command_line, codepage);
    }
    free(command_line);
    return code;
}

/* ------------------------------------------------------------------ */
/* builtins                                                           */
/* ------------------------------------------------------------------ */

static void print_cwd(sink *out)
{
    wchar_t wide[1024];
    char utf8[4096];

    if (!GetCurrentDirectoryW((DWORD)RICE_ARRAY_LEN(wide), wide))
        wcscpy(wide, L"?");
    if (utf8_from_wide_buf(wide, utf8, sizeof(utf8)))
        sink_printf(out, "%s\r\n", utf8);
}

static void strip_quotes(wchar_t *text)
{
    size_t len = wcslen(text);

    if (len >= 2 && text[0] == L'"' && text[len - 1] == L'"') {
        memmove(text, text + 1, (len - 2) * sizeof(wchar_t));
        text[len - 2] = 0;
    }
}

static int change_dir(sink *out, const char *argument)
{
    wchar_t target[1024];
    const char *text = skip_space(argument);

    if (!*text) {
        print_cwd(out);
        return 0;
    }

    wide_from_utf8_buf(text, target, RICE_ARRAY_LEN(target));
    if (wcsncmp(target, L"/d ", 3) == 0)
        memmove(target, target + 3, (wcslen(target + 3) + 1) * sizeof(wchar_t));

    if (target[0] == L'~') {
        wchar_t home[1024];

        if (GetEnvironmentVariableW(L"USERPROFILE", home, RICE_ARRAY_LEN(home))) {
            size_t used = wcslen(home);

            if (used + wcslen(target) < RICE_ARRAY_LEN(target))
                wcscat(home, target + 1);
            wcscpy(target, home);
        }
    }

    /* "D:" means the root of that drive when used with SetCurrentDirectory. */
    if (iswalpha(target[0]) && target[1] == L':' && target[2] == 0) {
        target[2] = L'\\';
        target[3] = 0;
    }

    strip_quotes(target);
    if (!SetCurrentDirectoryW(target)) {
        sink_printf(out, "rice: cd: no such directory: %s\r\n", text);
        return 1;
    }
    return 0;
}

static bool is_drive_change(const char *line)
{
    const char *rest;

    if (!isalpha((unsigned char)line[0]) || line[1] != ':')
        return false;
    rest = skip_space(line + 2);
    return *rest == 0;
}

/* ------------------------------------------------------------------ */
/* line input                                                         */
/* ------------------------------------------------------------------ */

static char stash[4096];
static size_t stash_len;

static int read_line(rice_console *console, char *buf, size_t cap)
{
    size_t len = 0;

    if (!console)
        return -1;

    /* Serve anything left over from a pasted multi-line block first. */
    if (stash_len) {
        size_t i;

        for (i = 0; i < stash_len && stash[i] != '\n'; i++)
            ;
        if (i < stash_len) {
            size_t take = RICE_MIN(i, cap - 1);

            memcpy(buf, stash, take);
            len = take;
            memmove(stash, stash + i + 1, stash_len - i - 1);
            stash_len -= i + 1;
            buf[len] = 0;
            return (int)len;
        }
        len = RICE_MIN(stash_len, cap - 1);
        memcpy(buf, stash, len);
        stash_len = 0;
        buf[len] = 0;
        return (int)len;
    }

    for (;;) {
        char chunk[512];
        int got = rice_console_read(console, chunk, sizeof(chunk), -1);
        int i;

        if (got < 0)
            return -1;
        if (got == 0)
            return (int)len;

        for (i = 0; i < got; i++) {
            if (chunk[i] == '\n') {
                stash_len = (size_t)(got - i - 1);
                if (stash_len)
                    memcpy(stash, chunk + i + 1, stash_len);
                buf[len] = 0;
                return (int)len;
            }
            if (chunk[i] == '\r')
                continue;
            if (len + 1 < cap)
                buf[len++] = chunk[i];
        }
    }
}

bool rice_router_prompt_text(char *buf, size_t cap)
{
    wchar_t wide[1024];
    char utf8[4096];
    size_t used;

    if (!buf || cap == 0)
        return false;
    if (!GetCurrentDirectoryW((DWORD)RICE_ARRAY_LEN(wide), wide))
        wcscpy(wide, L"?");
    if (!utf8_from_wide_buf(wide, utf8, sizeof(utf8)))
        strcpy(utf8, "?");
    used = strlen(utf8);
    if (used + 3 > cap)
        return false;
    memcpy(buf, utf8, used);
    buf[used++] = '>';
    buf[used++] = ' ';
    buf[used] = 0;
    return true;
}

static void print_prompt(sink *out)
{
    char text[4096];

    if (!rice_router_prompt_text(text, sizeof(text)))
        strcpy(text, "> ");
    sink_printf(out, "\x1b[36m%s\x1b[0m", text);
}

/* ------------------------------------------------------------------ */
/* dispatch                                                           */
/* ------------------------------------------------------------------ */

static int dispatch(sink *out, const char *line)
{
    const char *text = skip_space(line);
    size_t word = token_length(text);
    shell_kind kind;
    bool force_tty = false;

    if (!*text)
        return 0;

    if (_stricmp(text, "exit") == 0 || _stricmp(text, "quit") == 0)
        return RICE_ROUTER_EXIT;
    if (_stricmp(text, "cls") == 0 || _stricmp(text, "clear") == 0) {
        sink_write(out, "\x1b[2J\x1b[3J\x1b[H");
        return 0;
    }
    if (token_matches(text, word, "cd") || token_matches(text, word, "chdir") ||
        token_matches(text, word, "sl") || token_matches(text, word, "set-location"))
        return change_dir(out, text + word);
    if (is_drive_change(text)) {
        wchar_t root[4] = { (wchar_t)text[0], L':', L'\\', 0 };

        SetCurrentDirectoryW(root);
        return 0;
    }

    if (starts_with_ci(text, "cmd:")) {
        kind = SHELL_CMD;
        text = skip_space(text + 4);
    } else if (starts_with_ci(text, "pwsh:")) {
        kind = SHELL_PWSH;
        text = skip_space(text + 5);
    } else if (starts_with_ci(text, "ps:")) {
        kind = SHELL_PWSH;
        text = skip_space(text + 3);
    } else if (starts_with_ci(text, "tty:")) {
        force_tty = true;
        text = skip_space(text + 4);
        kind = classify(text);
    } else {
        kind = classify(text);
    }

    if (!*text)
        return 0;

    {
        int code = execute(out, text, kind, force_tty);

        return code < 0 ? 1 : code;
    }
}

/* ------------------------------------------------------------------ */
/* entry points                                                       */
/* ------------------------------------------------------------------ */

static BOOL WINAPI router_ctrl_handler(DWORD type)
{
    /* Ctrl+C belongs to the running command, not to rice. */
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT)
        return TRUE;
    return FALSE;
}

int rice_router_exec(rice_console *console, const char *line)
{
    sink out = { console, NULL, 0, false };
    int code = dispatch(&out, line);

    if (code == RICE_ROUTER_EXIT)
        return 0;
    return code;
}

int rice_router_exec_io(const char *line, const rice_router_io *io,
                        bool allow_tty)
{
    sink out = { NULL, io, 0, allow_tty };
    int code = dispatch(&out, line);

    if (code == RICE_ROUTER_EXIT)
        return RICE_ROUTER_EXIT;
    return code < 0 ? 1 : code;
}

int rice_router_run(rice_console *console)
{
    sink out = { console, NULL, 0, true };
    char line[4096];

    SetConsoleCtrlHandler(router_ctrl_handler, TRUE);
    sink_printf(&out, "\x1b[2mrice %s \xc2\xb7 cmd + pwsh \xc2\xb7 exit to leave\x1b[0m\r\n",
                RICE_VERSION_STRING);

    for (;;) {
        int len;

        if (out.last && out.last != '\n')
            sink_write(&out, "\r\n");
        print_prompt(&out);

        len = read_line(console, line, sizeof(line));
        if (len < 0)
            break;
        if (len == 0)
            continue;

        {
            int code = dispatch(&out, line);

            if (code == RICE_ROUTER_EXIT)
                break;
            if (code > 0)
                sink_printf(&out, "\x1b[2m(exit %d)\x1b[0m\r\n", code);
        }
    }

    SetConsoleCtrlHandler(router_ctrl_handler, FALSE);
    sink_write(&out, "\r\n");
    return 0;
}
