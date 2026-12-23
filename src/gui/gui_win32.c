/* rice-gui - the windowed front end.
 *
 * The router stays the same; this file supplies a terminal for it. Output
 * from commands is parsed into a cell grid by rice/term.h and painted with
 * GDI into an offscreen bitmap. Interactive programs run under ConPTY and
 * exchange bytes with the window.
 */

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN

#include "rice/config.h"
#include "rice/cursor.h"
#include "rice/pty.h"
#include "rice/rice.h"
#include "rice/router.h"
#include "rice/term.h"

#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define APP_OUTPUT (WM_APP + 1)
#define APP_DONE (WM_APP + 2)
#define APP_TTY (WM_APP + 3)

#define GUI_CLASS L"RiceTerminalWindow"
#define GUI_PAD 4
#define GUI_LINE_MAX 4096
#define GUI_HISTORY_MAX 32
#define TIMER_CURSOR 1

#define DEFAULT_BG 0x0C0C0C
#define DEFAULT_FG 0xCCCCCC

#define RGB_BG RGB(12, 12, 12)
#define RGB_FG RGB(204, 204, 204)
#define RGB_CURSOR RGB(204, 204, 204)
#define RGB_SEL_BG RGB(38, 79, 120)
#define RGB_SEL_FG RGB(255, 255, 255)

/* Text zoom, browser style: percentages of the 11 pt default. */
#define GUI_ZOOM_DEFAULT 100
#define GUI_ZOOM_STEP 10
#define GUI_ZOOM_MIN 50
#define GUI_ZOOM_MAX 400

/* Cursor shapes, from config.ini [cursor] shape. */
#define GUI_CURSOR_BLOCK 0
#define GUI_CURSOR_UNDERLINE 1
#define GUI_CURSOR_BAR 2
#define GUI_CURSOR_THICKNESS 2

typedef struct {
    HWND hwnd;
    rice_term *term;

    HFONT font;
    HFONT font_bold;
    HDC mem_dc;
    HBITMAP mem_bitmap;
    HBITMAP mem_old;
    int mem_w, mem_h;
    HBRUSH bg_brush;
    HBRUSH cursor_brush;
    HBRUSH sel_brush;

    int cell_w, cell_h;
    int dpi;
    int zoom;
    int cols, rows;
    volatile LONG shared_cols;
    volatile LONG shared_rows;

    bool ready;
    bool focused;
    bool cursor_on;
    int cursor_shape; /* GUI_CURSOR_* */
    int blink_ms;     /* 0 = steady */
    rice_cursors cursors; /* mouse cursor theme */
    bool closing;
    bool running;
    bool ctrl_down;
    bool shift_down;
    /* A shortcut consumed this keydown; ignore the WM_CHARs it produces so
     * Ctrl+= / Ctrl+- / Ctrl+0 never insert text into the prompt. Cleared by
     * the next WM_KEYDOWN, not by the first character. */
    bool swallow_char;
    volatile LONG raw_input;

    CRITICAL_SECTION out_lock;
    char *out_buf;
    size_t out_len, out_cap;
    bool out_posted;

    CRITICAL_SECTION in_lock;
    char *in_buf;
    size_t in_len, in_cap;

    CRITICAL_SECTION pty_lock;
    rice_pty *pty;

    volatile PVOID child; /* job handle for the running batch command */
    volatile LONG interrupted;

    HANDLE worker;
    rice_router_io io;
    char window_title[256];

    wchar_t line[GUI_LINE_MAX];
    size_t line_len, line_pos;
    wchar_t pending_high;

    char prompt[GUI_LINE_MAX * 2];
    int prompt_x, prompt_y;
    bool prompt_active;

    /* mouse selection, in cell coordinates (inclusive) */
    bool sel_active;
    bool selecting;
    int sel_ax, sel_ay;
    int sel_bx, sel_by;

    /* Lines scrolled back from the live screen; 0 is the bottom. */
    int scroll_offset;

    wchar_t history[GUI_HISTORY_MAX][GUI_LINE_MAX];
    int history_count;
    int history_index;
} gui_app;

/* ---------------------------------------------------------------- */
/* output queue                                                     */
/* ---------------------------------------------------------------- */

static void output_append(gui_app *app, const char *data, size_t len)
{
    bool post = false;

    if (!data || len == 0 || !app)
        return;

    EnterCriticalSection(&app->out_lock);
    if (app->out_len + len > app->out_cap) {
        size_t cap = app->out_cap ? app->out_cap : 8192;
        char *grown;

        while (cap < app->out_len + len)
            cap *= 2;
        grown = realloc(app->out_buf, cap);
        if (grown) {
            app->out_buf = grown;
            app->out_cap = cap;
        }
    }
    if (app->out_len + len <= app->out_cap) {
        memcpy(app->out_buf + app->out_len, data, len);
        app->out_len += len;
    }
    if (!app->out_posted && app->out_len > 0) {
        app->out_posted = true;
        post = true;
    }
    LeaveCriticalSection(&app->out_lock);

    if (post)
        PostMessageW(app->hwnd, APP_OUTPUT, 0, 0);
}

static void input_append(gui_app *app, const char *data, size_t len)
{
    if (!data || len == 0)
        return;

    EnterCriticalSection(&app->in_lock);
    if (app->in_len + len > app->in_cap) {
        size_t cap = app->in_cap ? app->in_cap : 1024;
        char *grown;

        while (cap < app->in_len + len)
            cap *= 2;
        grown = realloc(app->in_buf, cap);
        if (grown) {
            app->in_buf = grown;
            app->in_cap = cap;
        }
    }
    if (app->in_len + len <= app->in_cap) {
        memcpy(app->in_buf + app->in_len, data, len);
        app->in_len += len;
    }
    LeaveCriticalSection(&app->in_lock);
}

static void input_clear(gui_app *app)
{
    EnterCriticalSection(&app->in_lock);
    app->in_len = 0;
    LeaveCriticalSection(&app->in_lock);
}

/* ---------------------------------------------------------------- */
/* router I/O                                                       */
/* ---------------------------------------------------------------- */

static void io_write(void *user, const char *data, size_t len)
{
    output_append(user, data, len);
}

static int io_read(void *user, char *buf, size_t cap, int timeout_ms)
{
    gui_app *app = user;
    DWORD start = GetTickCount();

    for (;;) {
        size_t take = 0;

        EnterCriticalSection(&app->in_lock);
        if (app->in_len > 0) {
            take = app->in_len < cap ? app->in_len : cap;
            memcpy(buf, app->in_buf, take);
            memmove(app->in_buf, app->in_buf + take, app->in_len - take);
            app->in_len -= take;
        }
        LeaveCriticalSection(&app->in_lock);

        if (take > 0)
            return (int)take;
        if (app->closing)
            return -1;
        if (timeout_ms <= 0)
            return 0;
        if (GetTickCount() - start >= (DWORD)timeout_ms)
            return 0;
        Sleep(3);
    }
}

static bool io_size(void *user, int *cols, int *rows)
{
    gui_app *app = user;
    LONG width = InterlockedCompareExchange(&app->shared_cols, 0, 0);
    LONG height = InterlockedCompareExchange(&app->shared_rows, 0, 0);

    if (width <= 0 || height <= 0)
        return false;
    *cols = (int)width;
    *rows = (int)height;
    return true;
}

static void io_tty(void *user, bool interactive)
{
    gui_app *app = user;

    InterlockedExchange(&app->raw_input, interactive ? 1 : 0);
    input_clear(app);
    PostMessageW(app->hwnd, APP_TTY, interactive ? 1 : 0, 0);
}

static void io_attach(void *user, void *pty)
{
    gui_app *app = user;

    EnterCriticalSection(&app->pty_lock);
    app->pty = pty;
    LeaveCriticalSection(&app->pty_lock);
}

static void io_child(void *user, void *job)
{
    gui_app *app = user;

    InterlockedExchangePointer(&app->child, job);
}

/* ---------------------------------------------------------------- */
/* text helpers                                                     */
/* ---------------------------------------------------------------- */

static void feed_text(gui_app *app, const char *text)
{
    if (app->term && text)
        rice_term_feed(app->term, text, strlen(text));
}

static void feed_bytes(gui_app *app, const char *data, size_t len)
{
    if (app->term && len) {
        FILE *f = fopen("C:\\Users\\abhishek.c\\AppData\\Local\\Temp\\opencode\\raw2.bin",
                        "ab");

        if (f) {
            fwrite(data, 1, len, f);
            fclose(f);
        }
        rice_term_feed(app->term, data, len);
    }
}

static size_t wide_to_utf8(const wchar_t *text, int len, char *dst, size_t cap)
{
    int bytes;

    if (cap == 0)
        return 0;
    if (len <= 0) {
        dst[0] = 0;
        return 0;
    }
    bytes = WideCharToMultiByte(CP_UTF8, 0, text, len, dst, (int)cap - 1,
                                NULL, NULL);
    if (bytes < 0)
        bytes = 0;
    dst[bytes] = 0;
    return (size_t)bytes;
}

static wchar_t *clipboard_text(gui_app *app)
{
    HANDLE handle;
    wchar_t *copy = NULL;

    if (!OpenClipboard(app->hwnd))
        return NULL;
    handle = GetClipboardData(CF_UNICODETEXT);
    if (handle) {
        const wchar_t *text = GlobalLock(handle);

        if (text) {
            size_t len = wcslen(text) + 1;

            copy = malloc(len * sizeof(*copy));
            if (copy)
                wcscpy(copy, text);
            GlobalUnlock(handle);
        }
    }
    CloseClipboard();
    return copy;
}

/* ---------------------------------------------------------------- */
/* prompt and line editor                                           */
/* ---------------------------------------------------------------- */

static void gui_show_prompt(gui_app *app);
static void selection_clear(gui_app *app);
static void gui_scroll(gui_app *app, int lines);

static void gui_update_title(gui_app *app)
{
    const char *title = rice_term_title(app->term);

    if (strcmp(title, app->window_title) == 0)
        return;
    strncpy(app->window_title, title, sizeof(app->window_title) - 1);
    app->window_title[sizeof(app->window_title) - 1] = 0;
    if (title[0]) {
        wchar_t wide[256];
        int len = MultiByteToWideChar(CP_UTF8, 0, title, -1, wide,
                                      (int)RICE_ARRAY_LEN(wide));

        if (len > 0)
            SetWindowTextW(app->hwnd, wide);
    } else {
        SetWindowTextW(app->hwnd, L"rice");
    }
}

static void gui_redraw_line(gui_app *app)
{
    char whole[GUI_LINE_MAX * 2];
    char prefix[GUI_LINE_MAX * 2];
    char seq[64];
    int scroll_before, scroll_after, suffix;
    int end_x, end_y, linear, target_x, target_y;

    if (!app->prompt_active || !app->term)
        return;

    wide_to_utf8(app->line, (int)app->line_len, whole, sizeof(whole));
    wide_to_utf8(app->line, (int)app->line_pos, prefix, sizeof(prefix));

    scroll_before = rice_term_scroll_count(app->term);
    snprintf(seq, sizeof(seq), "\x1b[%d;%dH", app->prompt_y + 1,
             app->prompt_x + 1);
    feed_text(app, seq);
    feed_text(app, "\x1b[36m");
    feed_text(app, app->prompt);
    feed_text(app, "\x1b[0m");
    feed_text(app, whole);
    feed_text(app, "\x1b[J");

    scroll_after = rice_term_scroll_count(app->term);
    if (scroll_after > scroll_before) {
        app->prompt_y -= scroll_after - scroll_before;
        if (app->prompt_y < 0)
            app->prompt_y = 0;
    }

    end_x = rice_term_cursor_x(app->term);
    end_y = rice_term_cursor_y(app->term);
    suffix = rice_text_width(whole, strlen(whole)) -
             rice_text_width(prefix, strlen(prefix));
    linear = end_y * app->cols + end_x - suffix;
    if (linear < 0)
        linear = 0;
    target_x = linear % app->cols;
    target_y = linear / app->cols;
    snprintf(seq, sizeof(seq), "\x1b[%d;%dH", target_y + 1, target_x + 1);
    feed_text(app, seq);
    InvalidateRect(app->hwnd, NULL, FALSE);
}

static void gui_show_prompt(gui_app *app)
{
    char text[GUI_LINE_MAX * 2];

    if (!app->term)
        return;
    /* A full-screen child (or one killed mid-frame) can leave the cursor in
     * the middle of, or at the start of, its last row. Start the prompt on a
     * clean line instead of writing over those leftovers. */
    if (rice_term_cursor_x(app->term) > 0)
        feed_text(app, "\r\n");
    feed_text(app, "\x1b[K");
    if (!rice_router_prompt_text(text, sizeof(text)))
        strcpy(text, "> ");
    app->scroll_offset = 0;

    app->prompt_x = rice_term_cursor_x(app->term);
    app->prompt_y = rice_term_cursor_y(app->term);
    strncpy(app->prompt, text, sizeof(app->prompt) - 1);
    app->prompt[sizeof(app->prompt) - 1] = 0;

    feed_text(app, "\x1b[36m");
    feed_text(app, text);
    feed_text(app, "\x1b[0m");

    app->line_len = 0;
    app->line_pos = 0;
    app->pending_high = 0;
    app->prompt_active = true;
    app->cursor_on = true;
    InvalidateRect(app->hwnd, NULL, FALSE);
}

static void line_insert_codepoint(gui_app *app, wchar_t ch)
{
    if (app->line_len + 1 >= GUI_LINE_MAX)
        return;
    memmove(app->line + app->line_pos + 1, app->line + app->line_pos,
            (app->line_len - app->line_pos) * sizeof(wchar_t));
    app->line[app->line_pos++] = ch;
    app->line_len++;
    gui_redraw_line(app);
}

static void line_clear(gui_app *app)
{
    app->line_len = 0;
    app->line_pos = 0;
}

static void line_backspace(gui_app *app)
{
    size_t remove = 1;

    if (app->line_pos == 0)
        return;
    if (app->line_pos >= 2 && app->line[app->line_pos - 1] >= 0xDC00 &&
        app->line[app->line_pos - 1] <= 0xDFFF &&
        app->line[app->line_pos - 2] >= 0xD800 &&
        app->line[app->line_pos - 2] <= 0xDBFF)
        remove = 2;
    memmove(app->line + app->line_pos - remove,
            app->line + app->line_pos,
            (app->line_len - app->line_pos) * sizeof(wchar_t));
    app->line_pos -= remove;
    app->line_len -= remove;
    gui_redraw_line(app);
}

static void line_delete(gui_app *app)
{
    size_t remove = 1;

    if (app->line_pos >= app->line_len)
        return;
    if (app->line_pos + 1 < app->line_len &&
        app->line[app->line_pos] >= 0xD800 &&
        app->line[app->line_pos] <= 0xDBFF &&
        app->line[app->line_pos + 1] >= 0xDC00 &&
        app->line[app->line_pos + 1] <= 0xDFFF)
        remove = 2;
    memmove(app->line + app->line_pos,
            app->line + app->line_pos + remove,
            (app->line_len - app->line_pos - remove) * sizeof(wchar_t));
    app->line_len -= remove;
    gui_redraw_line(app);
}

static void line_home(gui_app *app)
{
    app->line_pos = 0;
    gui_redraw_line(app);
}

static void line_end(gui_app *app)
{
    app->line_pos = app->line_len;
    gui_redraw_line(app);
}

static void line_move(gui_app *app, int delta)
{
    size_t next;

    if (delta < 0) {
        size_t step = 1;

        if (app->line_pos >= 2 && app->line[app->line_pos - 1] >= 0xDC00 &&
            app->line[app->line_pos - 1] <= 0xDFFF &&
            app->line[app->line_pos - 2] >= 0xD800 &&
            app->line[app->line_pos - 2] <= 0xDBFF)
            step = 2;
        next = app->line_pos >= step ? app->line_pos - step : 0;
    } else {
        size_t step = 1;

        if (app->line_pos + 1 < app->line_len &&
            app->line[app->line_pos] >= 0xD800 &&
            app->line[app->line_pos] <= 0xDBFF &&
            app->line[app->line_pos + 1] >= 0xDC00 &&
            app->line[app->line_pos + 1] <= 0xDFFF)
            step = 2;
        next = app->line_pos + step <= app->line_len ? app->line_pos + step
                                                     : app->line_len;
    }
    app->line_pos = next;
    gui_redraw_line(app);
}

static void line_delete_word(gui_app *app)
{
    size_t start = app->line_pos;

    while (start > 0 && (app->line[start - 1] == L' ' ||
                         app->line[start - 1] == L'\t'))
        start--;
    while (start > 0 && app->line[start - 1] != L' ' &&
           app->line[start - 1] != L'\t')
        start--;
    memmove(app->line + start, app->line + app->line_pos,
            (app->line_len - app->line_pos) * sizeof(wchar_t));
    app->line_len -= app->line_pos - start;
    app->line_pos = start;
    gui_redraw_line(app);
}

static void line_kill_to_start(gui_app *app)
{
    memmove(app->line, app->line + app->line_pos,
            (app->line_len - app->line_pos) * sizeof(wchar_t));
    app->line_len -= app->line_pos;
    app->line_pos = 0;
    gui_redraw_line(app);
}

static void line_kill_to_end(gui_app *app)
{
    app->line_len = app->line_pos;
    gui_redraw_line(app);
}

static void history_add(gui_app *app)
{
    if (app->line_len == 0 || app->line_len >= GUI_LINE_MAX)
        return;
    if (app->history_count > 0 &&
        wcscmp(app->history[app->history_count - 1], app->line) == 0)
        return;
    if (app->history_count == GUI_HISTORY_MAX) {
        memmove(app->history[0], app->history[1],
                (GUI_HISTORY_MAX - 1) * GUI_LINE_MAX * sizeof(wchar_t));
        app->history_count--;
    }
    memcpy(app->history[app->history_count], app->line,
           (app->line_len + 1) * sizeof(wchar_t));
    app->history_count++;
}

static void history_navigate(gui_app *app, int direction)
{
    if (app->history_count == 0)
        return;
    if (direction < 0) {
        if (app->history_index > 0)
            app->history_index--;
        else
            app->history_index = app->history_count - 1;
    } else {
        if (app->history_index + 1 < app->history_count)
            app->history_index++;
        else {
            app->line_len = 0;
            app->line_pos = 0;
            gui_redraw_line(app);
            return;
        }
    }

    app->line_len = wcslen(app->history[app->history_index]);
    if (app->line_len >= GUI_LINE_MAX)
        app->line_len = GUI_LINE_MAX - 1;
    memcpy(app->line, app->history[app->history_index],
           app->line_len * sizeof(wchar_t));
    app->line[app->line_len] = 0;
    app->line_pos = app->line_len;
    gui_redraw_line(app);
}

static void line_insert_text(gui_app *app, const wchar_t *text)
{
    size_t i = 0;

    while (text[i]) {
        wchar_t ch = text[i++];

        if (ch == L'\r' || ch == L'\n' || ch == L'\t')
            ch = L' ';
        if (ch < 0x20)
            continue;
        if (app->line_len + 1 >= GUI_LINE_MAX)
            break;
        memmove(app->line + app->line_pos + 1, app->line + app->line_pos,
                (app->line_len - app->line_pos) * sizeof(wchar_t));
        app->line[app->line_pos++] = ch;
        app->line_len++;
    }
    gui_redraw_line(app);
}

/* ---------------------------------------------------------------- */
/* command execution                                                */
/* ---------------------------------------------------------------- */

typedef struct {
    gui_app *app;
    char *line;
} command_job;

static DWORD WINAPI worker_main(void *param)
{
    command_job *job = param;
    gui_app *app = job->app;
    int code = rice_router_exec_io(job->line, &app->io, true);

    free(job->line);
    free(job);
    PostMessageW(app->hwnd, APP_DONE, (WPARAM)(LONG_PTR)code, 0);
    return 0;
}

static void gui_submit(gui_app *app)
{
    char *utf8;
    size_t bytes;
    bool started = false;
    command_job *job;

    if (app->pending_high) {
        line_insert_codepoint(app, app->pending_high);
        app->pending_high = 0;
    }
    if (app->line_len == 0) {
        feed_text(app, "\r\n");
        gui_show_prompt(app);
        return;
    }

    bytes = (size_t)WideCharToMultiByte(CP_UTF8, 0, app->line,
                                        (int)app->line_len, NULL, 0, NULL, NULL);
    utf8 = malloc(bytes + 1);
    job = calloc(1, sizeof(*job));
    if (!utf8 || !job) {
        free(utf8);
        free(job);
        feed_text(app, "rice: out of memory\r\n");
        gui_show_prompt(app);
        return;
    }
    WideCharToMultiByte(CP_UTF8, 0, app->line, (int)app->line_len, utf8,
                        (int)bytes, NULL, NULL);
    utf8[bytes] = 0;

    history_add(app);
    app->prompt_active = false;
    app->running = true;
    app->scroll_offset = 0;
    selection_clear(app);
    InterlockedExchange(&app->raw_input, 0);
    input_clear(app);
    feed_text(app, "\r\n");

    job->app = app;
    job->line = utf8;
    app->worker = CreateThread(NULL, 0, worker_main, job, 0, NULL);
    if (app->worker)
        started = true;

    if (!started) {
        free(job->line);
        free(job);
        app->running = false;
        feed_text(app, "rice: cannot start command\r\n");
        gui_show_prompt(app);
        return;
    }

    line_clear(app);
    InvalidateRect(app->hwnd, NULL, FALSE);
}

/* ---------------------------------------------------------------- */
/* keyboard                                                         */
/* ---------------------------------------------------------------- */

static bool key_down(int key)
{
    return (GetKeyState(key) & 0x8000) != 0;
}

/* GetKeyState is authoritative for real keyboards, but posted or injected
 * keys may not reach this thread's queue. Tracking the control key from the
 * messages we do receive keeps shortcuts working either way. */
static bool ctrl_pressed(const gui_app *app)
{
    return app->ctrl_down || key_down(VK_CONTROL);
}

static bool shift_pressed(const gui_app *app)
{
    return app->shift_down || key_down(VK_SHIFT);
}

/* Stops the batch command that is currently running, together with anything
 * it spawned, the way Ctrl+C behaves at a real prompt. */
static void gui_interrupt(gui_app *app)
{
    void *job = InterlockedExchangePointer(&app->child, NULL);

    InterlockedExchange(&app->interrupted, 1);
    if (job)
        TerminateJobObject((HANDLE)job, 130);
}

static void raw_key(gui_app *app, WPARAM key)
{
    bool ctrl = ctrl_pressed(app);
    char data[8];
    int len = 0;
    const char *sequence = NULL;

    if (app->scroll_offset)
        gui_scroll(app, -app->scroll_offset);

    switch (key) {
    case VK_RETURN:
        data[len++] = '\r';
        break;
    case VK_BACK:
        data[len++] = 0x7F;
        break;
    case VK_TAB:
        data[len++] = '\t';
        break;
    case VK_ESCAPE:
        data[len++] = 0x1B;
        break;
    case VK_UP:
        sequence = "\x1b[A";
        break;
    case VK_DOWN:
        sequence = "\x1b[B";
        break;
    case VK_RIGHT:
        sequence = "\x1b[C";
        break;
    case VK_LEFT:
        sequence = "\x1b[D";
        break;
    case VK_HOME:
        sequence = "\x1b[H";
        break;
    case VK_END:
        sequence = "\x1b[F";
        break;
    case VK_INSERT:
        sequence = "\x1b[2~";
        break;
    case VK_DELETE:
        sequence = "\x1b[3~";
        break;
    case VK_PRIOR:
        sequence = "\x1b[5~";
        break;
    case VK_NEXT:
        sequence = "\x1b[6~";
        break;
    default:
        break;
    }

    if (!sequence && len == 0 && ctrl) {
        if (key >= 'A' && key <= 'Z') {
            data[len++] = (char)(key - 'A' + 1);
        } else if (key == VK_SPACE || key == '2') {
            data[len++] = 0;
        } else if (key == VK_OEM_4) {
            data[len++] = 0x1B;
        } else if (key == VK_OEM_5) {
            data[len++] = 0x1C;
        } else if (key == VK_OEM_6) {
            data[len++] = 0x1D;
        } else if (key == VK_OEM_3) {
            data[len++] = 0;
        }
    }

    if (sequence)
        input_append(app, sequence, strlen(sequence));
    else if (len > 0)
        input_append(app, data, (size_t)len);
}

static void gui_paste(gui_app *app)
{
    wchar_t *text = clipboard_text(app);

    if (!text)
        return;
    if (app->raw_input) {
        int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, NULL, 0, NULL, NULL);

        if (bytes > 1) {
            char *utf8 = malloc((size_t)bytes);

            if (utf8) {
                WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, bytes, NULL, NULL);
                input_append(app, utf8, (size_t)bytes - 1);
                free(utf8);
            }
        }
    } else if (!app->running) {
        line_insert_text(app, text);
    }
    free(text);
}

static void line_key(gui_app *app, WPARAM key)
{
    bool ctrl = ctrl_pressed(app);

    if (app->running)
        return;
    if (app->scroll_offset)
        gui_scroll(app, -app->scroll_offset);

    switch (key) {
    case VK_RETURN:
        gui_submit(app);
        break;
    case VK_BACK:
        line_backspace(app);
        break;
    case VK_DELETE:
        line_delete(app);
        break;
    case VK_LEFT:
        line_move(app, -1);
        break;
    case VK_RIGHT:
        line_move(app, 1);
        break;
    case VK_HOME:
        line_home(app);
        break;
    case VK_END:
        line_end(app);
        break;
    case VK_UP:
        history_navigate(app, -1);
        break;
    case VK_DOWN:
        history_navigate(app, 1);
        break;
    default:
        if (!ctrl)
            break;
        switch (key) {
        case 'A':
            line_home(app);
            break;
        case 'E':
            line_end(app);
            break;
        case 'C':
            feed_text(app, "^C\r\n");
            line_clear(app);
            gui_show_prompt(app);
            break;
        case 'D':
            if (app->line_len == 0)
                PostMessageW(app->hwnd, WM_CLOSE, 0, 0);
            break;
        case 'L':
            feed_text(app, "\x1b[2J\x1b[3J\x1b[H");
            app->prompt_active = false;
            line_clear(app);
            gui_show_prompt(app);
            break;
        case 'U':
            line_kill_to_start(app);
            break;
        case 'K':
            line_kill_to_end(app);
            break;
        case 'W':
            line_delete_word(app);
            break;
        case 'V':
            gui_paste(app);
            break;
        default:
            break;
        }
        break;
    }
}

static void gui_char(gui_app *app, wchar_t ch)
{
    /* A shortcut key can produce more than one WM_CHAR (translate runs for
     * both keydown and keyup of a posted key), so stay quiet until the next
     * WM_KEYDOWN clears the flag. */
    if (app->swallow_char)
        return;
    /* Typing means "take me back to the prompt", like a browser's Home. */
    if (app->scroll_offset)
        gui_scroll(app, -app->scroll_offset);
    if (ch >= 0x20 && app->sel_active)
        selection_clear(app);
    if (app->raw_input) {
        char utf8[16];
        int bytes;

        if (ch >= 0xD800 && ch <= 0xDBFF) {
            app->pending_high = ch;
            return;
        }
        if (ch >= 0xDC00 && ch <= 0xDFFF) {
            wchar_t pair[2];

            if (!app->pending_high)
                return;
            pair[0] = app->pending_high;
            pair[1] = ch;
            app->pending_high = 0;
            bytes = WideCharToMultiByte(CP_UTF8, 0, pair, 2, utf8, sizeof(utf8),
                                        NULL, NULL);
            if (bytes > 0)
                input_append(app, utf8, (size_t)bytes);
            return;
        }
        if (app->pending_high) {
            wchar_t lead = app->pending_high;

            app->pending_high = 0;
            bytes = WideCharToMultiByte(CP_UTF8, 0, &lead, 1, utf8, sizeof(utf8),
                                        NULL, NULL);
            if (bytes > 0)
                input_append(app, utf8, (size_t)bytes);
        }
        if (ch < 0x20 || ch == 0x7F)
            return;
        bytes = WideCharToMultiByte(CP_UTF8, 0, &ch, 1, utf8, sizeof(utf8),
                                    NULL, NULL);
        if (bytes > 0)
            input_append(app, utf8, (size_t)bytes);
        return;
    }
    if (app->running)
        return;

    if (ch >= 0xD800 && ch <= 0xDBFF) {
        app->pending_high = ch;
        return;
    }
    if (ch >= 0xDC00 && ch <= 0xDFFF) {
        if (app->pending_high) {
            wchar_t pair[3];

            pair[0] = app->pending_high;
            pair[1] = ch;
            pair[2] = 0;
            app->pending_high = 0;
            line_insert_text(app, pair);
        }
        return;
    }
    if (app->pending_high) {
        line_insert_codepoint(app, app->pending_high);
        app->pending_high = 0;
    }
    if (ch == 0x09) {
        line_insert_text(app, L"    ");
        return;
    }
    if (ch < 0x20 || ch == 0x7F)
        return;
    line_insert_codepoint(app, ch);
}

/* ---------------------------------------------------------------- */
/* rendering                                                        */
/* ---------------------------------------------------------------- */

static int CALLBACK font_enum(const LOGFONTW *lf, const TEXTMETRICW *metrics,
                              DWORD type, LPARAM data)
{
    (void)lf;
    (void)metrics;
    (void)type;
    *(bool *)data = true;
    return 0;
}

static bool font_exists(const wchar_t *name)
{
    LOGFONTW lf;
    HDC dc;
    bool found = false;

    memset(&lf, 0, sizeof(lf));
    lf.lfCharSet = DEFAULT_CHARSET;
    wcsncpy(lf.lfFaceName, name, RICE_ARRAY_LEN(lf.lfFaceName) - 1);
    dc = GetDC(NULL);
    if (!dc)
        return false;
    EnumFontFamiliesExW(dc, &lf, font_enum, (LPARAM)&found, 0);
    ReleaseDC(NULL, dc);
    return found;
}

static void release_fonts(gui_app *app)
{
    if (app->font)
        DeleteObject(app->font);
    if (app->font_bold)
        DeleteObject(app->font_bold);
    app->font = NULL;
    app->font_bold = NULL;
}

static void create_fonts(gui_app *app)
{
    const wchar_t *face = L"Consolas";
    HDC dc;
    HGDIOBJ old;
    TEXTMETRICW metrics;
    SIZE size;
    int height;
    int points;

    release_fonts(app);
    if (font_exists(L"Cascadia Mono"))
        face = L"Cascadia Mono";
    else if (!font_exists(L"Consolas"))
        face = L"Courier New";

    /* Zoom scales the point size, not the pixel height, so the default
     * stays exactly the old font and DPI changes compose with it. */
    points = MulDiv(11 * app->zoom, 1, 100);
    if (points < 3)
        points = 3;
    height = -MulDiv(points, app->dpi, 72);
    if (height > -3)
        height = -3;
    app->font = CreateFontW(height, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_TT_PRECIS,
                            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            FIXED_PITCH | FF_MODERN, face);
    app->font_bold = CreateFontW(height, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_TT_PRECIS,
                                 CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 FIXED_PITCH | FF_MODERN, face);

    dc = GetDC(app->hwnd);
    if (!dc)
        return;
    old = SelectObject(dc, app->font ? app->font : GetStockObject(SYSTEM_FIXED_FONT));
    if (GetTextMetricsW(dc, &metrics)) {
        app->cell_h = metrics.tmHeight + 2;
        if (app->cell_h < 6)
            app->cell_h = 16;
    } else {
        app->cell_h = 16;
    }
    if (GetTextExtentPoint32W(dc, L"M", 1, &size) && size.cx > 0)
        app->cell_w = size.cx;
    else
        app->cell_w = 8;
    SelectObject(dc, old);
    ReleaseDC(app->hwnd, dc);
}

static void release_backbuffer(gui_app *app)
{
    if (app->mem_dc) {
        if (app->mem_old)
            SelectObject(app->mem_dc, app->mem_old);
        DeleteDC(app->mem_dc);
    }
    if (app->mem_bitmap)
        DeleteObject(app->mem_bitmap);
    app->mem_dc = NULL;
    app->mem_bitmap = NULL;
    app->mem_old = NULL;
    app->mem_w = 0;
    app->mem_h = 0;
}

static bool ensure_backbuffer(gui_app *app, int width, int height)
{
    HDC screen;

    if (app->mem_dc && app->mem_w == width && app->mem_h == height)
        return true;
    release_backbuffer(app);

    screen = GetDC(app->hwnd);
    if (!screen)
        return false;
    app->mem_dc = CreateCompatibleDC(screen);
    if (app->mem_dc)
        app->mem_bitmap = CreateCompatibleBitmap(screen, width, height);
    ReleaseDC(app->hwnd, screen);

    if (!app->mem_dc || !app->mem_bitmap) {
        release_backbuffer(app);
        return false;
    }
    app->mem_old = SelectObject(app->mem_dc, app->mem_bitmap);
    app->mem_w = width;
    app->mem_h = height;
    return true;
}

static uint32_t blend_toward(uint32_t fg, uint32_t bg)
{
    uint32_t r = (((fg >> 16) & 0xFF) * 55 + ((bg >> 16) & 0xFF) * 45) / 100;
    uint32_t g = (((fg >> 8) & 0xFF) * 55 + ((bg >> 8) & 0xFF) * 45) / 100;
    uint32_t b = ((fg & 0xFF) * 55 + (bg & 0xFF) * 45) / 100;

    return (r << 16) | (g << 8) | b;
}

static void cell_colours(const rice_term_cell *cell, uint32_t *fg, uint32_t *bg)
{
    uint32_t fore = (cell->flags & RICE_CELL_FG_DEFAULT) ? DEFAULT_FG : cell->fg;
    uint32_t back = (cell->flags & RICE_CELL_BG_DEFAULT) ? DEFAULT_BG : cell->bg;

    if (cell->flags & RICE_CELL_REVERSE) {
        uint32_t swap = fore;

        fore = back;
        back = swap;
    }
    if (cell->flags & RICE_CELL_DIM)
        fore = blend_toward(fore, back);
    *fg = fore;
    *bg = back;
}

static int append_codepoint(wchar_t *dst, uint32_t cp)
{
    if (cp == 0) {
        dst[0] = L' ';
        return 1;
    }
    if (cp > 0x10FFFF)
        cp = 0xFFFD;
    if (cp <= 0xFFFF) {
        dst[0] = (wchar_t)cp;
        return 1;
    }
    cp -= 0x10000;
    dst[0] = (wchar_t)(0xD800 + (cp >> 10));
    dst[1] = (wchar_t)(0xDC00 + (cp & 0x3FF));
    return 2;
}

/* ---------------------------------------------------------------- */
/* selection and clipboard                                          */
/* ---------------------------------------------------------------- */

static void selection_clear(gui_app *app)
{
    if (!app->sel_active && !app->selecting)
        return;
    app->sel_active = false;
    app->selecting = false;
    InvalidateRect(app->hwnd, NULL, FALSE);
}

/* Ordered so that (x0,y0) is the start of the selection. */
static void selection_bounds(const gui_app *app, int *x0, int *y0, int *x1,
                             int *y1)
{
    bool forwards = app->sel_ay < app->sel_by ||
                    (app->sel_ay == app->sel_by && app->sel_ax <= app->sel_bx);

    *x0 = forwards ? app->sel_ax : app->sel_bx;
    *y0 = forwards ? app->sel_ay : app->sel_by;
    *x1 = forwards ? app->sel_bx : app->sel_ax;
    *y1 = forwards ? app->sel_by : app->sel_ay;
}

/* Maps a row of the visible view onto the live grid or the scrollback. */
static const rice_term_cell *view_cell(const gui_app *app, int x, int y)
{
    int history = rice_term_history_lines(app->term);
    int line = history - app->scroll_offset + y;

    if (line < history)
        return rice_term_history_cell_at(app->term, line, x);
    return rice_term_cell_at(app->term, x, line - history);
}

static bool cell_at_point(gui_app *app, int px, int py, int *x, int *y)
{
    int cx, cy;

    if (!app->term || app->cell_w <= 0 || app->cell_h <= 0)
        return false;
    cx = (px - GUI_PAD) / app->cell_w;
    cy = (py - GUI_PAD) / app->cell_h;
    if (cx < 0)
        cx = 0;
    if (cy < 0)
        cy = 0;
    if (cx >= app->cols)
        cx = app->cols - 1;
    if (cy >= app->rows)
        cy = app->rows - 1;
    *x = cx;
    *y = cy;
    return true;
}

static size_t utf8_encode(uint32_t cp, char *out)
{
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static bool text_add(char **buf, size_t *len, size_t *cap, const char *text,
                     size_t count)
{
    if (*len + count + 1 > *cap) {
        size_t size = *cap ? *cap : 256;
        char *grown;

        while (size < *len + count + 1)
            size *= 2;
        grown = realloc(*buf, size);
        if (!grown)
            return false;
        *buf = grown;
        *cap = size;
    }
    memcpy(*buf + *len, text, count);
    *len += count;
    (*buf)[*len] = 0;
    return true;
}

/* The selected cells as UTF-8: one line per row, CRLF between them, trailing
 * blanks trimmed. Wide characters appear once; continuation cells are empty. */
static char *selection_text(gui_app *app, size_t *out_len)
{
    char *out = NULL;
    size_t len = 0, cap = 0;
    size_t row_cap = (size_t)app->cols * 4 + 4;
    char *row = malloc(row_cap);
    int x0, y0, x1, y1, y;

    if (!row)
        return NULL;

    selection_bounds(app, &x0, &y0, &x1, &y1);
    for (y = y0; y <= y1; y++) {
        size_t used = 0;
        int x = y == y0 ? x0 : 0;
        int last = y == y1 ? x1 : app->cols - 1;

        for (; x <= last; x++) {
            const rice_term_cell *cell = view_cell(app, x, y);

            if (!cell || cell->width == 0)
                continue;
            if (cell->codepoint == 0) {
                row[used++] = ' ';
            } else {
                used += utf8_encode(cell->codepoint, row + used);
            }
        }
        while (used > 0 && row[used - 1] == ' ')
            used--;
        if (!text_add(&out, &len, &cap, row, used) ||
            (y < y1 && !text_add(&out, &len, &cap, "\r\n", 2))) {
            free(row);
            free(out);
            return NULL;
        }
    }
    free(row);

    if (!out) {
        out = malloc(1);
        if (out)
            out[0] = 0;
    }
    *out_len = len;
    return out;
}

static void clipboard_put(gui_app *app, const char *utf8, size_t len)
{
    int wide_len = MultiByteToWideChar(CP_UTF8, 0, utf8, (int)len, NULL, 0);
    HGLOBAL handle;
    wchar_t *dst;

    if (wide_len <= 0)
        return;
    handle = GlobalAlloc(GMEM_MOVEABLE,
                         ((size_t)wide_len + 1) * sizeof(wchar_t));
    if (!handle)
        return;
    dst = GlobalLock(handle);
    if (!dst) {
        GlobalFree(handle);
        return;
    }
    MultiByteToWideChar(CP_UTF8, 0, utf8, (int)len, dst, wide_len);
    dst[wide_len] = 0;
    GlobalUnlock(handle);

    if (!OpenClipboard(app->hwnd)) {
        GlobalFree(handle);
        return;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, handle))
        GlobalFree(handle);
    CloseClipboard();
}

static bool selection_copy(gui_app *app)
{
    size_t len = 0;
    char *text;

    if (!app->sel_active)
        return false;
    text = selection_text(app, &len);
    if (!text)
        return false;
    if (len > 0)
        clipboard_put(app, text, len);
    free(text);
    return true;
}

static void paint(gui_app *app, HDC target)
{
    RECT client;
    int width, height;
    wchar_t *text;
    int y;

    GetClientRect(app->hwnd, &client);
    width = client.right - client.left;
    height = client.bottom - client.top;
    if (width <= 0 || height <= 0)
        return;
    if (!ensure_backbuffer(app, width, height))
        return;

    FillRect(app->mem_dc, &client, app->bg_brush);

    if (app->term) {
        int cols = rice_term_cols(app->term);
        int rows = rice_term_rows(app->term);

        text = malloc(((size_t)cols * 2 + 4) * sizeof(*text));
        if (text) {
            SetBkMode(app->mem_dc, TRANSPARENT);
            for (y = 0; y < rows; y++) {
                int x = 0;

                while (x < cols) {
                    const rice_term_cell *cell = view_cell(app, x, y);
                    uint32_t fg, bg;
                    uint16_t flags;
                    int start, used = 0;
                    RECT box;

                    if (!cell || cell->width == 0) {
                        x++;
                        continue;
                    }
                    cell_colours(cell, &fg, &bg);
                    flags = cell->flags;
                    start = x;

                    while (x < cols) {
                        const rice_term_cell *next = view_cell(app, x, y);
                        uint32_t next_fg, next_bg;

                        if (!next || next->width == 0) {
                            x++;
                            continue;
                        }
                        cell_colours(next, &next_fg, &next_bg);
                        if (x > start &&
                            (next_fg != fg || next_bg != bg ||
                             next->flags != flags))
                            break;
                        used += append_codepoint(text + used, next->codepoint);
                        x += next->width;
                    }

                    box.left = GUI_PAD + start * app->cell_w;
                    box.top = GUI_PAD + y * app->cell_h;
                    box.right = GUI_PAD + x * app->cell_w;
                    box.bottom = GUI_PAD + (y + 1) * app->cell_h;

                    SetTextColor(app->mem_dc,
                                 RGB((int)((fg >> 16) & 0xFF),
                                     (int)((fg >> 8) & 0xFF),
                                     (int)(fg & 0xFF)));
                    SetBkColor(app->mem_dc,
                               RGB((int)((bg >> 16) & 0xFF),
                                   (int)((bg >> 8) & 0xFF),
                                   (int)(bg & 0xFF)));
                    SelectObject(app->mem_dc,
                                 (flags & RICE_CELL_BOLD) && app->font_bold
                                     ? app->font_bold
                                     : app->font);
                    ExtTextOutW(app->mem_dc, box.left, box.top,
                                ETO_CLIPPED |
                                    ((bg != DEFAULT_BG) ? ETO_OPAQUE : 0),
                                &box, text, used, NULL);
                    if (flags & RICE_CELL_UNDERLINE) {
                        HBRUSH brush = CreateSolidBrush(
                            RGB((int)((fg >> 16) & 0xFF),
                                (int)((fg >> 8) & 0xFF), (int)(fg & 0xFF)));
                        RECT line;

                        if (brush) {
                            line.left = box.left;
                            line.right = box.right;
                            line.top = box.bottom - 2;
                            line.bottom = box.bottom - 1;
                            FillRect(app->mem_dc, &line, brush);
                            DeleteObject(brush);
                        }
                    }
                }
            }
            free(text);
        }

        /* Highlight after the text so colours of individual cells do not
         * matter: a flat selection colour and white glyphs read the same
         * everywhere. */
        if (app->sel_active && app->sel_brush) {
            int x0, y0, x1, y1, row;

            selection_bounds(app, &x0, &y0, &x1, &y1);
            SetBkMode(app->mem_dc, TRANSPARENT);
            SetTextColor(app->mem_dc, RGB_SEL_FG);
            SelectObject(app->mem_dc, app->font);
            for (row = y0; row <= y1; row++) {
                int first = row == y0 ? x0 : 0;
                int last = row == y1 ? x1 : cols - 1;
                int x;
                RECT area;

                area.left = GUI_PAD + first * app->cell_w;
                area.top = GUI_PAD + row * app->cell_h;
                area.right = GUI_PAD + (last + 1) * app->cell_w;
                area.bottom = area.top + app->cell_h;
                FillRect(app->mem_dc, &area, app->sel_brush);

                for (x = first; x <= last; x++) {
                    const rice_term_cell *cell = view_cell(app, x, row);
                    wchar_t glyph[4];
                    RECT box;
                    int used;

                    if (!cell || cell->width == 0 || cell->codepoint == 0)
                        continue;
                    used = append_codepoint(glyph, cell->codepoint);
                    box = area;
                    box.left = GUI_PAD + x * app->cell_w;
                    box.right = box.left + cell->width * app->cell_w;
                    ExtTextOutW(app->mem_dc, box.left, box.top, ETO_CLIPPED,
                                &box, glyph, used, NULL);
                }
            }
        }

        if (app->scroll_offset == 0 && app->focused && app->cursor_on &&
            rice_term_cursor_visible(app->term)) {
            int cx = rice_term_cursor_x(app->term);
            int cy = rice_term_cursor_y(app->term);
            const rice_term_cell *cell = rice_term_cell_at(app->term, cx, cy);
            int cells = cell && cell->width == 2 ? 2 : 1;
            RECT box;

            box.left = GUI_PAD + cx * app->cell_w;
            box.top = GUI_PAD + cy * app->cell_h;
            box.right = box.left + cells * app->cell_w;
            box.bottom = box.top + app->cell_h;
            if (app->cursor_shape == GUI_CURSOR_BAR)
                box.right = box.left + GUI_CURSOR_THICKNESS;
            else if (app->cursor_shape == GUI_CURSOR_UNDERLINE)
                box.top = box.bottom - GUI_CURSOR_THICKNESS;
            FillRect(app->mem_dc, &box, app->cursor_brush);
            /* Only a block covers the glyph; bar and underline leave it
             * readable as already drawn. */
            if (app->cursor_shape == GUI_CURSOR_BLOCK && cell &&
                cell->codepoint) {
                wchar_t glyph[4];
                int used = append_codepoint(glyph, cell->codepoint);
                uint32_t fg, bg;

                cell_colours(cell, &fg, &bg);
                SetBkMode(app->mem_dc, TRANSPARENT);
                SetTextColor(app->mem_dc,
                             RGB((int)((bg >> 16) & 0xFF),
                                 (int)((bg >> 8) & 0xFF),
                                 (int)(bg & 0xFF)));
                SelectObject(app->mem_dc, app->font);
                ExtTextOutW(app->mem_dc, box.left, box.top, ETO_CLIPPED, &box,
                            glyph, used, NULL);
            }
        }
    }

    {
        BitBlt(target, 0, 0, width, height, app->mem_dc, 0, 0, SRCCOPY);
    }
}

/* ---------------------------------------------------------------- */
/* window plumbing                                                  */
/* ---------------------------------------------------------------- */

static void gui_layout(gui_app *app, bool reprint)
{
    RECT client;
    int width, height, cols, rows;

    /* Cells move under a selection when the grid is re-shaped. */
    app->sel_active = false;
    app->selecting = false;
    GetClientRect(app->hwnd, &client);
    width = client.right - client.left - GUI_PAD * 2;
    height = client.bottom - client.top - GUI_PAD * 2;
    cols = app->cell_w > 0 ? width / app->cell_w : 80;
    rows = app->cell_h > 0 ? height / app->cell_h : 24;
    if (cols < 1)
        cols = 1;
    if (rows < 1)
        rows = 1;
    if (cols > 1000)
        cols = 1000;
    if (rows > 1000)
        rows = 1000;

    if (!app->term)
        app->term = rice_term_new(cols, rows);
    else
        rice_term_resize(app->term, cols, rows);

    app->cols = cols;
    app->rows = rows;
    if (app->scroll_offset > rice_term_history_lines(app->term))
        app->scroll_offset = rice_term_history_lines(app->term);
    InterlockedExchange(&app->shared_cols, cols);
    InterlockedExchange(&app->shared_rows, rows);

    EnterCriticalSection(&app->pty_lock);
    if (app->pty)
        rice_pty_resize(app->pty, cols, rows);
    LeaveCriticalSection(&app->pty_lock);

    if (app->ready && reprint && !app->running) {
        wchar_t saved[GUI_LINE_MAX];
        size_t saved_len = app->line_len;
        size_t saved_pos = app->line_pos;
        char seq[32];

        if (saved_len > 0)
            memcpy(saved, app->line, saved_len * sizeof(wchar_t));

        /* The prompt is the last thing on screen, so clearing from its first
         * row removes the old copy (and its wrapped continuation) before the
         * new one is drawn at the re-shaped bottom. */
        if (app->prompt_active) {
            int row = app->prompt_y;

            if (row < 0)
                row = 0;
            if (row > app->rows - 1)
                row = app->rows - 1;
            snprintf(seq, sizeof(seq), "\x1b[%d;1H\x1b[J", row + 1);
            feed_text(app, seq);
        }
        app->prompt_active = false;
        line_clear(app);
        gui_show_prompt(app);

        if (saved_len > 0) {
            memcpy(app->line, saved, saved_len * sizeof(wchar_t));
            app->line_len = saved_len;
            app->line_pos = saved_pos <= saved_len ? saved_pos : saved_len;
            gui_redraw_line(app);
        }
    }
    InvalidateRect(app->hwnd, NULL, FALSE);
}

/* direction: +1 zooms in, -1 out, 0 resets. The grid is re-shaped around the
 * new cell size and the prompt is redrawn, like a browser window resize. */
static void gui_zoom(gui_app *app, int direction)
{
    int zoom;

    if (direction == 0) {
        zoom = GUI_ZOOM_DEFAULT;
    } else {
        zoom = app->zoom + direction * GUI_ZOOM_STEP;
        if (zoom < GUI_ZOOM_MIN)
            zoom = GUI_ZOOM_MIN;
        if (zoom > GUI_ZOOM_MAX)
            zoom = GUI_ZOOM_MAX;
    }
    if (zoom == app->zoom)
        return;

    app->zoom = zoom;
    release_backbuffer(app);
    create_fonts(app);
    gui_layout(app, true);
}

/* Positive `lines` goes back into scrollback, negative towards the live
 * screen. Selection is cleared because the cells under it move. */
static void gui_scroll(gui_app *app, int lines)
{
    int history, offset;
    FILE *log = fopen("C:\\Users\\abhishek.c\\AppData\\Local\\Temp\\opencode\\scroll.log", "a");

    if (log) {
        fprintf(log, "scroll %d history %d rows %d\n", lines,
                app->term ? rice_term_history_lines(app->term) : -1, app->rows);
        fclose(log);
    }
    if (!app->term)
        return;
    history = rice_term_history_lines(app->term);
    offset = app->scroll_offset + lines;
    if (offset < 0)
        offset = 0;
    if (offset > history)
        offset = history;
    if (offset == app->scroll_offset)
        return;
    app->scroll_offset = offset;
    selection_clear(app);
    InvalidateRect(app->hwnd, NULL, FALSE);
}

static void drain_output(gui_app *app)
{
    char *data = NULL;
    size_t len = 0;

    EnterCriticalSection(&app->out_lock);
    data = app->out_buf;
    len = app->out_len;
    app->out_buf = NULL;
    app->out_len = 0;
    app->out_cap = 0;
    app->out_posted = false;
    LeaveCriticalSection(&app->out_lock);

    if (data) {
        int before = rice_term_history_lines(app->term);

        feed_bytes(app, data, len);
        free(data);
        gui_update_title(app);
        /* Reading back through history should not jump when output arrives:
         * keep the view on the same lines unless it was already at the
         * bottom. */
        if (app->scroll_offset > 0 && app->term) {
            app->scroll_offset += rice_term_history_lines(app->term) - before;
            if (app->scroll_offset > rice_term_history_lines(app->term))
                app->scroll_offset = rice_term_history_lines(app->term);
        }
    }
    InvalidateRect(app->hwnd, NULL, FALSE);
}

static void gui_done(gui_app *app, int code)
{
    bool interrupted;

    if (app->worker) {
        WaitForSingleObject(app->worker, 2000);
        CloseHandle(app->worker);
        app->worker = NULL;
    }
    app->running = false;
    InterlockedExchange(&app->raw_input, 0);
    InterlockedExchangePointer(&app->child, NULL);
    interrupted = InterlockedExchange(&app->interrupted, 0) != 0;

    if (code == RICE_ROUTER_EXIT) {
        PostMessageW(app->hwnd, WM_CLOSE, 0, 0);
        return;
    }
    if (interrupted) {
        feed_text(app, "\x1b[2m^C\x1b[0m\r\n");
    } else if (code > 0) {
        char message[64];

        snprintf(message, sizeof(message), "\x1b[2m(exit %d)\x1b[0m\r\n", code);
        feed_text(app, message);
    }
    gui_show_prompt(app);
}

static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam,
                                    LPARAM lparam)
{
    gui_app *app = (gui_app *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    switch (message) {
    case WM_CREATE: {
        CREATESTRUCTW *create = (CREATESTRUCTW *)lparam;

        app = create->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)app);
        app->hwnd = hwnd;
        app->dpi = 96;
        {
            HDC dc = GetDC(NULL);

            if (dc) {
                app->dpi = GetDeviceCaps(dc, LOGPIXELSY);
                ReleaseDC(NULL, dc);
            }
        }
        app->bg_brush = CreateSolidBrush(RGB_BG);
        app->cursor_brush = CreateSolidBrush(RGB_CURSOR);
        app->sel_brush = CreateSolidBrush(RGB_SEL_BG);
        {
            rice_config config;

            rice_config_load(&config);
            app->zoom = config.zoom > 0 ? config.zoom : GUI_ZOOM_DEFAULT;
            app->blink_ms = config.blink_ms;
            if (_stricmp(config.cursor_shape, "underline") == 0)
                app->cursor_shape = GUI_CURSOR_UNDERLINE;
            else if (_stricmp(config.cursor_shape, "bar") == 0 ||
                     _stricmp(config.cursor_shape, "line") == 0)
                app->cursor_shape = GUI_CURSOR_BAR;
            else
                app->cursor_shape = GUI_CURSOR_BLOCK;
        }
        rice_cursors_load(&app->cursors);
        create_fonts(app);
        return 0;
    }
    case WM_SIZE:
        if (app) {
            release_backbuffer(app);
            if (app->ready)
                gui_layout(app, true);
        }
        return 0;
    case WM_DPICHANGED:
        if (app) {
            RECT *suggested = (RECT *)lparam;

            app->dpi = HIWORD(wparam);
            release_backbuffer(app);
            create_fonts(app);
            if (suggested)
                SetWindowPos(hwnd, NULL, suggested->left, suggested->top,
                             suggested->right - suggested->left,
                             suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            if (app->ready)
                gui_layout(app, true);
        }
        return 0;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *info = (MINMAXINFO *)lparam;

        info->ptMinTrackSize.x = 320;
        info->ptMinTrackSize.y = 200;
        return 0;
    }
    case WM_SETFOCUS:
        if (app) {
            app->focused = true;
            app->ctrl_down = false;
            app->shift_down = false;
            app->cursor_on = true;
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    case WM_KILLFOCUS:
        if (app) {
            app->focused = false;
            app->ctrl_down = false;
            app->shift_down = false;
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    case WM_LBUTTONDOWN: {
        int x, y;

        SetFocus(hwnd);
        if (app && cell_at_point(app, (int)(short)LOWORD(lparam),
                                 (int)(short)HIWORD(lparam), &x, &y)) {
            app->sel_ax = x;
            app->sel_ay = y;
            app->sel_bx = x;
            app->sel_by = y;
            app->sel_active = false;
            app->selecting = true;
            SetCapture(hwnd);
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (app && app->selecting) {
            int x, y;

            if (cell_at_point(app, (int)(short)LOWORD(lparam),
                              (int)(short)HIWORD(lparam), &x, &y) &&
                (x != app->sel_bx || y != app->sel_by)) {
                app->sel_bx = x;
                app->sel_by = y;
                app->sel_active = x != app->sel_ax || y != app->sel_ay;
                InvalidateRect(hwnd, NULL, FALSE);
            }
        }
        return 0;
    case WM_LBUTTONUP:
        if (app && app->selecting) {
            int x, y;

            app->selecting = false;
            ReleaseCapture();
            if (cell_at_point(app, (int)(short)LOWORD(lparam),
                              (int)(short)HIWORD(lparam), &x, &y)) {
                app->sel_bx = x;
                app->sel_by = y;
                app->sel_active = x != app->sel_ax || y != app->sel_ay;
            }
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    case WM_CAPTURECHANGED:
        /* Another window took the mouse; stop extending the selection. */
        if (app)
            app->selecting = false;
        return 0;
    case WM_RBUTTONUP:
        /* Right click copies a selection; without one it pastes, like the
         * Windows console. */
        if (app) {
            if (app->sel_active) {
                if (selection_copy(app))
                    selection_clear(app);
            } else if (app->raw_input || !app->running) {
                gui_paste(app);
            }
        }
        return 0;
    case WM_MOUSEWHEEL:
        if (app && ctrl_pressed(app)) {
            gui_zoom(app, GET_WHEEL_DELTA_WPARAM(wparam) > 0 ? 1 : -1);
            return 0;
        }
        if (app) {
            gui_scroll(app, GET_WHEEL_DELTA_WPARAM(wparam) > 0 ? 3 : -3);
            return 0;
        }
        break;
    case WM_KEYDOWN:
        if (app) {
            bool ctrl = ctrl_pressed(app);
            bool shift = shift_pressed(app);

            if (wparam == VK_CONTROL)
                app->ctrl_down = true;
            if (wparam == VK_SHIFT)
                app->shift_down = true;

            /* From here on only this key's own messages are pending. */
            app->swallow_char = false;

            /* Browser-style text zoom: Ctrl+= / Ctrl++ in, Ctrl+- out,
             * Ctrl+0 reset, and Ctrl+wheel below. */
            if (ctrl) {
                if (wparam == VK_OEM_PLUS || wparam == VK_ADD) {
                    app->swallow_char = true;
                    gui_zoom(app, 1);
                    return 0;
                }
                if (wparam == VK_OEM_MINUS || wparam == VK_SUBTRACT) {
                    app->swallow_char = true;
                    gui_zoom(app, -1);
                    return 0;
                }
                if (wparam == '0' || wparam == VK_NUMPAD0) {
                    app->swallow_char = true;
                    gui_zoom(app, 0);
                    return 0;
                }
            }

            /* Copy wins while a selection exists: Ctrl+Shift+C anywhere,
             * Ctrl+C at the prompt, and the old Ctrl+Insert. */
            if (app->sel_active &&
                ((wparam == 'C' && ctrl &&
                  (shift || (!app->raw_input && !app->running))) ||
                 (wparam == VK_INSERT && ctrl))) {
                if (selection_copy(app))
                    selection_clear(app);
                return 0;
            }
            if (wparam == VK_INSERT && shift) {
                gui_paste(app);
                return 0;
            }

            /* Shift+PageUp/PageDown/Home/End walk the scrollback, even while
             * a full-screen child owns the keyboard. */
            if (shift && !ctrl) {
                int history = rice_term_history_lines(app->term);

                if (wparam == VK_PRIOR) {
                    gui_scroll(app, app->rows > 1 ? app->rows - 1 : 1);
                    return 0;
                }
                if (wparam == VK_NEXT) {
                    gui_scroll(app, app->rows > 1 ? -(app->rows - 1) : -1);
                    return 0;
                }
                if (wparam == VK_HOME) {
                    gui_scroll(app, history);
                    return 0;
                }
                if (wparam == VK_END) {
                    gui_scroll(app, -history);
                    return 0;
                }
            }
            if (wparam == VK_ESCAPE && app->sel_active && !app->raw_input) {
                selection_clear(app);
                return 0;
            }

            if (app->raw_input)
                raw_key(app, wparam);
            else if (app->running) {
                if (wparam == 'C' && ctrl)
                    gui_interrupt(app);
            } else
                line_key(app, wparam);
        }
        return 0;
    case WM_KEYUP:
        if (app) {
            if (wparam == VK_CONTROL)
                app->ctrl_down = false;
            if (wparam == VK_SHIFT)
                app->shift_down = false;
        }
        return 0;
    case WM_CHAR:
        if (app)
            gui_char(app, (wchar_t)wparam);
        return 0;
    case WM_PASTE:
        if (app && !app->running)
            gui_paste(app);
        return 0;
    case WM_TIMER:
        if (app && wparam == TIMER_CURSOR) {
            app->cursor_on = !app->cursor_on;
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT paint_info;

        BeginPaint(hwnd, &paint_info);
        if (app)
            paint(app, paint_info.hdc);
        EndPaint(hwnd, &paint_info);
        return 0;
    }
    case WM_PRINTCLIENT:
        if (app)
            paint(app, (HDC)wparam);
        return 0;
    case APP_OUTPUT:
        if (app)
            drain_output(app);
        return 0;
    case APP_DONE:
        if (app) {
            drain_output(app);
            gui_done(app, (int)(LONG_PTR)wparam);
        }
        return 0;
    case APP_TTY:
        if (app) {
            app->pending_high = 0;
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    case WM_CLOSE:
        if (app) {
            if (app->running)
                gui_interrupt(app);
            app->closing = true;
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_SETCURSOR:
        if (app && LOWORD(lparam) == HTCLIENT) {
            HCURSOR cursor = rice_cursors_get(&app->cursors, RICE_CURSOR_TEXT);

            if (!cursor)
                cursor = rice_cursors_get(&app->cursors, RICE_CURSOR_DEFAULT);
            if (cursor) {
                SetCursor(cursor);
                return TRUE;
            }
        } else if (app) {
            /* Resize borders keep the system cursors unless a theme maps
             * one: DefWindowProc below picks the right direction. */
            HCURSOR cursor = rice_cursors_get(&app->cursors, RICE_CURSOR_RESIZE);

            if (cursor && LOWORD(lparam) >= HTLEFT &&
                LOWORD(lparam) <= HTBOTTOMRIGHT) {
                SetCursor(cursor);
                return TRUE;
            }
        }
        break;
    case WM_ACTIVATE:
        /* Config reload without a restart: re-read the theme whenever the
         * window comes back. */
        if (app && LOWORD(wparam) != WA_INACTIVE) {
            SetCursor(NULL);
            rice_cursors_load(&app->cursors);
        }
        break;
    case WM_DESTROY:
        KillTimer(hwnd, TIMER_CURSOR);
        if (app) {
            rice_cursors_free(&app->cursors);
            release_backbuffer(app);
            release_fonts(app);
            if (app->bg_brush)
                DeleteObject(app->bg_brush);
            if (app->cursor_brush)
                DeleteObject(app->cursor_brush);
            if (app->sel_brush)
                DeleteObject(app->sel_brush);
            app->bg_brush = NULL;
            app->cursor_brush = NULL;
            app->sel_brush = NULL;
        }
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous, LPSTR command_line,
                   int show)
{
    gui_app *app;
    WNDCLASSEXW window_class;
    RECT bounds;
    HWND hwnd;
    MSG message;

    (void)previous;
    (void)command_line;

    app = calloc(1, sizeof(*app));
    if (!app)
        return 1;

    SetProcessDPIAware();
    InitializeCriticalSection(&app->out_lock);
    InitializeCriticalSection(&app->in_lock);
    InitializeCriticalSection(&app->pty_lock);

    app->io.user = app;
    app->io.write = io_write;
    app->io.read = io_read;
    app->io.size = io_size;
    app->io.tty = io_tty;
    app->io.attach = io_attach;
    app->io.child = io_child;
    app->cursor_on = true;

    memset(&window_class, 0, sizeof(window_class));
    window_class.cbSize = sizeof(window_class);
    window_class.style = CS_HREDRAW | CS_VREDRAW;
    window_class.lpfnWndProc = window_proc;
    window_class.hInstance = instance;
    window_class.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32513));
    window_class.hbrBackground = NULL;
    window_class.lpszClassName = GUI_CLASS;

    if (!RegisterClassExW(&window_class))
        return 1;

    {
        HDC dc = GetDC(NULL);
        int dpi = 96;
        int width = 1040, height = 660;
        RECT work;

        if (dc) {
            dpi = GetDeviceCaps(dc, LOGPIXELSY);
            ReleaseDC(NULL, dc);
        }
        if (dpi < 96)
            dpi = 96;
        width = MulDiv(1040, dpi, 96);
        height = MulDiv(660, dpi, 96);
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
            int max_w = work.right - work.left - 48;
            int max_h = work.bottom - work.top - 48;

            if (width > max_w)
                width = max_w;
            if (height > max_h)
                height = max_h;
        }
        bounds.left = 0;
        bounds.top = 0;
        bounds.right = width;
        bounds.bottom = height;
    }
    AdjustWindowRectEx(&bounds, WS_OVERLAPPEDWINDOW, FALSE, 0);

    hwnd = CreateWindowExW(0, GUI_CLASS, L"rice", WS_OVERLAPPEDWINDOW,
                           CW_USEDEFAULT, CW_USEDEFAULT,
                           bounds.right - bounds.left,
                           bounds.bottom - bounds.top, NULL, NULL, instance, app);
    if (!hwnd)
        return 1;

    app->ready = false;
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);
    gui_layout(app, false);

    feed_text(app, "\x1b[2mrice " RICE_VERSION_STRING
                   " \xc2\xb7 cmd + pwsh \xc2\xb7 exit to leave\x1b[0m\r\n");
    gui_show_prompt(app);
    app->ready = true;
    if (app->blink_ms > 0)
        SetTimer(hwnd, TIMER_CURSOR, (UINT)app->blink_ms, NULL);

    while (GetMessageW(&message, NULL, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return (int)message.wParam;
}
