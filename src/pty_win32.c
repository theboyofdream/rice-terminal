#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN

#include "rice/pty.h"

#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifndef PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE
#define PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE \
    ProcThreadAttributeValue(ProcThreadAttributePseudoConsole, FALSE, TRUE, FALSE)
#endif

struct rice_pty {
    HPCON hpc;
    HANDLE in_write;
    HANDLE out_read;
    HANDLE process;
    HANDLE reader;
    DWORD pid;
    volatile LONG cancelled;
    rice_pty_output_fn on_output;
    void *user;
};

static wchar_t *widen(const char *utf8)
{
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    wchar_t *wide;

    if (len <= 0)
        return NULL;
    wide = malloc((size_t)len * sizeof(*wide));
    if (!wide)
        return NULL;
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide, len);
    return wide;
}

static wchar_t *default_shell(void)
{
    DWORD len = GetEnvironmentVariableW(L"COMSPEC", NULL, 0);
    wchar_t *shell;

    if (len == 0)
        return widen("cmd.exe");
    shell = malloc((size_t)len * sizeof(*shell));
    if (!shell)
        return NULL;
    if (GetEnvironmentVariableW(L"COMSPEC", shell, len) == 0) {
        free(shell);
        return widen("cmd.exe");
    }
    return shell;
}

/* cmd wants /c, PowerShell wants -Command. */
static const wchar_t *command_flag(const wchar_t *shell)
{
    const wchar_t *base = wcsrchr(shell, L'\\');

    base = base ? base + 1 : shell;
    if (_wcsicmp(base, L"powershell.exe") == 0 || _wcsicmp(base, L"pwsh.exe") == 0)
        return L"-Command";
    return L"/c";
}

static wchar_t *build_command_line(const wchar_t *shell, const char *command)
{
    wchar_t *wide_command = NULL;
    wchar_t *line;
    size_t cap = wcslen(shell) + 32;

    if (command && *command) {
        wide_command = widen(command);
        if (!wide_command)
            return NULL;
    }

    if (wide_command)
        cap += wcslen(wide_command) + wcslen(command_flag(shell)) + 4;

    line = malloc(cap * sizeof(*line));
    if (!line) {
        free(wide_command);
        return NULL;
    }

    if (wide_command)
        swprintf(line, cap, L"\"%ls\" %ls %ls", shell, command_flag(shell), wide_command);
    else
        swprintf(line, cap, L"\"%ls\"", shell);

    free(wide_command);
    return line;
}

static DWORD WINAPI reader_main(void *param)
{
    rice_pty *pty = param;
    char buf[16384];
    int idle;

    for (;;) {
        DWORD got = 0;

        if (!ReadFile(pty->out_read, buf, sizeof(buf), &got, NULL) || got == 0)
            break;
        pty->on_output(pty->user, buf, got);
    }

    /* ConPTY keeps the output pipe open after the client exits, so the
     * reader is cancelled once the process is gone. Drain what is still
     * buffered before reporting end of stream. */
    for (idle = 0; idle < 8;) {
        DWORD avail = 0;
        DWORD got = 0;
        DWORD want;

        if (!PeekNamedPipe(pty->out_read, NULL, 0, NULL, &avail, NULL))
            break;
        if (avail == 0) {
            Sleep(2);
            idle++;
            continue;
        }
        want = avail < sizeof(buf) ? avail : (DWORD)sizeof(buf);
        if (!ReadFile(pty->out_read, buf, want, &got, NULL) || got == 0)
            break;
        pty->on_output(pty->user, buf, got);
        idle = 0;
    }

    pty->on_output(pty->user, NULL, 0);
    return 0;
}

rice_pty *rice_pty_spawn(const rice_pty_options *options)
{
    SECURITY_ATTRIBUTES inherit = { sizeof(inherit), NULL, TRUE };
    STARTUPINFOEXW startup;
    PROCESS_INFORMATION process;
    rice_pty *pty;
    wchar_t *shell = NULL;
    wchar_t *line = NULL;
    HANDLE in_read = NULL, in_write = NULL;
    HANDLE out_read = NULL, out_write = NULL;
    HPCON hpc = NULL;
    COORD size;
    BOOL started;

    if (!options || !options->on_output || options->cols <= 0 || options->rows <= 0)
        return NULL;

    ZeroMemory(&startup, sizeof(startup));
    startup.StartupInfo.cb = sizeof(startup);

    if (options->command_line) {
        size_t len = wcslen(options->command_line) + 1;

        line = malloc(len * sizeof(*line));
        if (!line)
            return NULL;
        wcscpy(line, options->command_line);
    } else {
        shell = options->shell ? widen(options->shell) : default_shell();
        if (!shell)
            return NULL;

        line = build_command_line(shell, options->command);
        free(shell);
        if (!line)
            return NULL;
    }

    if (!CreatePipe(&in_read, &in_write, &inherit, 0))
        goto fail;
    if (!CreatePipe(&out_read, &out_write, &inherit, 0))
        goto fail;

    size.X = (SHORT)RICE_MIN(options->cols, 32767);
    size.Y = (SHORT)RICE_MIN(options->rows, 32767);
    if (FAILED(CreatePseudoConsole(size, in_read, out_write, 0, &hpc)))
        goto fail;

    {
        SIZE_T bytes = 0;

        InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
        startup.lpAttributeList = malloc(bytes);
        if (!startup.lpAttributeList)
            goto fail;
        if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes))
            goto fail;
        if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0,
                                       PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                       hpc, sizeof(hpc), NULL, NULL))
            goto fail;
    }

    ZeroMemory(&process, sizeof(process));
    started = CreateProcessW(NULL, line, NULL, NULL, FALSE,
                             EXTENDED_STARTUPINFO_PRESENT, NULL, NULL,
                             &startup.StartupInfo, &process);
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    free(startup.lpAttributeList);
    startup.lpAttributeList = NULL;
    free(line);
    line = NULL;

    if (!started)
        goto fail;

    /* ConPTY duplicated these; ours must go so EOF propagates. */
    CloseHandle(in_read);
    in_read = NULL;
    CloseHandle(out_write);
    out_write = NULL;
    CloseHandle(process.hThread);

    pty = calloc(1, sizeof(*pty));
    if (!pty) {
        TerminateProcess(process.hProcess, 1);
        CloseHandle(process.hProcess);
        ClosePseudoConsole(hpc);
        CloseHandle(in_write);
        CloseHandle(out_read);
        return NULL;
    }

    pty->hpc = hpc;
    pty->in_write = in_write;
    pty->out_read = out_read;
    pty->process = process.hProcess;
    pty->pid = process.dwProcessId;
    pty->on_output = options->on_output;
    pty->user = options->user;

    pty->reader = CreateThread(NULL, 0, reader_main, pty, 0, NULL);
    if (!pty->reader) {
        rice_pty_free(pty);
        return NULL;
    }
    return pty;

fail:
    if (startup.lpAttributeList) {
        DeleteProcThreadAttributeList(startup.lpAttributeList);
        free(startup.lpAttributeList);
    }
    if (in_read)
        CloseHandle(in_read);
    if (in_write)
        CloseHandle(in_write);
    if (out_read)
        CloseHandle(out_read);
    if (out_write)
        CloseHandle(out_write);
    if (hpc)
        ClosePseudoConsole(hpc);
    free(line);
    return NULL;
}

int rice_pty_write(rice_pty *pty, const void *data, size_t len)
{
    const char *bytes = data;
    size_t sent = 0;

    if (!pty || !pty->in_write)
        return -1;

    while (sent < len) {
        DWORD chunk = (DWORD)RICE_MIN(len - sent, (size_t)32768);
        DWORD written = 0;

        if (!WriteFile(pty->in_write, bytes + sent, chunk, &written, NULL) || written == 0)
            return -1;
        sent += written;
    }
    return 0;
}

int rice_pty_resize(rice_pty *pty, int cols, int rows)
{
    COORD size;

    if (!pty || !pty->hpc || cols <= 0 || rows <= 0)
        return -1;
    size.X = (SHORT)RICE_MIN(cols, 32767);
    size.Y = (SHORT)RICE_MIN(rows, 32767);
    return FAILED(ResizePseudoConsole(pty->hpc, size)) ? -1 : 0;
}

bool rice_pty_wait(rice_pty *pty, int *exit_code, int timeout_ms)
{
    DWORD wait = timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms;

    if (!pty || !pty->process)
        return true;
    if (WaitForSingleObject(pty->process, wait) != WAIT_OBJECT_0)
        return false;
    if (exit_code) {
        DWORD code = 0;
        GetExitCodeProcess(pty->process, &code);
        *exit_code = (int)code;
    }
    /* Unblock the reader so it can drain and report end of stream. */
    if (pty->reader && InterlockedExchange(&pty->cancelled, 1) == 0)
        CancelSynchronousIo(pty->reader);
    return true;
}

void rice_pty_free(rice_pty *pty)
{
    if (!pty)
        return;

    if (pty->reader) {
        CancelSynchronousIo(pty->reader);
        WaitForSingleObject(pty->reader, 2000);
        CloseHandle(pty->reader);
    }
    if (pty->in_write)
        CloseHandle(pty->in_write);
    if (pty->out_read)
        CloseHandle(pty->out_read);
    if (pty->hpc)
        ClosePseudoConsole(pty->hpc);
    if (pty->process) {
        WaitForSingleObject(pty->process, 500);
        CloseHandle(pty->process);
    }
    free(pty);
}
