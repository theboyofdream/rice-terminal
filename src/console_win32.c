#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN

#include "rice/console.h"

#include <windows.h>

#include <stdlib.h>

struct rice_console {
    HANDLE in;
    HANDLE out;
    bool in_owned;
    bool out_owned;
    bool out_is_console;
    DWORD in_mode;
    DWORD out_mode;
    /* Modes rice applies while it owns the terminal; restored after a child
     * that needs the console itself (node, python, ssh, ...) exits. */
    DWORD rice_in_mode;
    DWORD rice_out_mode;
    UINT in_codepage;
    rice_console_mode mode;

    /* Optional journal tee (see console.h). */
    rice_console_journal_fn journal;
    void *journal_user;

    /* Incremental UTF-8 -> UTF-16 state, so split codepoints survive. */
    uint32_t codepoint;
    int remaining;
};

void rice_console_set_journal(rice_console *console,
                              rice_console_journal_fn fn, void *user)
{
    if (!console)
        return;
    console->journal = fn;
    console->journal_user = user;
}

static void write_wide(rice_console *console, const wchar_t *text, size_t len)
{
    DWORD written = 0;

    if (len)
        WriteConsoleW(console->out, text, (DWORD)len, &written, NULL);
}

void rice_console_write(rice_console *console, const char *data, size_t len)
{
    wchar_t buf[1024];
    size_t used = 0;
    size_t i;

    if (!console)
        return;

    if (console->journal)
        console->journal(console->journal_user, false, data, len);

    /* Under ConPTY (and when stdout is redirected) the output handle is a
     * pipe: it already speaks UTF-8, so write the bytes through. */
    if (!console->out_is_console) {
        DWORD written = 0;

        while (len > 0) {
            DWORD chunk = len > 65536 ? 65536 : (DWORD)len;

            if (!WriteFile(console->out, data, chunk, &written, NULL) || written == 0)
                break;
            data += written;
            len -= written;
        }
        return;
    }

    for (i = 0; i < len; i++) {
        unsigned char byte = (unsigned char)data[i];
        uint32_t cp;

        if (used + 2 > RICE_ARRAY_LEN(buf)) {
            write_wide(console, buf, used);
            used = 0;
        }

        if (console->remaining > 0) {
            if ((byte & 0xC0) != 0x80) {
                console->remaining = 0;
                buf[used++] = 0xFFFD;
                i--; /* reprocess this byte as a fresh lead */
                continue;
            }
            console->codepoint = (console->codepoint << 6) | (byte & 0x3F);
            if (--console->remaining > 0)
                continue;
            cp = console->codepoint;
            if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
                cp = 0xFFFD;
        } else if (byte < 0x80) {
            cp = byte;
        } else if ((byte & 0xE0) == 0xC0) {
            console->codepoint = byte & 0x1F;
            console->remaining = 1;
            continue;
        } else if ((byte & 0xF0) == 0xE0) {
            console->codepoint = byte & 0x0F;
            console->remaining = 2;
            continue;
        } else if ((byte & 0xF8) == 0xF0) {
            console->codepoint = byte & 0x07;
            console->remaining = 3;
            continue;
        } else {
            cp = 0xFFFD;
        }

        if (cp >= 0x10000) {
            cp -= 0x10000;
            buf[used++] = (wchar_t)(0xD800 + (cp >> 10));
            buf[used++] = (wchar_t)(0xDC00 + (cp & 0x3FF));
        } else {
            buf[used++] = (wchar_t)cp;
        }
    }

    write_wide(console, buf, used);
}

static HANDLE open_console_device(const wchar_t *name)
{
    return CreateFileW(name, GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                       OPEN_EXISTING, 0, NULL);
}

rice_console *rice_console_open(rice_console_mode mode, bool interactive)
{
    rice_console *console;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD in_mode = 0, out_mode = 0;
    bool in_owned = false, out_owned = false;
    bool in_is_console = GetConsoleMode(in, &in_mode) != 0;
    bool out_is_console = GetConsoleMode(out, &out_mode) != 0;

    if (!interactive) {
        /* -x / -c: honour redirection, so only run when both standard
         * handles are really consoles; otherwise the caller prints through
         * stdout/stderr itself. */
        if (!in_is_console || !out_is_console)
            return NULL;
    } else {
        if (!in_is_console && GetFileType(in) == FILE_TYPE_CHAR) {
            /* ConPTY hands the child pty handles instead of console handles,
             * but the terminal itself is still reachable through CONIN$.
             * Adopt it so line input, echo and Ctrl+C work. */
            HANDLE conin = open_console_device(L"CONIN$");
            DWORD console_mode = 0;

            if (conin != INVALID_HANDLE_VALUE && GetConsoleMode(conin, &console_mode)) {
                in = conin;
                in_mode = console_mode;
                in_owned = true;
                in_is_console = true;
                SetStdHandle(STD_INPUT_HANDLE, in);
            } else if (conin != INVALID_HANDLE_VALUE) {
                CloseHandle(conin);
            }
        }
        if (!in_is_console)
            return NULL;

        /* Interactive output belongs on the terminal even when ConPTY gave
         * us a pipe: CONOUT$ keeps rice's writes and the child's output in
         * order and lets attached programs see a real console. */
        if (!out_is_console) {
            HANDLE conout = open_console_device(L"CONOUT$");
            DWORD console_mode = 0;

            if (conout != INVALID_HANDLE_VALUE && GetConsoleMode(conout, &console_mode)) {
                out = conout;
                out_mode = console_mode;
                out_owned = true;
                out_is_console = true;
                SetStdHandle(STD_OUTPUT_HANDLE, out);
            } else if (conout != INVALID_HANDLE_VALUE) {
                CloseHandle(conout);
            }
        }
    }

    console = calloc(1, sizeof(*console));
    if (!console) {
        if (in_owned)
            CloseHandle(in);
        if (out_owned)
            CloseHandle(out);
        return NULL;
    }

    console->in = in;
    console->out = out;
    console->in_owned = in_owned;
    console->out_owned = out_owned;
    console->out_is_console = out_is_console;
    console->in_mode = in_mode;
    console->out_mode = out_mode;
    console->mode = mode;

    /* Input is read as bytes; keep it UTF-8 for both the child shell and
     * the router. */
    console->in_codepage = GetConsoleCP();
    SetConsoleCP(CP_UTF8);

    console->rice_out_mode = out_mode | ENABLE_PROCESSED_OUTPUT |
                             ENABLE_VIRTUAL_TERMINAL_PROCESSING |
                             ENABLE_WRAP_AT_EOL_OUTPUT;
    if (out_is_console)
        SetConsoleMode(out, console->rice_out_mode);

    if (mode == RICE_CONSOLE_LINE) {
        DWORD line_mode = ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT |
                          ENABLE_PROCESSED_INPUT | ENABLE_INSERT_MODE |
                          ENABLE_EXTENDED_FLAGS;
        DWORD raw_in = in_mode & ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT |
                                   ENABLE_PROCESSED_INPUT | ENABLE_MOUSE_INPUT |
                                   ENABLE_INSERT_MODE | ENABLE_QUICK_EDIT_MODE);

        if (SetConsoleMode(in, line_mode)) {
            console->rice_in_mode = line_mode;
        } else {
            raw_in |= ENABLE_EXTENDED_FLAGS;
            SetConsoleMode(in, raw_in);
            console->rice_in_mode = raw_in;
            console->mode = RICE_CONSOLE_RAW;
        }
    } else {
        /* QuickEdit stays as the window had it: mouse selection and
         * right-click copy/paste are the console's clipboard, and rice
         * does not use mouse events. */
        DWORD raw_in = in_mode & ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT |
                                   ENABLE_PROCESSED_INPUT | ENABLE_MOUSE_INPUT |
                                   ENABLE_INSERT_MODE);

        raw_in |= ENABLE_EXTENDED_FLAGS;
        if (SetConsoleMode(in, raw_in | ENABLE_VIRTUAL_TERMINAL_INPUT)) {
            console->rice_in_mode = raw_in | ENABLE_VIRTUAL_TERMINAL_INPUT;
        } else {
            SetConsoleMode(in, raw_in);
            console->rice_in_mode = raw_in;
        }
    }

    return console;
}

void rice_console_suspend(rice_console *console)
{
    if (!console)
        return;
    /* A real terminal keeps VT processing on; the child expects it. */
    if (console->out_is_console)
        SetConsoleMode(console->out, console->out_mode | ENABLE_PROCESSED_OUTPUT |
                                         ENABLE_VIRTUAL_TERMINAL_PROCESSING |
                                         ENABLE_WRAP_AT_EOL_OUTPUT);
    SetConsoleMode(console->in, console->in_mode);
}

void rice_console_resume(rice_console *console)
{
    if (!console)
        return;
    SetConsoleMode(console->in, console->rice_in_mode);
    if (console->out_is_console)
        SetConsoleMode(console->out, console->rice_out_mode);
}

int rice_console_column(rice_console *console)
{
    CONSOLE_SCREEN_BUFFER_INFO info;

    if (!console || !console->out_is_console ||
        !GetConsoleScreenBufferInfo(console->out, &info))
        return 0;
    return (int)info.dwCursorPosition.X;
}

bool rice_console_position(rice_console *console, int *col, int *row)
{
    CONSOLE_SCREEN_BUFFER_INFO info;

    if (!console || !console->out_is_console ||
        !GetConsoleScreenBufferInfo(console->out, &info))
        return false;
    if (col)
        *col = info.dwCursorPosition.X;
    if (row)
        *row = info.dwCursorPosition.Y - info.srWindow.Top;
    return true;
}

void rice_console_close(rice_console *console)
{
    static const char reset[] = "\x1b[0m\x1b[?25h\x1b[?1049l";

    if (!console)
        return;

    /* Escape sequences belong to a terminal, not to a redirected pipe. The
     * final newline only when the cursor is mid-row: the router's prompt
     * already ended its line, and an extra blank line per exit adds up. */
    if (console->out_is_console) {
        rice_console_write(console, reset, sizeof(reset) - 1);
        if (rice_console_column(console) > 0)
            rice_console_write(console, "\r\n", 2);
    }
    SetConsoleMode(console->in, console->in_mode);
    if (console->out_is_console)
        SetConsoleMode(console->out, console->out_mode);
    if (console->in_codepage)
        SetConsoleCP(console->in_codepage);
    if (console->in_owned)
        CloseHandle(console->in);
    if (console->out_owned)
        CloseHandle(console->out);
    free(console);
}

int rice_console_read(rice_console *console, char *buf, size_t cap, int timeout_ms)
{
    DWORD got = 0;

    if (!console)
        return -1;
    if (WaitForSingleObject(console->in, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms) !=
        WAIT_OBJECT_0)
        return 0;
    if (!ReadFile(console->in, buf, (DWORD)cap, &got, NULL))
        return -1;
    if (got && console->journal)
        console->journal(console->journal_user, true, buf, got);
    return (int)got;
}

bool rice_console_size(rice_console *console, int *cols, int *rows)
{
    CONSOLE_SCREEN_BUFFER_INFO info;

    if (!console || !console->out_is_console ||
        !GetConsoleScreenBufferInfo(console->out, &info))
        return false;
    *cols = info.srWindow.Right - info.srWindow.Left + 1;
    *rows = info.srWindow.Bottom - info.srWindow.Top + 1;
    return true;
}

int rice_console_ctrl_c_pending(rice_console *console)
{
    INPUT_RECORD records[32];
    DWORD got = 0;
    DWORD i;
    int presses = 0;

    if (!console ||
        !PeekConsoleInputW(console->in, records,
                           (DWORD)(sizeof(records) / sizeof(records[0])),
                           &got))
        return 0;
    for (i = 0; i < got; i++) {
        const KEY_EVENT_RECORD *key;

        if (records[i].EventType != KEY_EVENT)
            continue;
        key = &records[i].Event.KeyEvent;
        if (!key->bKeyDown)
            continue;
        /* A real console sets the key code and the ctrl state; ConPTY only
         * synthesizes the ETX character. Either one is Ctrl+C. */
        if (key->uChar.UnicodeChar != 0x03 &&
            !(key->wVirtualKeyCode == 'C' &&
              (key->dwControlKeyState &
               (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED))))
            continue;
        presses++;
    }
    return presses;
}

bool rice_console_adopted(rice_console *console)
{
    return console && console->in_owned;
}

void rice_console_flush_input(rice_console *console)
{
    if (console && console->in)
        FlushConsoleInputBuffer(console->in);
}
