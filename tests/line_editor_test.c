/* Harness for the router's raw-mode line editor.
 *
 * Includes router_win32.c so the static editor can be driven with scripted
 * console input, then checks the resulting line buffers and the rendered
 * screen. Not part of the shipped binaries; scripts/check.ps1 (make check)
 * builds and runs it. */

#include <windows.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "router_win32.c"

static const char *script;
static size_t script_len;
static size_t script_pos;
static size_t chunk_limit;
static size_t timeout_at = (size_t)-1; /* script offset that reads as a timeout */
static size_t written;

int rice_console_read(rice_console *console, char *buf, size_t cap,
                      int timeout_ms)
{
    size_t n;

    (void)console;
    if (script_pos >= script_len)
        return -1;
    if (script_pos == timeout_at && timeout_ms >= 0)
        return 0;
    n = script_len - script_pos;
    if (chunk_limit && n > chunk_limit)
        n = chunk_limit;
    if (n > cap)
        n = cap;
    memcpy(buf, script + script_pos, n);
    script_pos += n;
    return (int)n;
}

bool rice_console_size(rice_console *console, int *cols, int *rows)
{
    (void)console;
    *cols = 80;
    *rows = 25;
    return true;
}

static char captured[1 << 20];
static size_t captured_len;

void rice_console_write(rice_console *console, const char *data, size_t len)
{
    (void)console;
    written += len;
    if (captured_len + len < sizeof(captured)) {
        memcpy(captured + captured_len, data, len);
        captured_len += len;
    }
}

/* Minimal ANSI screen: enough of what the editor emits (\r, \n, CSI K/J/H/A/B/C/D,
 * 2J, 3J, SGR ignored) to show what a terminal would display. */
#define SCR_COLS 80
#define SCR_ROWS 40
static char scr[SCR_ROWS][SCR_COLS];
static int scr_x, scr_y;

static void scr_clear(void)
{
    memset(scr, ' ', sizeof(scr));
    scr_x = scr_y = 0;
}

static void scr_put(char c)
{
    if (c == '\r') {
        scr_x = 0;
    } else if (c == '\n') {
        scr_y++;
        if (scr_y >= SCR_ROWS) {
            memmove(scr[0], scr[1], (SCR_ROWS - 1) * SCR_COLS);
            memset(scr[SCR_ROWS - 1], ' ', SCR_COLS);
            scr_y = SCR_ROWS - 1;
        }
    } else if (c == '\b') {
        if (scr_x > 0)
            scr_x--;
    } else if (c == '\a') {
        /* bell: nothing */
    } else if ((unsigned char)c >= 0x20) {
        if (scr_x < SCR_COLS)
            scr[scr_y][scr_x] = c;
        scr_x++;
        if (scr_x > SCR_COLS)
            scr_x = SCR_COLS;
    }
}

/* Applies ESC [ params final. Returns consumed length or 0. */
static size_t scr_csi(const char *p, size_t len)
{
    size_t i = 0;
    int n = 0;
    char final;
    bool have = false;

    while (i < len && (p[i] < 0x40 || p[i] > 0x7e)) {
        if (p[i] >= '0' && p[i] <= '9') {
            n = n * 10 + (p[i] - '0');
            have = true;
        }
        i++;
    }
    if (i >= len)
        return 0;
    final = p[i];
    switch (final) {
    case 'A':
        scr_y -= have ? n : 1;
        if (scr_y < 0)
            scr_y = 0;
        break;
    case 'B':
        scr_y += have ? n : 1;
        if (scr_y >= SCR_ROWS)
            scr_y = SCR_ROWS - 1;
        break;
    case 'C':
        scr_x += have ? n : 1;
        if (scr_x >= SCR_COLS)
            scr_x = SCR_COLS - 1;
        break;
    case 'D':
        scr_x -= have ? n : 1;
        if (scr_x < 0)
            scr_x = 0;
        break;
    case 'H':
    case 'f':
        scr_x = scr_y = 0;
        break;
    case 'K':
        if (!have || n == 0)
            memset(scr[scr_y] + scr_x, ' ', SCR_COLS - scr_x);
        else if (n == 2)
            memset(scr[scr_y], ' ', SCR_COLS);
        break;
    case 'J':
        if (!have || n == 0) {
            int y;
            memset(scr[scr_y] + scr_x, ' ', SCR_COLS - scr_x);
            for (y = scr_y + 1; y < SCR_ROWS; y++)
                memset(scr[y], ' ', SCR_COLS);
        } else if (n == 2 || n == 3)
            scr_clear();
        break;
    default:
        break;
    }
    return i + 1;
}

static void scr_feed(const char *p, size_t len)
{
    size_t i = 0;

    while (i < len) {
        if (p[i] == 0x1b && i + 1 < len && p[i + 1] == '[') {
            size_t used = scr_csi(p + i + 2, len - i - 2);

            if (!used)
                return;
            i += 2 + used;
            continue;
        }
        if (p[i] == 0x1b) { /* 2-byte escape: skip the next byte too */
            i += i + 1 < len ? 2 : 1;
            continue;
        }
        scr_put(p[i]);
        i++;
    }
}

static void dump_screen(const char *name)
{
    char rows[SCR_ROWS][SCR_COLS + 1];
    int y, last = -1;

    scr_clear();
    scr_feed(captured, captured_len);
    printf("=== %s ===\n", name);
    for (y = 0; y < SCR_ROWS; y++) {
        int x;

        memcpy(rows[y], scr[y], SCR_COLS);
        rows[y][SCR_COLS] = 0;
        for (x = SCR_COLS - 1; x >= 0 && rows[y][x] == ' '; x--)
            rows[y][x] = 0;
        if (rows[y][0])
            last = y;
    }
    for (y = 0; y <= last; y++)
        printf("%2d|%s\n", y, rows[y]);
    printf("   cursor %d,%d\n", scr_x, scr_y);
}

/* Kept only because the exported router entry points pull `execute` in. */
void rice_console_suspend(rice_console *console) { (void)console; }
void rice_console_resume(rice_console *console) { (void)console; }
int rice_console_column(rice_console *console) { (void)console; return 0; }
rice_pty *rice_pty_spawn(const rice_pty_options *options)
{
    (void)options;
    return NULL;
}
int rice_pty_write(rice_pty *pty, const void *data, size_t len)
{
    (void)pty;
    (void)data;
    (void)len;
    return -1;
}
int rice_pty_resize(rice_pty *pty, int cols, int rows)
{
    (void)pty;
    (void)cols;
    (void)rows;
    return -1;
}
bool rice_pty_wait(rice_pty *pty, int *exit_code, int timeout_ms)
{
    (void)pty;
    (void)exit_code;
    (void)timeout_ms;
    return true;
}
void rice_pty_free(rice_pty *pty) { (void)pty; }

static int failures;

static int read_one(const char *input, size_t chunk, char *line, size_t cap)
{
    sink out = { (rice_console *)1, NULL, 0, true };

    script = input;
    script_len = strlen(input);
    script_pos = 0;
    timeout_at = (size_t)-1;
    chunk_limit = chunk;
    captured_len = 0;
    stash_len = 0;
    swallow_lf = false;
    memset(line, 0, cap);
    return read_line(&out, (rice_console *)1, "C:\\t> ", line, cap);
}

static void run(const char *name, const char *input, const char *expect,
                size_t chunk)
{
    char line[4096];
    int n = read_one(input, chunk, line, sizeof(line));

    if (n < 0) {
        printf("FAIL %-44s read_line returned -1\n", name);
        failures++;
        return;
    }
    if (strcmp(line, expect) != 0) {
        printf("FAIL %-44s got \"%s\" want \"%s\"\n", name, line, expect);
        failures++;
        return;
    }
    printf("ok   %-44s \"%s\"\n", name, line);
}

/* A paste of several lines: the first returns from the chunk, the rest is
 * served from the stash on the following calls. */
static void run_paste(const char *name, const char *input, size_t chunk,
                      const char *const *expect, int count)
{
    char line[4096];
    int i;

    read_one(input, chunk, line, sizeof(line));
    for (i = 0; i < count; i++) {
        sink out = { (rice_console *)1, NULL, 0, true };

        if (i > 0)
            memset(line, 0, sizeof(line));
        if (i > 0)
            read_line(&out, (rice_console *)1, "C:\\t> ", line, sizeof(line));
        if (strcmp(line, expect[i]) != 0) {
            printf("FAIL %-44s line %d got \"%s\" want \"%s\"\n", name, i, line,
                   expect[i]);
            failures++;
            return;
        }
    }
    printf("ok   %-44s %d lines in order\n", name, count);
}

static void touch(const wchar_t *path)
{
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);

    if (h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
}

static wchar_t root[MAX_PATH];

static void fixture(void)
{
    wchar_t tmp[MAX_PATH];
    wchar_t p[MAX_PATH];

    GetTempPathW(MAX_PATH, tmp);
    wcscpy(root, tmp);
    wcscat(root, L"rice-tab-harness");

    wcscpy(p, root);
    wcscat(p, L"\\unique");
    CreateDirectoryW(p, NULL);
    wcscat(p, L"\\LICENSE");
    touch(p);

    wcscpy(p, root);
    wcscat(p, L"\\multi");
    CreateDirectoryW(p, NULL);
    wcscat(p, L"\\LICENSE");
    touch(p);
    wcscpy(p, root);
    wcscat(p, L"\\multi\\LICENSE.txt");
    touch(p);

    wcscpy(p, root);
    wcscat(p, L"\\dirs");
    CreateDirectoryW(p, NULL);
    wcscat(p, L"\\src");
    CreateDirectoryW(p, NULL);
}

static void enter(const wchar_t *sub)
{
    wchar_t p[MAX_PATH];

    wcscpy(p, root);
    if (sub[0]) {
        wcscat(p, L"\\");
        wcscat(p, sub);
    }
    if (!SetCurrentDirectoryW(p)) {
        printf("FAIL cannot enter fixture %ls\n", p);
        failures++;
    }
}

int main(void)
{
    static const char *const pasted[] = { "one", "two", "three" };
    char big[5002];
    char line[4096];
    int n;

    fixture();

    /* rendered scenarios: what the screen looks like while typing */
    {
        char line[4096];

        read_one("cls", 0, line, sizeof(line));
        dump_screen("typing cls (prompt C:\\t> , no enter)");
        read_one("abc\x1b[D\x1b[D\x7f", 0, line, sizeof(line));
        dump_screen("abc, left left, backspace");
    }

    {
        wchar_t exe[MAX_PATH];

        parent_shell_path(exe, MAX_PATH);
        printf("parent shell: %ls (%s)\n", exe,
               exe[0] ? shell_name(exe) : "unknown");
    }

    /* editing */
    enter(L"unique");
    run("plain typing", "hello\r", "hello", 0);
    run("mid-line insert", "abc\x1b[DX\r", "abXc", 0);
    run("home/end", "abc\x1b[HX\x1b[FY\r", "XabcY", 0);
    run("delete key", "abc\x1b[H\x1b[3~\r", "bc", 0);
    run("backspace", "abc\x7f\r", "ab", 0);
    run("ctrl+u", "abc def\x15\r", "", 0);
    run("ctrl+k", "abc def\x1b[D\x1b[D\x1b[D\x0b\r", "abc ", 0);
    run("ctrl+w", "abc def\x17\r", "abc ", 0);
    run("ctrl+a/e", "abc\x01X\x05Y\r", "XabcY", 0);

    /* word movement, both encodings */
    run("ctrl+left CSI 1;5", "one two three\x1b[1;5DX\r", "one two Xthree", 0);
    run("ctrl+left CSI 5", "one two three\x1b[5DX\r", "one two Xthree", 0);
    run("ctrl+right CSI 1;5", "one two\x1b[H\x1b[1;5CC\r", "oneC two", 0);

    /* split sequences and UTF-8 across reads */
    run("split escape sequence", "ab\x1b[DX\r", "aXb", 1);
    run("split utf-8 insert", "a\xc3\xa9\r", "a\xc3\xa9", 1);
    run("utf-8 backspace", "a\xc3\xa9\x7f\r", "a", 0);

    /* completion */
    run("unique file completion", "vi LI\t\r", "vi LICENSE", 0);
    run("multi longest prefix", "vi LI\t\t\r", "vi LICENSE", 0);
    enter(L"dirs");
    run("directory gets separator", "cd s\t\r", "cd src\\", 0);
    enter(L"unique");
    run("no match keeps line", "vi zz\t\r", "vi zz", 0);
    run("completion keeps tail", "LI X\x1b[D\x1b[D\t\r", "LICENSE X", 0);

    /* inline history suggestions: ghost text is accepted into the buffer
     * by Right at the end of the line, and only then */
    router_history_add("echo hello", 10);
    run("ghost accepted by right", "ec\x1b[C\r", "echo hello", 0);
    run("enter keeps the typed line", "ec\r", "ec", 0);
    router_history_add("Echo World", 10);
    run("ghost: newest match, disk casing", "ec\x1b[C\r", "echo World", 0);
    {
        char longline[120];
        int before = (int)router_history_count;

        memset(longline, 'z', 100);
        longline[100] = 0;
        router_history_add(longline, 100);
        run("ghost suppressed when too wide", "zz\x1b[C\r", "zz", 0);

        char overlong[1100];

        memset(overlong, 'o', sizeof(overlong) - 1);
        overlong[sizeof(overlong) - 1] = 0;
        router_history_add("dup", 3);
        router_history_add("dup", 3);
        router_history_add("   ", 3);
        router_history_add(overlong, sizeof(overlong) - 1);
        if ((int)router_history_count != before + 2) {
            printf("FAIL %-44s count %d want %d\n", "history skips dup/blank",
                   (int)router_history_count, before + 2);
            failures++;
        } else {
            printf("ok   %-44s\n", "history skips dup/blank");
        }
    }
    {
        /* Esc, then a 40 ms timeout (the stub times out at offset 3), so
         * Right afterwards must not accept anything. */
        sink out = { (rice_console *)1, NULL, 0, true };

        script = "ec\x1b\x1b[C\r";
        script_len = strlen(script);
        script_pos = 0;
        timeout_at = 3;
        chunk_limit = 1;
        stash_len = 0;
        swallow_lf = false;
        memset(line, 0, sizeof(line));
        read_line(&out, (rice_console *)1, "C:\\t> ", line, sizeof(line));
        if (strcmp(line, "ec") != 0) {
            printf("FAIL %-44s got \"%s\" want \"ec\"\n", "esc dismisses ghost",
                   line);
            failures++;
        } else {
            printf("ok   %-44s \"%s\"\n", "esc dismisses ghost", line);
        }
        timeout_at = (size_t)-1;
    }

    /* paste stash */
    run_paste("paste stash", "one\r\ntwo\r\nthree\r\n", 0, pasted, 3);
    run_paste("paste stash split chunks", "one\r\ntwo\r\nthree\r\n", 1,
              pasted, 3);

    /* CR at chunk end, LF in the next one */
    read_one("ab\r\ncd\r", 1, line, sizeof(line));
    if (strcmp(line, "ab") != 0) {
        printf("FAIL swallow-lf first line got \"%s\"\n", line);
        failures++;
    } else {
        sink out = { (rice_console *)1, NULL, 0, true };

        memset(line, 0, sizeof(line));
        read_line(&out, (rice_console *)1, "C:\\t> ", line, sizeof(line));
        if (strcmp(line, "cd") != 0) {
            printf("FAIL swallow-lf second line got \"%s\"\n", line);
            failures++;
        } else {
            printf("ok   %-44s CR/LF split across chunks\n", "swallow lf");
        }
    }

    /* buffer overflow guard */
    memset(big, 'a', sizeof(big) - 2);
    big[sizeof(big) - 2] = '\r';
    big[sizeof(big) - 1] = 0;
    n = read_one(big, 0, line, sizeof(line));
    if (n != (int)sizeof(line) - 1) {
        printf("FAIL %-44s got %d want %d\n", "long paste clamps", n,
               (int)sizeof(line) - 1);
        failures++;
    } else {
        printf("ok   %-44s %d bytes\n", "long paste clamps", n);
    }

    printf("\n%s (%d failure%s)\n", failures ? "FAILED" : "PASSED", failures,
           failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
