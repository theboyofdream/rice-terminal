#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN

#include "rice/router.h"

#include "rice/config.h"
#include "rice/path.h"
#include "rice/pty.h"

#include <windows.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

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

/* First real command word of a line: the shell prefixes rice handles
 * ("cmd:", "pwsh:", "ps:", "tty:") are skipped. Returns the word length,
 * 0 when there is none, and copies the word to `out`. */
static size_t command_word(const char *line, size_t len, char *out, size_t cap)
{
    size_t start = 0;

    for (;;) {
        size_t end;

        while (start < len && (line[start] == ' ' || line[start] == '\t'))
            start++;
        end = start;
        while (end < len && line[end] != ' ' && line[end] != '\t')
            end++;
        if (end == start || end - start >= cap)
            return 0;
        memcpy(out, line + start, end - start);
        out[end - start] = 0;
        if (_stricmp(out, "cmd:") != 0 && _stricmp(out, "pwsh:") != 0 &&
            _stricmp(out, "ps:") != 0 && _stricmp(out, "tty:") != 0)
            return end - start;
        start = end;
    }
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

/* Same, for a counted range (no NUL needed at text[len]). */
static bool utf8_from_wide_range(const wchar_t *text, size_t len, char *dst,
                                 size_t cap)
{
    int bytes = WideCharToMultiByte(CP_UTF8, 0, text, (int)len, dst,
                                    (int)cap - 1, NULL, NULL);

    if (bytes <= 0)
        return false;
    dst[bytes] = 0;
    return true;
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

/* Sets a themed colour. An empty value or "default"/"normal" keeps the
 * terminal's own foreground, so rice can blend into any colour scheme. */
static void sink_color(sink *out, const char *color)
{
    if (color[0] == 0 || _stricmp(color, "default") == 0 ||
        _stricmp(color, "normal") == 0)
        return;
    sink_printf(out, "\x1b[%sm", color);
}

/* Output from piped children in the window: cmd builtins speak the OEM
 * codepage, while programs aimed at pipes (node, Go, Rust, git) write UTF-8.
 * There is no console to ask, so the first non-ASCII character decides for
 * the whole command: valid UTF-8 means UTF-8, anything else means OEM. */
typedef struct {
    UINT oem;
    UINT mode; /* 0 until the first non-ASCII byte, then CP_UTF8 or oem */
    char carry[4];
    size_t carried;
} child_decoder;

static bool utf8_valid(const char *data, size_t len)
{
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, (int)len,
                               NULL, 0) > 0;
}

/* Bytes a UTF-8 sequence that starts with `byte` should have; 0 when the
 * byte cannot start one. Validity is checked once the sequence is whole. */
static size_t utf8_need(unsigned char byte)
{
    if (byte >= 0xF0)
        return 4;
    if (byte >= 0xE0)
        return 3;
    if (byte >= 0xC2)
        return 2;
    return 0;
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

static void decoder_write(sink *out, child_decoder *decoder, const char *data,
                          size_t len)
{
    size_t i = 0;

    while (i < len) {
        size_t have = decoder->carried;
        size_t need;
        char seq[4];

        if (decoder->mode != 0) {
            sink_write_cp(out, data + i, len - i, decoder->mode);
            return;
        }

        if (have > 0) {
            /* Finish the sequence started in an earlier read. The lead byte
             * is in the carry buffer, not in this chunk. */
            need = utf8_need((unsigned char)decoder->carry[0]);
            if (need == 0) {
                decoder->mode = decoder->oem;
                continue;
            }
        } else {
            unsigned char byte = (unsigned char)data[i];

            if (byte < 0x80) {
                size_t run = i + 1;

                while (run < len && (unsigned char)data[run] < 0x80)
                    run++;
                sink_raw(out, data + i, run - i);
                i = run;
                continue;
            }

            need = utf8_need(byte);
            if (need == 0) {
                decoder->mode = decoder->oem;
                continue;
            }
        }

        if (len - i + have < need) {
            /* The sequence is split across reads; keep what we have. */
            memcpy(decoder->carry + have, data + i, len - i);
            decoder->carried += len - i;
            return;
        }
        memcpy(seq, decoder->carry, have);
        memcpy(seq + have, data + i, need - have);
        decoder->carried = 0;
        decoder->mode = utf8_valid(seq, need) ? CP_UTF8 : decoder->oem;
        sink_write_cp(out, seq, need, decoder->mode);
        i += need - have;
    }
}

static void decoder_flush(sink *out, child_decoder *decoder)
{
    UINT mode;

    if (decoder->carried == 0)
        return;
    if (decoder->mode != 0)
        mode = decoder->mode;
    else
        mode = utf8_valid(decoder->carry, decoder->carried) ? CP_UTF8
                                                            : decoder->oem;
    sink_write_cp(out, decoder->carry, decoder->carried, mode);
    decoder->carried = 0;
}

/* ------------------------------------------------------------------ */
/* classifiers                                                        */
/* ------------------------------------------------------------------ */

/* One config for the process, read on first use. Tests fill it directly. */
static rice_config router_config;
static bool router_config_loaded;

static rice_config *router_cfg(void)
{
    if (!router_config_loaded) {
        rice_config_load(&router_config);
        router_config_loaded = true;
    }
    return &router_config;
}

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

/* Matches `token` against a comma (or space) separated config list. */
static bool config_word(const char *list, const char *token, size_t len)
{
    const char *at = list;

    while (at && *at) {
        const char *end;
        size_t word_len;

        while (*at == ',' || *at == ' ' || *at == '\t')
            at++;
        end = at;
        while (*end && *end != ',' && *end != ' ' && *end != '\t')
            end++;
        word_len = (size_t)(end - at);
        if (word_len == len && _strnicmp(at, token, len) == 0)
            return true;
        at = end;
    }
    return false;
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
    if (config_word(router_cfg()->pwsh_extra, token, len))
        return SHELL_PWSH;

    for (i = 0; i < RICE_ARRAY_LEN(cmd_words); i++)
        if (token_matches(token, len, cmd_words[i]))
            return SHELL_CMD;
    if (config_word(router_cfg()->cmd_extra, token, len))
        return SHELL_CMD;

    return SHELL_CMD;
}

/* ------------------------------------------------------------------ */
/* process execution                                                  */
/* ------------------------------------------------------------------ */

static const wchar_t *cmd_shell(void)
{
    static wchar_t path[MAX_PATH];

    if (router_cfg()->cmd_shell[0]) {
        wide_from_utf8_buf(router_cfg()->cmd_shell, path, RICE_ARRAY_LEN(path));
        if (path[0])
            return path;
    }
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

    if (router_cfg()->pwsh_shell[0]) {
        wide_from_utf8_buf(router_cfg()->pwsh_shell, path, RICE_ARRAY_LEN(path));
        if (path[0])
            return path;
    }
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

/* ------------------------------------------------------------------ */
/* Ctrl+C during a child                                              */
/* ------------------------------------------------------------------ */

/* The child in the foreground, so the console Ctrl+C handler can stop its
 * whole tree. A piped child cannot see the console (its stdin is NUL), so
 * the first Ctrl+C kills it. An attached child gets the event itself and
 * is only killed when Ctrl+C arrives twice: once to let it exit cleanly,
 * twice to insist. Interactive programs (editors, REPLs) are never killed;
 * Ctrl+C is theirs. */

typedef struct {
    HANDLE process;
    HANDLE job;
    bool force; /* kill on the first Ctrl+C */
    bool armed; /* may be killed at all */
    int ctrl_count;
} foreground_child;

static foreground_child foreground;
static CRITICAL_SECTION foreground_lock;
static bool foreground_lock_ready;

static void foreground_lock_init(void)
{
    if (foreground_lock_ready)
        return;
    InitializeCriticalSection(&foreground_lock);
    foreground_lock_ready = true;
}

static void foreground_begin(HANDLE process, HANDLE job, bool force,
                             bool armed)
{
    foreground_lock_init();
    EnterCriticalSection(&foreground_lock);
    foreground.process = process;
    foreground.job = job;
    foreground.force = force;
    foreground.armed = armed;
    foreground.ctrl_count = 0;
    LeaveCriticalSection(&foreground_lock);
}

/* Handles are closed only after this, so the handler never touches a
 * closed handle. */
static void foreground_end(void)
{
    foreground_lock_init();
    EnterCriticalSection(&foreground_lock);
    memset(&foreground, 0, sizeof(foreground));
    LeaveCriticalSection(&foreground_lock);
}

/* Records one Ctrl+C from the handler thread: the first is passed on, the
 * next one stops the child (a piped child on the first). */
static void foreground_ctrl_c(void)
{
    if (!foreground_lock_ready)
        return;
    EnterCriticalSection(&foreground_lock);
    if (foreground.armed) {
        if (foreground.force)
            foreground.ctrl_count = 100; /* the first press is enough */
        else
            foreground.ctrl_count++;
        if (foreground.ctrl_count >= router_cfg()->kill_presses) {
            if (foreground.job)
                TerminateJobObject(foreground.job, 130);
            if (foreground.process)
                TerminateProcess(foreground.process, 130);
            foreground.armed = false;
        }
    }
    LeaveCriticalSection(&foreground_lock);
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
    child_decoder decoder;
    /* The interactive prompt owns the console: a child here can be
     * interrupted like cmd interrupts a pipeline. */
    bool prompt = out->tty && out->console != NULL;
    /* A child may call chcp (or pwsh may retune the console); put the
     * codepages back so later children and rice's own input stay correct. */
    UINT saved_in_cp = GetConsoleCP();
    UINT saved_out_cp = GetConsoleOutputCP();

    /* codepage 0 means the window: no console, so the stream itself has to
     * say whether it is UTF-8. */
    decoder.oem = GetOEMCP();
    decoder.mode = 0;
    decoder.carried = 0;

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
    started = CreateProcessW(NULL, (wchar_t *)command_line, NULL, NULL, TRUE,
                             GetConsoleCP() == 0 ? CREATE_NO_WINDOW : 0, NULL,
                             NULL, &startup, &process);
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

    /* While a piped child runs the prompt is not reading. The console stays
     * in rice's raw mode - under ConPTY that is the only mode where Ctrl+C
     * is still visible as a key record - so the handler and the poll below
     * can stop the child's tree. */
    if (prompt)
        foreground_begin(process.hProcess, job, true, true);

    for (;;) {
        DWORD got = 0;

        if (prompt) {
            DWORD available = 0;

            if (PeekNamedPipe(read_end, NULL, 0, NULL, &available, NULL) &&
                available > 0) {
                DWORD want = available < sizeof(buf) ? available
                                                     : (DWORD)sizeof(buf);

                if (!ReadFile(read_end, buf, want, &got, NULL) || got == 0)
                    break;
            } else if (WaitForSingleObject(process.hProcess, 0) ==
                       WAIT_OBJECT_0) {
                break;
            } else {
                if (rice_console_ctrl_c_pending(out->console) >= 1) {
                    if (job)
                        TerminateJobObject(job, 130);
                    else
                        TerminateProcess(process.hProcess, 130);
                    rice_console_flush_input(out->console);
                }
                Sleep(10);
                continue;
            }
        } else if (!ReadFile(read_end, buf, sizeof(buf), &got, NULL) ||
                   got == 0) {
            break;
        }
        if (codepage == 0)
            decoder_write(out, &decoder, buf, got);
        else
            sink_write_cp(out, buf, got, codepage);
    }
    if (codepage == 0)
        decoder_flush(out, &decoder);

    WaitForSingleObject(process.hProcess, INFINITE);
    GetExitCodeProcess(process.hProcess, &code);
    if (out->io && out->io->child)
        out->io->child(out->io->user, NULL);
    if (prompt)
        foreground_end();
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
    /* full-screen tools: they need a real tty, not a pipe */
    "opencode", "claude", "codex", "aider", "gemini", "crush",
    "lazygit", "gitui", "tig", "fzf", "yazi", "ranger", "nnn", "mc",
    "k9s", "lazydocker", "btm",
};

/* A command with no pipes or redirection only prints: giving it the real
 * terminal costs nothing rice needs and gains progress bars, colours,
 * pagers and prompts (git push, npm, ping...). Anything with shell
 * operators keeps the piped path. Conservative on purpose: '^' is cmd's
 * escape character, so it counts as an operator too. */
static bool simple_command(const char *line)
{
    const char *p;

    for (p = line; *p; p++)
        if (*p == '|' || *p == '>' || *p == '<' || *p == '&' || *p == '^')
            return false;
    return true;
}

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
 * gets a TTY: echo, line editing, Ctrl+C and its own screen handling.
 * `interruptible` arms the Ctrl+C escape hatch for programs that are not
 * interactive by nature (a dev server, a long build): interactive ones own
 * Ctrl+C and are never killed behind their back. */
static int run_attached(sink *out, const wchar_t *command_line,
                        bool interruptible)
{
    STARTUPINFOW startup;
    PROCESS_INFORMATION process;
    DWORD code = 0;
    HANDLE handles[3];
    HANDLE job = NULL;
    size_t i;
    UINT saved_in_cp = GetConsoleCP();
    UINT saved_out_cp = GetConsoleOutputCP();
    /* Under ConPTY the terminal only delivers Ctrl+C as a raw key record,
     * so keep rice's raw input for children we may have to stop - their
     * stdin is a pty pipe, not this console. A real console gets its
     * normal mode back for the child (prompts, echo, line editing). */
    bool keep_raw = interruptible && rice_console_adopted(out->console);

    if (!keep_raw)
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

    if (interruptible) {
        /* Group the tree so a forced Ctrl+C stops pnpm and the node it
         * spawned, not only the cmd.exe wrapper. */
        job = CreateJobObjectW(NULL, NULL);
        if (job && !AssignProcessToJobObject(job, process.hProcess)) {
            CloseHandle(job);
            job = NULL;
        }
        foreground_begin(process.hProcess, job, false, true);
        while (WaitForSingleObject(process.hProcess, 250) == WAIT_TIMEOUT) {
            /* Two Ctrl+C records in the buffer (see ctrl_c_pending): the
             * first is left to the child, the second stops its tree. */
            if (rice_console_ctrl_c_pending(out->console) >=
                router_cfg()->kill_presses) {
                if (job)
                    TerminateJobObject(job, 130);
                else
                    TerminateProcess(process.hProcess, 130);
                rice_console_flush_input(out->console);
                break;
            }
        }
        foreground_end();
    } else {
        WaitForSingleObject(process.hProcess, INFINITE);
    }
    GetExitCodeProcess(process.hProcess, &code);
    if (job)
        CloseHandle(job);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    if (!keep_raw)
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

/* ------------------------------------------------------------------ */
/* persistent PowerShell session                                      */
/* ------------------------------------------------------------------ */

/* pwsh/powershell is expensive to start, so rice keeps one alive and talks
 * to it over a named pipe. One UTF-8 line per message:
 *
 *   E <name-b64> <value-b64>   set a variable for the next command
 *   E <name-b64> -             unset a variable for the next command
 *   C <cwd-b64>                enter rice's working directory
 *   R <command-b64>            run a command
 *
 * After the command, the session writes one RS-delimited marker to stdout:
 *
 *   \x1eRICE <code> <cwd-b64> [+name,value | -name]...\x1e
 *
 * Carrying the environment diff and cwd in the marker lets rice apply
 * `$env:X = ...` and `Set-Location` to itself, so cmd sees them too. */

typedef struct {
    wchar_t *name;
    wchar_t *value; /* NULL means unset */
} env_change;

typedef struct {
    HANDLE process;
    HANDLE job;
    HANDLE input; /* server end: commands go in */
    HANDLE output;
    HANDLE event;
    bool alive;
} pwsh_session;

static pwsh_session session;
static int session_failures;
static env_change *pending;
static size_t pending_len, pending_cap;
static char *marker;
static size_t marker_len, marker_cap;
static bool marker_open;
/* 1: the marker's line break is still in the stream, 2: its CR was seen. */
static int marker_eol;

/* The marker is written with WriteLine, so exactly one CRLF follows it.
 * Swallow it here instead of leaving a blank line after every command. */
static size_t skip_marker_eol(const char *data, size_t len)
{
    size_t used = 0;

    while (used < len && marker_eol != 0) {
        char c = data[used];

        if (marker_eol == 1) {
            if (c == '\r') {
                marker_eol = 2;
                used++;
            } else if (c == '\n') {
                marker_eol = 0;
                used++;
            } else {
                marker_eol = 0;
            }
        } else {
            if (c == '\n')
                used++;
            marker_eol = 0;
        }
    }
    return used;
}

static void pending_clear(void)
{
    size_t i;

    for (i = 0; i < pending_len; i++) {
        free(pending[i].name);
        free(pending[i].value);
    }
    pending_len = 0;
}

static void pending_set(const wchar_t *name, const wchar_t *value)
{
    size_t i;

    for (i = 0; i < pending_len; i++) {
        if (_wcsicmp(pending[i].name, name) == 0) {
            wchar_t *copy = value ? _wcsdup(value) : NULL;

            if (value && !copy)
                return;
            free(pending[i].value);
            pending[i].value = copy;
            return;
        }
    }

    if (pending_len == pending_cap) {
        size_t cap = pending_cap ? pending_cap * 2 : 8;
        env_change *bigger = realloc(pending, cap * sizeof(*bigger));

        if (!bigger)
            return;
        pending = bigger;
        pending_cap = cap;
    }

    pending[pending_len].name = _wcsdup(name);
    pending[pending_len].value = value ? _wcsdup(value) : NULL;
    if (!pending[pending_len].name || (value && !pending[pending_len].value)) {
        free(pending[pending_len].name);
        free(pending[pending_len].value);
        return;
    }
    pending_len++;
}

static char *utf8_from_wide(const wchar_t *text)
{
    int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, NULL, 0, NULL, NULL);
    char *out;

    if (bytes <= 0)
        return NULL;
    out = malloc((size_t)bytes);
    if (!out)
        return NULL;
    if (WideCharToMultiByte(CP_UTF8, 0, text, -1, out, bytes, NULL, NULL) <= 0) {
        free(out);
        return NULL;
    }
    return out;
}

static const char base64_chars[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static char *base64_encode(const char *data, size_t len)
{
    const unsigned char *bytes = (const unsigned char *)data;
    size_t out_len = (len + 2) / 3 * 4;
    char *out = malloc(out_len + 1);
    size_t i, j = 0;

    if (!out)
        return NULL;

    for (i = 0; i + 2 < len; i += 3) {
        unsigned int v = ((unsigned int)bytes[i] << 16) |
                         ((unsigned int)bytes[i + 1] << 8) |
                         (unsigned int)bytes[i + 2];

        out[j++] = base64_chars[(v >> 18) & 63];
        out[j++] = base64_chars[(v >> 12) & 63];
        out[j++] = base64_chars[(v >> 6) & 63];
        out[j++] = base64_chars[v & 63];
    }

    if (i < len) {
        unsigned int v = (unsigned int)bytes[i] << 16;
        bool two = i + 1 < len;

        if (two)
            v |= (unsigned int)bytes[i + 1] << 8;
        out[j++] = base64_chars[(v >> 18) & 63];
        out[j++] = base64_chars[(v >> 12) & 63];
        out[j++] = two ? base64_chars[(v >> 6) & 63] : '=';
        out[j++] = '=';
    }

    out[j] = 0;
    return out;
}

static int base64_value(char c)
{
    const char *at;

    if (c == '=')
        return -2;
    at = strchr(base64_chars, c);
    return at ? (int)(at - base64_chars) : -1;
}

static char *base64_decode(const char *text, size_t len, size_t *out_len)
{
    char *out = malloc(len / 4 * 3 + 4);
    size_t i, j = 0;
    unsigned int bits = 0;
    unsigned int acc = 0;

    if (!out)
        return NULL;

    for (i = 0; i < len; i++) {
        int value = base64_value(text[i]);

        if (value == -2)
            break;
        if (value < 0)
            continue;
        acc = (acc << 6) | (unsigned int)value;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[j++] = (char)((acc >> bits) & 0xFF);
        }
    }

    out[j] = 0;
    if (out_len)
        *out_len = j;
    return out;
}

static bool payload_add(char **buf, size_t *len, size_t *cap,
                        const char *text, size_t n)
{
    if (*len + n + 1 > *cap) {
        size_t size = *cap ? *cap : 256;
        char *bigger;

        while (size < *len + n + 1)
            size *= 2;
        bigger = realloc(*buf, size);
        if (!bigger)
            return false;
        *buf = bigger;
        *cap = size;
    }
    memcpy(*buf + *len, text, n);
    *len += n;
    (*buf)[*len] = 0;
    return true;
}

static bool pipe_connect(HANDLE pipe, HANDLE event, HANDLE process, int timeout_ms)
{
    OVERLAPPED io;
    DWORD error;
    DWORD started;

    ZeroMemory(&io, sizeof(io));
    io.hEvent = event;
    if (ConnectNamedPipe(pipe, &io))
        return true;

    error = GetLastError();
    if (error == ERROR_PIPE_CONNECTED)
        return true;
    if (error != ERROR_IO_PENDING) {
        CancelIoEx(pipe, &io);
        return false;
    }

    /* Wait for the client, but give up as soon as it is clear it will
     * never come: a broken pwsh usually exits at once. */
    started = GetTickCount();
    for (;;) {
        DWORD done = 0;

        if (WaitForSingleObject(event, 50) == WAIT_OBJECT_0)
            return GetOverlappedResult(pipe, &io, &done, FALSE) != 0;
        if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0) {
            CancelIoEx(pipe, &io);
            return false;
        }
        if (GetTickCount() - started >= (DWORD)timeout_ms) {
            CancelIoEx(pipe, &io);
            return false;
        }
    }
}

static bool pipe_write(HANDLE pipe, HANDLE event, const char *data, size_t len)
{
    OVERLAPPED io;
    DWORD written = 0;

    ZeroMemory(&io, sizeof(io));
    io.hEvent = event;
    if (!WriteFile(pipe, data, (DWORD)len, &written, &io)) {
        if (GetLastError() != ERROR_IO_PENDING)
            return false;
        if (WaitForSingleObject(event, 10000) != WAIT_OBJECT_0 ||
            !GetOverlappedResult(pipe, &io, &written, FALSE))
            return false;
    }
    return written == len;
}

/* The bootstrap loop. Everything is one line so it can travel as a quoted
 * -Command argument. It uses single quotes only, so C has nothing to escape;
 * the pipe name is spliced in by session_start(). PS 5.1-safe except for the
 * guarded $PSStyle assignment. Kept as UTF-8 (it is plain ASCII) so the
 * image only stores one byte per character; session_script widens it. */
static const char session_prologue[] =
    "try { [Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false) } catch { }"
    "; try { $OutputEncoding = [System.Text.UTF8Encoding]::new($false) } catch { }"
    "; if ($PSVersionTable.PSVersion.Major -ge 6) { try { $PSStyle.OutputRendering = 'Ansi' } catch { } }"
    "; $pipe = [System.IO.Pipes.NamedPipeClientStream]::new('.', '";
static const char session_epilogue[] =
    "', [System.IO.Pipes.PipeDirection]::In)"
    "; try { $pipe.Connect(10000) } catch { exit 3 }"
    "; $enc = [System.Text.UTF8Encoding]::new($false)"
    "; $reader = [System.IO.StreamReader]::new($pipe, $enc)"
    "; function B64([string]$s) { return [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($s)) }"
    "; function D64([string]$s) { return [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($s)) }"
    "; $snap = @{}"
    "; foreach ($e in [Environment]::GetEnvironmentVariables().GetEnumerator()) { $snap[[string]$e.Key] = [string]$e.Value }"
    "; $lastCwd = [string][Environment]::CurrentDirectory"
    "; while ($true) {"
    "$line = $reader.ReadLine()"
    "; if ($null -eq $line) { break }"
    "; if ($line.Length -lt 3) { continue }"
    "; if ($line.StartsWith('E ')) {"
    "$f = $line.Substring(2).Split(' ')"
    "; if ($f.Length -ge 2) {"
    "$n = D64 $f[0]"
    "; if ($f[1] -eq '-') { [Environment]::SetEnvironmentVariable($n, $null, 'Process'); $snap.Remove($n) }"
    " else { $v = D64 $f[1]; [Environment]::SetEnvironmentVariable($n, $v, 'Process'); $snap[$n] = $v }"
    " }"
    "; continue }"
    "; if ($line.StartsWith('C ')) {"
    "$c = D64 $line.Substring(2)"
    "; try { [Environment]::CurrentDirectory = $c; Set-Location -LiteralPath $c } catch { }"
    "; continue }"
    "; if (-not $line.StartsWith('R ')) { continue }"
    "; $cmd = D64 $line.Substring(2)"
    "; $global:LASTEXITCODE = 0"
    "; $errBefore = $Error.Count"
    "; $failed = $false"
    "; try { $sb = [scriptblock]::Create($cmd); & $sb | Out-Host }"
    " catch { if ($_.Exception -isnot [System.Management.Automation.PipelineStoppedException]) { $_ | Out-Host }; $failed = $true }"
    "; if ($global:LASTEXITCODE -ne 0) { $code = [int]$global:LASTEXITCODE }"
    " elseif ($failed -or $Error.Count -gt $errBefore) { $code = 1 }"
    " else { $code = 0 }"
    "; $Error.Clear()"
    "; $loc = $null; try { $loc = Get-Location } catch { }"
    "; if ($loc -and $loc.Provider -and $loc.Provider.Name -eq 'FileSystem') { $lastCwd = [string]$loc.ProviderPath }"
    " else { $lastCwd = [string][Environment]::CurrentDirectory }"
    "; $now = @{}"
    "; foreach ($e in [Environment]::GetEnvironmentVariables().GetEnumerator()) { $now[[string]$e.Key] = [string]$e.Value }"
    "; $parts = [System.Collections.Generic.List[string]]::new()"
    "; $parts.Add('RICE'); $parts.Add([string]$code); $parts.Add((B64 $lastCwd))"
    "; foreach ($k in $now.Keys) {"
    "if (-not $snap.ContainsKey($k)) { $parts.Add('+' + (B64 $k) + ',' + (B64 $now[$k])) }"
    " elseif ($snap[$k] -cne $now[$k]) { $parts.Add('+' + (B64 $k) + ',' + (B64 $now[$k])) }"
    " }"
    "; foreach ($k in $snap.Keys) { if (-not $now.ContainsKey($k)) { $parts.Add('-' + (B64 $k)) } }"
    "; $snap = $now"
    "; [Console]::Out.WriteLine(([char]0x1e) + ($parts -join ' ') + ([char]0x1e))"
    "; [Console]::Out.Flush()"
    " }";

/* The bootstrap script as UTF-16, the pipe name spliced in. */
static wchar_t *session_script(const wchar_t *pipe_name)
{
    wchar_t *prologue = wide_from_utf8(session_prologue);
    wchar_t *epilogue = wide_from_utf8(session_epilogue);
    wchar_t *script = NULL;
    size_t len;

    if (!prologue || !epilogue)
        goto out;
    len = wcslen(prologue) + wcslen(pipe_name) + wcslen(epilogue) + 1;
    script = malloc(len * sizeof(*script));
    if (script)
        swprintf(script, len, L"%ls%ls%ls", prologue, pipe_name, epilogue);
out:
    free(prologue);
    free(epilogue);
    return script;
}

static bool session_start(void)
{
    SECURITY_ATTRIBUTES inherit = { sizeof(inherit), NULL, TRUE };
    STARTUPINFOW startup;
    PROCESS_INFORMATION process;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits;
    HANDLE pipe = NULL, event = NULL, read_end = NULL, write_end = NULL;
    HANDLE null_in = NULL, job = NULL;
    wchar_t pipe_name[96];
    wchar_t *script = NULL;
    wchar_t *command_line = NULL;
    DWORD flags = 0;
    bool null_owned = false;
    bool started = false;

    swprintf(pipe_name, RICE_ARRAY_LEN(pipe_name),
             L"rice-pwsh-%lu-%lu", (unsigned long)GetCurrentProcessId(),
             (unsigned long)GetTickCount());

    {
        wchar_t path[128];
        const wchar_t *shell = pwsh_shell();

        if (!shell)
            return false;

        swprintf(path, RICE_ARRAY_LEN(path), L"\\\\.\\pipe\\%ls", pipe_name);
        pipe = CreateNamedPipeW(path, PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED,
                                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                1, 65536, 65536, 0, NULL);
        if (pipe == INVALID_HANDLE_VALUE) {
            pipe = NULL;
            return false;
        }

        event = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!event)
            goto done;

        script = session_script(pipe_name);
        if (!script)
            goto done;

        {
            const wchar_t *options = L" -NoLogo -NoProfile -NonInteractive -Command ";
            size_t cap = wcslen(shell) + wcslen(options) + quoted_length(script) + 8;
            wchar_t *out;

            command_line = malloc(cap * sizeof(*command_line));
            if (!command_line)
                goto done;
            out = command_line;
            *out++ = L'"';
            wcscpy(out, shell);
            out += wcslen(shell);
            *out++ = L'"';
            wcscpy(out, options);
            out += wcslen(options);
            append_quoted(out, script);
        }
    }

    if (!CreatePipe(&read_end, &write_end, &inherit, 0))
        goto done;
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);

    null_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                          &inherit, OPEN_EXISTING, 0, NULL);
    if (null_in == INVALID_HANDLE_VALUE)
        null_in = NULL;
    else
        null_owned = true;
    if (!null_in)
        null_in = GetStdHandle(STD_INPUT_HANDLE);

    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = null_in;
    startup.hStdOutput = write_end;
    startup.hStdError = write_end;

    /* A windowed rice has no console; without this the console-subsystem
     * PowerShell would pop one up and keep it open. GetConsoleCP() is zero
     * when there is no console; GetConsoleWindow() is unreliable under
     * ConPTY, where the console exists but has no visible window. */
    if (GetConsoleCP() == 0)
        flags |= CREATE_NO_WINDOW;

    ZeroMemory(&process, sizeof(process));
    if (!CreateProcessW(NULL, command_line, NULL, NULL, TRUE, flags, NULL, NULL,
                        &startup, &process))
        goto done;
    started = true;
    CloseHandle(write_end);
    write_end = NULL;

    job = CreateJobObjectW(NULL, NULL);
    if (job) {
        ZeroMemory(&limits, sizeof(limits));
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                     &limits, sizeof(limits)) ||
            !AssignProcessToJobObject(job, process.hProcess)) {
            CloseHandle(job);
            job = NULL;
        }
    }

    if (!pipe_connect(pipe, event, process.hProcess, 15000))
        goto done;

    session.process = process.hProcess;
    session.job = job;
    session.input = pipe;
    session.output = read_end;
    session.event = event;
    session.alive = true;
    session_failures = 0;
    /* The new process inherited rice's environment, pending changes and
     * all, so there is nothing left to replay. */
    pending_clear();

    CloseHandle(process.hThread);
    if (null_owned)
        CloseHandle(null_in);
    free(script);
    free(command_line);
    return true;

done:
    if (write_end)
        CloseHandle(write_end);
    if (read_end)
        CloseHandle(read_end);
    if (pipe)
        CloseHandle(pipe);
    if (event)
        CloseHandle(event);
    if (job)
        CloseHandle(job);
    if (started) {
        TerminateProcess(process.hProcess, 0);
        WaitForSingleObject(process.hProcess, 2000);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
    if (null_owned)
        CloseHandle(null_in);
    free(script);
    free(command_line);
    if (session_failures < 100)
        session_failures++;
    return false;
}

static void session_close(void)
{
    if (session.input) {
        CloseHandle(session.input);
        session.input = NULL;
    }
    if (session.output) {
        CloseHandle(session.output);
        session.output = NULL;
    }
    if (session.event) {
        CloseHandle(session.event);
        session.event = NULL;
    }
    if (session.job) {
        CloseHandle(session.job);
        session.job = NULL;
    }
    if (session.process) {
        TerminateProcess(session.process, 0);
        WaitForSingleObject(session.process, 2000);
        CloseHandle(session.process);
        session.process = NULL;
    }
    session.alive = false;
    free(marker);
    marker = NULL;
    marker_len = marker_cap = 0;
    marker_open = false;
    marker_eol = 0;
}

static bool session_send(const char *line)
{
    char *payload = NULL;
    size_t len = 0, cap = 0;
    size_t i;
    wchar_t cwd[1024];
    char *text;
    char *encoded;

    for (i = 0; i < pending_len; i++) {
        char *name = utf8_from_wide(pending[i].name);
        char *value = pending[i].value ? utf8_from_wide(pending[i].value) : NULL;
        bool ok;

        if (!name || (pending[i].value && !value)) {
            free(name);
            free(value);
            goto fail;
        }
        encoded = base64_encode(name, strlen(name));
        free(name);
        if (!encoded)
            goto fail;
        ok = payload_add(&payload, &len, &cap, "E ", 2) &&
             payload_add(&payload, &len, &cap, encoded, strlen(encoded)) &&
             payload_add(&payload, &len, &cap, " ", 1);
        free(encoded);
        if (!ok)
            goto fail;

        if (value) {
            encoded = base64_encode(value, strlen(value));
            free(value);
            if (!encoded)
                goto fail;
            ok = payload_add(&payload, &len, &cap, encoded, strlen(encoded));
            free(encoded);
            if (!ok)
                goto fail;
        } else if (!payload_add(&payload, &len, &cap, "-", 1)) {
            goto fail;
        }
        if (!payload_add(&payload, &len, &cap, "\n", 1))
            goto fail;
    }

    if (!GetCurrentDirectoryW((DWORD)RICE_ARRAY_LEN(cwd), cwd))
        cwd[0] = 0;
    text = utf8_from_wide(cwd);
    if (!text)
        goto fail;
    encoded = base64_encode(text, strlen(text));
    free(text);
    if (!encoded)
        goto fail;
    {
        bool ok = payload_add(&payload, &len, &cap, "C ", 2) &&
                  payload_add(&payload, &len, &cap, encoded, strlen(encoded)) &&
                  payload_add(&payload, &len, &cap, "\n", 1);

        free(encoded);
        if (!ok)
            goto fail;
    }

    encoded = base64_encode(line, strlen(line));
    if (!encoded)
        goto fail;
    {
        bool ok = payload_add(&payload, &len, &cap, "R ", 2) &&
                  payload_add(&payload, &len, &cap, encoded, strlen(encoded)) &&
                  payload_add(&payload, &len, &cap, "\n", 1);

        free(encoded);
        if (!ok)
            goto fail;
    }

    if (!pipe_write(session.input, session.event, payload, len))
        goto fail;

    free(payload);
    pending_clear();
    return true;

fail:
    free(payload);
    return false;
}

static bool marker_append(const char *data, size_t len)
{
    if (marker_len + len + 1 > marker_cap) {
        size_t cap = marker_cap ? marker_cap : 256;
        char *bigger;

        while (cap < marker_len + len + 1)
            cap *= 2;
        bigger = realloc(marker, cap);
        if (!bigger)
            return false;
        marker = bigger;
        marker_cap = cap;
    }
    memcpy(marker + marker_len, data, len);
    marker_len += len;
    marker[marker_len] = 0;
    return true;
}

static bool session_marker(const char *body, size_t len, int *code)
{
    char *copy;
    char *at;
    char *end;
    long number;

    if (len < 7 || memcmp(body, "RICE ", 5) != 0)
        return false;

    copy = malloc(len + 1);
    if (!copy)
        return false;
    memcpy(copy, body, len);
    copy[len] = 0;

    at = copy + 5;
    number = strtol(at, &end, 10);
    if (end == at) {
        free(copy);
        return false;
    }
    *code = (int)number;
    at = end;
    while (*at == ' ')
        at++;

    /* Working directory. */
    end = strchr(at, ' ');
    if (end)
        *end = 0;
    if (*at) {
        char *decoded = base64_decode(at, strlen(at), NULL);

        if (decoded) {
            wchar_t *wide = wide_from_utf8(decoded);

            if (wide) {
                if (wide[0])
                    SetCurrentDirectoryW(wide);
                free(wide);
            }
            free(decoded);
        }
    }
    if (!end) {
        free(copy);
        return true;
    }
    at = end + 1;

    while (*at) {
        char kind = *at++;
        char *space = strchr(at, ' ');
        size_t size = space ? (size_t)(space - at) : strlen(at);

        if (kind == '+') {
            char *comma = memchr(at, ',', size);

            if (comma) {
                char *name;
                char *value;

                *comma = 0;
                name = base64_decode(at, strlen(at), NULL);
                value = base64_decode(comma + 1, strlen(comma + 1), NULL);
                if (name && value) {
                    wchar_t *wide_name = wide_from_utf8(name);
                    wchar_t *wide_value = wide_from_utf8(value);

                    if (wide_name && wide_value)
                        SetEnvironmentVariableW(wide_name,
                                                wide_value[0] ? wide_value : NULL);
                    free(wide_name);
                    free(wide_value);
                }
                free(name);
                free(value);
            }
        } else if (kind == '-') {
            char *name = base64_decode(at, size, NULL);

            if (name) {
                wchar_t *wide = wide_from_utf8(name);

                if (wide)
                    SetEnvironmentVariableW(wide, NULL);
                free(wide);
            }
            free(name);
        }

        if (!space)
            break;
        at = space + 1;
    }

    free(copy);
    return true;
}

/* Returns true once the marker for this command has been seen; output is
 * streamed as it arrives in the meantime. */
static bool session_consume(sink *out, const char *data, size_t len, int *code)
{
    size_t pos = 0;
    bool done = false;

    while (pos < len) {
        if (marker_eol != 0) {
            pos += skip_marker_eol(data + pos, len - pos);
            if (pos >= len)
                break;
        }

        if (!marker_open) {
            const char *rs = memchr(data + pos, 0x1e, len - pos);

            if (!rs) {
                sink_raw(out, data + pos, len - pos);
                break;
            }
            if (rs > data + pos)
                sink_raw(out, data + pos, (size_t)(rs - (data + pos)));
            pos = (size_t)(rs - data) + 1;
            marker_open = true;
            marker_len = 0;
        } else {
            const char *rs = memchr(data + pos, 0x1e, len - pos);
            size_t size = rs ? (size_t)(rs - (data + pos)) : len - pos;

            if (!marker_append(data + pos, size)) {
                /* Out of memory: pass the candidate through untouched. */
                sink_raw(out, "\x1e", 1);
                if (marker_len)
                    sink_raw(out, marker, marker_len);
                sink_raw(out, data + pos, size);
                marker_len = 0;
                marker_open = false;
                pos += size;
                if (rs) {
                    sink_raw(out, "\x1e", 1);
                    pos++;
                }
                continue;
            }

            if (!rs)
                break;

            if (session_marker(marker, marker_len, code)) {
                done = true;
                marker_eol = 1;
            } else {
                sink_raw(out, "\x1e", 1);
                if (marker_len)
                    sink_raw(out, marker, marker_len);
                sink_raw(out, "\x1e", 1);
            }
            marker_len = 0;
            marker_open = false;
            pos = (size_t)(rs - data) + 1;
        }
    }

    return done;
}

static int session_read(sink *out)
{
    char buf[8192];
    int code = 0;
    bool done = false;

    while (!done) {
        DWORD got = 0;
        DWORD available = 0;

        if (!PeekNamedPipe(session.output, NULL, 0, NULL, &available, NULL))
            break;
        if (available > 0) {
            DWORD want = available < sizeof(buf) ? available
                                                 : (DWORD)sizeof(buf);

            if (!ReadFile(session.output, buf, want, &got, NULL) || got == 0)
                break;
            if (session_consume(out, buf, got, &code))
                done = true;
            continue;
        }
        if (WaitForSingleObject(session.process, 0) == WAIT_OBJECT_0)
            break; /* drained, and the session is gone */
        /* Two Ctrl+C records in the prompt's buffer: stop the session. It
         * is restarted for the next PowerShell command. */
        if (out->console &&
            rice_console_ctrl_c_pending(out->console) >=
                router_cfg()->kill_presses) {
            if (session.job)
                TerminateJobObject(session.job, 130);
            else
                TerminateProcess(session.process, 130);
            rice_console_flush_input(out->console);
            continue;
        }
        Sleep(10);
    }

    if (!done) {
        DWORD status = 0;

        session.alive = false;
        if (GetExitCodeProcess(session.process, &status) && status != STILL_ACTIVE) {
            if (status == 0xC000013A) /* Ctrl+C killed the child */
                return 130;
            return (int)status;
        }
        return 1;
    }

    if (WaitForSingleObject(session.process, 0) == WAIT_OBJECT_0)
        session.alive = false; /* e.g. the command ran `exit` */
    return code;
}

static bool run_session(sink *out, const char *line, int *code)
{
    if (session_failures >= 3)
        return false;
    if (!session.alive && !session_start())
        return false;
    if (!session_send(line)) {
        session_close();
        return false;
    }

    if (out->io && out->io->child)
        out->io->child(out->io->user, session.job);
    /* The session child shares the console; the prompt keeps it raw so
     * Ctrl+C records stay visible, and session_read stops the session when
     * the user presses it twice. */
    if (out->console)
        foreground_begin(session.process, session.job, false, true);
    *code = session_read(out);
    if (out->console)
        foreground_end();
    if (out->io && out->io->child)
        out->io->child(out->io->user, NULL);
    if (!session.alive)
        session_close();
    return true;
}

static int execute(sink *out, const char *line, shell_kind kind, bool force_tty)
{
    wchar_t *command_line;
    UINT codepage;
    int code;

    /* PowerShell's startup dominates a short command; use the warm session.
     * Commands that need a terminal, or a missing PowerShell, keep the
     * one-shot path so behaviour and errors stay the same. */
    if (kind == SHELL_PWSH && out->tty && !force_tty &&
        !is_interactive_program(line) && run_session(out, line, &code))
        return code;

    command_line = build_command_line(line, kind);
    if (!command_line) {
        sink_printf(out, "rice: %s is not available\r\n",
                    kind == SHELL_PWSH ? "PowerShell" : "cmd");
        return 127;
    }

    /* pwsh writes UTF-8; cmd writes in the console's active output codepage,
     * which may differ from the OEM default if something ran chcp. Without a
     * console (the window) GetConsoleOutputCP() is 0 and run_program sniffs
     * the stream instead: UTF-8 from node and friends, OEM from cmd itself. */
    codepage = kind == SHELL_PWSH ? CP_UTF8 : GetConsoleOutputCP();

    {
        bool interactive = is_interactive_program(line);

        if (out->tty && (force_tty || interactive ||
                         (out->console && simple_command(line)))) {
            if (out->console)
                code = run_attached(out, command_line, !interactive);
            else if (out->io)
                code = run_pty(out, command_line);
            else
                code = run_program(out, command_line, codepage);
            if (code == (int)0xC000013A) /* Ctrl+C killed the child */
                code = 130;
        } else {
            code = run_program(out, command_line, codepage);
        }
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

static wchar_t *utf8_range_to_wide(const char *text, size_t len)
{
    wchar_t *out;
    int need;

    if (len == 0) {
        out = malloc(sizeof(*out));
        if (out)
            out[0] = 0;
        return out;
    }

    need = MultiByteToWideChar(CP_UTF8, 0, text, (int)len, NULL, 0);
    if (need <= 0)
        return NULL;
    out = malloc(((size_t)need + 1) * sizeof(*out));
    if (!out)
        return NULL;
    MultiByteToWideChar(CP_UTF8, 0, text, (int)len, out, need);
    out[need] = 0;
    return out;
}

static bool wide_grow(wchar_t **buf, size_t *cap, size_t need)
{
    if (need <= *cap)
        return true;
    {
        size_t size = *cap ? *cap * 2 : 64;
        wchar_t *bigger;

        while (size < need)
            size *= 2;
        bigger = realloc(*buf, size * sizeof(**buf));
        if (!bigger)
            return false;
        *buf = bigger;
        *cap = size;
    }
    return true;
}

/* cmd expands %NAME% once, before `set` runs. Mirror that so the value rice
 * stores is the value cmd would have stored. */
static wchar_t *expand_percent(const wchar_t *text)
{
    size_t cap = 64;
    size_t len = 0;
    wchar_t *out = malloc(cap * sizeof(*out));

    if (!out)
        return NULL;

    while (*text) {
        if (*text == L'%') {
            const wchar_t *close = wcschr(text + 1, L'%');

            if (close && close > text + 1) {
                size_t name_len = (size_t)(close - text - 1);
                wchar_t name[256];

                if (name_len < RICE_ARRAY_LEN(name)) {
                    DWORD got;

                    memcpy(name, text + 1, name_len * sizeof(*name));
                    name[name_len] = 0;

                    /* cmd's pseudo-variable, not part of the environment. */
                    if (_wcsicmp(name, L"CD") == 0) {
                        wchar_t cwd[1024];
                        DWORD n = GetCurrentDirectoryW(RICE_ARRAY_LEN(cwd), cwd);

                        if (n > 0) {
                            if (!wide_grow(&out, &cap, len + n + 1)) {
                                free(out);
                                return NULL;
                            }
                            memcpy(out + len, cwd, n * sizeof(*cwd));
                            len += n;
                            text = close + 1;
                            continue;
                        }
                    }

                    got = GetEnvironmentVariableW(name, NULL, 0);
                    if (got > 0) {
                        if (!wide_grow(&out, &cap, len + got)) {
                            free(out);
                            return NULL;
                        }
                        got = GetEnvironmentVariableW(name, out + len, got);
                        if (got > 0)
                            len += got;
                        text = close + 1;
                        continue;
                    }
                }
            }
        }

        if (!wide_grow(&out, &cap, len + 2)) {
            free(out);
            return NULL;
        }
        out[len++] = *text++;
    }

    out[len] = 0;
    return out;
}

/* `set "NAME=VALUE"` changes cmd's environment for this window, so rice
 * keeps it: later cmd children inherit it and the PowerShell session is told
 * before its next command. Anything with a pipe, redirection or /option is a
 * job for cmd itself. */
static bool has_unquoted_meta(const char *text)
{
    bool quoted = false;

    for (; *text; text++) {
        if (*text == '"')
            quoted = !quoted;
        else if (!quoted && (*text == '&' || *text == '|' ||
                             *text == '<' || *text == '>'))
            return true;
    }
    return false;
}

static bool handle_set(sink *out, const char *argument, int *code)
{
    const char *text = skip_space(argument);
    const char *open = text;
    const char *close = NULL;
    const char *equals;
    wchar_t *name;
    wchar_t *value;

    (void)out;

    if (!*text || *text == '/' || has_unquoted_meta(text))
        return false;

    if (*text == '"') {
        close = strchr(text + 1, '"');
        if (!close || *skip_space(close + 1) != 0)
            return false;
        open = text + 1;
    }

    equals = memchr(open, '=', close ? (size_t)(close - open) : strlen(open));
    if (!equals || equals == open)
        return false;

    name = utf8_range_to_wide(open, (size_t)(equals - open));
    {
        wchar_t *raw = utf8_range_to_wide(
            equals + 1, close ? (size_t)(close - equals - 1) : strlen(equals + 1));

        if (!name || !raw) {
            free(name);
            free(raw);
            return false;
        }
        value = expand_percent(raw);
        free(raw);
    }
    if (!value) {
        free(name);
        return false;
    }

    if (!SetEnvironmentVariableW(name, value[0] ? value : NULL)) {
        free(name);
        free(value);
        return false;
    }
    pending_set(name, value[0] ? value : NULL);
    free(name);
    free(value);
    *code = 0;
    return true;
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

/* The interactive router owns the terminal in raw mode, so it also owns
 * echo, editing and Tab completion. The buffer holds UTF-8 bytes and the
 * cursor always sits on a codepoint boundary. Tab completes the token before
 * the cursor: a unique match is inserted as-is (directories get a trailing
 * '\'); several matches extend to their longest common prefix, and Tab again
 * with no typing in between lists the candidates below the line.
 *
 * Executed lines are also kept in a small session history, and the rest of
 * the most recent entry that extends the current line is shown after the
 * cursor as dim ghost text. Right at the end of the line accepts it, and it
 * is only drawn when it fits on the current row. Ctrl+R searches the history
 * incrementally: the query sits on the prompt line and the matching commands
 * are listed under it, with the line left alone until the search is accepted.
 * Esc closes the list, then the ghost, then clears the line, as cmd does.
 *
 * Known limits: display width counts codepoints, so wide (CJK) and combining
 * characters can misplace the cursor; the terminal size is read once per
 * prompt, so a resize mid-line is not tracked; tokens are whitespace
 * delimited, so quoted paths with spaces are not completed. */

#define RICE_ROUTER_HISTORY_LINE 1024
#define RICE_SYNTAX_LINE 192

typedef struct {
    wchar_t *name;
    bool is_dir;
    int fuzzy;                /* match quality against the pattern, higher wins */
    unsigned long long score; /* ranking weight, filled before sorting */
} path_match;

#define RICE_MENU_MAX 64
#define RICE_MENU_NAME 128

/* Suggestion list: matching entries of the line's first token. Commands
 * come first (ranked), then directories (Enter enters them), then files. The
 * base is the part before the last separator; names keep the casing on
 * disk. */
typedef struct {
    wchar_t base[1024];
    wchar_t names[RICE_MENU_MAX][RICE_MENU_NAME];
    bool is_dir[RICE_MENU_MAX];
    bool is_cmd[RICE_MENU_MAX];
    unsigned rank[RICE_MENU_MAX];
    int count;
    int selected;
    int top;  /* first visible row, for scrolling */
    int shown; /* rows drawn by the last redraw */
    int last_col; /* column the last drawn row ends at */
    bool open;
    bool moved; /* Up/Down picked an entry explicitly */
    size_t len_seen;    /* buffer state the list was computed from */
    size_t cursor_seen;
} dir_menu;

typedef struct {
    sink *out;
    rice_console *console;
    char *buf;
    size_t cap;
    size_t len;
    size_t cursor;
    int cols;
    int rows;
    int prompt_cols;
    int drawn_abs; /* cursor offset in cells from the start of the prompt */
    int esc_state; /* 0 none, 1 after ESC, 2 CSI, 3 SS3 */
    char esc[24];
    size_t esc_len;
    unsigned char seq[4];
    int seq_have;
    int seq_need;
    bool tab_armed; /* an ambiguous Tab happened and nothing changed since */
    char suggestion[RICE_ROUTER_HISTORY_LINE]; /* ghost suffix, not in buf */
    size_t suggestion_len;
    bool suggestion_dismissed;
    char syntax[RICE_SYNTAX_LINE]; /* usage hint under the line, not in buf */
    size_t syntax_len;
    size_t hist_index; /* entry shown by Up/Down; count means the fresh line */
    bool search_active; /* Ctrl+R incremental search is showing */
    char search[128];   /* the search query, never in buf */
    size_t search_len;
    size_t search_hits[RICE_MENU_MAX]; /* matching entries, newest first */
    int search_hit_count;
    int search_sel;      /* highlighted hit, 0 = newest */
    int search_last_col; /* column the last drawn list row ends at */
    dir_menu menu;
} line_editor;

typedef enum {
    EDIT_NONE = 0,
    EDIT_SUBMIT_CR,
    EDIT_SUBMIT_LF,
    EDIT_CANCEL,
    EDIT_NAVIGATE, /* Enter changed the directory; reprint the prompt */
} edit_action;

/* ---------------------------------------------------------------- */
/* key bindings                                                      */
/* ---------------------------------------------------------------- */

/* What a bound key does. [keys] action = key in config.ini overrides the
 * defaults below; unknown actions and keys are ignored. */
typedef enum {
    ACTION_NONE = 0,
    ACTION_ACCEPT,
    ACTION_CANCEL,
    ACTION_COMPLETE,
    ACTION_BACKSPACE,
    ACTION_DELETE_CHAR,
    ACTION_KILL_LINE,
    ACTION_KILL_WORD,
    ACTION_KILL_BEFORE,
    ACTION_CLEAR_SCREEN,
    ACTION_PASTE,
    ACTION_TRANSPOSE,
    ACTION_HISTORY_PREV,
    ACTION_HISTORY_NEXT,
    ACTION_HISTORY_SEARCH,
    ACTION_MOVE_HOME,
    ACTION_MOVE_END,
    ACTION_MOVE_LEFT,
    ACTION_MOVE_RIGHT,
    ACTION_MOVE_WORD_LEFT,
    ACTION_MOVE_WORD_RIGHT,
} editor_action_id;

typedef struct {
    const char *name;
    editor_action_id action;
} action_name;

static const action_name action_names[] = {
    { "accept-line", ACTION_ACCEPT },
    { "cancel-line", ACTION_CANCEL },
    { "complete", ACTION_COMPLETE },
    { "backspace", ACTION_BACKSPACE },
    { "delete-char", ACTION_DELETE_CHAR },
    { "kill-line", ACTION_KILL_LINE },
    { "kill-word", ACTION_KILL_WORD },
    { "kill-before", ACTION_KILL_BEFORE },
    { "clear-screen", ACTION_CLEAR_SCREEN },
    { "paste", ACTION_PASTE },
    { "transpose", ACTION_TRANSPOSE },
    { "history-prev", ACTION_HISTORY_PREV },
    { "history-next", ACTION_HISTORY_NEXT },
    { "history-search", ACTION_HISTORY_SEARCH },
    { "move-home", ACTION_MOVE_HOME },
    { "move-end", ACTION_MOVE_END },
    { "move-left", ACTION_MOVE_LEFT },
    { "move-right", ACTION_MOVE_RIGHT },
    { "move-word-left", ACTION_MOVE_WORD_LEFT },
    { "move-word-right", ACTION_MOVE_WORD_RIGHT },
};

typedef struct {
    unsigned char byte;
    editor_action_id action;
} byte_binding;

/* What a plain byte does by default; 0x08 and 0x0a share the bindings of
 * 0x7f and 0x0d so both encodings of Backspace and Enter work. */
static const byte_binding byte_defaults[] = {
    { 0x0d, ACTION_ACCEPT },       { 0x0a, ACTION_ACCEPT },
    { 0x03, ACTION_CANCEL },       { 0x09, ACTION_COMPLETE },
    { 0x7f, ACTION_BACKSPACE },    { 0x08, ACTION_BACKSPACE },
    { 0x04, ACTION_DELETE_CHAR },  { 0x0b, ACTION_KILL_LINE },
    { 0x17, ACTION_KILL_WORD },    { 0x15, ACTION_KILL_BEFORE },
    { 0x0c, ACTION_CLEAR_SCREEN }, { 0x16, ACTION_PASTE },
    { 0x14, ACTION_TRANSPOSE },    { 0x10, ACTION_HISTORY_PREV },
    { 0x0e, ACTION_HISTORY_NEXT }, { 0x12, ACTION_HISTORY_SEARCH },
    { 0x01, ACTION_MOVE_HOME },    { 0x05, ACTION_MOVE_END },
    { 0x02, ACTION_MOVE_LEFT },    { 0x06, ACTION_MOVE_RIGHT },
};

typedef struct {
    const char *name;
    editor_action_id action;
} sequence_binding;

/* Escape sequences by the name config.ini uses for them. */
static const sequence_binding sequence_defaults[] = {
    { "up", ACTION_HISTORY_PREV },
    { "down", ACTION_HISTORY_NEXT },
    { "left", ACTION_MOVE_LEFT },
    { "right", ACTION_MOVE_RIGHT },
    { "home", ACTION_MOVE_HOME },
    { "end", ACTION_MOVE_END },
    { "delete", ACTION_DELETE_CHAR },
    { "ctrl-left", ACTION_MOVE_WORD_LEFT },
    { "ctrl-right", ACTION_MOVE_WORD_RIGHT },
};

static unsigned char byte_action[256];
static editor_action_id sequence_action[RICE_ARRAY_LEN(sequence_defaults)];

/* Trimmed, lower-cased copy of a binding name. */
static void binding_name(char *out, size_t cap, const char *name)
{
    size_t len;
    size_t i;

    while (*name == ' ' || *name == '\t')
        name++;
    len = strlen(name);
    while (len && (name[len - 1] == ' ' || name[len - 1] == '\t'))
        len--;
    if (len >= cap)
        len = cap - 1;
    for (i = 0; i < len; i++)
        out[i] = (char)tolower((unsigned char)name[i]);
    out[len] = 0;
}

static editor_action_id action_by_name(const char *name)
{
    char norm[RICE_KEY_ACTION_MAX];
    size_t i;

    binding_name(norm, sizeof(norm), name);
    for (i = 0; i < RICE_ARRAY_LEN(action_names); i++)
        if (strcmp(norm, action_names[i].name) == 0)
            return action_names[i].action;
    return ACTION_NONE;
}

static int sequence_by_name(const char *name)
{
    char norm[RICE_KEY_NAME_MAX];
    size_t i;

    binding_name(norm, sizeof(norm), name);
    for (i = 0; i < RICE_ARRAY_LEN(sequence_defaults); i++)
        if (strcmp(norm, sequence_defaults[i].name) == 0)
            return (int)i;
    return -1;
}

/* A single byte key name, or -1 for a sequence (or an unknown name). */
static int byte_by_name(const char *name)
{
    char norm[RICE_KEY_NAME_MAX];

    binding_name(norm, sizeof(norm), name);
    if (strcmp(norm, "tab") == 0)
        return 0x09;
    if (strcmp(norm, "enter") == 0 || strcmp(norm, "return") == 0)
        return 0x0d;
    if (strcmp(norm, "esc") == 0 || strcmp(norm, "escape") == 0)
        return 0x1b;
    if (strcmp(norm, "backspace") == 0)
        return 0x7f;
    if (strcmp(norm, "space") == 0)
        return 0x20;
    if (strncmp(norm, "ctrl-", 5) == 0 && norm[5] && !norm[6]) {
        if (norm[5] >= 'a' && norm[5] <= 'z')
            return norm[5] - 'a' + 1;
        if (norm[5] == '?')
            return 0x7f;
    }
    return -1;
}

/* Defaults, then the [keys] overrides in file order (later wins). Rebuilt at
 * the start of every read_line so tests and reloads see new config. */
static void editor_keys_load(const rice_config *cfg)
{
    size_t i;

    memset(byte_action, 0, sizeof(byte_action));
    for (i = 0; i < RICE_ARRAY_LEN(byte_defaults); i++)
        byte_action[byte_defaults[i].byte] =
            (unsigned char)byte_defaults[i].action;
    for (i = 0; i < RICE_ARRAY_LEN(sequence_defaults); i++)
        sequence_action[i] = sequence_defaults[i].action;

    for (i = 0; i < RICE_KEY_PAIRS; i++) {
        editor_action_id action;
        int slot;

        if ((int)i >= cfg->key_count)
            break;
        action = action_by_name(cfg->keys[i].action);
        if (action == ACTION_NONE)
            continue;
        slot = byte_by_name(cfg->keys[i].key);
        if (slot >= 0) {
            byte_action[slot] = (unsigned char)action;
            continue;
        }
        slot = sequence_by_name(cfg->keys[i].key);
        if (slot >= 0)
            sequence_action[slot] = action;
    }
}

/* Whether any byte is bound to `action`; the search's fallback keys only
 * apply when the action has no binding at all. */
static bool action_bound(editor_action_id action)
{
    int i;

    for (i = 0; i < 256; i++)
        if (byte_action[i] == (unsigned char)action)
            return true;
    return false;
}

static char stash[4096];
static size_t stash_len;
static bool swallow_lf;

static size_t utf8_step(const char *text, size_t len, size_t pos)
{
    size_t need = utf8_need((unsigned char)text[pos]);

    if (need == 0)
        return pos + 1;
    if (pos + need > len)
        return len;
    return pos + need;
}

static size_t utf8_prev(const char *text, size_t pos)
{
    if (pos == 0)
        return 0;
    pos--;
    while (pos > 0 && ((unsigned char)text[pos] & 0xC0) == 0x80)
        pos--;
    return pos;
}

static int utf8_columns(const char *text, size_t len)
{
    int columns = 0;
    size_t i = 0;

    while (i < len) {
        if (((unsigned char)text[i] & 0xC0) != 0x80)
            columns++;
        i = utf8_step(text, len, i);
    }
    return columns;
}

/* ---------------------------------------------------------------- */
/* session history                                                   */
/* ---------------------------------------------------------------- */

static char (*router_history)[RICE_ROUTER_HISTORY_LINE];
/* Failed commands are recalled with Up/Down but never suggested. */
static bool *router_history_failed;
static size_t router_history_max;
static size_t router_history_count;

/* The ring size comes from config; allocate it once. */
static bool history_ensure(void)
{
    size_t want;

    if (router_history)
        return true;
    want = (size_t)router_cfg()->history_max;
    if (want < 1)
        want = 1;
    router_history = calloc(want, sizeof(*router_history));
    router_history_failed = calloc(want, sizeof(*router_history_failed));
    if (!router_history || !router_history_failed) {
        free(router_history);
        free(router_history_failed);
        router_history = NULL;
        router_history_failed = NULL;
        return false;
    }
    router_history_max = want;
    return true;
}

/* On-disk history, so completion and suggestions survive a restart. The
 * file grows by appends and is rewritten from the ring when it gets big.
 * A failed line is stored with a leading 0x02 marker. */
#define RICE_HISTORY_FILE_MAX (64 * 1024)
#define RICE_HISTORY_FAILED '\x02'

static bool history_loaded;
static bool history_loading;
static size_t history_bytes;

static bool router_history_add(const char *line, size_t len, bool ok);

static bool history_file_path(wchar_t *out, size_t cap)
{
    wchar_t dir[1024];

    if (!rice_config_dir(dir, RICE_ARRAY_LEN(dir)))
        return false;
    rice_path_join(out, cap, dir, L"history");

    return true;
}

static void history_save(void)
{
    wchar_t path[1024];
    FILE *file;
    size_t i;

    if (!history_file_path(path, RICE_ARRAY_LEN(path)))
        return;
    file = _wfopen(path, L"wb");
    if (!file)
        return;
    for (i = 0; i < router_history_count; i++) {
        if (router_history_failed[i])
            fputc(RICE_HISTORY_FAILED, file);
        fputs(router_history[i], file);
        fputc('\n', file);
    }
    fclose(file);
    history_bytes = 0;
}

static void history_load(void)
{
    wchar_t path[1024];
    FILE *file;
    char line[RICE_ROUTER_HISTORY_LINE];

    if (history_loaded)
        return;
    history_loaded = true;
    if (!history_file_path(path, RICE_ARRAY_LEN(path)))
        return;
    file = _wfopen(path, L"rb");
    if (!file)
        return;
    history_loading = true;
    while (fgets(line, sizeof(line), file)) {
        size_t len = strlen(line);
        bool failed = line[0] == RICE_HISTORY_FAILED;

        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = 0;
        if (failed)
            router_history_add(line + 1, len - 1, false);
        else if (len)
            router_history_add(line, len, true);
    }
    history_loading = false;
    history_bytes = (size_t)ftell(file);
    fclose(file);
}

static void history_append(const char *line, size_t len, bool ok)
{
    wchar_t dir[1024];
    wchar_t path[1024];
    FILE *file;

    if (history_loading)
        return;
    if (!rice_config_dir(dir, RICE_ARRAY_LEN(dir)) ||
        !history_file_path(path, RICE_ARRAY_LEN(path)))
        return;
    SHCreateDirectoryExW(NULL, dir, NULL);
    file = _wfopen(path, L"ab");
    if (!file)
        return;
    /* One fwrite for the whole record: an appending write is atomic, so
     * several rice instances never interleave halves of a line. */
    {
        char record[RICE_ROUTER_HISTORY_LINE + 2];
        size_t used = 0;

        if (!ok)
            record[used++] = RICE_HISTORY_FAILED;
        memcpy(record + used, line, len);
        used += len;
        record[used++] = '\n';
        fwrite(record, 1, used, file);
        history_bytes += used;
    }
    fclose(file);
    if (history_bytes > RICE_HISTORY_FILE_MAX)
        history_save();
}

/* Several rice instances share the history file. Called at each prompt: when
 * another instance appended (or compacted), the ring is reloaded instead of
 * keeping a stale copy. True when it reloaded. */
static bool history_reload(void)
{
    wchar_t path[1024];
    WIN32_FILE_ATTRIBUTE_DATA info;
    unsigned long long size;

    if (!history_file_path(path, RICE_ARRAY_LEN(path)))
        return false;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &info))
        return false;
    size = ((unsigned long long)info.nFileSizeHigh << 32) | info.nFileSizeLow;
    if (size == (unsigned long long)history_bytes)
        return false;
    router_history_count = 0;
    if (router_history_failed)
        memset(router_history_failed, 0,
               router_history_max * sizeof(*router_history_failed));
    history_loaded = false;
    history_bytes = 0;
    history_load();
    return true;
}

/* Records an executed line. Empty, whitespace-only, overlong and repeated
 * lines are skipped; the oldest entry drops out when the ring is full.
 * `ok` is false for a command that failed. True when the line was kept. */
static bool router_history_add(const char *line, size_t len, bool ok)
{
    size_t i;

    if (!history_ensure())
        return false;
    if (len == 0 || len >= RICE_ROUTER_HISTORY_LINE)
        return false;
    for (i = 0; i < len; i++)
        if (line[i] != ' ' && line[i] != '\t')
            break;
    if (i == len)
        return false;
    if (router_cfg()->history_dedupe && router_history_count > 0 &&
        strcmp(router_history[router_history_count - 1], line) == 0)
        return false;
    if (router_history_count == router_history_max) {
        memmove(router_history[0], router_history[1],
                (router_history_max - 1) * RICE_ROUTER_HISTORY_LINE);
        memmove(router_history_failed, router_history_failed + 1,
                (router_history_max - 1) * sizeof(*router_history_failed));
        router_history_count--;
    }
    memcpy(router_history[router_history_count], line, len);
    router_history[router_history_count][len] = 0;
    router_history_failed[router_history_count] = !ok;
    router_history_count++;
    return true;
}

/* Defined with the transition store below. */
static bool transitions_next(char *out, size_t cap);

/* Suffix of the most recent history entry that starts with `line` (ASCII
 * case-insensitive, the entry's own casing is kept), or 0. Control bytes
 * never reach the screen from history. An empty line offers what usually
 * follows the last command instead. */
static size_t router_history_suggest(const char *line, size_t len, char *out,
                                     size_t cap)
{
    size_t i;

    if (len == 0) {
        if (!router_cfg()->transitions || !transitions_next(out, cap))
            return 0;
        return strlen(out);
    }
    for (i = 0; i < len; i++)
        if ((unsigned char)line[i] < 0x20 || line[i] == 0x7f)
            return 0;
    for (i = router_history_count; i > 0; i--) {
        const char *entry = router_history[i - 1];
        size_t entry_len = strlen(entry);
        size_t suffix_len;
        size_t k;

        if (router_history_failed[i - 1] && !router_cfg()->suggest_failed)
            continue;
        if (entry_len <= len)
            continue;
        for (k = 0; k < len; k++) {
            unsigned char a = (unsigned char)entry[k];
            unsigned char b = (unsigned char)line[k];

            if (a >= 'A' && a <= 'Z')
                a = (unsigned char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z')
                b = (unsigned char)(b - 'A' + 'a');
            /* The menu completes with backslashes, typing may use either. */
            if (a == '/')
                a = '\\';
            if (b == '/')
                b = '\\';
            if (a != b)
                break;
        }
        if (k < len)
            continue;
        suffix_len = entry_len - len;
        if (suffix_len + 1 > cap)
            continue;
        for (k = 0; k < suffix_len; k++)
            if ((unsigned char)entry[len + k] < 0x20 ||
                entry[len + k] == 0x7f)
                break;
        if (k < suffix_len)
            continue;
        memcpy(out, entry + len, suffix_len);
        out[suffix_len] = 0;
        return suffix_len;
    }
    return 0;
}

/* Case-insensitive substring test for history search (ASCII folds, like the
 * ghost suggestion). An empty query matches everything. */
static bool history_contains(const char *entry, const char *query,
                             size_t query_len)
{
    size_t entry_len = strlen(entry);
    size_t i;

    if (query_len == 0)
        return true;
    if (entry_len < query_len)
        return false;
    for (i = 0; i + query_len <= entry_len; i++) {
        size_t k;

        for (k = 0; k < query_len; k++) {
            unsigned char a = (unsigned char)entry[i + k];
            unsigned char b = (unsigned char)query[k];

            if (a >= 'A' && a <= 'Z')
                a = (unsigned char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z')
                b = (unsigned char)(b - 'A' + 'a');
            if (a != b)
                break;
        }
        if (k == query_len)
            return true;
    }
    return false;
}

/* Decides what ghost text the current line shows. Visual only: nothing here
 * ever enters the buffer, and only a suffix that fits on the row is shown. */
static void editor_update_suggestion(line_editor *ed)
{
    size_t len;

    ed->suggestion_len = 0;
    if (!router_cfg()->suggestion || ed->cursor != ed->len ||
        ed->suggestion_dismissed)
        return;
    len = router_history_suggest(ed->buf, ed->len, ed->suggestion,
                                 sizeof(ed->suggestion));
    if (len == 0)
        return;
    if (ed->prompt_cols + utf8_columns(ed->buf, ed->len) +
            utf8_columns(ed->suggestion, len) >= ed->cols)
        return;
    ed->suggestion_len = len;
}

/* ---------------------------------------------------------------- */
/* command syntax cache                                              */
/* ---------------------------------------------------------------- */

/* A usage line per command, probed once in the background the first time a
 * command runs (the shells at startup) and kept in a plain array of structs
 * backed by a file next to the history. The same probe keeps a short cleaned
 * excerpt of the help text for `help`'s full-text search. Showing the hint
 * costs the editor one short locked scan; a probe never touches the input
 * loop. */

#define RICE_SYNTAX_MAX 128
#define RICE_SYNTAX_NAME 64
#define RICE_SYNTAX_QUEUE 8
#define RICE_SYNTAX_FILE_MAX (256 * 1024)
#define RICE_SYNTAX_HEADER "rice-syntax 1"
#define RICE_SYNTAX_CAPTURE 2048
#define RICE_SYNTAX_DOCS 512
#define RICE_SYNTAX_PWSH_TIMEOUT 3000

typedef struct {
    char name[RICE_SYNTAX_NAME];
    char syntax[RICE_SYNTAX_LINE];
    char flags[RICE_SYNTAX_LINE]; /* space separated options from help */
    char docs[RICE_SYNTAX_DOCS];  /* cleaned help excerpt, searched by `help` */
    unsigned char state;         /* 0 empty, 1 queued, 2 probed */
} syntax_entry;

static syntax_entry syntax_cache[RICE_SYNTAX_MAX];
static size_t syntax_count;
static CRITICAL_SECTION syntax_lock;
static bool syntax_lock_ready;
static bool syntax_loaded;
static HANDLE syntax_event;
static HANDLE syntax_thread;
static volatile LONG syntax_stop;
static char syntax_queue[RICE_SYNTAX_QUEUE][RICE_SYNTAX_NAME];
static size_t syntax_queue_head;
static size_t syntax_queue_tail;
static size_t syntax_queue_count;

static void syntax_lock_init(void)
{
    if (syntax_lock_ready)
        return;
    InitializeCriticalSection(&syntax_lock);
    syntax_lock_ready = true;
}

/* Entry for a command name, or NULL. Caller holds the lock, or nothing
 * else is running yet. */
static syntax_entry *syntax_slot(const char *name)
{
    size_t i;

    for (i = 0; i < syntax_count; i++)
        if (_stricmp(syntax_cache[i].name, name) == 0)
            return &syntax_cache[i];
    return NULL;
}

/* Copies the cached usage line for `name` into `out`; 0 when the command
 * was never probed or has no usage line. */
static size_t syntax_lookup(const char *name, char *out, size_t cap)
{
    size_t i;
    size_t len = 0;

    if (!syntax_lock_ready || cap == 0)
        return 0;
    EnterCriticalSection(&syntax_lock);
    for (i = 0; i < syntax_count; i++) {
        if (syntax_cache[i].state == 2 &&
            _stricmp(syntax_cache[i].name, name) == 0) {
            strncpy(out, syntax_cache[i].syntax, cap - 1);
            out[cap - 1] = 0;
            len = strlen(out);
            break;
        }
    }
    LeaveCriticalSection(&syntax_lock);
    return len;
}

/* Copies the cached options for `name`; 0 when there are none. */
static size_t syntax_lookup_flags(const char *name, char *out, size_t cap)
{
    size_t i;
    size_t len = 0;

    if (!syntax_lock_ready || cap == 0)
        return 0;
    EnterCriticalSection(&syntax_lock);
    for (i = 0; i < syntax_count; i++) {
        if (syntax_cache[i].state == 2 &&
            _stricmp(syntax_cache[i].name, name) == 0) {
            strncpy(out, syntax_cache[i].flags, cap - 1);
            out[cap - 1] = 0;
            len = strlen(out);
            break;
        }
    }
    LeaveCriticalSection(&syntax_lock);
    return len;
}

static bool syntax_file_path(wchar_t *out, size_t cap)
{
    wchar_t dir[1024];

    if (!rice_config_dir(dir, RICE_ARRAY_LEN(dir)))
        return false;
    rice_path_join(out, cap, dir, L"syntax");

    return true;
}

/* Rewrites the file from the cache, dropping duplicates and stale records. */
static void syntax_save_all(void)
{
    wchar_t dir[1024];
    wchar_t path[1024];
    FILE *file;
    size_t i;

    if (!rice_config_dir(dir, RICE_ARRAY_LEN(dir)) ||
        !syntax_file_path(path, RICE_ARRAY_LEN(path)))
        return;
    SHCreateDirectoryExW(NULL, dir, NULL);
    file = _wfopen(path, L"wb");
    if (!file)
        return;
    fputs(RICE_SYNTAX_HEADER "\n", file);
    EnterCriticalSection(&syntax_lock);
    for (i = 0; i < syntax_count; i++)
        if (syntax_cache[i].state == 2)
            fprintf(file, "%s\t%s\t%s\t%s\n", syntax_cache[i].name,
                    syntax_cache[i].syntax, syntax_cache[i].flags,
                    syntax_cache[i].docs);
    LeaveCriticalSection(&syntax_lock);
    fclose(file);
}

/* Appends one record. Like the history, the file is append-only until it
 * grows past the cap; a duplicate name is skipped on load. Runs in the
 * worker, never at the prompt. */
static void syntax_save_entry(const char *name, const char *syntax,
                              const char *flags, const char *docs)
{
    wchar_t dir[1024];
    wchar_t path[1024];
    WIN32_FILE_ATTRIBUTE_DATA info;
    FILE *file;
    bool fresh;

    if (!rice_config_dir(dir, RICE_ARRAY_LEN(dir)) ||
        !syntax_file_path(path, RICE_ARRAY_LEN(path)))
        return;
    SHCreateDirectoryExW(NULL, dir, NULL);
    fresh = GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES;
    file = _wfopen(path, L"ab");
    if (file) {
        if (fresh)
            fputs(RICE_SYNTAX_HEADER "\n", file);
        fprintf(file, "%s\t%s\t%s\t%s\n", name, syntax, flags, docs);
        fclose(file);
    }
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &info))
        return;
    if ((((unsigned long long)info.nFileSizeHigh << 32) | info.nFileSizeLow) >
        RICE_SYNTAX_FILE_MAX)
        syntax_save_all();
}

static void syntax_load(void)
{
    wchar_t path[1024];
    FILE *file;
    char line[RICE_SYNTAX_NAME + RICE_SYNTAX_LINE * 2 + RICE_SYNTAX_DOCS + 8];

    if (syntax_loaded)
        return;
    syntax_loaded = true;
    syntax_lock_init();
    if (!syntax_file_path(path, RICE_ARRAY_LEN(path)))
        return;
    file = _wfopen(path, L"rb");
    if (!file)
        return;
    while (fgets(line, sizeof(line), file)) {
        char *tab;
        size_t len = strlen(line);

        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = 0;
        if (!line[0] || strcmp(line, RICE_SYNTAX_HEADER) == 0)
            continue;
        tab = strchr(line, '\t');
        /* An empty syntax after the tab is a cached "nothing to show": kept
         * so a probed command is never probed again. */
        if (!tab || tab == line)
            continue;
        *tab = 0;
        {
            /* Old records have three fields (name, syntax, flags); the docs
             * excerpt is a fourth field and simply stays empty for them. */
            char *flags = strchr(tab + 1, '\t');
            char *docs = NULL;

            if (flags) {
                *flags++ = 0;
                docs = strchr(flags, '\t');
                if (docs)
                    *docs++ = 0;
            }
            if (strlen(line) >= RICE_SYNTAX_NAME ||
                strlen(tab + 1) >= RICE_SYNTAX_LINE || syntax_slot(line))
                continue;
            if (syntax_count >= RICE_SYNTAX_MAX)
                break;
            strcpy(syntax_cache[syntax_count].name, line);
            strcpy(syntax_cache[syntax_count].syntax, tab + 1);
            syntax_cache[syntax_count].flags[0] = 0;
            if (flags && strlen(flags) < RICE_SYNTAX_LINE)
                strcpy(syntax_cache[syntax_count].flags, flags);
            syntax_cache[syntax_count].docs[0] = 0;
            if (docs && strlen(docs) < RICE_SYNTAX_DOCS)
                strcpy(syntax_cache[syntax_count].docs, docs);
            syntax_cache[syntax_count].state = 2;
            syntax_count++;
        }
    }
    fclose(file);
}

/* One displayable line: whitespace runs collapse, control bytes go. */
static void syntax_clean(const char *text, size_t len, char *out, size_t cap)
{
    size_t i = 0;
    size_t used = 0;
    bool space = false;

    if (cap == 0)
        return;
    while (i < len && used + 1 < cap) {
        unsigned char c = (unsigned char)text[i++];

        if (c == ' ' || c == '\t') {
            space = used > 0;
            continue;
        }
        if (c < 0x20 || c == 0x7f)
            continue;
        if (space && used + 1 < cap)
            out[used++] = ' ';
        space = false;
        out[used++] = (char)c;
    }
    out[used] = 0;
}

/* Options mentioned in help output, appended to `out` as space separated
 * tokens (-x, --long-name): deduplicated and bounded by cap. */
static void syntax_collect_flags(const char *text, char *out, size_t cap)
{
    const char *p = text;
    size_t used = strlen(out);

    while (*p && used + 1 < cap) {
        const char *start;
        size_t len;
        char flag[32];
        const char *seen;
        bool dup = false;

        while (*p && *p != '-')
            p++;
        if (!*p)
            break;
        start = p++;
        while (*p && (isalnum((unsigned char)*p) || *p == '-'))
            p++;
        len = (size_t)(p - start);
        if (len < 2 || len >= sizeof(flag))
            continue;
        memcpy(flag, start, len);
        flag[len] = 0;
        if (!isalpha((unsigned char)flag[1]))
            continue;
        for (seen = strstr(out, flag); seen; seen = strstr(seen + len, flag)) {
            bool head = seen == out || seen[-1] == ' ';
            bool tail = seen[len] == ' ' || seen[len] == 0;

            if (head && tail) {
                dup = true;
                break;
            }
        }
        if (dup)
            continue;
        if (used) {
            out[used++] = ' ';
            out[used] = 0;
        }
        if (used + len + 1 > cap)
            break;
        memcpy(out + used, flag, len);
        used += len;
        out[used] = 0;
    }
}

/* The usage line inside help output: an explicit "usage:" line, the line
 * under a SYNTAX heading, else the first line that starts with the command
 * name and continues like a command line ("dir [...", "CMD [/A..."). */
static bool syntax_extract(const char *text, const char *name, char *out,
                           size_t cap)
{
    const char *line = text;
    const char *candidate = NULL;
    size_t candidate_len = 0;
    size_t name_len = strlen(name);
    bool syntax_next = false;

    while (line && *line) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        const char *trim = line;
        size_t trim_len = len;

        while (trim_len && (*trim == ' ' || *trim == '\t')) {
            trim++;
            trim_len--;
        }
        while (trim_len && (trim[trim_len - 1] == ' ' ||
                            trim[trim_len - 1] == '\t' ||
                            trim[trim_len - 1] == '\r'))
            trim_len--;

        if (syntax_next && trim_len) {
            syntax_clean(trim, trim_len, out, cap);
            return true;
        }
        if (trim_len >= 6 && _strnicmp(trim, "syntax", 6) == 0 &&
            (trim_len == 6 || trim[6] == ':')) {
            syntax_next = true;
        } else if (trim_len >= 6 && _strnicmp(trim, "usage:", 6) == 0) {
            const char *rest = trim + 6;
            size_t rest_len = trim_len - 6;

            while (rest_len && (*rest == ' ' || *rest == '\t')) {
                rest++;
                rest_len--;
            }
            if (rest_len) {
                syntax_clean(rest, rest_len, out, cap);
                return true;
            }
            syntax_next = true;
        } else if (!candidate && name_len && trim_len > name_len &&
                   _strnicmp(trim, name, name_len) == 0) {
            char after = trim[name_len];

            if (after == ' ' || after == '[' || after == '(') {
                candidate = trim;
                candidate_len = trim_len;
            }
        }
        if (!end)
            break;
        line = end + 1;
    }
    if (candidate) {
        syntax_clean(candidate, candidate_len, out, cap);
        return true;
    }
    return false;
}

/* Copies at most cap-1 bytes of UTF-8, never splitting a sequence. */
static size_t syntax_copy_utf8(const char *text, size_t len, char *out,
                               size_t cap)
{
    if (len > cap - 1)
        len = cap - 1;
    while (len > 0 && ((unsigned char)text[len] & 0xC0) == 0x80)
        len--;
    memcpy(out, text, len);
    out[len] = 0;
    return len;
}

/* Runs one help probe and keeps the first bytes of its output. The child
 * gets NUL stdin, a hidden window and a hard deadline. */
static size_t syntax_capture(const wchar_t *command_line, UINT codepage,
                             char *out, size_t cap, DWORD timeout_ms)
{
    SECURITY_ATTRIBUTES inherit = { sizeof(inherit), NULL, TRUE };
    STARTUPINFOW startup;
    PROCESS_INFORMATION process;
    HANDLE read_end = NULL;
    HANDLE write_end = NULL;
    HANDLE null_in = NULL;
    bool null_owned = false;
    bool started = false;
    char raw[RICE_SYNTAX_CAPTURE];
    size_t used = 0;
    DWORD began = GetTickCount();

    if (cap == 0)
        return 0;
    out[0] = 0;
    if (!CreatePipe(&read_end, &write_end, &inherit, 0))
        return 0;
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);

    null_in = CreateFileW(L"NUL", GENERIC_READ,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                          OPEN_EXISTING, 0, NULL);
    if (null_in == INVALID_HANDLE_VALUE)
        null_in = NULL;
    else
        null_owned = true;
    if (!null_in)
        null_in = GetStdHandle(STD_INPUT_HANDLE);

    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    startup.hStdInput = null_in;
    startup.hStdOutput = write_end;
    startup.hStdError = write_end;

    ZeroMemory(&process, sizeof(process));
    if (CreateProcessW(NULL, (wchar_t *)command_line, NULL, NULL, TRUE,
                       CREATE_NO_WINDOW, NULL, NULL, &startup, &process))
        started = true;
    CloseHandle(write_end);
    if (!started) {
        CloseHandle(read_end);
        if (null_owned)
            CloseHandle(null_in);
        return 0;
    }

    while (used + 1 < sizeof(raw)) {
        DWORD available = 0;

        if (PeekNamedPipe(read_end, NULL, 0, NULL, &available, NULL) &&
            available > 0) {
            DWORD got = 0;
            DWORD want = (DWORD)(sizeof(raw) - 1 - used);

            if (available < want)
                want = available;
            if (!ReadFile(read_end, raw + used, want, &got, NULL) || got == 0)
                break;
            used += got;
            continue;
        }
        if (WaitForSingleObject(process.hProcess, 0) == WAIT_OBJECT_0)
            break;
        if (GetTickCount() - began >= timeout_ms || syntax_stop) {
            TerminateProcess(process.hProcess, 0);
            break;
        }
        Sleep(10);
    }
    raw[used] = 0;

    /* Still running means the loop stopped early (deadline or a full
     * buffer): kill it instead of waiting on a child that may be blocked
     * writing to the pipe we stopped reading. */
    if (WaitForSingleObject(process.hProcess, 0) != WAIT_OBJECT_0)
        TerminateProcess(process.hProcess, 0);
    WaitForSingleObject(process.hProcess, 1000);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(read_end);
    if (null_owned)
        CloseHandle(null_in);

    if (codepage == 0 || codepage == CP_UTF8)
        return syntax_copy_utf8(raw, used, out, cap);
    {
        wchar_t wide[RICE_SYNTAX_CAPTURE];
        char *utf8;
        int wlen = MultiByteToWideChar(codepage, 0, raw, (int)used, wide,
                                      (int)RICE_ARRAY_LEN(wide));
        int len;
        size_t result;

        if (wlen <= 0)
            return syntax_copy_utf8(raw, used, out, cap);
        utf8 = malloc((size_t)wlen * 3 + 1);
        if (!utf8)
            return syntax_copy_utf8(raw, used, out, cap);
        len = WideCharToMultiByte(CP_UTF8, 0, wide, wlen, utf8, wlen * 3,
                                 NULL, NULL);
        result = len > 0 ? syntax_copy_utf8(utf8, (size_t)len, out, cap) : 0;
        if (result == 0)
            out[0] = 0;
        free(utf8);
        return result;
    }
}

/* Probe deadline from config. */
static DWORD syntax_timeout(void)
{
    return (DWORD)router_cfg()->probe_timeout_ms;
}

/* One probe: capture, decode, keep any flags and extract the usage line.
 * True when a usage line was found. */
static bool syntax_probe_line(const wchar_t *command_line, const char *name,
                              UINT codepage, DWORD timeout_ms, char *out,
                              size_t cap, char *flags, size_t flags_cap,
                              char *docs, size_t docs_cap)
{
    char raw[RICE_SYNTAX_CAPTURE];
    size_t len = syntax_capture(command_line, codepage, raw, sizeof(raw),
                                timeout_ms);

    if (len == 0)
        return false;
    if (docs_cap)
        syntax_clean(raw, strlen(raw), docs, docs_cap);
    syntax_collect_flags(raw, flags, flags_cap);
    return syntax_extract(raw, name, out, cap);
}

static bool is_ps_word(const char *name)
{
    size_t len = strlen(name);
    size_t i;

    if (is_verb_noun(name, len))
        return true;
    for (i = 0; i < RICE_ARRAY_LEN(ps_alias_words); i++)
        if (token_matches(name, len, ps_alias_words[i]))
            return true;
    return false;
}

/* Fills `out` with the usage line for one command, cheapest source first:
 * builtin help for cmd words, Get-Command for PowerShell words, the usual
 * -h/--help//? ladder for everything else. Options seen in the help land in
 * `flags`, the cleaned help text in `docs`. */
static void syntax_probe(const char *name, char *out, size_t cap, char *flags,
                         size_t flags_cap, char *docs, size_t docs_cap)
{
    wchar_t wide[RICE_SYNTAX_NAME];
    wchar_t command[2048];
    char base[RICE_SYNTAX_NAME];
    const wchar_t *shell = pwsh_shell();
    size_t i;
    size_t base_start = 0;

    out[0] = 0;
    flags[0] = 0;
    if (docs_cap)
        docs[0] = 0;
    wide_from_utf8_buf(name, wide, RICE_ARRAY_LEN(wide));
    if (!wide[0])
        return;
    for (i = 0; wide[i]; i++)
        if (wide[i] == L'\\' || wide[i] == L'/')
            base_start = i + 1;
    if (!utf8_from_wide_range(wide + base_start, wcslen(wide + base_start),
                              base, sizeof(base)))
        return;
    i = strlen(base);
    if (i > 4 && _stricmp(base + i - 4, ".exe") == 0)
        base[i - 4] = 0;
    if (!base[0])
        return;

    if (_stricmp(base, "cmd") == 0) {
        _snwprintf(command, RICE_ARRAY_LEN(command), L"\"%ls\" /?",
                   cmd_shell());
        command[RICE_ARRAY_LEN(command) - 1] = 0;
        syntax_probe_line(command, base, GetOEMCP(), syntax_timeout(), out,
                          cap, flags, flags_cap, docs, docs_cap);
        return;
    }
    if (shell && (_stricmp(base, "pwsh") == 0 ||
                  _stricmp(base, "powershell") == 0)) {
        _snwprintf(command, RICE_ARRAY_LEN(command), L"\"%ls\" -?", shell);
        command[RICE_ARRAY_LEN(command) - 1] = 0;
        syntax_probe_line(command, base, CP_UTF8, RICE_SYNTAX_PWSH_TIMEOUT,
                          out, cap, flags, flags_cap, docs, docs_cap);
        return;
    }

    /* cmd builtins and the tools cmd knows: their own /? is the help. */
    for (i = 0; i < RICE_ARRAY_LEN(cmd_words); i++) {
        if (_stricmp(base, cmd_words[i]) != 0)
            continue;
        _snwprintf(command, RICE_ARRAY_LEN(command), L"\"%ls\" /d /c %ls /?",
                   cmd_shell(), wide);
        command[RICE_ARRAY_LEN(command) - 1] = 0;
        if (syntax_probe_line(command, base, GetOEMCP(), syntax_timeout(),
                              out, cap, flags, flags_cap, docs, docs_cap))
            return;
        _snwprintf(command, RICE_ARRAY_LEN(command),
                   L"\"%ls\" /d /c help %ls", cmd_shell(), wide);
        command[RICE_ARRAY_LEN(command) - 1] = 0;
        syntax_probe_line(command, base, GetOEMCP(), syntax_timeout(), out,
                          cap, flags, flags_cap, docs, docs_cap);
        return;
    }

    if (shell && is_ps_word(name)) {
        static const wchar_t *const forms[] = {
            L"Get-Command '%ls' -Syntax",
            L"Get-Help '%ls'",
        };
        size_t f;

        for (f = 0; f < RICE_ARRAY_LEN(forms); f++) {
            int used;

            used = swprintf(command, RICE_ARRAY_LEN(command),
                            L"\"%ls\" -NoLogo -NoProfile -NonInteractive -Command ",
                            shell);
            if (used <= 0)
                continue;
            {
                wchar_t script[RICE_SYNTAX_NAME + 64];

                _snwprintf(script, RICE_ARRAY_LEN(script), forms[f], wide);
                script[RICE_ARRAY_LEN(script) - 1] = 0;
                append_quoted(command + used, script);
            }
            if (syntax_probe_line(command, base, CP_UTF8,
                                  RICE_SYNTAX_PWSH_TIMEOUT, out, cap, flags,
                                  flags_cap, docs, docs_cap))
                return;
        }
        return;
    }

    {
        static const wchar_t *const ladder[] = { L"-h", L"--help", L"/?" };
        size_t k;

        for (k = 0; k < RICE_ARRAY_LEN(ladder); k++) {
            _snwprintf(command, RICE_ARRAY_LEN(command), L"\"%ls\" %ls", wide,
                       ladder[k]);
            command[RICE_ARRAY_LEN(command) - 1] = 0;
            if (syntax_probe_line(command, base, GetOEMCP(),
                                  syntax_timeout(), out, cap, flags,
                                  flags_cap, docs, docs_cap))
                return;
        }
    }
}

static DWORD WINAPI syntax_thread_main(LPVOID param)
{
    (void)param;
    for (;;) {
        WaitForSingleObject(syntax_event, INFINITE);
        for (;;) {
            char name[RICE_SYNTAX_NAME];
            char syntax[RICE_SYNTAX_LINE];
            char flags[RICE_SYNTAX_LINE];
            char docs[RICE_SYNTAX_DOCS];
            syntax_entry *entry;

            if (syntax_stop)
                return 0;
            EnterCriticalSection(&syntax_lock);
            if (syntax_queue_count == 0) {
                LeaveCriticalSection(&syntax_lock);
                break;
            }
            strcpy(name, syntax_queue[syntax_queue_head]);
            syntax_queue_head = (syntax_queue_head + 1) % RICE_SYNTAX_QUEUE;
            syntax_queue_count--;
            LeaveCriticalSection(&syntax_lock);

            syntax_probe(name, syntax, sizeof(syntax), flags, sizeof(flags),
                         docs, sizeof(docs));

            EnterCriticalSection(&syntax_lock);
            entry = syntax_slot(name);
            if (entry) {
                memcpy(entry->syntax, syntax, sizeof(entry->syntax));
                entry->syntax[sizeof(entry->syntax) - 1] = 0;
                memcpy(entry->flags, flags, sizeof(entry->flags));
                entry->flags[sizeof(entry->flags) - 1] = 0;
                memcpy(entry->docs, docs, sizeof(entry->docs));
                entry->docs[sizeof(entry->docs) - 1] = 0;
                entry->state = 2;
            }
            LeaveCriticalSection(&syntax_lock);
            syntax_save_entry(name, syntax, flags, docs);
        }
    }
}

static bool syntax_start(void)
{
    if (syntax_thread)
        return true;
    syntax_lock_init();
    if (!syntax_event)
        syntax_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!syntax_event)
        return false;
    InterlockedExchange(&syntax_stop, 0);
    syntax_thread = CreateThread(NULL, 256 * 1024, syntax_thread_main, NULL,
                                 0, NULL);
    return syntax_thread != NULL;
}

/* Called when the prompt loop ends: a running probe is killed at its next
 * poll, so this never waits for a full timeout. */
static void syntax_shutdown(void)
{
    if (!syntax_thread)
        return;
    InterlockedExchange(&syntax_stop, 1);
    SetEvent(syntax_event);
    WaitForSingleObject(syntax_thread, 5000);
    CloseHandle(syntax_thread);
    syntax_thread = NULL;
}

/* Queues a command for probing unless it was already probed or is queued. */
static void syntax_enqueue(const char *name)
{
    syntax_entry *entry;
    bool push = false;

    if (!name[0] || strlen(name) >= RICE_SYNTAX_NAME)
        return;
    syntax_lock_init();
    EnterCriticalSection(&syntax_lock);
    entry = syntax_slot(name);
    if (!entry) {
        if (syntax_count >= RICE_SYNTAX_MAX) {
            LeaveCriticalSection(&syntax_lock);
            return;
        }
        entry = &syntax_cache[syntax_count++];
        strcpy(entry->name, name);
        entry->syntax[0] = 0;
        entry->flags[0] = 0;
        entry->docs[0] = 0;
        entry->state = 0;
    }
    if (entry->state == 0 && syntax_queue_count < RICE_SYNTAX_QUEUE) {
        strcpy(syntax_queue[syntax_queue_tail], name);
        syntax_queue_tail = (syntax_queue_tail + 1) % RICE_SYNTAX_QUEUE;
        syntax_queue_count++;
        entry->state = 1;
        push = true;
    }
    LeaveCriticalSection(&syntax_lock);

    if (!push)
        return;
    if (syntax_start())
        SetEvent(syntax_event);
    else {
        /* No worker: leave the slot free so a later line retries. */
        EnterCriticalSection(&syntax_lock);
        entry->state = 0;
        LeaveCriticalSection(&syntax_lock);
    }
}

/* Seeded at startup: the shells are always there and most lines start with
 * them or their builtins. Only queues; the worker does the probing. */
static void syntax_seed(void)
{
    const wchar_t *shell = pwsh_shell();

    syntax_enqueue("cmd");
    if (shell) {
        const wchar_t *base = wcsrchr(shell, L'\\');
        char name[RICE_SYNTAX_NAME];
        size_t len;

        base = base ? base + 1 : shell;
        len = wcslen(base);
        if (len > 4)
            len -= 4; /* .exe */
        if (utf8_from_wide_range(base, len, name, sizeof(name)))
            syntax_enqueue(name);
    }
}

/* Queues the command word of an executed line. Shell prefixes only choose
 * the interpreter, so the word after them is the one probed; rice's own
 * builtins and names with shell metacharacters are skipped. */
static void syntax_note(const char *line, size_t len)
{
    char name[RICE_SYNTAX_NAME];
    size_t i;

    if (command_word(line, len, name, sizeof(name)) == 0)
        return;
    if (_stricmp(name, "exit") == 0 || _stricmp(name, "quit") == 0)
        return;
    if (config_word(router_cfg()->syntax_skip, name, strlen(name)))
        return;
    for (i = 0; name[i]; i++) {
        unsigned char c = (unsigned char)name[i];

        if (!(isalnum(c) || c == '.' || c == '_' || c == '-' || c == ':' ||
              c == '\\' || c == '/'))
            return;
    }
    syntax_enqueue(name);
}

/* The usage hint under the prompt: the first word of the line, when it has
 * been probed before. Pure cache lookup, nothing here starts a process. */
static void editor_update_syntax(line_editor *ed)
{
    char name[RICE_SYNTAX_NAME];
    size_t start = 0;
    size_t end;
    size_t len;

    ed->syntax_len = 0;
    if (!router_cfg()->syntax || ed->cols < 4)
        return;
    while (start < ed->len && (ed->buf[start] == ' ' || ed->buf[start] == '\t'))
        start++;
    end = start;
    while (end < ed->len && ed->buf[end] != ' ' && ed->buf[end] != '\t')
        end++;
    if (end == start || end - start >= sizeof(name))
        return;
    memcpy(name, ed->buf + start, end - start);
    name[end - start] = 0;
    len = syntax_lookup(name, ed->syntax, sizeof(ed->syntax));
    while (len > 0 && utf8_columns(ed->syntax, len) > ed->cols - 1)
        len = utf8_prev(ed->syntax, len);
    ed->syntax[len] = 0;
    ed->syntax_len = len;
}

/* ~ is the home directory (as in cd) and / is \ on Windows, so the same
 * input works whichever separator habit the user has. */
static bool expand_input(const wchar_t *input, wchar_t *out, size_t cap)
{
    wchar_t text[1024];
    size_t i;

    if (wcslen(input) >= RICE_ARRAY_LEN(text))
        return false;
    wcscpy(text, input);
    if (text[0] == L'~') {
        wchar_t home[1024];
        wchar_t rest[1024];

        if (!GetEnvironmentVariableW(L"USERPROFILE", home,
                                     RICE_ARRAY_LEN(home)))
            return false;
        wcscpy(rest, text + 1);
        if (wcslen(home) + wcslen(rest) >= RICE_ARRAY_LEN(text))
            return false;
        wcscpy(text, home);
        wcscat(text, rest);
    }
    for (i = 0; text[i]; i++)
        if (text[i] == L'/')
            text[i] = L'\\';
    if (wcslen(text) >= cap)
        return false;
    wcscpy(out, text);
    return true;
}

static bool is_directory(const wchar_t *path)
{
    DWORD attributes = GetFileAttributesW(path);

    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

/* Hidden or system entries, unless the config asks for them. */
static bool entry_hidden(DWORD attributes)
{
    return !router_cfg()->show_hidden &&
           (attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0;
}

/* Directories and files under the base directory come from the completion
 * index below; declared here because the menu is filled before they are
 * defined. */
static size_t path_command_matches(path_match **matches, size_t count,
                                  size_t *cap, const wchar_t *leaf,
                                  size_t leaf_len);
static void rank_matches(path_match *matches, size_t count,
                         const wchar_t *pattern, size_t len);

/* Group of a list entry: commands first, then directories, then files. */
static int menu_kind(const dir_menu *menu, int index)
{
    if (menu->is_cmd[index])
        return 0;
    return menu->is_dir[index] ? 1 : 2;
}

/* Commands by rank, everything else by name. Insertion sort: the list is
 * short and the parallel arrays move together. */
static void menu_sort(dir_menu *menu)
{
    int i;

    for (i = 1; i < menu->count; i++) {
        wchar_t name[RICE_MENU_NAME];
        bool is_dir = menu->is_dir[i];
        bool is_cmd = menu->is_cmd[i];
        unsigned rank = menu->rank[i];
        int kind = menu_kind(menu, i);
        int j = i - 1;

        wcscpy(name, menu->names[i]);
        while (j >= 0) {
            int other = menu_kind(menu, j);
            bool before;

            if (kind != other)
                before = kind < other;
            else if (kind == 0 && rank != menu->rank[j])
                before = rank > menu->rank[j];
            else
                before = _wcsicmp(menu->names[j], name) > 0;
            if (!before)
                break;
            wcscpy(menu->names[j + 1], menu->names[j]);
            menu->is_dir[j + 1] = menu->is_dir[j];
            menu->is_cmd[j + 1] = menu->is_cmd[j];
            menu->rank[j + 1] = menu->rank[j];
            j--;
        }
        wcscpy(menu->names[j + 1], name);
        menu->is_dir[j + 1] = is_dir;
        menu->is_cmd[j + 1] = is_cmd;
        menu->rank[j + 1] = rank;
    }
}

/* One level of entries under the input's base directory, filtered by its
 * name prefix and never recursive. */
static void menu_add_paths(dir_menu *menu, const wchar_t *text)
{
    wchar_t pattern[1024];
    size_t len = wcslen(text);
    size_t split = 0;
    size_t i;
    WIN32_FIND_DATAW data;
    HANDLE find;

    for (i = 0; i < len; i++)
        if (text[i] == L'\\')
            split = i + 1;
    if (split == 0) {
        wcscpy(menu->base, L".");
    } else {
        memcpy(menu->base, text, split * sizeof(wchar_t));
        menu->base[split] = 0;
    }
    if (wcslen(text + split) >= RICE_MENU_NAME)
        return;
    if (!is_directory(menu->base))
        return;

    rice_path_join(pattern, RICE_ARRAY_LEN(pattern), menu->base, L"*");

    find = FindFirstFileW(pattern, &data);
    if (find == INVALID_HANDLE_VALUE)
        return;
    do {
        if (wcscmp(data.cFileName, L".") == 0 ||
            wcscmp(data.cFileName, L"..") == 0)
            continue;
        if (entry_hidden(data.dwFileAttributes))
            continue;
        if (_wcsnicmp(data.cFileName, text + split, wcslen(text + split)) != 0)
            continue;
        if (wcslen(data.cFileName) >= RICE_MENU_NAME)
            continue;
        if (menu->count >= RICE_MENU_MAX)
            break;
        wcscpy(menu->names[menu->count], data.cFileName);
        menu->is_dir[menu->count] =
            (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        menu->is_cmd[menu->count] = false;
        menu->rank[menu->count] = 0;
        menu->count++;
    } while (FindNextFileW(find, &data));
    FindClose(find);
}

/* PATH commands matching the token, ranked by usage. Only for a plain first
 * word: with a separator the token is a path. */
static void menu_add_commands(dir_menu *menu, const wchar_t *token)
{
    path_match *matches = NULL;
    size_t count = 0;
    size_t cap = 0;
    size_t i;

    if (wcschr(token, L'\\') || wcschr(token, L'/'))
        return;
    count = path_command_matches(&matches, count, &cap, token, wcslen(token));
    rank_matches(matches, count, token, wcslen(token));
    for (i = 0; i < count && menu->count < RICE_MENU_MAX; i++) {
        if (wcslen(matches[i].name) >= RICE_MENU_NAME)
            continue;
        wcscpy(menu->names[menu->count], matches[i].name);
        menu->is_dir[menu->count] = false;
        menu->is_cmd[menu->count] = true;
        menu->rank[menu->count] = (unsigned)(count - i);
        menu->count++;
    }
    for (i = 0; i < count; i++)
        free(matches[i].name);
    free(matches);
}

/* Pure matching, no input or rendering: the first token lists matching
 * commands and the entries under its base directory. Empty input lists
 * nothing. */
static void dir_menu_update(dir_menu *menu, const wchar_t *input)
{
    wchar_t text[1024];

    menu->count = 0;
    menu->selected = 0;
    menu->top = 0;
    menu->open = false;
    menu->moved = false;
    menu->base[0] = 0;
    if (input[0] == 0)
        return;
    if (expand_input(input, text, RICE_ARRAY_LEN(text)))
        menu_add_paths(menu, text);
    menu_add_commands(menu, input);
    menu_sort(menu);
    menu->open = menu->count > 0;
}

/* Recomputes the list only when the line or cursor moved: menu navigation
 * (Up/Down) redraws without changing either, so the selection survives. */
static void editor_menu_sync(line_editor *ed)
{
    if (ed->menu.len_seen == ed->len &&
        ed->menu.cursor_seen == ed->cursor)
        return;
    ed->menu.len_seen = ed->len;
    ed->menu.cursor_seen = ed->cursor;
    if (ed->cursor != ed->len || memchr(ed->buf, ' ', ed->cursor) ||
        memchr(ed->buf, '\t', ed->cursor)) {
        ed->menu.count = 0;
        ed->menu.open = false;
        return;
    }
    {
        char token[1024];
        wchar_t input[1024];
        size_t len = ed->cursor;

        if (len >= sizeof(token))
            len = sizeof(token) - 1;
        memcpy(token, ed->buf, len);
        token[len] = 0;
        wide_from_utf8_buf(token, input, RICE_ARRAY_LEN(input));
        dir_menu_update(&ed->menu, input);
    }
}

/* Draws the visible entries under the line and returns how many rows that
 * took, so editor_redraw can put the cursor back on the input line.
 * `below` is how many rows are really left under the line on screen; the
 * list never draws past the last one (that would scroll the window and
 * push the earlier output away). One row is still shown when the prompt
 * sits on the last row, letting the window scroll once rather than hiding
 * the list entirely. */
/* One list row, padded to clear the rest of the line: the in-place repaint
 * overwrites rows without clearing the screen first. Gray is SGR 90, not
 * dim: conhost renders SGR 2 as normal text. The selection is only
 * highlighted once Up/Down picked it - nothing is highlighted just because
 * the list opened. */
static int editor_menu_row(line_editor *ed, int index)
{
    char utf8[RICE_MENU_NAME * 4];
    int width;

    utf8_from_wide_buf(ed->menu.names[index], utf8, sizeof(utf8));
    /* 2 spaces, name, separator for directories, 1 space */
    width = 3 + utf8_columns(utf8, strlen(utf8)) +
            (ed->menu.is_dir[index] ? 1 : 0);
    if (index == ed->menu.selected && ed->menu.moved)
        sink_printf(ed->out, "\x1b[7m  %s%s \x1b[0m\x1b[K", utf8,
                    ed->menu.is_dir[index] ? L"\\" : L"");
    else {
        sink_color(ed->out, router_cfg()->color_menu);
        sink_printf(ed->out, "  %s%s \x1b[0m\x1b[K",
                    utf8, ed->menu.is_dir[index] ? L"\\" : L"");
    }
    return width;
}

/* Draws the visible entries under the line and returns how many rows that
 * took, so editor_redraw can put the cursor back on the input line.
 * `below` is how many rows are really left under the line on screen; the
 * list never draws past the last one (that would scroll the window and
 * push the earlier output away). One row is still shown when the prompt
 * sits on the last row, letting the window scroll once rather than hiding
 * the list entirely. */
static int editor_draw_menu(line_editor *ed, int below)
{
    int visible = below;
    int i;
    int drawn = 0;

    if (!ed->menu.open) {
        ed->menu.shown = 0;
        return 0;
    }
    if (visible > ed->menu.count)
        visible = ed->menu.count;
    if (visible > router_cfg()->menu_rows)
        visible = router_cfg()->menu_rows;
    if (visible < 1)
        visible = 1;
    if (ed->menu.selected < ed->menu.top)
        ed->menu.top = ed->menu.selected;
    if (ed->menu.selected >= ed->menu.top + visible)
        ed->menu.top = ed->menu.selected - visible + 1;
    for (i = ed->menu.top; i < ed->menu.count && drawn < visible;
         i++, drawn++) {
        sink_write(ed->out, "\r\n");
        ed->menu.last_col = editor_menu_row(ed, i);
    }
    ed->menu.shown = drawn;
    return drawn;
}

/* One history match row: two spaces, the entry (control bytes as spaces,
 * cut to the terminal width) and a trailing space. The selected row is
 * reverse video: it is the line Enter will run. Returns the row width. */
static int editor_search_row(line_editor *ed, int index)
{
    const char *entry = router_history[ed->search_hits[index]];
    size_t len = strlen(entry);
    char text[RICE_ROUTER_HISTORY_LINE];
    size_t used = 0;
    size_t i = 0;
    int columns = 0;
    int limit = ed->cols - 3;

    if (limit < 1)
        limit = 1;
    while (i < len && columns < limit) {
        size_t step = utf8_step(entry, len, i);
        unsigned char c = (unsigned char)entry[i];

        if (c < 0x20 || c == 0x7f) {
            text[used++] = ' ';
            i++;
        } else {
            memcpy(text + used, entry + i, step - i);
            used += step - i;
            i = step;
        }
        columns++;
    }
    if (index == ed->search_sel)
        sink_printf(ed->out, "\x1b[7m  %.*s \x1b[0m\x1b[K", (int)used, text);
    else {
        sink_color(ed->out, router_cfg()->color_menu);
        sink_printf(ed->out, "  %.*s \x1b[0m\x1b[K", (int)used, text);
    }
    return columns + 3;
}

/* Draws the matching history entries under the search prompt, newest
 * first, scrolled so the selection is visible. Returns the rows drawn. */
static int editor_draw_search(line_editor *ed, int below)
{
    int visible = below;
    int top;
    int i;
    int drawn = 0;

    ed->search_last_col = 0;
    if (ed->search_hit_count == 0)
        return 0;
    if (visible > ed->search_hit_count)
        visible = ed->search_hit_count;
    if (visible > router_cfg()->menu_rows)
        visible = router_cfg()->menu_rows;
    if (visible < 1)
        return 0;
    top = ed->search_sel >= visible ? ed->search_sel - visible + 1 : 0;
    for (i = top; i < ed->search_hit_count && drawn < visible; i++, drawn++) {
        sink_write(ed->out, "\r\n");
        ed->search_last_col = editor_search_row(ed, i);
    }
    return drawn;
}

static void wrap_pos(int width, int cols, int *row, int *col)
{
    if (width <= 0) {
        *row = 0;
        *col = 0;
    } else if (width % cols == 0) {
        *row = width / cols - 1;
        *col = cols - 1;
    } else {
        *row = width / cols;
        *col = width % cols;
    }
}

static void editor_beep(line_editor *ed)
{
    sink_write(ed->out, "\a");
}

/* Batches one redraw into a single console write. Many small writes made
 * the cursor flicker: the console redraws it between them. */
typedef struct {
    sink *out;
    rice_router_io io;
    sink sink;
    char data[16384];
    size_t len;
} editor_frame;

static void frame_write(void *user, const char *data, size_t len)
{
    editor_frame *frame = user;

    if (len > sizeof(frame->data)) {
        if (frame->len)
            sink_raw(frame->out, frame->data, frame->len);
        frame->len = 0;
        sink_raw(frame->out, data, len);
        return;
    }
    if (frame->len + len > sizeof(frame->data)) {
        sink_raw(frame->out, frame->data, frame->len);
        frame->len = 0;
    }
    memcpy(frame->data + frame->len, data, len);
    frame->len += len;
}

static void editor_frame_open(editor_frame *frame, line_editor *ed)
{
    frame->out = ed->out;
    frame->len = 0;
    memset(&frame->io, 0, sizeof(frame->io));
    frame->io.user = frame;
    frame->io.write = frame_write;
    memset(&frame->sink, 0, sizeof(frame->sink));
    frame->sink.io = &frame->io;
    ed->out = &frame->sink;
}

static void editor_frame_close(editor_frame *frame, line_editor *ed)
{
    ed->out = frame->out;
    if (frame->len)
        sink_raw(frame->out, frame->data, frame->len);
    frame->len = 0;
}

static void editor_redraw(line_editor *ed, const char *prompt, bool fresh)
{
    editor_frame frame;
    int old_row, old_col;
    int end_row, end_col;
    int cur_row, cur_col;
    int prompt_row = 0;
    int below;
    char search_prompt[192];
    const char *shown = prompt;
    const char *text = ed->buf;
    size_t len = ed->len;
    size_t cursor = ed->cursor;
    int prompt_cols = ed->prompt_cols;
    int search_cursor = -1; /* caret column inside the search query */
    int total;
    int cur;

    if (ed->search_active) {
        bool failed = ed->search_hit_count == 0 && ed->search_len > 0;

        snprintf(search_prompt, sizeof(search_prompt),
                 "(%sreverse-i-search)`%s': ", failed ? "failed " : "",
                 ed->search);
        shown = search_prompt;
        prompt_cols = utf8_columns(shown, strlen(shown));
        text = "";
        len = 0;
        cursor = 0;
        /* The caret belongs right after the query, inside the backticks:
         * the closing `': ` after it is prompt furniture, not input. */
        search_cursor = prompt_cols - 3;
        ed->suggestion_len = 0;
    } else {
        editor_update_suggestion(ed);
        editor_update_syntax(ed);
        editor_menu_sync(ed);
    }
    total = prompt_cols + utf8_columns(text, len);
    cur = prompt_cols + utf8_columns(text, cursor);
    if (search_cursor >= 0)
        cur = search_cursor;
    wrap_pos(ed->drawn_abs, ed->cols, &old_row, &old_col);
    {
        /* Where the prompt starts on screen, so the list knows how many
         * rows are really left under it. */
        int abs_col, abs_row;

        if (ed->console && rice_console_position(ed->console, &abs_col,
                                                &abs_row))
            prompt_row = fresh ? abs_row : abs_row - old_row;
        if (prompt_row < 0)
            prompt_row = 0;
    }
    editor_frame_open(&frame, ed);
    if (!fresh) {
        if (old_row > 0)
            sink_printf(ed->out, "\x1b[%dA", old_row);
        sink_write(ed->out, "\r");
    }
    sink_color(ed->out, router_cfg()->color_prompt);
    sink_printf(ed->out, "%s\x1b[0m", shown);
    sink_raw(ed->out, text, len);
    /* Ghost text after the line. It is only shown when it fits on this row,
     * so the cursor math below (which ignores it) stays correct. */
    if (!ed->search_active && ed->suggestion_len) {
        /* Gray (SGR 90) by default, not dim: conhost renders SGR 2 as
         * normal text. */
        sink_color(ed->out, router_cfg()->color_suggestion);
        sink_raw(ed->out, ed->suggestion, ed->suggestion_len);
        sink_write(ed->out, "\x1b[0m");
    }
    /* Leftovers from a longer line (backspace, completion) sit on this row,
     * before the menu rows, so the erase at the end of the frame cannot
     * reach them: clear the row tail first. */
    sink_write(ed->out, "\x1b[K");
    wrap_pos(total, ed->cols, &end_row, &end_col);
    wrap_pos(cur, ed->cols, &cur_row, &cur_col);
    below = ed->rows - prompt_row - end_row - 1;
    {
        int extra = ed->search_active ? editor_draw_search(ed, below)
                                      : editor_draw_menu(ed, below);
        int footer = 0;
        int last_row;
        int last_col;

        /* The usage hint sits under the line, never under the list: the
         * list rows are repainted in place and must stay the last thing
         * drawn. The "Syntax:" header takes a row of its own when one is
         * free; with a single row left the usage line is shown alone. */
        if (!ed->menu.open && !ed->search_active && ed->syntax_len &&
            below - extra >= 1) {
            sink_write(ed->out, "\r\n");
            sink_color(ed->out, router_cfg()->color_hint);
            if (below - extra >= 2) {
                /* Erase the row tail: the previous frame may have drawn a
                 * longer menu or syntax row here. */
                sink_write(ed->out, "Syntax:\x1b[K\r\n");
                footer = 2;
            } else {
                footer = 1;
            }
            sink_raw(ed->out, ed->syntax, ed->syntax_len);
            sink_write(ed->out, "\x1b[0m");
        }
        /* Column where the painted frame really ends: the hint's row, the
         * list's last row, or the line plus the ghost text after it. */
        last_row = end_row + extra + footer;
        last_col = footer
                       ? utf8_columns(ed->syntax, ed->syntax_len)
                       : extra
                             ? (ed->search_active ? ed->search_last_col
                                                  : ed->menu.last_col)
                             : end_col + (ed->suggestion_len
                                              ? utf8_columns(ed->suggestion,
                                                             ed->suggestion_len)
                                              : 0);

        sink_write(ed->out, "\x1b[J");
        /* Relative moves only: going through column 0 (CR) made the cursor
         * visibly jump left and back on every key. */
        if (last_row > cur_row)
            sink_printf(ed->out, "\x1b[%dA", last_row - cur_row);
        if (last_col > cur_col)
            sink_printf(ed->out, "\x1b[%dD", last_col - cur_col);
        else if (last_col < cur_col)
            sink_printf(ed->out, "\x1b[%dC", cur_col - last_col);
    }
    editor_frame_close(&frame, ed);
    ed->drawn_abs = cur;
}

/* Repaints only the list rows after the selection moved: the input line is
 * left alone and nothing is cleared, so walking a long list does not blink.
 * Cursor movement uses CSI B/A, which never scrolls the window. */
static void editor_menu_repaint(line_editor *ed)
{
    editor_frame frame;
    int end_row, end_col;
    int cur_row, cur_col;
    int total = ed->prompt_cols + utf8_columns(ed->buf, ed->len);
    int cur = ed->prompt_cols + utf8_columns(ed->buf, ed->cursor);
    int i;
    int drawn = 0;

    if (!ed->menu.open || ed->menu.shown == 0)
        return;
    /* Scroll the window with the selection, as the full redraw does. */
    if (ed->menu.selected < ed->menu.top)
        ed->menu.top = ed->menu.selected;
    if (ed->menu.selected >= ed->menu.top + ed->menu.shown)
        ed->menu.top = ed->menu.selected - ed->menu.shown + 1;
    wrap_pos(total, ed->cols, &end_row, &end_col);
    wrap_pos(cur, ed->cols, &cur_row, &cur_col);
    editor_frame_open(&frame, ed);
    if (end_row + 1 > cur_row)
        sink_printf(ed->out, "\x1b[%dB", end_row + 1 - cur_row);
    for (i = ed->menu.top; i < ed->menu.count && drawn < ed->menu.shown;
         i++, drawn++) {
        if (drawn)
            sink_write(ed->out, "\x1b[1B");
        sink_write(ed->out, "\r");
        ed->menu.last_col = editor_menu_row(ed, i);
    }
    if (end_row + drawn > cur_row)
        sink_printf(ed->out, "\x1b[%dA", end_row + drawn - cur_row);
    if (ed->menu.last_col > cur_col)
        sink_printf(ed->out, "\x1b[%dD", ed->menu.last_col - cur_col);
    else if (ed->menu.last_col < cur_col)
        sink_printf(ed->out, "\x1b[%dC", cur_col - ed->menu.last_col);
    editor_frame_close(&frame, ed);
}

/* Shows the cancel the way the shells do: ^C right after the text, then a
 * fresh line; whatever was drawn below (ghost, list) is erased. The prompt
 * and the typed text stay on screen. */
static void editor_cancel_display(line_editor *ed)
{
    sink_write(ed->out, "\x1b[J^C\r\n");
    ed->drawn_abs = 0;
}

static void editor_search_cancel(line_editor *ed, const char *prompt);

/* Esc, in layers like cmd's line editor: first closes the directory list,
 * then hides the ghost text until the next edit or cursor move, and with
 * nothing left to dismiss clears the line. */
static void editor_dismiss(line_editor *ed, const char *prompt)
{
    ed->esc_state = 0;
    if (ed->search_active) {
        editor_search_cancel(ed, prompt);
        return;
    }
    if (ed->menu.open) {
        ed->menu.open = false;
        editor_redraw(ed, prompt, false);
        return;
    }
    if (ed->suggestion_len) {
        ed->suggestion_dismissed = true;
        ed->suggestion_len = 0;
        editor_redraw(ed, prompt, false);
        return;
    }
    ed->suggestion_dismissed = true;
    if (ed->len) {
        ed->len = 0;
        ed->cursor = 0;
        ed->buf[0] = 0;
        editor_redraw(ed, prompt, false);
    }
}

static bool editor_replace(line_editor *ed, size_t from, size_t to,
                           const char *text, size_t len)
{
    size_t tail = ed->len - to;

    if (from + len + tail > ed->cap - 1)
        return false;
    memmove(ed->buf + from + len, ed->buf + to, tail + 1);
    memcpy(ed->buf + from, text, len);
    ed->len = from + len + tail;
    ed->cursor = from + len;
    return true;
}

static void editor_delete(line_editor *ed, size_t from, size_t to)
{
    if (from >= to)
        return;
    memmove(ed->buf + from, ed->buf + to, ed->len - to + 1);
    ed->len -= to - from;
    ed->cursor = from;
    /* A dismissed ghost comes back on the next edit. */
    ed->suggestion_dismissed = false;
}

static void editor_insert(line_editor *ed, const char *text, size_t len)
{
    if (ed->len + len > ed->cap - 1) {
        editor_beep(ed);
        return;
    }
    memmove(ed->buf + ed->cursor + len, ed->buf + ed->cursor,
            ed->len - ed->cursor + 1);
    memcpy(ed->buf + ed->cursor, text, len);
    ed->len += len;
    ed->cursor += len;
    /* A dismissed ghost comes back on the next edit. */
    ed->suggestion_dismissed = false;
}

/* ---------------------------------------------------------------- */
/* history search (Ctrl+R)                                           */
/* ---------------------------------------------------------------- */

/* The query is drawn on the prompt line and the matches are listed under
 * it, newest first; buf stays untouched until a match is accepted, so
 * cancelling needs no saved copy. */

/* Refills the hit list for the query, newest first. A new query starts over
 * at the newest match. */
static void editor_search_filter(line_editor *ed, bool reset)
{
    size_t i;

    ed->search_hit_count = 0;
    for (i = router_history_count;
         i > 0 && ed->search_hit_count < (int)RICE_MENU_MAX; i--) {
        if (history_contains(router_history[i - 1], ed->search, ed->search_len))
            ed->search_hits[ed->search_hit_count++] = i - 1;
    }
    if (reset)
        ed->search_sel = 0;
    if (ed->search_sel >= ed->search_hit_count)
        ed->search_sel = ed->search_hit_count - 1;
    if (ed->search_sel < 0)
        ed->search_sel = 0;
}

/* Moves the selection through the list: +1 is older (down), -1 newer. */
static void editor_search_move(line_editor *ed, int delta, const char *prompt)
{
    int next = ed->search_sel + delta;

    if (ed->search_hit_count == 0 || next < 0 ||
        next >= ed->search_hit_count) {
        editor_beep(ed);
        return;
    }
    ed->search_sel = next;
    editor_redraw(ed, prompt, false);
}

static void editor_search_query(line_editor *ed, const char *prompt)
{
    editor_search_filter(ed, true);
    if (ed->search_hit_count == 0 && ed->search_len)
        editor_beep(ed);
    editor_redraw(ed, prompt, false);
}

static void editor_search_start(line_editor *ed, const char *prompt)
{
    if (ed->search_active) {
        editor_search_move(ed, 1, prompt);
        return;
    }
    ed->search_active = true;
    ed->search_len = 0;
    ed->search[0] = 0;
    ed->search_sel = 0;
    ed->menu.open = false;
    ed->suggestion_len = 0;
    editor_search_filter(ed, true);
    editor_redraw(ed, prompt, false);
}

static void editor_search_accept(line_editor *ed)
{
    if (ed->search_hit_count > 0) {
        size_t at = ed->search_hits[ed->search_sel];
        const char *match = router_history[at];
        size_t len = strlen(match);

        if (len > ed->cap - 1)
            len = ed->cap - 1;
        editor_replace(ed, 0, ed->len, match, len);
        ed->hist_index = at;
    }
    ed->search_active = false;
    ed->search_len = 0;
    ed->search_hit_count = 0;
    ed->search_sel = 0;
}

static void editor_search_cancel(line_editor *ed, const char *prompt)
{
    ed->search_active = false;
    ed->search_len = 0;
    ed->search_hit_count = 0;
    ed->search_sel = 0;
    editor_redraw(ed, prompt, false);
}

typedef enum {
    SEARCH_HANDLED = 0,
    SEARCH_SUBMIT, /* the match was accepted and Enter still runs it */
    SEARCH_PASS,   /* the search ended; handle the byte normally */
} search_action;

static search_action editor_search_key(line_editor *ed, const char *prompt,
                                       unsigned char byte)
{
    bool next_match = byte_action[byte] == ACTION_HISTORY_SEARCH ||
                      (!action_bound(ACTION_HISTORY_SEARCH) && byte == 0x12);
    bool query_back = byte_action[byte] == ACTION_BACKSPACE ||
                      (!action_bound(ACTION_BACKSPACE) &&
                       (byte == 0x7f || byte == 0x08));

    if (next_match) {
        editor_search_move(ed, 1, prompt);
        return SEARCH_HANDLED;
    }
    switch (byte) {
    case 0x07: /* Ctrl+G */
        editor_search_cancel(ed, prompt);
        return SEARCH_HANDLED;
    case '\r':
    case '\n':
        editor_search_accept(ed);
        editor_redraw(ed, prompt, false);
        return SEARCH_SUBMIT;
    case '\t':
    case 0x06: /* Ctrl+F */
    case 0x05: /* Ctrl+E */
        editor_search_accept(ed);
        editor_redraw(ed, prompt, false);
        return SEARCH_HANDLED;
    default:
        if (query_back) {
            if (ed->search_len > 0) {
                ed->search[--ed->search_len] = 0;
                editor_search_query(ed, prompt);
            }
            return SEARCH_HANDLED;
        }
        if (byte >= 0x20 && byte < 0x7f) {
            if (ed->search_len + 1 < sizeof(ed->search)) {
                ed->search[ed->search_len++] = (char)byte;
                ed->search[ed->search_len] = 0;
                editor_search_query(ed, prompt);
            }
            return SEARCH_HANDLED;
        }
        /* Other control keys and non-ASCII bytes leave the search and are
         * handled normally (Ctrl+C still clears the line). */
        editor_search_cancel(ed, prompt);
        return SEARCH_PASS;
    }
}

/* Clipboard text as UTF-8. False when the clipboard has no text. */
static bool clipboard_read(char *out, size_t cap)
{
    HANDLE data;
    const wchar_t *text;
    bool ok = false;

    if (!OpenClipboard(NULL))
        return false;
    data = GetClipboardData(CF_UNICODETEXT);
    if (data) {
        text = GlobalLock(data);
        if (text) {
            ok = WideCharToMultiByte(CP_UTF8, 0, text, -1, out, (int)cap, NULL,
                                     NULL) > 0;
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
    return ok;
}

/* Ctrl+V: insert the clipboard at the cursor. Everything after the first
 * line goes into the paste stash, so the following lines run in order like
 * a pasted block. */
static void editor_paste(line_editor *ed, const char *prompt)
{
    char text[4096];
    size_t len = 0;
    size_t i;
    size_t used;
    bool first = true;

    if (!clipboard_read(text, sizeof(text)))
        return;
    /* One line break shape, and no control bytes the editor cannot show. */
    for (i = 0; text[i] && len + 1 < sizeof(text); i++) {
        unsigned char c = (unsigned char)text[i];

        if (c == '\r') {
            if (text[i + 1] == '\n')
                i++;
            text[len++] = '\n';
        } else if (c == '\t' || c == '\n' || c >= 0x20) {
            text[len++] = (char)c;
        }
    }
    text[len] = 0;
    if (len == 0)
        return;

    used = 0;
    for (;;) {
        size_t end = used;

        while (end < len && text[end] != '\n')
            end++;
        if (end > used) {
            if (first) {
                editor_insert(ed, text + used, end - used);
                first = false;
            } else if (stash_len + (end - used) + 1 < sizeof(stash)) {
                memcpy(stash + stash_len, text + used, end - used);
                stash_len += end - used;
                stash[stash_len++] = '\n';
            }
        }
        if (end >= len)
            break;
        used = end + 1;
    }
    editor_redraw(ed, prompt, false);
}

static size_t editor_word_left(const line_editor *ed)
{
    size_t pos = ed->cursor;

    while (pos > 0) {
        size_t prev = utf8_prev(ed->buf, pos);
        char c = ed->buf[prev];

        if (c != ' ' && c != '\t')
            break;
        pos = prev;
    }
    while (pos > 0) {
        size_t prev = utf8_prev(ed->buf, pos);
        char c = ed->buf[prev];

        if (c == ' ' || c == '\t')
            break;
        pos = prev;
    }
    return pos;
}

static size_t editor_word_right(const line_editor *ed)
{
    size_t pos = ed->cursor;

    while (pos < ed->len) {
        char c = ed->buf[pos];

        if (c != ' ' && c != '\t')
            break;
        pos = utf8_step(ed->buf, ed->len, pos);
    }
    while (pos < ed->len) {
        char c = ed->buf[pos];

        if (c == ' ' || c == '\t')
            break;
        pos = utf8_step(ed->buf, ed->len, pos);
    }
    return pos;
}

#define RICE_COMPLETE_MAX 200
#define RICE_TRIE_MAX 4096
#define RICE_USAGE_MAX 256

/* Adds one candidate, growing the list. False when full or out of memory. */
static bool match_add(path_match **matches, size_t *count, size_t *cap,
                      const wchar_t *name, bool is_dir)
{
    size_t len = wcslen(name) + 1;
    wchar_t *copy;

    if (*count >= RICE_COMPLETE_MAX)
        return false;
    if (*count == *cap) {
        size_t new_cap = *cap ? *cap * 2 : 16;
        path_match *grown = realloc(*matches, new_cap * sizeof(*grown));

        if (!grown)
            return false;
        *matches = grown;
        *cap = new_cap;
    }
    copy = malloc(len * sizeof(*copy));
    if (!copy)
        return false;
    memcpy(copy, name, len * sizeof(*copy));
    (*matches)[*count].name = copy;
    (*matches)[*count].is_dir = is_dir;
    (*matches)[*count].fuzzy = 0;
    (*matches)[*count].score = 0;
    (*count)++;
    return true;
}

/* Match quality of `name` against `pattern`: a subsequence match where
 * consecutive runs and word starts score highest. 0 when the pattern does
 * not appear in the name in order. */
static int fuzzy_score(const wchar_t *name, const wchar_t *pattern, size_t len)
{
    int score = 0;
    size_t i = 0;
    size_t k;
    size_t last = (size_t)-1;

    if (len == 0)
        return 0x1000;
    for (k = 0; k < len; k++) {
        wchar_t want = towlower(pattern[k]);
        bool found = false;

        for (; name[i]; i++) {
            if (towlower(name[i]) != want)
                continue;
            score += (last != (size_t)-1 && i == last + 1) ? 8 : 2;
            if (i == 0 || name[i - 1] == L'-' || name[i - 1] == L'_' ||
                name[i - 1] == L'.' || name[i - 1] == L'\\' ||
                name[i - 1] == L'/')
                score += 6;
            last = i;
            i++;
            found = true;
            break;
        }
        if (!found)
            return 0;
    }
    score -= (int)(last + 1 - len); /* gaps and trailing length */
    return score > 0 ? score : 1;
}

/* Rank class of a candidate: exact name, prefix, then fuzzy match. */
static int fuzzy_rank(const wchar_t *name, const wchar_t *pattern, size_t len)
{
    int score = fuzzy_score(name, pattern, len);

    if (score == 0)
        return 0;
    if (_wcsicmp(name, pattern) == 0)
        return 0x3000 + score;
    if (_wcsnicmp(name, pattern, len) == 0)
        return 0x2000 + score;
    return score;
}

/* ---------------------------------------------------------------- */
/* command index: PATH executables in a trie                         */
/* ---------------------------------------------------------------- */

/* Compact trie: nodes in one array, children as a linked list. The command
 * vocabulary is small (a few hundred names), so a linear child search per
 * character is cheaper than any hash or map structure. */
typedef struct {
    int first_child;
    int next_sibling;
    int word; /* index into trie_words, -1 for inner nodes */
    char ch;
    bool terminal;
} trie_node;

/* Edges hold folded (lowercase) characters so lookup is case-insensitive
   like the command shell, while trie_words keeps the name as found on
   disk for insertion. */
#define RICE_TRIE_WORDS 1024

static trie_node trie[RICE_TRIE_MAX];
static char trie_words[RICE_TRIE_WORDS][64];
static size_t trie_word_count;
static int trie_nodes;
static bool trie_built;

static void trie_reset(void)
{
    trie_nodes = 1;
    trie_word_count = 0;
    trie[0].first_child = -1;
    trie[0].next_sibling = -1;
    trie[0].word = -1;
    trie[0].ch = 0;
    trie[0].terminal = false;
}

static bool trie_insert(const char *word)
{
    int node = 0;
    const char *text = word;

    for (; *word; word++) {
        char ch = (char)tolower((unsigned char)*word);
        int child = trie[node].first_child;

        while (child >= 0 && trie[child].ch != ch)
            child = trie[child].next_sibling;
        if (child < 0) {
            if (trie_nodes >= RICE_TRIE_MAX)
                return false;
            child = trie_nodes++;
            trie[child].first_child = -1;
            trie[child].next_sibling = trie[node].first_child;
            trie[child].word = -1;
            trie[child].ch = ch;
            trie[child].terminal = false;
            trie[node].first_child = child;
        }
        node = child;
    }
    if (!trie[node].terminal) {
        if (trie_word_count >= RICE_TRIE_WORDS)
            return false;
        strncpy(trie_words[trie_word_count], text,
                sizeof(trie_words[0]) - 1);
        trie_words[trie_word_count][sizeof(trie_words[0]) - 1] = 0;
        trie[node].terminal = true;
        trie[node].word = (int)trie_word_count++;
    }
    return true;
}

static int trie_walk(const char *prefix)
{
    int node = 0;

    for (; *prefix; prefix++) {
        char ch = (char)tolower((unsigned char)*prefix);
        int child = trie[node].first_child;

        while (child >= 0 && trie[child].ch != ch)
            child = trie[child].next_sibling;
        if (child < 0)
            return -1;
        node = child;
    }
    return node;
}

/* Appends every name under `node`. */
static size_t trie_collect(path_match **matches, size_t count, size_t *cap,
                           int node)
{
    int child;

    if (trie[node].terminal && trie[node].word >= 0) {
        wchar_t wide[256];

        wide_from_utf8_buf(trie_words[trie[node].word], wide,
                           RICE_ARRAY_LEN(wide));
        if (wide[0])
            match_add(matches, &count, cap, wide, false);
    }
    for (child = trie[node].first_child; child >= 0;
         child = trie[child].next_sibling)
        count = trie_collect(matches, count, cap, child);
    return count;
}

/* Appends every indexed name that fuzzy-matches `pattern` and is not in the
 * list yet. */
static size_t trie_collect_fuzzy(path_match **matches, size_t count,
                                size_t *cap, int node, const wchar_t *pattern,
                                size_t len)
{
    int child;

    if (trie[node].terminal && trie[node].word >= 0) {
        wchar_t wide[256];
        size_t i;
        bool seen = false;

        wide_from_utf8_buf(trie_words[trie[node].word], wide,
                           RICE_ARRAY_LEN(wide));
        if (wide[0]) {
            for (i = 0; i < count; i++)
                if (_wcsicmp((*matches)[i].name, wide) == 0) {
                    seen = true;
                    break;
                }
            if (!seen && fuzzy_score(wide, pattern, len) > 0)
                match_add(matches, &count, cap, wide, false);
        }
    }
    for (child = trie[node].first_child; child >= 0;
         child = trie[child].next_sibling)
        count = trie_collect_fuzzy(matches, count, cap, child, pattern, len);
    return count;
}

/* Indexes PATH once per process: executables, extension dropped (cmd
 * resolves clang.exe for clang), each name once. */
static void command_index_build(void)
{
    static const wchar_t *const extensions[] = { L".exe", L".cmd", L".bat",
                                                 L".com" };
    wchar_t path[32768];
    wchar_t *dir;

    if (trie_built)
        return;
    trie_built = true;
    trie_reset();
    if (!GetEnvironmentVariableW(L"PATH", path, RICE_ARRAY_LEN(path)))
        return;
    dir = path;
    for (;;) {
        wchar_t *semi = wcschr(dir, L';');
        wchar_t pattern[1024];
        WIN32_FIND_DATAW data;
        HANDLE find;

        if (semi)
            *semi = 0;
        if (dir[0]) {
            _snwprintf(pattern, RICE_ARRAY_LEN(pattern), L"%s\\*", dir);
            pattern[RICE_ARRAY_LEN(pattern) - 1] = 0;
            find = FindFirstFileW(pattern, &data);
            if (find != INVALID_HANDLE_VALUE) {
                do {
                    char name[256];
                    size_t name_len;
                    size_t strip;
                    size_t e;

                    if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                        continue;
                    name_len = wcslen(data.cFileName);
                    strip = name_len;
                    for (e = 0; e < RICE_ARRAY_LEN(extensions); e++) {
                        size_t ext_len = wcslen(extensions[e]);

                        if (name_len > ext_len &&
                            _wcsicmp(data.cFileName + name_len - ext_len,
                                     extensions[e]) == 0) {
                            strip = name_len - ext_len;
                            break;
                        }
                    }
                    if (strip == name_len || strip == 0)
                        continue;
                    if (!utf8_from_wide_range(data.cFileName, strip, name,
                                              sizeof(name)))
                        continue;
                    if (!trie_insert(name))
                        break;
                } while (FindNextFileW(find, &data));
                FindClose(find);
            }
        }
        if (!semi)
            break;
        dir = semi + 1;
    }
}

static size_t path_command_matches(path_match **matches, size_t count,
                                  size_t *cap, const wchar_t *leaf,
                                  size_t leaf_len)
{
    char prefix[RICE_ROUTER_HISTORY_LINE];
    wchar_t pattern[RICE_SYNTAX_NAME];
    int node;

    command_index_build();
    if (!utf8_from_wide_range(leaf, leaf_len, prefix, sizeof(prefix)))
        return count;
    node = trie_walk(prefix);
    if (node >= 0)
        count = trie_collect(matches, count, cap, node);
    /* Fuzzy matches come after the prefix ones: the ranking sorts them. */
    if (router_cfg()->fuzzy && leaf_len >= 2 &&
        leaf_len < RICE_ARRAY_LEN(pattern)) {
        memcpy(pattern, leaf, leaf_len * sizeof(*pattern));
        pattern[leaf_len] = 0;
        count = trie_collect_fuzzy(matches, count, cap, 0, pattern, leaf_len);
    }
    return count;
}

/* ---------------------------------------------------------------- */
/* usage statistics and ranking                                     */
/* ---------------------------------------------------------------- */

/* Persisted next to the history, one command per line:
 *   <count> <sequence> <name>
 * `sequence` grows on every use, so a bigger number is more recent. */
typedef struct {
    char name[64];
    unsigned count;
    unsigned seq;
} usage_entry;

static usage_entry usage[RICE_USAGE_MAX];
static size_t usage_count;
static unsigned usage_seq;
static bool usage_loaded;

static usage_entry *usage_find(const char *name)
{
    size_t i;

    for (i = 0; i < usage_count; i++)
        if (_stricmp(usage[i].name, name) == 0)
            return &usage[i];
    return NULL;
}

static bool usage_file_path(wchar_t *out, size_t cap)
{
    wchar_t dir[1024];

    if (!rice_config_dir(dir, RICE_ARRAY_LEN(dir)))
        return false;
    rice_path_join(out, cap, dir, L"usage");

    return true;
}

static void usage_save(void)
{
    wchar_t dir[1024];
    wchar_t path[1024];
    FILE *file;
    size_t i;

    if (!rice_config_dir(dir, RICE_ARRAY_LEN(dir)) ||
        !usage_file_path(path, RICE_ARRAY_LEN(path)))
        return;
    SHCreateDirectoryExW(NULL, dir, NULL);
    file = _wfopen(path, L"wb");
    if (!file)
        return;
    for (i = 0; i < usage_count; i++)
        fprintf(file, "%u %u %s\n", usage[i].count, usage[i].seq,
                usage[i].name);
    fclose(file);
}

static void usage_load(void)
{
    wchar_t path[1024];
    FILE *file;
    char line[128];

    if (usage_loaded)
        return;
    usage_loaded = true;
    if (!usage_file_path(path, RICE_ARRAY_LEN(path)))
        return;
    file = _wfopen(path, L"rb");
    if (!file)
        return;
    while (fgets(line, sizeof(line), file)) {
        unsigned count, seq;
        char name[64];

        if (sscanf(line, "%u %u %63s", &count, &seq, name) != 3)
            continue;
        if (usage_count < RICE_USAGE_MAX) {
            usage_entry *entry = &usage[usage_count++];

            strcpy(entry->name, name);
            entry->count = count;
            entry->seq = seq;
            if (seq > usage_seq)
                usage_seq = seq;
        }
    }
    fclose(file);
}

/* Counts the command word of an executed line. */
static void usage_record(const char *line, size_t len)
{
    char name[64];
    usage_entry *entry;

    if (command_word(line, len, name, sizeof(name)) == 0)
        return;
    entry = usage_find(name);
    if (!entry) {
        if (usage_count == RICE_USAGE_MAX) {
            memmove(&usage[0], &usage[1], (RICE_USAGE_MAX - 1) * sizeof(*usage));
            usage_count--;
        }
        entry = &usage[usage_count++];
        strcpy(entry->name, name);
        entry->count = 0;
        entry->seq = 0;
    }
    entry->count++;
    entry->seq = ++usage_seq;
    usage_save();
}

/* ---------------------------------------------------------------- */
/* command transitions                                              */
/* ---------------------------------------------------------------- */

/* What usually follows a command, learned from what is actually run:
 *   <count> <sequence> <from> <to>
 * one pair per line in config\transitions. Powers the ghost suggestion on
 * an empty line. Same fixed array + file shape as the usage counters. */

#define RICE_TRANSITION_MAX 128

typedef struct {
    char from[RICE_SYNTAX_NAME];
    char to[RICE_SYNTAX_NAME];
    unsigned count;
    unsigned seq;
} transition_entry;

static transition_entry transitions[RICE_TRANSITION_MAX];
static size_t transition_count;
static unsigned transition_seq;
static bool transitions_loaded;
static char last_command[RICE_SYNTAX_NAME];

static bool transitions_file_path(wchar_t *out, size_t cap)
{
    wchar_t dir[1024];

    if (!rice_config_dir(dir, RICE_ARRAY_LEN(dir)))
        return false;
    rice_path_join(out, cap, dir, L"transitions");

    return true;
}

static void transitions_save(void)
{
    wchar_t dir[1024];
    wchar_t path[1024];
    FILE *file;
    size_t i;

    if (!rice_config_dir(dir, RICE_ARRAY_LEN(dir)) ||
        !transitions_file_path(path, RICE_ARRAY_LEN(path)))
        return;
    SHCreateDirectoryExW(NULL, dir, NULL);
    file = _wfopen(path, L"wb");
    if (!file)
        return;
    for (i = 0; i < transition_count; i++)
        fprintf(file, "%u %u %s %s\n", transitions[i].count,
                transitions[i].seq, transitions[i].from, transitions[i].to);
    fclose(file);
}

static void transitions_load(void)
{
    wchar_t path[1024];
    FILE *file;
    char line[256];

    if (transitions_loaded)
        return;
    transitions_loaded = true;
    if (!transitions_file_path(path, RICE_ARRAY_LEN(path)))
        return;
    file = _wfopen(path, L"rb");
    if (!file)
        return;
    while (fgets(line, sizeof(line), file)) {
        unsigned count, seq;
        char from[RICE_SYNTAX_NAME];
        char to[RICE_SYNTAX_NAME];

        if (sscanf(line, "%u %u %63s %63s", &count, &seq, from, to) != 4)
            continue;
        if (transition_count < RICE_TRANSITION_MAX) {
            transition_entry *entry = &transitions[transition_count++];

            strcpy(entry->from, from);
            strcpy(entry->to, to);
            entry->count = count;
            entry->seq = seq;
            if (seq > transition_seq)
                transition_seq = seq;
        }
    }
    fclose(file);
}

/* Remembers that `line`'s command followed the previous one. */
static void transitions_record(const char *line, size_t len)
{
    char word[RICE_SYNTAX_NAME];
    transition_entry *entry = NULL;
    size_t i;

    if (!router_cfg()->transitions)
        return;
    if (command_word(line, len, word, sizeof(word)) == 0)
        return;
    if (last_command[0] == 0 || _stricmp(last_command, word) == 0) {
        strcpy(last_command, word);
        return;
    }
    for (i = 0; i < transition_count; i++) {
        if (_stricmp(transitions[i].from, last_command) == 0 &&
            _stricmp(transitions[i].to, word) == 0) {
            entry = &transitions[i];
            break;
        }
    }
    if (!entry) {
        if (transition_count == RICE_TRANSITION_MAX) {
            memmove(&transitions[0], &transitions[1],
                    (RICE_TRANSITION_MAX - 1) * sizeof(*transitions));
            transition_count--;
        }
        entry = &transitions[transition_count++];
        strcpy(entry->from, last_command);
        strcpy(entry->to, word);
        entry->count = 0;
        entry->seq = 0;
    }
    entry->count++;
    entry->seq = ++transition_seq;
    transitions_save();
    strcpy(last_command, word);
}

/* Most likely successor of the last command, by count then recency. */
static bool transitions_next(char *out, size_t cap)
{
    const transition_entry *best = NULL;
    size_t i;

    if (last_command[0] == 0 || cap == 0)
        return false;
    for (i = 0; i < transition_count; i++) {
        if (_stricmp(transitions[i].from, last_command) != 0)
            continue;
        /* A habit, not a coincidence: one pair is not a pattern. */
        if (transitions[i].count < 2)
            continue;
        if (!best || transitions[i].count > best->count ||
            (transitions[i].count == best->count &&
             transitions[i].seq > best->seq))
            best = &transitions[i];
    }
    if (!best)
        return false;
    strncpy(out, best->to, cap - 1);
    out[cap - 1] = 0;
    return true;
}

/* ---------------------------------------------------------------- */
/* completion specs                                                 */
/* ---------------------------------------------------------------- */

/* Declarative argument completion, read from config\specs:
 *
 *   git = add branch checkout commit push
 *   git checkout = -b --detach --force
 *   npm run = build test dev
 *
 * Left of the first '=' is a command path (one or more words), right is
 * the candidate list for that path. '#' or ';' starts a comment line and
 * blank lines are skipped. Same fixed array + file shape as the usage
 * counters: loaded once, no heap. */

#define RICE_SPEC_MAX 64
#define RICE_SPEC_PATH 128
#define RICE_SPEC_WORDS 256

typedef struct {
    char path[RICE_SPEC_PATH];   /* normalized: one space between words */
    char words[RICE_SPEC_WORDS]; /* space separated candidates */
} spec_entry;

static spec_entry specs[RICE_SPEC_MAX];
static size_t spec_count;
static bool specs_loaded;

static bool specs_file_path(wchar_t *out, size_t cap)
{
    wchar_t dir[1024];

    if (!rice_config_dir(dir, RICE_ARRAY_LEN(dir)))
        return false;
    rice_path_join(out, cap, dir, L"specs");

    return true;
}

/* Appends one word to a space separated list. False when it does not fit. */
static bool spec_word_append(char *out, size_t cap, size_t *used,
                             const char *word, size_t len)
{
    size_t need = len + (*used > 0 ? 1 : 0);

    if (*used + need >= cap)
        return false;
    if (*used > 0)
        out[(*used)++] = ' ';
    memcpy(out + *used, word, len);
    *used += len;
    out[*used] = 0;
    return true;
}

/* Copies the words of text[0..end) into out, single spaced. False when the
 * result is empty or does not fit. */
static bool spec_parse_path(const char *text, const char *end, char *out,
                            size_t cap)
{
    size_t used = 0;

    out[0] = 0;
    while (text < end) {
        const char *word;
        size_t len;

        while (text < end && (*text == ' ' || *text == '\t'))
            text++;
        if (text >= end)
            break;
        word = text;
        while (text < end && *text != ' ' && *text != '\t')
            text++;
        len = (size_t)(text - word);
        if (!spec_word_append(out, cap, &used, word, len))
            return false;
    }
    return used > 0;
}

/* Same for the candidate list right of '='. Words past the limit are
 * dropped, the ones that fit are kept. */
static bool spec_parse_words(const char *text, char *out, size_t cap)
{
    size_t used = 0;

    out[0] = 0;
    for (;;) {
        const char *word;
        size_t len;

        while (*text == ' ' || *text == '\t')
            text++;
        if (*text == 0 || *text == '\r' || *text == '\n')
            break;
        word = text;
        while (*text && *text != ' ' && *text != '\t' && *text != '\r' &&
               *text != '\n')
            text++;
        len = (size_t)(text - word);
        if (!spec_word_append(out, cap, &used, word, len))
            break;
    }
    return used > 0;
}

static void specs_load(void)
{
    wchar_t path[1024];
    FILE *file;
    char line[512];

    if (specs_loaded)
        return;
    specs_loaded = true;
    spec_count = 0;
    if (!specs_file_path(path, RICE_ARRAY_LEN(path)))
        return;
    file = _wfopen(path, L"rb");
    if (!file)
        return;
    while (spec_count < RICE_SPEC_MAX && fgets(line, sizeof(line), file)) {
        spec_entry entry;
        char *text = line;
        char *eq;

        memset(&entry, 0, sizeof(entry));
        while (*text == ' ' || *text == '\t')
            text++;
        if (*text == 0 || *text == '\r' || *text == '\n' || *text == '#' ||
            *text == ';')
            continue;
        eq = strchr(text, '=');
        if (!eq)
            continue;
        if (!spec_parse_path(text, eq, entry.path, sizeof(entry.path)))
            continue;
        if (!spec_parse_words(eq + 1, entry.words, sizeof(entry.words)))
            continue;
        specs[spec_count++] = entry;
    }
    fclose(file);
}

static size_t spec_words(const char *text)
{
    size_t words = 0;

    while (*text) {
        while (*text == ' ')
            text++;
        if (!*text)
            break;
        words++;
        while (*text && *text != ' ')
            text++;
    }
    return words;
}

/* True when the words of `path` are the first words of line[0..len). */
static bool spec_path_prefix(const char *line, size_t len, const char *path)
{
    size_t at = 0;

    while (*path) {
        size_t word_at, word_len;

        while (*path == ' ')
            path++;
        if (!*path)
            break;
        while (at < len && (line[at] == ' ' || line[at] == '\t'))
            at++;
        if (at >= len)
            return false;
        word_at = at;
        while (at < len && line[at] != ' ' && line[at] != '\t')
            at++;
        word_len = 0;
        while (path[word_len] && path[word_len] != ' ')
            word_len++;
        if (at - word_at != word_len ||
            _strnicmp(line + word_at, path, word_len) != 0)
            return false;
        path += word_len;
    }
    return true;
}

/* Candidates from the longest spec path matching the line before the token:
 * `git checkout -` reads `git checkout`'s options, `git ch` reads `git`'s
 * subcommands. Words already offered by another source are skipped. */
static size_t spec_matches(path_match **matches, size_t count, size_t *cap,
                           const char *line, size_t start, const char *token)
{
    const spec_entry *best = NULL;
    size_t best_words = 0;
    size_t token_len = strlen(token);
    size_t path_len = start;
    size_t i;

    while (path_len > 0 &&
           (line[path_len - 1] == ' ' || line[path_len - 1] == '\t'))
        path_len--;
    if (path_len == 0)
        return count;
    specs_load();
    for (i = 0; i < spec_count; i++) {
        size_t words = spec_words(specs[i].path);

        if (words <= best_words)
            continue;
        if (spec_path_prefix(line, path_len, specs[i].path)) {
            best = &specs[i];
            best_words = words;
        }
    }
    if (!best)
        return count;
    {
        const char *at = best->words;

        while (*at) {
            const char *end;
            size_t len;

            while (*at == ' ')
                at++;
            if (!*at)
                break;
            end = at;
            while (*end && *end != ' ')
                end++;
            len = (size_t)(end - at);
            if (len >= token_len && _strnicmp(at, token, token_len) == 0) {
                wchar_t *wide = utf8_range_to_wide(at, len);

                if (wide) {
                    size_t m;
                    bool seen = false;

                    for (m = 0; m < count; m++)
                        if (_wcsicmp((*matches)[m].name, wide) == 0) {
                            seen = true;
                            break;
                        }
                    if (!seen)
                        match_add(matches, &count, cap, wide, false);
                    free(wide);
                }
            }
            at = end;
        }
    }
    return count;
}

/* How often and how recently a command was used. */
static unsigned long long match_score(const wchar_t *name)
{
    unsigned long long score = 0;
    char utf8[64];

    if (utf8_from_wide_range(name, wcslen(name), utf8, sizeof(utf8))) {
        const usage_entry *entry = usage_find(utf8);

        if (entry)
            score += ((unsigned long long)entry->count << 32) + entry->seq;
    }
    return score;
}

static int ranked_cmp(const void *a, const void *b)
{
    const path_match *ma = a;
    const path_match *mb = b;

    if (ma->fuzzy != mb->fuzzy)
        return ma->fuzzy < mb->fuzzy ? 1 : -1;
    if (ma->score != mb->score)
        return ma->score < mb->score ? 1 : -1;
    return _wcsicmp(ma->name, mb->name);
}

/* Fills match quality and usage weight, then sorts best first: exact name,
 * prefix, then fuzzy quality, all broken by how much the command is used. */
static void rank_matches(path_match *matches, size_t count,
                         const wchar_t *pattern, size_t len)
{
    size_t i;

    for (i = 0; i < count; i++) {
        matches[i].fuzzy = fuzzy_rank(matches[i].name, pattern, len);
        matches[i].score = match_score(matches[i].name);
    }
    qsort(matches, count, sizeof(*matches), ranked_cmp);
}

/* Full path of one listed entry: the base directory plus the name, with a
 * separator when the base does not already end in one. */
static void menu_target(const dir_menu *menu, int index, wchar_t *out,
                        size_t cap)
{
    rice_path_join(out, cap, menu->base, menu->names[index]);
}

/* A word the router already treats as a command: it must still run, not
 * turn into a directory change. */
static bool is_known_command(const char *token, size_t len)
{
    size_t i;
    char word[256];
    int node;

    if (len == 0 || len >= sizeof(word))
        return false;
    for (i = 0; i < RICE_ARRAY_LEN(cmd_words); i++)
        if (token_matches(token, len, cmd_words[i]))
            return true;
    for (i = 0; i < RICE_ARRAY_LEN(ps_alias_words); i++)
        if (token_matches(token, len, ps_alias_words[i]))
            return true;
    if (token_matches(token, len, "cd") || token_matches(token, len, "chdir") ||
        token_matches(token, len, "sl") ||
        token_matches(token, len, "set-location") ||
        token_matches(token, len, "set") || token_matches(token, len, "cls") ||
        token_matches(token, len, "clear") || token_matches(token, len, "help") ||
        token_matches(token, len, "exit") || token_matches(token, len, "quit"))
        return true;
    command_index_build();
    memcpy(word, token, len);
    word[len] = 0;
    node = trie_walk(word);
    return node >= 0 && trie[node].terminal;
}

/* Enter: a single path token that names a directory goes there instead of
 * running. What was typed wins when it already is a directory ("../" means
 * the parent, not its first entry); otherwise the selected entry of the
 * open list is used. Commands always win over directories of the same
 * name. */
static bool editor_menu_accept(line_editor *ed)
{
    wchar_t input[1024];
    wchar_t target[1024];

    if (ed->cursor == 0 || ed->cursor != ed->len)
        return false;
    if (memchr(ed->buf, ' ', ed->cursor) || memchr(ed->buf, '\t', ed->cursor))
        return false;
    /* A highlighted command is put on the line and run. */
    if (ed->menu.open && ed->menu.moved && ed->menu.count > 0 &&
        ed->menu.is_cmd[ed->menu.selected]) {
        char utf8[RICE_MENU_NAME * 4];

        utf8_from_wide_buf(ed->menu.names[ed->menu.selected], utf8,
                           sizeof(utf8));
        editor_replace(ed, 0, ed->len, utf8, strlen(utf8));
        ed->menu.open = false;
        return false;
    }
    if (is_known_command(ed->buf, ed->len))
        return false;
    wide_from_utf8_buf(ed->buf, input, RICE_ARRAY_LEN(input));
    if (!expand_input(input, target, RICE_ARRAY_LEN(target)))
        return false;
    if (ed->menu.open && ed->menu.moved && ed->menu.count > 0) {
        menu_target(&ed->menu, ed->menu.selected, target,
                    RICE_ARRAY_LEN(target));
    } else if (!is_directory(target)) {
        if (!ed->menu.open || ed->menu.count == 0)
            return false;
        menu_target(&ed->menu, ed->menu.selected, target,
                    RICE_ARRAY_LEN(target));
    }
    if (!SetCurrentDirectoryW(target))
        return false;
    ed->menu.open = false;
    ed->buf[0] = 0;
    ed->len = 0;
    ed->cursor = 0;
    return true;
}

/* Tab with the list open: insert the selected entry, with a trailing
 * separator for a directory so the next Tab descends into it. */
static void editor_menu_complete(line_editor *ed, const char *prompt)
{
    wchar_t target[1024];
    char utf8[1024];
    size_t start = ed->cursor;
    size_t i;
    bool has_separator = false;

    while (start > 0 && ed->buf[start - 1] != ' ' && ed->buf[start - 1] != '\t')
        start--;
    for (i = start; i < ed->cursor; i++)
        if (ed->buf[i] == '\\' || ed->buf[i] == '/')
            has_separator = true;
    /* Without a separator the base is just the working directory: insert the
     * bare name rather than prefixing ".\". */
    if (has_separator && !ed->menu.is_cmd[ed->menu.selected])
        menu_target(&ed->menu, ed->menu.selected, target,
                    RICE_ARRAY_LEN(target) - 1);
    else
        wcscpy(target, ed->menu.names[ed->menu.selected]);
    if (ed->menu.is_dir[ed->menu.selected]) {
        size_t len = wcslen(target);

        target[len] = L'\\';
        target[len + 1] = 0;
    }
    if (!utf8_from_wide_buf(target, utf8, sizeof(utf8))) {
        editor_beep(ed);
        return;
    }
    if (!editor_replace(ed, start, ed->cursor, utf8, strlen(utf8))) {
        editor_beep(ed);
        return;
    }
    ed->menu.open = false;
    editor_redraw(ed, prompt, false);
}

/* Right in the open list: take the selected entry. A directory is entered
 * and its first entry gets the highlight, like yazi. */
static void editor_menu_enter(line_editor *ed, const char *prompt)
{
    bool is_dir = ed->menu.is_dir[ed->menu.selected];

    editor_menu_complete(ed, prompt);
    if (!is_dir)
        return;
    if (ed->menu.open && ed->menu.count > 0) {
        ed->menu.selected = 0;
        ed->menu.moved = true;
        editor_menu_repaint(ed);
    }
}

/* Left in the open list: leave one path segment and select what was left
 * behind in the parent listing. False when there is no path to leave. */
static bool editor_menu_back(line_editor *ed, const char *prompt)
{
    size_t len = ed->len;
    size_t start = len;
    size_t cut;
    wchar_t removed[RICE_MENU_NAME];
    int removed_len = 0;
    int i;

    if (len == 0)
        return false;
    if (ed->buf[len - 1] == '\\' || ed->buf[len - 1] == '/') {
        /* Inside a directory: leave it. */
        start--;
        while (start > 0 && ed->buf[start - 1] != '\\' &&
               ed->buf[start - 1] != '/')
            start--;
    } else {
        /* A partial name after a separator: drop it too. */
        while (start > 0 && ed->buf[start - 1] != '\\' &&
               ed->buf[start - 1] != '/')
            start--;
        if (start == 0)
            return false;
    }
    removed_len = (int)(len - start);
    if (removed_len && (ed->buf[start + removed_len - 1] == '\\' ||
                        ed->buf[start + removed_len - 1] == '/'))
        removed_len--;
    if (removed_len > 0)
        removed_len = MultiByteToWideChar(CP_UTF8, 0, ed->buf + start,
                                         removed_len, removed,
                                         RICE_MENU_NAME - 1);
    if (removed_len < 0)
        removed_len = 0;
    removed[removed_len] = 0;

    cut = start;
    if (cut == 0)
        cut = len - 1; /* keep the base, drop only the separator */
    editor_delete(ed, cut, len);
    editor_menu_sync(ed);
    ed->menu.selected = 0;
    ed->menu.moved = ed->menu.open;
    if (removed_len) {
        for (i = 0; i < ed->menu.count; i++) {
            if (_wcsnicmp(ed->menu.names[i], removed, (size_t)removed_len) == 0) {
                ed->menu.selected = i;
                break;
            }
        }
    }
    editor_redraw(ed, prompt, false);
    return true;
}

/* Cached options of the line's command that extend `token`. */
static size_t flag_matches(path_match **matches, size_t count, size_t *cap,
                           const char *line, size_t start, const char *token)
{
    char name[RICE_SYNTAX_NAME];
    char flags[RICE_SYNTAX_LINE];
    const char *at;
    size_t word = 0;
    size_t token_len = strlen(token);

    if (token[0] != '-')
        return count;
    while (word < start && line[word] != ' ' && line[word] != '\t')
        word++;
    if (word == 0 || word >= sizeof(name))
        return count;
    memcpy(name, line, word);
    name[word] = 0;
    if (syntax_lookup_flags(name, flags, sizeof(flags)) == 0)
        return count;
    at = flags;
    while (*at) {
        const char *end = strchr(at, ' ');
        size_t len = end ? (size_t)(end - at) : strlen(at);

        if (len > token_len && _strnicmp(at, token, token_len) == 0) {
            wchar_t *wide = utf8_range_to_wide(at, len);

            if (wide) {
                match_add(matches, &count, cap, wide, false);
                free(wide);
            }
        }
        at += len;
        while (*at == ' ')
            at++;
    }
    return count;
}

/* Words that followed the same text in history, newest first: `git ch`
 * offers `checkout` once `git checkout ...` has run. */
static size_t history_token_matches(path_match **matches, size_t count,
                                    size_t *cap, const char *line,
                                    size_t start, const char *token)
{
    size_t token_len = strlen(token);
    size_t i;

    for (i = router_history_count; i > 0; i--) {
        const char *entry = router_history[i - 1];
        const char *word;
        size_t len = 0;
        wchar_t *wide;
        size_t m;
        bool seen = false;

        if (strlen(entry) < start || _strnicmp(entry, line, start) != 0)
            continue;
        word = entry + start;
        while (word[len] && word[len] != ' ' && word[len] != '\t')
            len++;
        if (len == 0 || len < token_len ||
            _strnicmp(word, token, token_len) != 0)
            continue;
        wide = utf8_range_to_wide(word, len);
        if (!wide)
            continue;
        for (m = 0; m < count; m++)
            if (_wcsicmp((*matches)[m].name, wide) == 0) {
                seen = true;
                break;
            }
        if (!seen)
            match_add(matches, &count, cap, wide, false);
        free(wide);
    }
    return count;
}

static void editor_complete(line_editor *ed, const char *prompt)
{
    size_t start = ed->cursor;
    size_t to_end = ed->cursor;
    size_t token_len;
    size_t sep_idx = (size_t)-1;
    size_t prefix_len;
    size_t leaf_len;
    size_t i;
    wchar_t *token;
    wchar_t *leaf;
    wchar_t *search;
    path_match *matches = NULL;
    size_t count = 0, cap = 0;
    WIN32_FIND_DATAW data;
    HANDLE find;

    while (start > 0 && ed->buf[start - 1] != ' ' && ed->buf[start - 1] != '\t')
        start--;
    token_len = ed->cursor - start;

    token = utf8_range_to_wide(ed->buf + start, token_len);
    if (!token) {
        editor_beep(ed);
        return;
    }
    for (i = 0; token[i]; i++)
        if (token[i] == L'\\' || token[i] == L'/')
            sep_idx = i;

    prefix_len = sep_idx == (size_t)-1 ? 0 : sep_idx + 1;
    leaf = token + prefix_len;
    leaf_len = wcslen(leaf);

    search = malloc((prefix_len + 2) * sizeof(*search));
    if (!search) {
        free(token);
        editor_beep(ed);
        return;
    }
    for (i = 0; i < prefix_len; i++)
        search[i] = token[i] == L'/' ? L'\\' : token[i];
    search[prefix_len] = L'*';
    search[prefix_len + 1] = 0;

    find = FindFirstFileW(search, &data);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(data.cFileName, L".") == 0 ||
                wcscmp(data.cFileName, L"..") == 0)
                continue;
            if (entry_hidden(data.dwFileAttributes))
                continue;
            if (leaf_len &&
                _wcsnicmp(data.cFileName, leaf, leaf_len) != 0)
                continue;
            if (!match_add(&matches, &count, &cap, data.cFileName,
                           (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) !=
                               0))
                break;
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }
    free(search);

    /* The first word is a command: complete executables from PATH too. */
    if (start == 0 && sep_idx == (size_t)-1)
        count = path_command_matches(&matches, count, &cap, leaf, leaf_len);

    /* Past the command word: spec candidates for the command path, cached
     * options of the command and words that followed the same text before. */
    if (start > 0) {
        char token_utf8[RICE_MENU_NAME];
        size_t token_bytes = ed->cursor - start;

        if (token_bytes >= sizeof(token_utf8))
            token_bytes = sizeof(token_utf8) - 1;
        memcpy(token_utf8, ed->buf + start, token_bytes);
        token_utf8[token_bytes] = 0;
        count = spec_matches(&matches, count, &cap, ed->buf, start,
                             token_utf8);
        count = flag_matches(&matches, count, &cap, ed->buf, start,
                             token_utf8);
        count = history_token_matches(&matches, count, &cap, ed->buf, start,
                                      token_utf8);
    }

    if (count == 0) {
        free(token);
        free(matches);
        editor_beep(ed);
        return;
    }

    if (count == 1) {
        size_t name_len = wcslen(matches[0].name);
        wchar_t *wide = malloc((prefix_len + name_len + 2) * sizeof(*wide));
        char *utf8 = NULL;

        if (wide) {
            for (i = 0; i < prefix_len; i++)
                wide[i] = token[i];
            memcpy(wide + prefix_len, matches[0].name,
                   name_len * sizeof(*wide));
            wide[prefix_len + name_len] = matches[0].is_dir ? L'\\' : 0;
            wide[prefix_len + name_len + 1] = 0;
            utf8 = utf8_from_wide(wide);
            free(wide);
        }
        if (!utf8 ||
            !editor_replace(ed, start, to_end, utf8, strlen(utf8))) {
            editor_beep(ed);
        } else {
            editor_redraw(ed, prompt, false);
        }
        free(utf8);
        ed->tab_armed = false;
        free(matches[0].name);
        free(matches);
        free(token);
        return;
    }

    rank_matches(matches, count, leaf, leaf_len);
    {
        size_t lcp = wcslen(matches[0].name);
        size_t m;

        for (m = 1; m < count && lcp > 0; m++) {
            size_t k = 0;
            size_t other_len = wcslen(matches[m].name);

            while (k < lcp && k < other_len &&
                   towlower(matches[0].name[k]) ==
                       towlower(matches[m].name[k]))
                k++;
            lcp = k;
        }

        if (lcp > leaf_len) {
            wchar_t *wide = malloc((prefix_len + lcp + 1) * sizeof(*wide));
            char *utf8 = NULL;

            if (wide) {
                for (i = 0; i < prefix_len; i++)
                    wide[i] = token[i];
                memcpy(wide + prefix_len, matches[0].name,
                       lcp * sizeof(*wide));
                wide[prefix_len + lcp] = 0;
                utf8 = utf8_from_wide(wide);
                free(wide);
            }
            if (utf8 &&
                editor_replace(ed, start, to_end, utf8, strlen(utf8))) {
                editor_redraw(ed, prompt, false);
            } else {
                editor_beep(ed);
            }
            free(utf8);
            ed->tab_armed = true;
        } else if (!ed->tab_armed) {
            ed->tab_armed = true;
        } else {
            size_t m2;

            sink_write(ed->out, "\r\n");
            for (m2 = 0; m2 < count; m2++) {
                char *utf8 = utf8_from_wide(matches[m2].name);

                if (m2)
                    sink_write(ed->out, "  ");
                if (utf8) {
                    sink_raw(ed->out, utf8, strlen(utf8));
                    free(utf8);
                }
                if (matches[m2].is_dir)
                    sink_write(ed->out, "\\");
            }
            sink_write(ed->out, "\r\n");
            editor_redraw(ed, prompt, true);
            ed->tab_armed = true;
        }
    }

    for (i = 0; i < count; i++)
        free(matches[i].name);
    free(matches);
    free(token);
}

/* Up/Down walk the session history. Down past the newest entry leaves an
 * empty line, as cmd and bash do; the cursor goes to the end of the entry. */
static void editor_history(line_editor *ed, int direction, const char *prompt)
{
    size_t index = ed->hist_index;
    size_t len;

    if (router_history_count == 0)
        return;
    if (direction < 0) {
        if (index == 0)
            return;
        index--;
    } else {
        if (index >= router_history_count)
            return;
        index++;
    }
    ed->hist_index = index;
    ed->tab_armed = false;
    ed->suggestion_dismissed = false;
    len = index < router_history_count ? strlen(router_history[index]) : 0;
    if (len >= ed->cap)
        len = ed->cap - 1;
    if (len)
        memcpy(ed->buf, router_history[index], len);
    ed->buf[len] = 0;
    ed->len = len;
    ed->cursor = len;
    editor_redraw(ed, prompt, false);
}

static bool ctrl_motion(const char *params)
{
    return strcmp(params, "5") == 0 || strcmp(params, "1;5") == 0;
}

static edit_action editor_move_left(line_editor *ed, const char *prompt,
                                    bool word)
{
    /* With a highlighted list entry, Left leaves one path segment
     * (yazi-style) when configured; otherwise it moves the cursor. */
    if (router_cfg()->menu_arrows && ed->cursor == ed->len &&
        ed->menu.open && ed->menu.moved && ed->menu.count > 0 &&
        editor_menu_back(ed, prompt))
        return EDIT_NONE;
    {
        size_t pos = word ? editor_word_left(ed)
                          : utf8_prev(ed->buf, ed->cursor);

        if (pos != ed->cursor) {
            ed->cursor = pos;
            editor_redraw(ed, prompt, false);
        }
    }
    return EDIT_NONE;
}

static edit_action editor_move_right(line_editor *ed, const char *prompt,
                                     bool word)
{
    /* Right takes what is most explicit: a list entry the user highlighted,
     * then the inline suggestion, then the list's first entry. */
    if (ed->cursor == ed->len && router_cfg()->menu_arrows &&
        ed->menu.open && ed->menu.moved && ed->menu.count > 0) {
        editor_menu_enter(ed, prompt);
    } else if (ed->cursor == ed->len && ed->suggestion_len) {
        editor_insert(ed, ed->suggestion, ed->suggestion_len);
        ed->suggestion_len = 0;
        editor_redraw(ed, prompt, false);
    } else if (ed->cursor == ed->len && router_cfg()->menu_arrows &&
               ed->menu.open && ed->menu.count > 0) {
        editor_menu_enter(ed, prompt);
    } else {
        size_t pos = word ? editor_word_right(ed)
                          : (ed->cursor < ed->len
                                 ? utf8_step(ed->buf, ed->len, ed->cursor)
                                 : ed->len);

        if (pos != ed->cursor) {
            ed->cursor = pos;
            editor_redraw(ed, prompt, false);
        }
    }
    return EDIT_NONE;
}

/* Runs one bound action. Each branch is the body the raw byte switch used to
 * have, so the default tables keep the exact old behavior. */
static edit_action editor_run_action(line_editor *ed, const char *prompt,
                                     editor_action_id action)
{
    switch (action) {
    case ACTION_ACCEPT:
        ed->tab_armed = false;
        if (editor_menu_accept(ed))
            return EDIT_NAVIGATE;
        return EDIT_SUBMIT_CR;
    case ACTION_CANCEL:
        return EDIT_CANCEL;
    case ACTION_COMPLETE:
        if (ed->menu.open)
            editor_menu_complete(ed, prompt);
        else
            editor_complete(ed, prompt);
        return EDIT_NONE;
    case ACTION_BACKSPACE:
        if (ed->cursor > 0) {
            size_t prev = utf8_prev(ed->buf, ed->cursor);

            editor_delete(ed, prev, ed->cursor);
            editor_redraw(ed, prompt, false);
        }
        return EDIT_NONE;
    case ACTION_DELETE_CHAR:
        if (ed->cursor < ed->len) {
            editor_delete(ed, ed->cursor,
                          utf8_step(ed->buf, ed->len, ed->cursor));
            editor_redraw(ed, prompt, false);
        } else if (ed->len == 0) {
            editor_beep(ed);
        }
        return EDIT_NONE;
    case ACTION_KILL_LINE:
        if (ed->cursor < ed->len) {
            ed->len = ed->cursor;
            ed->buf[ed->len] = 0;
            editor_redraw(ed, prompt, false);
        }
        return EDIT_NONE;
    case ACTION_KILL_WORD:
        if (ed->cursor > 0) {
            size_t target = editor_word_left(ed);

            if (target != ed->cursor) {
                editor_delete(ed, target, ed->cursor);
                editor_redraw(ed, prompt, false);
            }
        }
        return EDIT_NONE;
    case ACTION_KILL_BEFORE:
        if (ed->cursor > 0) {
            editor_delete(ed, 0, ed->cursor);
            editor_redraw(ed, prompt, false);
        }
        return EDIT_NONE;
    case ACTION_CLEAR_SCREEN:
        sink_write(ed->out, "\x1b[2J\x1b[H");
        editor_redraw(ed, prompt, true);
        return EDIT_NONE;
    case ACTION_PASTE:
        editor_paste(ed, prompt);
        return EDIT_NONE;
    case ACTION_TRANSPOSE: {
        size_t mid;
        size_t left;
        size_t right;
        size_t first;
        char pair[8];

        if (ed->len < 2 || ed->cursor == 0)
            return EDIT_NONE;
        mid = ed->cursor < ed->len ? ed->cursor
                                   : utf8_prev(ed->buf, ed->len);
        left = utf8_prev(ed->buf, mid);
        right = mid < ed->len ? utf8_step(ed->buf, ed->len, mid) : ed->len;
        first = right - mid;
        memcpy(pair, ed->buf + mid, first);
        memcpy(pair + first, ed->buf + left, mid - left);
        if (editor_replace(ed, left, right, pair, first + (mid - left)))
            editor_redraw(ed, prompt, false);
        return EDIT_NONE;
    }
    case ACTION_HISTORY_PREV:
        ed->suggestion_dismissed = false;
        if (ed->menu.open) {
            /* First press highlights the last entry, like a dropdown. */
            if (!ed->menu.moved) {
                ed->menu.selected = ed->menu.count - 1;
                ed->menu.moved = true;
                editor_menu_repaint(ed);
            } else if (ed->menu.selected > 0) {
                ed->menu.selected--;
                editor_menu_repaint(ed);
            }
        } else {
            editor_history(ed, -1, prompt);
        }
        return EDIT_NONE;
    case ACTION_HISTORY_NEXT:
        ed->suggestion_dismissed = false;
        if (ed->menu.open) {
            /* First press highlights the first entry. */
            if (!ed->menu.moved) {
                ed->menu.selected = 0;
                ed->menu.moved = true;
                editor_menu_repaint(ed);
            } else if (ed->menu.selected + 1 < ed->menu.count) {
                ed->menu.selected++;
                editor_menu_repaint(ed);
            }
        } else {
            editor_history(ed, 1, prompt);
        }
        return EDIT_NONE;
    case ACTION_HISTORY_SEARCH:
        editor_search_start(ed, prompt);
        return EDIT_NONE;
    case ACTION_MOVE_HOME:
        if (ed->cursor != 0) {
            ed->cursor = 0;
            editor_redraw(ed, prompt, false);
        }
        return EDIT_NONE;
    case ACTION_MOVE_END:
        if (ed->cursor != ed->len) {
            ed->cursor = ed->len;
            editor_redraw(ed, prompt, false);
        }
        return EDIT_NONE;
    case ACTION_MOVE_LEFT:
        ed->suggestion_dismissed = false;
        return editor_move_left(ed, prompt, false);
    case ACTION_MOVE_RIGHT:
        ed->suggestion_dismissed = false;
        return editor_move_right(ed, prompt, false);
    case ACTION_MOVE_WORD_LEFT:
        return editor_move_left(ed, prompt, true);
    case ACTION_MOVE_WORD_RIGHT:
        return editor_move_right(ed, prompt, true);
    case ACTION_NONE:
    default:
        return EDIT_NONE;
    }
}

static void editor_escape_key(line_editor *ed, const char *params, char final,
                              const char *prompt)
{
    const char *name = NULL;
    int slot;

    /* While the search list shows, Up/Down walk it; other sequences do
     * nothing so they cannot edit the hidden line. */
    if (ed->search_active) {
        if (final == 'A')
            editor_search_move(ed, -1, prompt);
        else if (final == 'B')
            editor_search_move(ed, 1, prompt);
        return;
    }
    ed->tab_armed = false;
    ed->suggestion_dismissed = false;

    switch (final) {
    case 'A':
        name = "up";
        break;
    case 'B':
        name = "down";
        break;
    case 'C':
        name = ctrl_motion(params) ? "ctrl-right" : "right";
        break;
    case 'D':
        name = ctrl_motion(params) ? "ctrl-left" : "left";
        break;
    case 'H':
        name = "home";
        break;
    case 'F':
        name = "end";
        break;
    case '~': {
        int num = atoi(params);

        if (num == 1 || num == 7)
            name = "home";
        else if (num == 4 || num == 8)
            name = "end";
        else if (num == 3 && ed->cursor < ed->len)
            name = "delete";
        break;
    }
    default:
        break;
    }
    if (!name)
        return;
    slot = sequence_by_name(name);
    if (slot >= 0)
        editor_run_action(ed, prompt, sequence_action[slot]);
}

static edit_action editor_feed(line_editor *ed, const char *prompt,
                               unsigned char byte)
{
    editor_action_id bound;

    if (ed->esc_state != 0) {
        if (ed->esc_state == 1) {
            if (byte == '[') {
                ed->esc_state = 2;
                ed->esc_len = 0;
                return EDIT_NONE;
            }
            if (byte == 'O') {
                ed->esc_state = 3;
                ed->esc_len = 0;
                return EDIT_NONE;
            }
            if (byte == 0x1b)
                return EDIT_NONE;
            /* A lone Esc: dismiss the ghost text, then handle the byte. */
            editor_dismiss(ed, prompt);
        } else {
            if (byte >= 0x20 && byte <= 0x3f) {
                if (ed->esc_len + 1 < sizeof(ed->esc)) {
                    ed->esc[ed->esc_len++] = (char)byte;
                    ed->esc[ed->esc_len] = 0;
                } else {
                    ed->esc_state = 0;
                }
                return EDIT_NONE;
            }
            if (byte >= 0x40 && byte <= 0x7e) {
                ed->esc[ed->esc_len] = 0;
                editor_escape_key(ed, ed->esc, (char)byte, prompt);
                ed->esc_state = 0;
                return EDIT_NONE;
            }
            if (byte == 0x1b) {
                ed->esc_state = 1;
                ed->esc_len = 0;
                return EDIT_NONE;
            }
            ed->esc_state = 0;
        }
    }

    if (ed->search_active) {
        search_action action;

        /* Esc goes to the escape parser instead of the search: it starts a
         * sequence (arrow keys) that is then consumed without touching the
         * hidden line, or it is a lone Esc, which editor_dismiss turns into
         * a cancel once the next byte (or the timeout) shows it is not. */
        if (byte == 0x1b) {
            ed->esc_state = 1;
            ed->esc_len = 0;
            return EDIT_NONE;
        }
        action = editor_search_key(ed, prompt, byte);
        if (action == SEARCH_HANDLED)
            return EDIT_NONE;
        if (action == SEARCH_SUBMIT)
            return byte == '\r' ? EDIT_SUBMIT_CR : EDIT_SUBMIT_LF;
        /* SEARCH_PASS: the search ended; handle the byte normally. */
    }

    if (ed->seq_need > 0) {
        if ((byte & 0xC0) == 0x80) {
            ed->seq[ed->seq_have++] = byte;
            if (ed->seq_have == ed->seq_need) {
                editor_insert(ed, (const char *)ed->seq,
                              (size_t)ed->seq_need);
                ed->seq_have = 0;
                ed->seq_need = 0;
                ed->tab_armed = false;
                editor_redraw(ed, prompt, false);
            }
            return EDIT_NONE;
        }
        ed->seq_have = 0;
        ed->seq_need = 0;
    }

    if (byte >= 0x80) {
        if (byte >= 0xC2 && byte <= 0xF4) {
            ed->seq[0] = byte;
            ed->seq_have = 1;
            ed->seq_need = (int)utf8_need(byte);
        }
        return EDIT_NONE;
    }

    if (byte == 0x1b) {
        ed->esc_state = 1;
        ed->esc_len = 0;
        return EDIT_NONE;
    }
    /* Space takes the highlighted entry too (fish does the same), so the
     * selection lands in the line without running anything. Only once
     * Up/Down really highlighted one: a list that opened by itself must
     * not turn a space into a silent guess. A space with no highlight (or
     * no list) is just a space. */
    if (byte == ' ' && ed->menu.open && ed->menu.moved) {
        editor_menu_complete(ed, prompt);
        return EDIT_NONE;
    }

    /* Bound keys; the default tables reproduce the old hard-coded switch.
     * Tab keeps the armed state editor_complete uses to list on a second
     * press. */
    bound = (editor_action_id)byte_action[byte];
    if (bound != ACTION_NONE) {
        edit_action result;

        if (bound != ACTION_COMPLETE)
            ed->tab_armed = false;
        result = editor_run_action(ed, prompt, bound);
        if (bound == ACTION_ACCEPT && byte == '\n' &&
            result == EDIT_SUBMIT_CR)
            result = EDIT_SUBMIT_LF;
        return result;
    }
    ed->tab_armed = false;

    if (byte >= 0x20) {
        char ch = (char)byte;

        editor_insert(ed, &ch, 1);
        editor_redraw(ed, prompt, false);
    } else {
        /* An unbound control key: show it the way the console would
         * ("^T") instead of swallowing it. */
        char shown[2] = { '^', (char)(byte + 0x40) };

        editor_insert(ed, shown, 2);
        editor_redraw(ed, prompt, false);
    }
    return EDIT_NONE;
}

/* Back to a fresh prompt after Ctrl+C without leaving read_line: the rest
 * of the same input chunk belongs to the new line. */
static void editor_restart(line_editor *ed)
{
    ed->len = 0;
    ed->cursor = 0;
    ed->buf[0] = 0;
    ed->esc_state = 0;
    ed->esc_len = 0;
    ed->seq_have = 0;
    ed->seq_need = 0;
    ed->tab_armed = false;
    ed->suggestion_len = 0;
    ed->suggestion_dismissed = false;
    ed->hist_index = router_history_count;
    ed->menu.open = false;
    ed->menu.count = 0;
    ed->menu.len_seen = (size_t)-1;
    ed->menu.cursor_seen = (size_t)-1;
    ed->drawn_abs = ed->prompt_cols;
}

static int read_line(sink *out, rice_console *console, const char *prompt,
                     char *buf, size_t cap)
{
    line_editor ed;
    bool prefilled = false;

    if (!console || cap == 0)
        return -1;

    /* Cheap: the [keys] table is rebuilt per prompt so config changes (and
     * tests) apply to the next read_line. */
    editor_keys_load(router_cfg());

    /* Serve anything left over from a pasted multi-line block first:
     * returned as a line, or loaded into the next prompt for editing when
     * the config asks for confirmation. */
    if (stash_len) {
        size_t i;
        size_t take;
        size_t next;

        for (i = 0; i < stash_len && stash[i] != '\n' && stash[i] != '\r'; i++)
            ;
        take = RICE_MIN(i, cap - 1);
        memcpy(buf, stash, take);
        next = i;
        if (next < stash_len) {
            if (stash[next] == '\r' && next + 1 < stash_len &&
                stash[next + 1] == '\n')
                next += 2;
            else
                next++;
        }
        memmove(stash, stash + next, stash_len - next);
        stash_len -= next;
        buf[take] = 0;
        if (!router_cfg()->confirm_multiline) {
            sink_raw(out, buf, take);
            sink_write(out, "\r\n");
            return (int)take;
        }
        prefilled = true;
    }

    memset(&ed, 0, sizeof(ed));
    ed.out = out;
    ed.console = console;
    ed.buf = buf;
    ed.cap = cap;
    ed.cols = 80;
    ed.rows = 25;
    {
        int cols = 0, rows = 0;

        if (rice_console_size(console, &cols, &rows) && cols > 0) {
            ed.cols = cols;
            if (rows > 0)
                ed.rows = rows;
        }
    }
    ed.prompt_cols = utf8_columns(prompt, strlen(prompt));
    ed.drawn_abs = ed.prompt_cols;
    ed.hist_index = router_history_count;
    if (prefilled) {
        /* A pasted line waiting for its Enter. */
        ed.len = strlen(buf);
        ed.cursor = ed.len;
        sink_raw(out, buf, ed.len);
    } else {
        buf[0] = 0;
    }

    /* The empty-line suggestion (what usually follows the last command)
     * has no keystroke to trigger a redraw: paint it now, after the prompt
     * the caller already printed, and put the cursor back before it. */
    editor_update_suggestion(&ed);
    if (ed.suggestion_len) {
        int width = utf8_columns(ed.suggestion, ed.suggestion_len);

        sink_color(out, router_cfg()->color_suggestion);
        sink_raw(out, ed.suggestion, ed.suggestion_len);
        sink_write(out, "\x1b[0m");
        if (width > 0)
            sink_printf(out, "\x1b[%dD", width);
    }

    for (;;) {
        char chunk[512];
        /* A lone Esc is indistinguishable from the start of an escape
         * sequence until the next byte arrives: wait briefly, then treat it
         * as Esc (which dismisses the ghost text). */
        int timeout = ed.esc_state == 1 ? 40 : -1;
        int got = rice_console_read(console, chunk, sizeof(chunk), timeout);
        int i;

        if (got < 0)
            return -1;
        if (got == 0) {
            if (ed.esc_state == 1) {
                editor_dismiss(&ed, prompt);
                continue;
            }
            return (int)ed.len;
        }

        for (i = 0; i < got; i++) {
            unsigned char byte = (unsigned char)chunk[i];
            edit_action action;

            if (swallow_lf) {
                swallow_lf = false;
                if (byte == '\n')
                    continue;
            }

            action = editor_feed(&ed, prompt, byte);
            if (action == EDIT_CANCEL) {
                /* Every Ctrl+C shows its ^C and a fresh prompt, like the
                 * shells: keep processing the rest of the chunk. */
                editor_cancel_display(&ed);
                editor_restart(&ed);
                sink_color(out, router_cfg()->color_prompt);
                sink_printf(out, "%s\x1b[0m", prompt);
                continue;
            }
            if (action == EDIT_NAVIGATE) {
                /* The directory already changed; the router prints the
                 * next prompt in it. The typed line stays visible, the
                 * list below it is erased. */
                sink_write(out, "\x1b[J\r\n");
                return 0;
            }
            if (action == EDIT_SUBMIT_CR || action == EDIT_SUBMIT_LF) {
                size_t next = (size_t)i + 1;

                ed.suggestion_dismissed = true;
                if (ed.menu.open) {
                    ed.menu.open = false;
                    editor_redraw(&ed, prompt, false);
                }
                if (ed.cursor != ed.len) {
                    ed.cursor = ed.len;
                    editor_redraw(&ed, prompt, false);
                }
                /* The ghost text is on screen but not in the buffer: erase
                 * it so the submitted line shows exactly what will run, and
                 * clear the usage hint row under the line. */
                if (ed.suggestion_len) {
                    ed.suggestion_len = 0;
                    sink_write(out, "\x1b[K");
                }
                sink_write(out, "\r\n\x1b[J");
                if (action == EDIT_SUBMIT_CR && next < (size_t)got &&
                    chunk[next] == '\n') {
                    next++;
                } else if (action == EDIT_SUBMIT_CR && next == (size_t)got) {
                    swallow_lf = true;
                }
                if (next < (size_t)got) {
                    stash_len = (size_t)got - next;
                    if (stash_len > sizeof(stash))
                        stash_len = sizeof(stash);
                    memcpy(stash, chunk + next, stash_len);
                }
                return (int)ed.len;
            }
        }
    }
}

/* Last command result and duration, read by the %exit% and %dur% prompt
 * segments. */
static char router_last_exit[16] = "0";
static DWORD router_last_ms;

static void prompt_add(char *out, size_t cap, size_t *used, const char *text)
{
    size_t len = strlen(text);

    if (*used + len >= cap)
        len = cap - 1 - *used;
    memcpy(out + *used, text, len);
    *used += len;
    out[*used] = 0;
}

/* "(branch) " for the repository the working directory is in, or empty.
 * Reads .git\HEAD, walking up to the drive root. */
static void prompt_git(char *out, size_t cap)
{
    wchar_t dir[1024];
    wchar_t path[1100];

    out[0] = 0;
    if (!GetCurrentDirectoryW((DWORD)RICE_ARRAY_LEN(dir), dir))
        return;
    for (;;) {
        FILE *file;
        char line[256];

        rice_path_join(path, RICE_ARRAY_LEN(path), dir, L".git\\HEAD");

        file = _wfopen(path, L"rb");
        if (file) {
            if (fgets(line, sizeof(line), file)) {
                char *at = strstr(line, "refs/heads/");
                size_t len;

                if (at)
                    at += 11;
                else
                    at = line;
                len = strlen(at);
                while (len && (at[len - 1] == '\n' || at[len - 1] == '\r'))
                    len--;
                if (len > 40)
                    len = 40;
                if (len) {
                    snprintf(out, cap, "(%.*s) ", (int)len, at);
                    out[cap - 1] = 0;
                }
            }
            fclose(file);
            return;
        }
        {
            size_t len = wcslen(dir);

            while (len > 0 && dir[len - 1] != L'\\')
                len--;
            if (len <= 1)
                return;
            dir[len - 1] = 0;
        }
    }
}

bool rice_router_prompt_text(char *buf, size_t cap)
{
    wchar_t wide[1024];
    char cwd[4096];
    const char *format;
    size_t used = 0;

    if (!buf || cap == 0)
        return false;
    if (!GetCurrentDirectoryW((DWORD)RICE_ARRAY_LEN(wide), wide))
        wcscpy(wide, L"?");
    if (!utf8_from_wide_buf(wide, cwd, sizeof(cwd)))
        strcpy(cwd, "?");
    format = router_cfg()->prompt_format;
    buf[0] = 0;
    while (*format && used + 1 < cap) {
        const char *end;

        if (format[0] != '%' || (end = strchr(format + 1, '%')) == NULL) {
            buf[used++] = *format++;
            buf[used] = 0;
            continue;
        }
        {
            size_t token_len = (size_t)(end - format - 1);

            if (token_len == 3 && _strnicmp(format + 1, "cwd", 3) == 0) {
                prompt_add(buf, cap, &used, cwd);
            } else if (token_len == 4 &&
                       _strnicmp(format + 1, "exit", 4) == 0) {
                if (strcmp(router_last_exit, "0") != 0) {
                    char text[24];

                    snprintf(text, sizeof(text), "[%s] ", router_last_exit);
                    prompt_add(buf, cap, &used, text);
                }
            } else if (token_len == 3 &&
                       _strnicmp(format + 1, "dur", 3) == 0) {
                if (router_last_ms >= 500) {
                    char text[24];

                    if (router_last_ms < 1000)
                        snprintf(text, sizeof(text), "%lums ",
                                 (unsigned long)router_last_ms);
                    else
                        snprintf(text, sizeof(text), "%.1fs ",
                                 (double)router_last_ms / 1000.0);
                    prompt_add(buf, cap, &used, text);
                }
            } else if (token_len == 4 &&
                       _strnicmp(format + 1, "time", 4) == 0) {
                SYSTEMTIME now;
                char text[16];

                GetLocalTime(&now);
                snprintf(text, sizeof(text), "%02d:%02d ",
                         (int)now.wHour, (int)now.wMinute);
                prompt_add(buf, cap, &used, text);
            } else if (token_len == 3 &&
                       _strnicmp(format + 1, "git", 3) == 0) {
                char branch[64];

                prompt_git(branch, sizeof(branch));
                prompt_add(buf, cap, &used, branch);
            } else {
                /* Unknown token: keep it literally. */
                buf[used++] = '%';
                buf[used] = 0;
                format++;
                continue;
            }
        }
        format = end + 1;
    }
    return true;
}

static void print_prompt(sink *out, char *text, size_t cap)
{
    if (!rice_router_prompt_text(text, cap))
        strcpy(text, "> ");
    sink_color(out, router_cfg()->color_prompt);
    sink_printf(out, "%s\x1b[0m", text);
}

/* DECSCUSR parameter for the configured cursor: block 1/2, underline 3/4,
 * bar 5/6, odd blinks. The host terminal decides the blink rate and may
 * ignore the shape; rice-gui draws its own cursor. */
static int cursor_style_param(void)
{
    const rice_config *cfg = router_cfg();
    int base;

    if (_stricmp(cfg->cursor_shape, "underline") == 0)
        base = 3;
    else if (_stricmp(cfg->cursor_shape, "bar") == 0 ||
             _stricmp(cfg->cursor_shape, "line") == 0)
        base = 5;
    else
        base = 1;
    return cfg->blink_ms > 0 ? base : base + 1;
}

/* ------------------------------------------------------------------ */
/* dispatch                                                           */
/* ------------------------------------------------------------------ */

/* Case-insensitive occurrence of a counted word inside `text`. */
static const char *word_in_text(const char *text, const char *word, size_t len)
{
    if (len == 0)
        return NULL;
    for (; *text; text++)
        if (_strnicmp(text, word, len) == 0)
            return text;
    return NULL;
}

/* True when every whitespace separated word of `query` occurs (case
 * insensitively) in the entry's name, usage line, options or docs. */
static bool help_entry_matches(const syntax_entry *entry, const char *query)
{
    const char *at = query;

    while (*at) {
        const char *start;
        size_t len;

        while (*at == ' ' || *at == '\t')
            at++;
        if (!*at)
            break;
        start = at;
        while (*at && *at != ' ' && *at != '\t')
            at++;
        len = (size_t)(at - start);
        if (!word_in_text(entry->name, start, len) &&
            !word_in_text(entry->syntax, start, len) &&
            !word_in_text(entry->flags, start, len) &&
            !word_in_text(entry->docs, start, len))
            return false;
    }
    return true;
}

/* One-line excerpt of `docs` around `hit`: about 60 bytes of context on
 * each side, with "..." where it was cut. */
static void help_snippet(const char *docs, const char *hit, size_t hit_len,
                         char *out, size_t cap)
{
    size_t len = strlen(docs);
    size_t start = (size_t)(hit - docs);
    size_t end = start + hit_len;
    int used;

    if (cap == 0)
        return;
    if (start > 60)
        start -= 60;
    else
        start = 0;
    while (start > 0 && ((unsigned char)docs[start] & 0xC0) == 0x80)
        start--;
    if (end + 60 < len)
        end += 60;
    else
        end = len;
    while (end > start && end < len &&
           ((unsigned char)docs[end] & 0xC0) == 0x80)
        end--;
    used = _snprintf(out, cap, "%s%.*s%s", start > 0 ? "..." : "",
                     (int)(end - start), docs + start, end < len ? "..." : "");
    if (used < 0 || (size_t)used >= cap)
        out[cap - 1] = 0;
}

/* `help`: what the syntax cache knows. No argument lists every cached
 * command; a command shows its usage line, options and cached help text;
 * any other text searches names, usage lines, options and help text, one
 * word at a time (all words must match) and shows where each hit was. */
static void print_help(sink *out, const char *argument)
{
    const char *text = skip_space(argument);
    size_t word = token_length(text);
    char name[RICE_SYNTAX_NAME];
    size_t i;
    bool found = false;

    if (word >= sizeof(name))
        word = sizeof(name) - 1;
    memcpy(name, text, word);
    name[word] = 0;

    EnterCriticalSection(&syntax_lock);
    for (i = 0; i < syntax_count; i++) {
        const syntax_entry *entry = &syntax_cache[i];
        bool exact;
        bool match;

        if (entry->state != 2)
            continue;
        exact = word != 0 && _stricmp(entry->name, name) == 0;
        if (word == 0)
            match = entry->syntax[0] != 0;
        else if (exact)
            match = true;
        else
            match = help_entry_matches(entry, text);
        if (!match)
            continue;
        found = true;
        if (word == 0) {
            sink_printf(out, "%-18s %s\r\n", entry->name, entry->syntax);
            continue;
        }
        sink_printf(out, "%s\r\n", entry->name);
        if (entry->syntax[0])
            sink_printf(out, "  %s\r\n", entry->syntax);
        if (entry->flags[0])
            sink_printf(out, "  options: %s\r\n", entry->flags);
        if (!entry->docs[0])
            continue;
        if (exact) {
            sink_printf(out, "  %s\r\n", entry->docs);
        } else {
            const char *at = text;

            while (*at) {
                const char *start;
                const char *hit;
                size_t len;
                char snippet[256];

                while (*at == ' ' || *at == '\t')
                    at++;
                if (!*at)
                    break;
                start = at;
                while (*at && *at != ' ' && *at != '\t')
                    at++;
                len = (size_t)(at - start);
                hit = word_in_text(entry->docs, start, len);
                if (hit) {
                    help_snippet(entry->docs, hit, len, snippet,
                                 sizeof(snippet));
                    sink_printf(out, "  %s\r\n", snippet);
                    break;
                }
            }
        }
    }
    LeaveCriticalSection(&syntax_lock);
    if (!found && word)
        sink_printf(out, "rice: help: nothing cached for \"%s\" - run it once\r\n",
                    name);
    else if (!found)
        sink_printf(out, "rice: help: nothing cached yet\r\n");
}

static int dispatch(sink *out, const char *line)
{
    const char *text = skip_space(line);
    size_t word = token_length(text);
    shell_kind kind;
    bool force_tty = false;
    bool explicit_shell = false;

    if (!*text)
        return 0;

    if (_stricmp(text, "exit") == 0 || _stricmp(text, "quit") == 0)
        return RICE_ROUTER_EXIT;
    if (_stricmp(text, "cls") == 0 || _stricmp(text, "clear") == 0) {
        sink_write(out, "\x1b[2J\x1b[3J\x1b[H");
        return 0;
    }
    if (token_matches(text, word, "help")) {
        print_help(out, text + word);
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
        explicit_shell = true;
    } else if (starts_with_ci(text, "pwsh:")) {
        kind = SHELL_PWSH;
        text = skip_space(text + 5);
        explicit_shell = true;
    } else if (starts_with_ci(text, "ps:")) {
        kind = SHELL_PWSH;
        text = skip_space(text + 3);
        explicit_shell = true;
    } else if (starts_with_ci(text, "tty:")) {
        force_tty = true;
        text = skip_space(text + 4);
        kind = classify(text);
        explicit_shell = true;
    } else {
        kind = classify(text);
    }

    if (!*text)
        return 0;

    /* `set NAME=VALUE` is not a child process: the variable has to outlive
     * the command, so rice applies it to itself and tells pwsh later. */
    if (!explicit_shell) {
        size_t set_word = token_length(text);

        if (token_matches(text, set_word, "set")) {
            int code;

            if (handle_set(out, text + set_word, &code))
                return code;
        }
    }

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
    /* Ctrl+C belongs to the running command, not to rice: the console
     * passes it on, and foreground_ctrl_c stops the command's tree when
     * the user presses it again. */
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        foreground_ctrl_c();
        return TRUE;
    }
    return FALSE;
}

/* "cmd" or "pwsh" (powershell.exe counts as pwsh) for a shell path, NULL
 * for anything else. */
static const char *shell_name(const wchar_t *exe)
{
    const wchar_t *base = wcsrchr(exe, L'\\');

    base = base ? base + 1 : exe;
    if (_wcsicmp(base, L"cmd.exe") == 0)
        return "cmd";
    if (_wcsicmp(base, L"pwsh.exe") == 0 ||
        _wcsicmp(base, L"powershell.exe") == 0)
        return "pwsh";
    return NULL;
}

/* Full path of the shell rice was started from, or empty when the parent
 * is not a shell rice knows (a launcher, make, an IDE task...). */
static void parent_shell_path(wchar_t *exe, size_t cap)
{
    PROCESSENTRY32 entry;
    HANDLE snap;
    DWORD self = GetCurrentProcessId();
    DWORD parent = 0;

    exe[0] = 0;
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return;
    ZeroMemory(&entry, sizeof(entry));
    entry.dwSize = sizeof(entry);
    if (Process32First(snap, &entry)) {
        do {
            if (entry.th32ProcessID == self) {
                parent = entry.th32ParentProcessID;
                break;
            }
        } while (Process32Next(snap, &entry));
    }
    CloseHandle(snap);
    if (parent) {
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                     parent);

        if (process) {
            DWORD size = (DWORD)cap;

            if (!QueryFullProcessImageNameW(process, 0, exe, &size))
                exe[0] = 0;
            CloseHandle(process);
        }
    }
    if (exe[0] && !shell_name(exe))
        exe[0] = 0;
}

/* Shell wrappers (rice.cmd, rice.ps1) set RICE_CWD_FILE and change the
 * caller's directory themselves: a child cannot do it, but the wrapper
 * runs in the caller's shell. Rice just reports where it ended. True when
 * the file was written, so the nested-shell fallback is skipped. */
static bool report_cwd_for_wrapper(void)
{
    wchar_t file[1024];
    wchar_t cwd[1024];
    char utf8[4096];
    FILE *out;
    DWORD got = GetEnvironmentVariableW(L"RICE_CWD_FILE", file,
                                        RICE_ARRAY_LEN(file));

    if (got == 0 || got >= RICE_ARRAY_LEN(file))
        return false;
    if (!GetCurrentDirectoryW(RICE_ARRAY_LEN(cwd), cwd) ||
        !utf8_from_wide_buf(cwd, utf8, sizeof(utf8)))
        return false;
    out = _wfopen(file, L"wb");
    if (!out)
        return false;
    fputs(utf8, out);
    fputc('\n', out);
    fclose(out);
    return true;
}

/* Fallback when no shell can be restarted: the user applies the line. */
static void print_exit_hint(sink *out, const wchar_t *start)
{
    wchar_t now[1024];
    wchar_t exe[1024];
    char utf8[4096];
    const char *shell;

    if (!start[0] || !GetCurrentDirectoryW(RICE_ARRAY_LEN(now), now))
        return;
    if (_wcsicmp(now, start) == 0)
        return;
    if (!utf8_from_wide_buf(now, utf8, sizeof(utf8)))
        return;
    parent_shell_path(exe, RICE_ARRAY_LEN(exe));
    shell = exe[0] ? shell_name(exe) : NULL;
    sink_printf(out, "\x1b[2mrice: left in %s\x1b[0m\r\n", utf8);
    if (!shell || strcmp(shell, "cmd") == 0)
        sink_printf(out, "\x1b[2m  cd /d \"%s\"\x1b[0m\r\n", utf8);
    if (!shell || strcmp(shell, "pwsh") == 0)
        sink_printf(out, "\x1b[2m  Set-Location -LiteralPath \"%s\"\x1b[0m\r\n",
                    utf8);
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

int rice_router_run(rice_console *console, bool banner)
{
    sink out = { console, NULL, 0, true };
    size_t line_max = (size_t)router_cfg()->line_max;
    char *line = malloc(line_max);
    wchar_t start_cwd[1024];

    if (!line)
        return 1;
    if (!GetCurrentDirectoryW(RICE_ARRAY_LEN(start_cwd), start_cwd))
        start_cwd[0] = 0;
    history_load();
    usage_load();
    syntax_load();
    syntax_seed();
    transitions_load();
    foreground_lock_init();
    SetConsoleCtrlHandler(router_ctrl_handler, TRUE);
    if (banner)
        sink_printf(&out,
                    "\x1b[2mrice %s \xc2\xb7 cmd + pwsh \xc2\xb7 exit to leave\x1b[0m\r\n",
                    RICE_VERSION_STRING);

    for (;;) {
        char prompt[4096];
        int len;

        /* Another rice instance may have appended to the shared history. */
        history_reload();
        if (out.last && out.last != '\n')
            sink_write(&out, "\r\n");
        print_prompt(&out, prompt, sizeof(prompt));
        /* Children may change the cursor; every prompt sets it back. */
        sink_printf(&out, "\x1b[%d q", cursor_style_param());

        len = read_line(&out, console, prompt, line, line_max);
        if (len < 0)
            break;
        if (len == 0)
            continue;
        usage_record(line, (size_t)len);

        {
            DWORD began = GetTickCount();
            int code = dispatch(&out, line);
            bool ok = code == 0;

            /* What the prompt format may show next time. */
            router_last_ms = GetTickCount() - began;
            _snprintf(router_last_exit, sizeof(router_last_exit), "%d", code);

            /* The command exists now: queue its usage probe in the
             * background so the next line can show the hint, and remember
             * what followed what. */
            if (code != RICE_ROUTER_EXIT) {
                syntax_note(line, (size_t)len);
                transitions_record(line, (size_t)len);
            }

            /* Failed lines stay recallable (Up/Down) but are marked so they
             * are never suggested again. */
            if (code != RICE_ROUTER_EXIT) {
                if (router_history_add(line, (size_t)len, ok))
                    history_append(line, (size_t)len, ok);
            }
            if (code == RICE_ROUTER_EXIT)
                break;
            if (code > 0)
                sink_printf(&out, "\x1b[2m(exit %d)\x1b[0m\r\n", code);
        }
    }

    session_close();
    syntax_shutdown();
    /* The submitted line already ended with a newline; only finish the row
     * when something was printed without one. */
    if (rice_console_column(console) > 0)
        sink_write(&out, "\r\n");
    /* The wrappers move the caller's shell; a direct run only gets the
     * hint. Never start a nested shell: `exit` must exit. */
    if (!report_cwd_for_wrapper())
        print_exit_hint(&out, start_cwd);
    SetConsoleCtrlHandler(router_ctrl_handler, FALSE);
    free(line);
    return 0;
}
