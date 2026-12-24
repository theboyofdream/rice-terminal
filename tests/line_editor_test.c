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

static int console_row; /* row the prompt sits on, set by the tests */

bool rice_console_position(rice_console *console, int *col, int *row)
{
    (void)console;
    if (col)
        *col = 0;
    if (row)
        *row = console_row;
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
        captured[captured_len] = 0;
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
int rice_console_ctrl_c_pending(rice_console *console) { (void)console; return 0; }
bool rice_console_adopted(rice_console *console) { (void)console; return false; }
void rice_console_flush_input(rice_console *console) { (void)console; }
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
    captured[0] = 0;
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
    wcscpy(p, root);
    wcscat(p, L"\\dirs\\notes.txt");
    touch(p);

    wcscpy(p, root);
    wcscat(p, L"\\menu");
    CreateDirectoryW(p, NULL);
    wcscat(p, L"\\alpha");
    CreateDirectoryW(p, NULL);
    wcscpy(p, root);
    wcscat(p, L"\\menu\\beta");
    CreateDirectoryW(p, NULL);

    wcscpy(p, root);
    wcscat(p, L"\\many");
    CreateDirectoryW(p, NULL);
    {
        int k;
        wchar_t q[MAX_PATH];

        for (k = 0; k < 10; k++) {
            _snwprintf(q, MAX_PATH, L"%s\\d%d", p, k);
            q[MAX_PATH - 1] = 0;
            CreateDirectoryW(q, NULL);
        }
        /* one nested entry so entering d0 lists something */
        _snwprintf(q, MAX_PATH, L"%s\\d0\\e0", p);
        q[MAX_PATH - 1] = 0;
        CreateDirectoryW(q, NULL);
    }
}

/* How often `needle` appears after the last prompt draw, i.e. in the last
 * frame (the prompt is written cyan at the start of every redraw). */
static int count_in_last_frame(const char *needle)
{
    const char *at = NULL;
    const char *scan = captured;
    int count = 0;

    while ((scan = strstr(scan, "\x1b[36m")) != NULL) {
        at = scan;
        scan += 5;
    }
    at = at ? at : captured;
    while ((at = strstr(at, needle)) != NULL) {
        count++;
        at += strlen(needle);
    }
    return count;
}

/* Runs one menu interaction and checks the returned line and a suffix of
 * the working directory (NULL: do not care). One byte per read, so escape
 * sequences and timeouts are exercised split. */
static void menu_case(const char *name, const char *input,
                      const char *expect_line, const wchar_t *expect_cwd)
{
    char line[4096];
    wchar_t cwd[MAX_PATH];
    int n = read_one(input, 0, line, sizeof(line));
    bool cwd_ok = true;

    GetCurrentDirectoryW(MAX_PATH, cwd);
    if (expect_cwd) {
        size_t want = wcslen(expect_cwd);
        size_t have = wcslen(cwd);

        cwd_ok = have >= want && _wcsicmp(cwd + have - want, expect_cwd) == 0;
    }
    if (n < 0 || strcmp(line, expect_line) != 0 || !cwd_ok) {
        printf("FAIL %-44s line \"%s\" cwd %ls\n", name, line, cwd);
        failures++;
        return;
    }
    printf("ok   %-44s \"%s\"\n", name, line);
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

/* Spawns a child that outlives the call, arms the foreground guard for it,
 * fires `presses` Ctrl+C events and reports whether it exited within
 * `wait_ms`. */
static bool foreground_exits(bool force, int presses, DWORD wait_ms)
{
    STARTUPINFOW startup;
    PROCESS_INFORMATION child;
    HANDLE job = NULL;
    wchar_t cmdline[] = L"cmd.exe /d /c ping -n 5 127.0.0.1 >NUL";
    bool exited;
    int k;

    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    ZeroMemory(&child, sizeof(child));
    if (!CreateProcessW(NULL, cmdline, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                        NULL, NULL, &startup, &child))
        return false;
    job = CreateJobObjectW(NULL, NULL);
    if (job && !AssignProcessToJobObject(job, child.hProcess)) {
        CloseHandle(job);
        job = NULL;
    }
    foreground_begin(child.hProcess, job, force, true);
    for (k = 0; k < presses; k++)
        foreground_ctrl_c();
    exited = WaitForSingleObject(child.hProcess, wait_ms) == WAIT_OBJECT_0;
    foreground_end();
    if (job)
        CloseHandle(job);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    return exited;
}

int main(void)
{
    static const char *const pasted[] = { "one", "two", "three" };
    char big[5002];
    char line[4096];
    wchar_t saved_path[32768];
    wchar_t cmd_dir[MAX_PATH];
    DWORD saved_path_got;
    int n;

    /* Deterministic settings: never read the user's config.ini. */
    rice_config_defaults(&router_config);
    router_config_loaded = true;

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
    /* Ctrl+C clears the line and the next bytes start a fresh one, so
     * mashed or pasted ^C never swallows the input after it */
    run("ctrl+c clears the line", "abc\x03" "def\r", "def", 0);
    run("each ctrl+c starts over", "ab\x03\x03" "cd\r", "cd", 0);
    /* readline keys the shells bind, and a caret for the rest */
    run("ctrl+b/f move", "ab\x02X\x06Y\r", "aXbY", 0);
    run("ctrl+t transposes", "abd\x14\r", "adb", 0);
    run("ctrl+d deletes at cursor", "abc\x1b[D\x04\r", "ab", 0);
    run("unbound control shows caret", "a\x07" "b\r", "a^Gb", 0);
    /* the ^C shows after a prompt, and the next line starts on a new one */
    {
        char row0[SCR_COLS + 1];
        char row1[SCR_COLS + 1];

        read_one("ab\x03" "x\r", 0, line, sizeof(line));
        scr_clear();
        scr_feed(captured, captured_len);
        memcpy(row0, scr[0], SCR_COLS);
        row0[SCR_COLS] = 0;
        memcpy(row1, scr[1], SCR_COLS);
        row1[SCR_COLS] = 0;
        if (strncmp(row0, "C:\\t> ab^C", 10) != 0 ||
            strncmp(row1, "C:\\t> x", 7) != 0) {
            printf("FAIL %-44s row0 \"%s\" row1 \"%s\"\n",
                   "ctrl+c keeps the prompt", row0, row1);
            failures++;
        } else {
            printf("ok   %-44s\n", "ctrl+c keeps the prompt");
        }
    }
    /* cursor placement is relative: no CR after the prompt (that made it
     * jump to column 0 and back on every key) */
    read_one("abc\x1b[D", 0, line, sizeof(line));
    if (count_in_last_frame("\r") != 0 ||
        count_in_last_frame("\x1b[1D") != 1) {
        printf("FAIL %-44s cr %d left %d\n", "cursor moves without CR",
               count_in_last_frame("\r"), count_in_last_frame("\x1b[1D"));
        failures++;
    } else {
        printf("ok   %-44s\n", "cursor moves without CR");
    }

    /* word movement, both encodings */
    run("ctrl+left CSI 1;5", "one two three\x1b[1;5DX\r", "one two Xthree", 0);
    run("ctrl+left CSI 5", "one two three\x1b[5DX\r", "one two Xthree", 0);
    run("ctrl+right CSI 1;5", "one two\x1b[H\x1b[1;5CC\r", "oneC two", 0);

    /* split sequences and UTF-8 across reads */
    run("split escape sequence", "ab\x1b[DX\r", "aXb", 1);
    run("split utf-8 insert", "a\xc3\xa9\r", "a\xc3\xa9", 1);
    run("utf-8 backspace", "a\xc3\xa9\x7f\r", "a", 0);

    /* completion, with a controlled PATH: the real one has executables
     * that would join the candidate lists */
    _snwprintf(cmd_dir, RICE_ARRAY_LEN(cmd_dir), L"%s\\commands", root);
    cmd_dir[RICE_ARRAY_LEN(cmd_dir) - 1] = 0;
    CreateDirectoryW(cmd_dir, NULL);
    saved_path_got = GetEnvironmentVariableW(L"PATH", saved_path,
                                             RICE_ARRAY_LEN(saved_path));
    SetEnvironmentVariableW(L"PATH", cmd_dir);
    trie_built = false; /* the index may have been built from the real PATH */

    run("unique file completion", "vi LI\t\r", "vi LICENSE", 0);
    run("multi longest prefix", "vi LI\t\t\r", "vi LICENSE", 0);
    enter(L"dirs");
    run("directory gets separator", "cd s\t\r", "cd src\\", 0);
    enter(L"unique");
    run("no match keeps line", "vi zz\t\r", "vi zz", 0);
    run("completion keeps tail", "LI\x1b[D\t\r", "LICENSEI", 0);

    /* executable completion from PATH */
    {
        wchar_t p[MAX_PATH];

        _snwprintf(p, RICE_ARRAY_LEN(p), L"%s\\fakeone.exe", cmd_dir);
        p[RICE_ARRAY_LEN(p) - 1] = 0;
        touch(p);
        _snwprintf(p, RICE_ARRAY_LEN(p), L"%s\\faketwo.exe", cmd_dir);
        p[RICE_ARRAY_LEN(p) - 1] = 0;
        touch(p);
        _snwprintf(p, RICE_ARRAY_LEN(p), L"%s\\faketwo.cmd", cmd_dir);
        p[RICE_ARRAY_LEN(p) - 1] = 0;
        touch(p);
        _snwprintf(p, RICE_ARRAY_LEN(p), L"%s\\FakeThree.EXE", cmd_dir);
        p[RICE_ARRAY_LEN(p) - 1] = 0;
        touch(p);
        _snwprintf(p, RICE_ARRAY_LEN(p), L"%s\\notes.txt", cmd_dir);
        p[RICE_ARRAY_LEN(p) - 1] = 0;
        touch(p);
    }
    /* the index is built once per process; the fixture appeared later */
    trie_built = false;
    run("command completion unique", "fakeo\t\r", "fakeone", 0);
    run("command completion dedupes", "faketw\t\r", "faketwo", 0);
    run("command completion disk casing", "faketh\t\r", "FakeThree", 0);
    run("non-executable is skipped", "not\t\r", "not", 0);
    if (saved_path_got)
        SetEnvironmentVariableW(L"PATH", saved_path);
    else
        SetEnvironmentVariableW(L"PATH", NULL);

    /* inline history suggestions: ghost text is accepted into the buffer
     * by Right at the end of the line, and only then */
    router_history_add("echo hello", 10, true);
    run("ctrl+p recalls history", "\x10\r", "echo hello", 0);
    run("ghost accepted by right", "ec\x1b[C\r", "echo hello", 0);
    /* the ghost must come back after editing a line it filled */
    run("ghost returns after backspace", "ec\x1b[C\x7f\x1b[C\r", "echo hello", 0);
    run("ghost returns after ctrl+w", "ec\x1b[C\x17\x1b[C\r", "echo hello", 0);
    /* the menu completes with backslashes; history may hold either */
    router_history_add("./build/rice.exe", 16, true);
    run("ghost matches either slash", ".\\build\\rice.ex\x1b[C\r",
        ".\\build\\rice.exe", 0);
    run("enter keeps the typed line", "ec\r", "ec", 0);
    router_history_add("Echo World", 10, true);
    run("ghost: newest match, disk casing", "ec\x1b[C\r", "echo World", 0);
    {
        char longline[120];
        int before = (int)router_history_count;

        memset(longline, 'z', 100);
        longline[100] = 0;
        router_history_add(longline, 100, true);
        run("ghost suppressed when too wide", "zz\x1b[C\r", "zz", 0);

        char overlong[1100];

        memset(overlong, 'o', sizeof(overlong) - 1);
        overlong[sizeof(overlong) - 1] = 0;
        router_history_add("dup", 3, true);
        router_history_add("dup", 3, true);
        router_history_add("   ", 3, true);
        router_history_add(overlong, sizeof(overlong) - 1, true);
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

    /* Ctrl+R incremental reverse history search */
    router_history_count = 0;
    router_history_add("git status", 10, true);
    router_history_add("make check", 10, true);
    router_history_add("git commit -m wip", 17, true);
    run("ctrl+r enter runs newest", "\x12\r", "git commit -m wip", 0);
    run("ctrl+r typed text narrows", "\x12git\r", "git commit -m wip", 0);
    run("ctrl+r walks older matches", "\x12git\x12\r", "git status", 0);
    run("ctrl+r down walks the list", "\x12git\x1b[B\r", "git status", 0);
    run("ctrl+r up returns to newest", "\x12git\x1b[B\x1b[A\r",
        "git commit -m wip", 0);
    /* backspacing the query re-searches from the newest entry: "check"
     * matches only the older entry, "c" matches the newest one again */
    run("ctrl+r backspace re-searches", "\x12" "check\x7f\x7f\x7f\x7f\r",
        "git commit -m wip", 0);
    run("ctrl+r tab accepts for editing", "\x12git\t!\r",
        "git commit -m wip!", 0);
    run("ctrl+r ctrl+f accepts for editing", "\x12git\x06!\r",
        "git commit -m wip!", 0);
    run("ctrl+r ctrl+g cancels", "abc\x12git\x07\r", "abc", 0);
    run("ctrl+r esc cancels", "abc\x12git\x1b\r", "abc", 0);
    run("ctrl+r no match keeps the line", "abc\x12zzz\r", "abc", 0);
    {
        char searched[4096];

        read_one("\x12git", 0, searched, sizeof(searched));
        if (!strstr(captured, "(reverse-i-search)") ||
            !strstr(captured, "git commit -m wip") ||
            !strstr(captured, "git status")) {
            printf("FAIL %-44s\n", "ctrl+r lists the matches");
            failures++;
        } else {
            printf("ok   %-44s\n", "ctrl+r lists the matches");
        }
        /* The caret sits right after the typed query, inside the
         * backticks: "(reverse-i-search)`git" is 22 columns. */
        scr_clear();
        scr_feed(captured, captured_len);
        if (scr_y != 0 || scr_x != 22) {
            printf("FAIL %-44s cursor %d,%d\n", "ctrl+r caret after query",
                   scr_x, scr_y);
            failures++;
        } else {
            printf("ok   %-44s\n", "ctrl+r caret after query");
        }
    }
    /* a command that failed is still searchable */
    router_history_add("failed deploy", 13, false);
    run("ctrl+r finds a failed command", "\x12" "failed\r", "failed deploy", 0);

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

    /* Phase 2: trie prefix lookup, ranking and usage stats */
    {
        path_match *m = NULL;
        size_t cap = 0;
        size_t count;
        size_t i;
        bool seen[3] = { false, false, false };

        trie_built = true; /* keep the PATH index out of this check */
        trie_reset();
        trie_insert("git");
        trie_insert("grep");
        trie_insert("go");
        count = trie_collect(&m, 0, &cap, trie_walk("g"));
        for (i = 0; i < count; i++) {
            if (_wcsicmp(m[i].name, L"git") == 0)
                seen[0] = true;
            else if (_wcsicmp(m[i].name, L"grep") == 0)
                seen[1] = true;
            else if (_wcsicmp(m[i].name, L"go") == 0)
                seen[2] = true;
        }
        if (count != 3 || !seen[0] || !seen[1] || !seen[2] ||
            trie_walk("x") >= 0) {
            printf("FAIL %-44s count %d\n", "trie prefix lookup", (int)count);
            failures++;
        } else {
            printf("ok   %-44s\n", "trie prefix lookup");
        }
        for (i = 0; i < count; i++)
            free(m[i].name);
        free(m);

        m = calloc(3, sizeof(*m));
        m[0].name = _wcsdup(L"alpha");
        m[1].name = _wcsdup(L"beta");
        m[2].name = _wcsdup(L"gamma");
        usage_count = 0;
        usage_seq = 0;
        strcpy(usage[usage_count].name, "beta");
        usage[usage_count].count = 5;
        usage[usage_count++].seq = 10;
        strcpy(usage[usage_count].name, "alpha");
        usage[usage_count].count = 1;
        usage[usage_count++].seq = 11;
        rank_matches(m, 3, L"", 0);
        if (wcscmp(m[0].name, L"beta") != 0 ||
            wcscmp(m[1].name, L"alpha") != 0 ||
            wcscmp(m[2].name, L"gamma") != 0) {
            printf("FAIL %-44s order %ls %ls %ls\n", "ranking by usage", m[0].name,
                   m[1].name, m[2].name);
            failures++;
        } else {
            printf("ok   %-44s\n", "ranking by usage");
        }
        rank_matches(m, 3, L"beta", 4); /* exact name beats usage */
        if (wcscmp(m[0].name, L"beta") != 0) {
            printf("FAIL %-44s first %ls\n", "ranking exact match", m[0].name);
            failures++;
        } else {
            printf("ok   %-44s\n", "ranking exact match");
        }
        for (i = 0; i < 3; i++)
            free(m[i].name);
        free(m);
    }
    {
        wchar_t save[1024];
        wchar_t tmp[MAX_PATH];
        wchar_t dir[1024];
        wchar_t path[1024];
        DWORD got = GetEnvironmentVariableW(L"LOCALAPPDATA", save,
                                            RICE_ARRAY_LEN(save));

        GetTempPathW(MAX_PATH, tmp);
        SetEnvironmentVariableW(L"LOCALAPPDATA", tmp);
        usage_loaded = false;
        usage_count = 0;
        usage_seq = 0;
        _snwprintf(dir, RICE_ARRAY_LEN(dir), L"%s\\rice\\config", tmp);
        dir[RICE_ARRAY_LEN(dir) - 1] = 0;
        _snwprintf(path, RICE_ARRAY_LEN(path), L"%s\\usage", dir);
        path[RICE_ARRAY_LEN(path) - 1] = 0;
        DeleteFileW(path); /* start from nothing, even after an earlier run */
        usage_record("faketool arg", 12);
        usage_record("faketool", 8);
        usage_loaded = false;
        usage_count = 0;
        usage_seq = 0;
        usage_load();
        if (usage_count != 1 || usage[0].count != 2 ||
            strcmp(usage[0].name, "faketool") != 0) {
            printf("FAIL %-44s count %d\n", "usage file round-trip",
                   (int)usage_count);
            failures++;
        } else {
            printf("ok   %-44s\n", "usage file round-trip");
        }
        DeleteFileW(path);
        RemoveDirectoryW(dir);
        _snwprintf(dir, RICE_ARRAY_LEN(dir), L"%s\\rice", tmp);
        dir[RICE_ARRAY_LEN(dir) - 1] = 0;
        RemoveDirectoryW(dir);
        if (got)
            SetEnvironmentVariableW(L"LOCALAPPDATA", save);
        else
            SetEnvironmentVariableW(L"LOCALAPPDATA", NULL);
        usage_loaded = false;
        usage_count = 0;
        usage_seq = 0;
    }

    /* command syntax cache: parsing is pure, the store is a file */
    {
        char out[RICE_SYNTAX_LINE];

        if (!syntax_extract("usage: git [--version] [--help]\n", "git", out,
                            sizeof(out)) ||
            strcmp(out, "git [--version] [--help]") != 0) {
            printf("FAIL %-44s got \"%s\"\n", "syntax extract usage", out);
            failures++;
        } else {
            printf("ok   %-44s\n", "syntax extract usage");
        }
        if (!syntax_extract("intro\n\nCMD [/A | /U] [/Q]\n", "cmd", out,
                            sizeof(out)) ||
            strcmp(out, "CMD [/A | /U] [/Q]") != 0) {
            printf("FAIL %-44s got \"%s\"\n", "syntax extract name", out);
            failures++;
        } else {
            printf("ok   %-44s\n", "syntax extract name");
        }
        if (!syntax_extract("SYNTAX\n    Get-ChildItem [[-Path] <string[]>]\n",
                            "gci", out, sizeof(out)) ||
            strcmp(out, "Get-ChildItem [[-Path] <string[]>]") != 0) {
            printf("FAIL %-44s got \"%s\"\n", "syntax extract heading", out);
            failures++;
        } else {
            printf("ok   %-44s\n", "syntax extract heading");
        }
        if (syntax_extract("nothing useful here\n", "git", out, sizeof(out))) {
            printf("FAIL %-44s\n", "syntax extract none");
            failures++;
        } else {
            printf("ok   %-44s\n", "syntax extract none");
        }
    }
    {
        wchar_t save[1024];
        wchar_t tmp[MAX_PATH];
        wchar_t dir[1024];
        wchar_t path[1024];
        char out[RICE_SYNTAX_LINE];
        DWORD got = GetEnvironmentVariableW(L"LOCALAPPDATA", save,
                                            RICE_ARRAY_LEN(save));

        GetTempPathW(MAX_PATH, tmp);
        SetEnvironmentVariableW(L"LOCALAPPDATA", tmp);
        syntax_lock_init();
        EnterCriticalSection(&syntax_lock);
        syntax_count = 0;
        LeaveCriticalSection(&syntax_lock);
        syntax_loaded = false;
        _snwprintf(dir, RICE_ARRAY_LEN(dir), L"%s\\rice\\config", tmp);
        dir[RICE_ARRAY_LEN(dir) - 1] = 0;
        _snwprintf(path, RICE_ARRAY_LEN(path), L"%s\\syntax", dir);
        path[RICE_ARRAY_LEN(path) - 1] = 0;
        DeleteFileW(path); /* start from nothing, even after an earlier run */
        syntax_save_entry("faketool", "faketool [options] <file>",
                          "-f --force",
                          "faketool copies a file; banana mode is extra");
        syntax_load();
        {
            char flags[RICE_SYNTAX_LINE];
            syntax_entry *entry = syntax_slot("faketool");

            if (syntax_lookup("faketool", out, sizeof(out)) == 0 ||
                strcmp(out, "faketool [options] <file>") != 0 ||
                syntax_lookup("missing", out, sizeof(out)) != 0 ||
                syntax_lookup_flags("faketool", flags, sizeof(flags)) == 0 ||
                strcmp(flags, "-f --force") != 0 || !entry ||
                strcmp(entry->docs,
                       "faketool copies a file; banana mode is extra") != 0) {
                printf("FAIL %-44s got \"%s\"\n", "syntax file round-trip",
                       out);
                failures++;
            } else {
                printf("ok   %-44s\n", "syntax file round-trip");
            }
        }
        /* a record written before docs existed still loads */
        {
            FILE *file;

            EnterCriticalSection(&syntax_lock);
            syntax_count = 0;
            LeaveCriticalSection(&syntax_lock);
            syntax_loaded = false;
            file = _wfopen(path, L"wb");
            if (file) {
                fputs(RICE_SYNTAX_HEADER "\n", file);
                fputs("legacytool\tlegacytool [x]\t-x\n", file);
                fclose(file);
            }
            syntax_load();
            {
                syntax_entry *entry = syntax_slot("legacytool");

                if (!entry || strcmp(entry->syntax, "legacytool [x]") != 0 ||
                    strcmp(entry->flags, "-x") != 0 || entry->docs[0] != 0) {
                    printf("FAIL %-44s\n", "syntax legacy record");
                    failures++;
                } else {
                    printf("ok   %-44s\n", "syntax legacy record");
                }
            }
        }
        DeleteFileW(path);
        RemoveDirectoryW(dir);
        {
            wchar_t sub[1024];

            _snwprintf(sub, RICE_ARRAY_LEN(sub), L"%s\\rice", tmp);
            sub[RICE_ARRAY_LEN(sub) - 1] = 0;
            RemoveDirectoryW(sub);
        }
        if (got)
            SetEnvironmentVariableW(L"LOCALAPPDATA", save);
        else
            SetEnvironmentVariableW(L"LOCALAPPDATA", NULL);
        EnterCriticalSection(&syntax_lock);
        syntax_count = 0;
        LeaveCriticalSection(&syntax_lock);
        syntax_loaded = false;
    }

    /* the usage hint under the line */
    {
        syntax_lock_init();
        EnterCriticalSection(&syntax_lock);
        syntax_count = 0;
        strcpy(syntax_cache[syntax_count].name, "faketool");
        strcpy(syntax_cache[syntax_count].syntax, "faketool [options] <file>");
        strcpy(syntax_cache[syntax_count].flags, "-f --force");
        strcpy(syntax_cache[syntax_count].docs,
               "faketool copies a file; the banana mode is experimental");
        syntax_cache[syntax_count].state = 2;
        syntax_count++;
        LeaveCriticalSection(&syntax_lock);

        read_one("faketool x", 0, line, sizeof(line));
        if (!strstr(captured,
                    "\r\n\x1b[90mSyntax:\x1b[K\r\nfaketool [options] <file>")) {
            printf("FAIL %-44s\n", "syntax hint under the line");
            failures++;
        } else {
            printf("ok   %-44s\n", "syntax hint under the line");
        }
        /* One row left under the prompt: the usage line alone, no header. */
        console_row = 23;
        read_one("faketool x", 0, line, sizeof(line));
        console_row = 0;
        if (!strstr(captured, "\r\n\x1b[90mfaketool [options] <file>") ||
            strstr(captured, "Syntax:")) {
            printf("FAIL %-44s\n", "syntax hint without room for the header");
            failures++;
        } else {
            printf("ok   %-44s\n", "syntax hint without room for the header");
        }
        /* the hint row is painted below, but the cursor must come back to
         * the end of the input: 6 prompt columns + 10 typed */
        scr_clear();
        scr_feed(captured, captured_len);
        if (scr_y != 0 || scr_x != 16) {
            printf("FAIL %-44s cursor %d,%d\n", "syntax hint keeps cursor",
                   scr_x, scr_y);
            failures++;
        } else {
            printf("ok   %-44s\n", "syntax hint keeps cursor");
        }

        /* The header row reuses the row the command menu just occupied:
         * its tail must be erased or menu characters survive next to the
         * header ("Syntax:c"). Typing "fakeone" opens the menu, the space
         * closes it and the hint takes the rows over. */
        {
            wchar_t saved[32768];
            DWORD got = GetEnvironmentVariableW(L"PATH", saved,
                                                RICE_ARRAY_LEN(saved));
            char row1[SCR_COLS + 1];
            int x;

            EnterCriticalSection(&syntax_lock);
            strcpy(syntax_cache[syntax_count].name, "fakeone");
            strcpy(syntax_cache[syntax_count].syntax, "fakeone [opts]");
            syntax_cache[syntax_count].flags[0] = 0;
            syntax_cache[syntax_count].docs[0] = 0;
            syntax_cache[syntax_count].state = 2;
            syntax_count++;
            LeaveCriticalSection(&syntax_lock);
            SetEnvironmentVariableW(L"PATH", cmd_dir);
            trie_built = false;
            read_one("fakeone ", 0, line, sizeof(line));
            if (got)
                SetEnvironmentVariableW(L"PATH", saved);
            else
                SetEnvironmentVariableW(L"PATH", NULL);
            scr_clear();
            scr_feed(captured, captured_len);
            memcpy(row1, scr[1], SCR_COLS);
            row1[SCR_COLS] = 0;
            for (x = SCR_COLS - 1; x >= 0 && row1[x] == ' '; x--)
                row1[x] = 0;
            if (strcmp(row1, "Syntax:") != 0) {
                printf("FAIL %-44s row1 \"%s\"\n",
                       "syntax header erases the menu row", row1);
                failures++;
            } else {
                printf("ok   %-44s\n", "syntax header erases the menu row");
            }
        }

        read_one("othercmd", 0, line, sizeof(line));
        if (strstr(captured, "faketool [options]")) {
            printf("FAIL %-44s\n", "syntax hint only for known commands");
            failures++;
        } else {
            printf("ok   %-44s\n", "syntax hint only for known commands");
        }
        /* `help` reads the same cache */
        {
            sink help_out = { (rice_console *)1, NULL, 0, true };

            captured_len = 0;
            captured[0] = 0;
            print_help(&help_out, "faketool");
            if (!strstr(captured, "faketool [options] <file>") ||
                !strstr(captured, "options: -f --force") ||
                !strstr(captured, "the banana mode")) {
                printf("FAIL %-44s \"%s\"\n", "help shows cached usage",
                       captured);
                failures++;
            } else {
                printf("ok   %-44s\n", "help shows cached usage");
            }

            captured_len = 0;
            captured[0] = 0;
            print_help(&help_out, "banana");
            if (!strstr(captured, "faketool") ||
                strstr(captured, "nothing cached")) {
                printf("FAIL %-44s \"%s\"\n", "help searches the docs",
                       captured);
                failures++;
            } else {
                printf("ok   %-44s\n", "help searches the docs");
            }

            captured_len = 0;
            captured[0] = 0;
            print_help(&help_out, "BANANA");
            if (!strstr(captured, "faketool") ||
                strstr(captured, "nothing cached")) {
                printf("FAIL %-44s \"%s\"\n", "help search ignores case",
                       captured);
                failures++;
            } else {
                printf("ok   %-44s\n", "help search ignores case");
            }

            captured_len = 0;
            captured[0] = 0;
            print_help(&help_out, "banana experimental");
            if (!strstr(captured, "faketool") ||
                strstr(captured, "nothing cached")) {
                printf("FAIL %-44s \"%s\"\n", "help search needs every word",
                       captured);
                failures++;
            } else {
                printf("ok   %-44s\n", "help search needs every word");
            }

            captured_len = 0;
            captured[0] = 0;
            print_help(&help_out, "banana zebra");
            if (!strstr(captured, "nothing cached for")) {
                printf("FAIL %-44s \"%s\"\n",
                       "help search rejects half a query", captured);
                failures++;
            } else {
                printf("ok   %-44s\n", "help search rejects half a query");
            }

            captured_len = 0;
            captured[0] = 0;
            print_help(&help_out, "kiwi");
            if (!strstr(captured, "nothing cached")) {
                printf("FAIL %-44s \"%s\"\n", "help reports unknown words",
                       captured);
                failures++;
            } else {
                printf("ok   %-44s\n", "help reports unknown words");
            }
        }

        EnterCriticalSection(&syntax_lock);
        syntax_count = 0;
        LeaveCriticalSection(&syntax_lock);
    }

    /* implicit directory navigation */
    {
        dir_menu menu;

        enter(L"unique");
        dir_menu_update(&menu, L"..\\dirs\\s");
        if (menu.count != 1 || wcscmp(menu.names[0], L"src") != 0) {
            printf("FAIL %-44s count %d\n", "dir match relative parent",
                   menu.count);
            failures++;
        } else {
            printf("ok   %-44s\n", "dir match relative parent");
        }
        dir_menu_update(&menu, L"LI");
        if (menu.count != 1 || wcscmp(menu.names[0], L"LICENSE") != 0 ||
            menu.is_dir[0]) {
            printf("FAIL %-44s count %d\n", "files are listed too",
                   menu.count);
            failures++;
        } else {
            printf("ok   %-44s\n", "files are listed too");
        }
        enter(L"");
        dir_menu_update(&menu, L"dirs\\");
        if (menu.count != 2 || wcscmp(menu.names[0], L"src") != 0 ||
            !menu.is_dir[0] || menu.is_dir[1]) {
            printf("FAIL %-44s count %d\n", "directories come first",
                   menu.count);
            failures++;
        } else {
            printf("ok   %-44s\n", "directories come first");
        }
        dir_menu_update(&menu, L"");
        dir_menu_update(&menu, L"nope\\x");
        if (menu.count != 0 || menu.open) {
            printf("FAIL %-44s\n", "empty and invalid input list nothing");
            failures++;
        } else {
            printf("ok   %-44s\n", "empty and invalid input list nothing");
        }
        enter(L"");
        dir_menu_update(&menu, L"menu\\");
        if (menu.count != 2 || wcscmp(menu.names[0], L"alpha") != 0 ||
            wcscmp(menu.names[1], L"beta") != 0) {
            printf("FAIL %-44s count %d\n", "trailing separator lists", menu.count);
            failures++;
        } else {
            printf("ok   %-44s\n", "trailing separator lists");
        }

        /* Enter navigates, and only Enter does */
        enter(L"");
        menu_case("enter navigates to match", "uni\r", "", L"unique");
        enter(L"");
        /* a typed path that is already a directory wins over the list */
        menu_case("dotdot separator goes to parent", "../\r", "", L"Temp");
        enter(L"");
        menu_case("dotdot alone goes to parent", "..\r", "", L"Temp");
        enter(L"");
        menu_case("prefix still uses the selection", "menu\\b\r", "", L"beta");
        enter(L"");
        menu_case("down down selects the second", "menu\\\x1b[B\x1b[B\r", "",
                  L"beta");
        enter(L"");
        menu_case("tab completes the selection", "menu\\a\t\r", "", L"alpha");
        enter(L"");
        enter(L"unique");
        menu_case("tab completes a file", "LI\t\r", "LICENSE", L"unique");
        enter(L"");
        /* yazi-style: right enters, left backs out, the first entry is
         * highlighted when a directory is entered */
        menu_case("right enters and highlights", "many\\\x1b[C\r", "",
                  L"many\\d0\\e0");
        enter(L"");
        /* after entering with Right the caret must sit at the end of the
         * line, not on a list row */
        read_one("many\\\x1b[B\x1b[C", 0, line, sizeof(line));
        scr_clear();
        scr_feed(captured, captured_len);
        if (scr_y != 0 || scr_x != 14) {
            printf("FAIL %-44s cursor %d,%d line \"%s\"\n",
                   "right keeps the caret on the line", scr_x, scr_y, line);
            failures++;
        } else {
            printf("ok   %-44s\n", "right keeps the caret on the line");
        }
        enter(L"");
        menu_case("left backs out to the parent entry",
                  "many\\d0\\\x1b[B\x1b[D\r", "", L"many\\d0");
        enter(L"");
        /* space accepts only an entry Up/Down highlighted; an auto-opened
         * list must not eat the space */
        menu_case("space is a space until highlighted", "menu\\a b\r",
                  "menu\\a b", L"rice-tab-harness");
        enter(L"");
        menu_case("space completes a highlighted entry",
                  "menu\\\x1b[B b\r", "menu\\alpha\\b", L"rice-tab-harness");
        enter(L"");
        menu_case("space is a space with no list", "ab cd\r", "ab cd",
                  L"rice-tab-harness");
        enter(L"");
        /* without Esc this would have navigated into beta */
        menu_case("esc closes the list", "menu\\b\x1b\r", "menu\\b",
                  L"rice-tab-harness");
        enter(L"");
        menu_case("known command is not navigation", "dir\r", "dir", L"rice-tab-harness");
        enter(L"");
        menu_case("spaces mean a command line", "cd uni\r", "cd uni", L"rice-tab-harness");
        enter(L"unique");
        menu_case("empty input submits nothing", "\r", "", L"unique");
        menu_case("existing file is not a directory", "LI\r", "LI", L"unique");
        enter(L"");
    }

    /* the directory list never draws past the window's last row, and its
     * rows are erased when Enter navigates */
    {
        int drawn;

        /* Menu rows of the last redraw: each starts with CRLF (the selected
         * row is reverse video, not dim). */
#define LAST_MENU_ROWS() drawn = count_in_last_frame("\r\n")

        enter(L"");
        console_row = 0;
        read_one("menu\\", 0, line, sizeof(line));
        LAST_MENU_ROWS();
        if (drawn != 2) {
            printf("FAIL %-44s %d rows want 2\n", "menu lists all entries",
                   drawn);
            failures++;
        } else {
            printf("ok   %-44s\n", "menu lists all entries");
        }

        console_row = 24; /* prompt on the last row: one row, then scroll */
        read_one("menu\\", 0, line, sizeof(line));
        LAST_MENU_ROWS();
        if (drawn != 1) {
            printf("FAIL %-44s %d rows want 1\n", "menu clamps at last row",
                   drawn);
            failures++;
        } else {
            printf("ok   %-44s\n", "menu clamps at last row");
        }
        console_row = 0;

        read_one("many\\", 0, line, sizeof(line));
        LAST_MENU_ROWS();
        if (drawn != 8) {
            printf("FAIL %-44s %d rows want 8\n", "menu caps at eight rows",
                   drawn);
            failures++;
        } else {
            printf("ok   %-44s\n", "menu caps at eight rows");
        }

        /* Selection moves repaint the rows in place: the 8 rows of the
         * original draw get 8 more row writes, with no new CRLF (a full
         * redraw would add 8) and no clear. */
        read_one("many\\\x1b[B", 0, line, sizeof(line));
        if (count_in_last_frame("\x1b[K") != 17 ||
            count_in_last_frame("\r\n") != 8) {
            printf("FAIL %-44s rows %d crlf %d\n",
                   "selection repaints in place",
                   count_in_last_frame("\x1b[K"),
                   count_in_last_frame("\r\n"));
            failures++;
        } else {
            printf("ok   %-44s\n", "selection repaints in place");
        }

        /* Walking past the visible rows scrolls the window: the last drawn
         * row is the selection, not a stale early entry. */
        read_one("many\\\x1b[B\x1b[B\x1b[B\x1b[B\x1b[B\x1b[B\x1b[B\x1b[B"
                 "\x1b[B\x1b[B",
                 0, line, sizeof(line));
        {
            const char *at = NULL;
            const char *scan = captured;

            while ((scan = strstr(scan, "\x1b[1B")) != NULL) {
                at = scan + 4;
                scan += 4;
            }
            if (!at || !strstr(at, "d9")) {
                printf("FAIL %-44s last row not the selection\n",
                       "menu scrolls with the selection");
                failures++;
            } else {
                printf("ok   %-44s\n", "menu scrolls with the selection");
            }
        }

        read_one("menu\\", 0, line, sizeof(line));
        if (strstr(captured, "\x1b[7m")) {
            printf("FAIL %-44s\n", "no automatic highlight");
            failures++;
        } else {
            printf("ok   %-44s\n", "no automatic highlight");
        }
        read_one("menu\\\x1b[B", 0, line, sizeof(line));
        if (!strstr(captured, "\x1b[7m  alpha")) {
            printf("FAIL %-44s\n", "first down highlights the first");
            failures++;
        } else {
            printf("ok   %-44s\n", "first down highlights the first");
        }
        read_one("menu\\\x1b[A", 0, line, sizeof(line));
        if (!strstr(captured, "\x1b[7m  beta")) {
            printf("FAIL %-44s\n", "first up highlights the last");
            failures++;
        } else {
            printf("ok   %-44s\n", "first up highlights the last");
        }

        read_one("menu\\b\r", 0, line, sizeof(line));
        {
            size_t len = strlen(captured);

            if (len < 5 || strcmp(captured + len - 5, "\x1b[J\r\n") != 0) {
                printf("FAIL %-44s tail \"", "menu erased on enter");
                fwrite(captured + (len > 30 ? len - 30 : 0), 1,
                       len > 30 ? 30 : len, stdout);
                printf("\"\n");
                failures++;
            } else {
                printf("ok   %-44s\n", "menu erased on enter");
            }
        }
        enter(L"");
#undef LAST_MENU_ROWS
    }

    /* Esc layers: ghost first, then clear the line like cmd */
    {
        router_history_count = 0;
        router_history_add("Get-Date", 8, true);
        run("esc clears the line", "abc\x1b\r", "", 0);
        run("esc clears after the ghost", "Get\x1bx\x1b\r", "", 0);
        read_one("Get", 0, line, sizeof(line));
        if (!strstr(captured, "\x1b[90m-Date") || strstr(captured, "\x1b[2m")) {
            printf("FAIL %-44s\n", "ghost drawn gray");
            failures++;
        } else {
            printf("ok   %-44s\n", "ghost drawn gray");
        }
        /* cursor back at the end of the typed text, not after the ghost */
        if (count_in_last_frame("\x1b[5D") != 1) {
            printf("FAIL %-44s\n", "cursor before the ghost");
            failures++;
        } else {
            printf("ok   %-44s\n", "cursor before the ghost");
        }
    }

    /* failed commands are recalled but never suggested */
    {
        router_history_count = 0;
        router_history_add("broken --flag", 13, false);
        run("failed command is not suggested", "bro\x1b[C\r", "bro", 0);
        run("failed command is still recalled", "\x1b[A\r", "broken --flag", 0);
    }

    /* and the failed marker survives the history file */
    {
        wchar_t save[1024];
        wchar_t tmp[MAX_PATH];
        wchar_t history_root[1024];
        wchar_t dir[1024];
        wchar_t path[1024];
        DWORD got = GetEnvironmentVariableW(L"LOCALAPPDATA", save,
                                            RICE_ARRAY_LEN(save));
        char suffix[64];

        GetTempPathW(MAX_PATH, tmp);
        _snwprintf(history_root, RICE_ARRAY_LEN(history_root),
                   L"%srice-history-test", tmp);
        history_root[RICE_ARRAY_LEN(history_root) - 1] = 0;
        _snwprintf(dir, RICE_ARRAY_LEN(dir), L"%s\\rice\\config",
                   history_root);
        dir[RICE_ARRAY_LEN(dir) - 1] = 0;
        SHCreateDirectoryExW(NULL, dir, NULL);
        _snwprintf(path, RICE_ARRAY_LEN(path), L"%s\\history", dir);
        path[RICE_ARRAY_LEN(path) - 1] = 0;
        DeleteFileW(path); /* start from nothing, even after an earlier run */
        SetEnvironmentVariableW(L"LOCALAPPDATA", history_root);
        router_history_count = 0;
        history_loaded = false;
        history_bytes = 0;
        router_history_add("good one", 8, true);
        history_append("good one", 8, true);
        router_history_add("bad one", 7, false);
        history_append("bad one", 7, false);
        router_history_count = 0;
        history_loaded = false;
        history_load();
        if (router_history_count != 2 || router_history_failed[0] ||
            !router_history_failed[1] ||
            router_history_suggest("bad", 3, suffix, sizeof(suffix)) != 0 ||
            router_history_suggest("good", 4, suffix, sizeof(suffix)) == 0) {
            printf("FAIL %-44s count %d\n", "failed marker in history file",
                   (int)router_history_count);
            failures++;
        } else {
            printf("ok   %-44s\n", "failed marker in history file");
        }
        if (got)
            SetEnvironmentVariableW(L"LOCALAPPDATA", save);
        else
            SetEnvironmentVariableW(L"LOCALAPPDATA", NULL);
        DeleteFileW(path);
        RemoveDirectoryW(dir);
        {
            wchar_t sub[1024];

            _snwprintf(sub, RICE_ARRAY_LEN(sub), L"%s\\rice", history_root);
            sub[RICE_ARRAY_LEN(sub) - 1] = 0;
            RemoveDirectoryW(sub);
        }
        RemoveDirectoryW(history_root);
        router_history_count = 0;
        history_loaded = false;
        history_bytes = 0;
    }

    /* shell wrapper contract: the final directory is reported to a file */
    {
        wchar_t save[1024];
        wchar_t tmp[MAX_PATH];
        wchar_t file[1024];
        wchar_t cwd[MAX_PATH];
        char expect[4096];
        char content[4096];
        FILE *in;
        DWORD got = GetEnvironmentVariableW(L"RICE_CWD_FILE", save,
                                            RICE_ARRAY_LEN(save));

        GetTempPathW(MAX_PATH, tmp);
        _snwprintf(file, RICE_ARRAY_LEN(file), L"%srice-cwd-test.txt", tmp);
        file[RICE_ARRAY_LEN(file) - 1] = 0;
        DeleteFileW(file);
        SetEnvironmentVariableW(L"RICE_CWD_FILE", file);
        GetCurrentDirectoryW(MAX_PATH, cwd);
        utf8_from_wide_buf(cwd, expect, sizeof(expect));
        content[0] = 0;
        if (!report_cwd_for_wrapper()) {
            printf("FAIL %-44s not written\n", "wrapper cwd report");
            failures++;
        } else {
            in = _wfopen(file, L"rb");
            if (in) {
                if (!fgets(content, sizeof(content), in))
                    content[0] = 0;
                fclose(in);
            }
            {
                size_t len = strlen(content);

                while (len && (content[len - 1] == '\n' ||
                               content[len - 1] == '\r'))
                    content[--len] = 0;
            }
            if (strcmp(content, expect) != 0) {
                printf("FAIL %-44s got \"%s\" want \"%s\"\n",
                       "wrapper cwd report", content, expect);
                failures++;
            } else {
                printf("ok   %-44s\n", "wrapper cwd report");
            }
        }
        SetEnvironmentVariableW(L"RICE_CWD_FILE", got ? save : NULL);
        DeleteFileW(file);
    }

    /* Ctrl+C escape hatch: the first press is passed on for an attached
     * child (it may exit cleanly), the second stops the tree; a piped
     * child is stopped on the first, like cmd stops a pipeline. */
    if (!foreground_exits(true, 1, 2000) ||
        foreground_exits(false, 1, 300) ||
        !foreground_exits(false, 2, 2000)) {
        printf("FAIL %-44s\n", "foreground ctrl+c stops the tree");
        failures++;
    } else {
        printf("ok   %-44s\n", "foreground ctrl+c stops the tree");
    }

    /* config.ini parsing: defaults, then the file's keys */
    {
        wchar_t save[1024];
        wchar_t tmp[MAX_PATH];
        wchar_t dir[1024];
        wchar_t path[1024];
        rice_config cfg;
        FILE *file;
        DWORD got = GetEnvironmentVariableW(L"LOCALAPPDATA", save,
                                            RICE_ARRAY_LEN(save));

        GetTempPathW(MAX_PATH, tmp);
        SetEnvironmentVariableW(L"LOCALAPPDATA", tmp);
        _snwprintf(dir, RICE_ARRAY_LEN(dir), L"%s\\rice\\config", tmp);
        dir[RICE_ARRAY_LEN(dir) - 1] = 0;
        SHCreateDirectoryExW(NULL, dir, NULL);
        _snwprintf(path, RICE_ARRAY_LEN(path), L"%s\\config.ini", dir);
        path[RICE_ARRAY_LEN(path) - 1] = 0;
        file = _wfopen(path, L"wb");
        if (file) {
            fputs("[prompt]\nmenu_rows = 3\nfuzzy = off\nformat = %cwd%$\n"
                  "[history]\nmax = 4\ndedupe = off\n"
                  "[syntax]\ntimeout_ms = 250\nskip = nope\n"
                  "[completion]\nhidden = on\n"
                  "[theme]\nprompt = 35\n"
                  "[shell]\ncmd = C:\\bin\\cmd.exe\n"
                  "[cursor]\nshape = underline\nblink_ms = 0\nenabled = on\n"
                  "theme = minimal\nscale = 1.5\n"
                  "[cursor.overrides]\ndefault = arrow.cur\ntext = ibeam.ani\n"
                  "[keys]\nhistory-search = ctrl-s\nmove-left = right\n",
                  file);
            fclose(file);
        }
        rice_config_load(&cfg);
        if (cfg.menu_rows != 3 || cfg.fuzzy || !cfg.syntax ||
            strcmp(cfg.color_prompt, "35") != 0 ||
            strcmp(cfg.cmd_shell, "C:\\bin\\cmd.exe") != 0 ||
            cfg.zoom != 100 || strcmp(cfg.cursor_shape, "underline") != 0 ||
            cfg.blink_ms != 0 || strcmp(cfg.prompt_format, "%cwd%$") != 0 ||
            cfg.history_max != 4 || cfg.history_dedupe ||
            cfg.probe_timeout_ms != 250 || strcmp(cfg.syntax_skip, "nope") != 0 ||
            !cfg.show_hidden || !cfg.cursor_enabled ||
            strcmp(cfg.cursor_theme, "minimal") != 0 || cfg.cursor_scale != 1.5 ||
            strcmp(cfg.cursor_default, "arrow.cur") != 0 ||
            strcmp(cfg.cursor_text, "ibeam.ani") != 0 || cfg.cursor_link[0] ||
            cfg.key_count != 2 ||
            strcmp(cfg.keys[0].action, "history-search") != 0 ||
            strcmp(cfg.keys[0].key, "ctrl-s") != 0 ||
            strcmp(cfg.keys[1].action, "move-left") != 0 ||
            strcmp(cfg.keys[1].key, "right") != 0) {
            printf("FAIL %-44s rows %d fuzzy %d prompt %s cmd %s keys %d\n",
                   "config file parsed", cfg.menu_rows, cfg.fuzzy,
                   cfg.color_prompt, cfg.cmd_shell, cfg.key_count);
            failures++;
        } else {
            printf("ok   %-44s\n", "config file parsed");
        }
        DeleteFileW(path);
        RemoveDirectoryW(dir);
        _snwprintf(dir, RICE_ARRAY_LEN(dir), L"%s\\rice", tmp);
        dir[RICE_ARRAY_LEN(dir) - 1] = 0;
        RemoveDirectoryW(dir);
        if (got)
            SetEnvironmentVariableW(L"LOCALAPPDATA", save);
        else
            SetEnvironmentVariableW(L"LOCALAPPDATA", NULL);
    }

    /* command dropdown: PATH commands join the list and run on Enter */
    {
        wchar_t saved_path[32768];
        DWORD got = GetEnvironmentVariableW(L"PATH", saved_path,
                                            RICE_ARRAY_LEN(saved_path));
        dir_menu menu;

        SetEnvironmentVariableW(L"PATH", cmd_dir);
        trie_built = false;
        enter(L"");
        dir_menu_update(&menu, L"fake");
        if (menu.count != 3 || !menu.is_cmd[0] ||
            wcscmp(menu.names[0], L"fakeone") != 0) {
            printf("FAIL %-44s count %d first %ls\n", "command list ranked",
                   menu.count, menu.count ? menu.names[0] : L"-");
            failures++;
        } else {
            printf("ok   %-44s\n", "command list ranked");
        }
        dir_menu_update(&menu, L"fkone");
        if (menu.count != 1 || !menu.is_cmd[0] ||
            wcscmp(menu.names[0], L"fakeone") != 0) {
            printf("FAIL %-44s count %d\n", "fuzzy command match", menu.count);
            failures++;
        } else {
            printf("ok   %-44s\n", "fuzzy command match");
        }
        dir_menu_update(&menu, L"fzz");
        if (menu.count != 0) {
            printf("FAIL %-44s count %d\n", "fuzzy rejects non-subsequence",
                   menu.count);
            failures++;
        } else {
            printf("ok   %-44s\n", "fuzzy rejects non-subsequence");
        }
        menu_case("enter runs a highlighted command", "fake\x1b[B\r",
                  "fakeone", L"rice-tab-harness");
        menu_case("right completes the highlighted entry",
                  "fake\x1b[B\x1b[C\r", "fakeone", L"rice-tab-harness");
        router_config.menu_arrows = false;
        run("arrows do not navigate when off", "fake\x1b[CX\r", "fakeX", 0);
        router_config.menu_arrows = true;
        /* the inline suggestion wins over the list on Right */
        router_history_count = 0;
        router_history_add("fakeone alpha", 13, true);
        menu_case("inline suggestion wins over the list", "fake\x1b[C\r",
                  "fakeone alpha", L"rice-tab-harness");
        router_history_count = 0;
        if (got)
            SetEnvironmentVariableW(L"PATH", saved_path);
        else
            SetEnvironmentVariableW(L"PATH", NULL);
        trie_built = false;
    }

    /* option and next-word completion after the command */
    {
        sink out = { (rice_console *)1, NULL, 0, true };

        syntax_lock_init();
        EnterCriticalSection(&syntax_lock);
        syntax_count = 0;
        strcpy(syntax_cache[syntax_count].name, "faketool");
        strcpy(syntax_cache[syntax_count].flags, "--verbose -f --force");
        syntax_cache[syntax_count].state = 2;
        syntax_count++;
        LeaveCriticalSection(&syntax_lock);
        router_history_count = 0;
        router_history_add("faketool --force all", 20, true);
        run("flag completes from the cache", "faketool --v\t\r",
            "faketool --verbose", 0);
        run("history completes the next word", "faketool --f\t\r",
            "faketool --force", 0);
        router_history_count = 0;
        EnterCriticalSection(&syntax_lock);
        syntax_count = 0;
        LeaveCriticalSection(&syntax_lock);
        (void)out;
    }

    /* declarative completion specs from config\specs */
    {
        wchar_t save[1024];
        wchar_t tmp[MAX_PATH];
        wchar_t dir[1024];
        wchar_t path[1024];
        FILE *file;
        DWORD got = GetEnvironmentVariableW(L"LOCALAPPDATA", save,
                                            RICE_ARRAY_LEN(save));

        GetTempPathW(MAX_PATH, tmp);
        SetEnvironmentVariableW(L"LOCALAPPDATA", tmp);
        _snwprintf(dir, RICE_ARRAY_LEN(dir), L"%s\\rice\\config", tmp);
        dir[RICE_ARRAY_LEN(dir) - 1] = 0;
        SHCreateDirectoryExW(NULL, dir, NULL);
        _snwprintf(path, RICE_ARRAY_LEN(path), L"%s\\specs", dir);
        path[RICE_ARRAY_LEN(path) - 1] = 0;
        file = _wfopen(path, L"wb");
        if (file) {
            fputs("# comment line\n"
                  "; the other comment style\n"
                  "\n"
                  "git = add branch checkout commit\n"
                  "git   checkout\t=  -b\n"
                  "git sub = one two\n"
                  "git remote = add remove\n"
                  "npm run = build test\n", file);
            fclose(file);
        }
        specs_loaded = false;
        router_history_count = 0;
        enter(L"");
        run("spec completes a subcommand", "git ch\t\r", "git checkout", 0);
        run("spec completes an option", "git checkout -\t\r",
            "git checkout -b", 0);
        run("longest spec path wins", "git sub o\t\r", "git sub one", 0);
        run("spec skips non-extending words", "git remote x\t\r",
            "git remote x", 0);
        run("spec match is case-insensitive", "GIT CH\t\r", "GIT checkout", 0);
        if (spec_count != 5 || strcmp(specs[1].path, "git checkout") != 0 ||
            strcmp(specs[1].words, "-b") != 0) {
            printf("FAIL %-44s count %d path \"%s\" words \"%s\"\n",
                   "specs file parses", (int)spec_count,
                   spec_count > 1 ? specs[1].path : "",
                   spec_count > 1 ? specs[1].words : "");
            failures++;
        } else {
            printf("ok   %-44s\n", "specs file parses");
        }
        DeleteFileW(path);
        specs_loaded = false;
        spec_count = 0;
        run("missing specs file changes nothing", "git ch\t\r", "git ch", 0);
        router_history_count = 0;
        specs_loaded = false;
        spec_count = 0;
        if (got)
            SetEnvironmentVariableW(L"LOCALAPPDATA", save);
        else
            SetEnvironmentVariableW(L"LOCALAPPDATA", NULL);
        RemoveDirectoryW(dir);
        {
            wchar_t sub[1024];

            _snwprintf(sub, RICE_ARRAY_LEN(sub), L"%s\\rice", tmp);
            sub[RICE_ARRAY_LEN(sub) - 1] = 0;
            RemoveDirectoryW(sub);
        }
    }

    /* next-command ghost from transitions */
    {
        wchar_t save[1024];
        wchar_t tmp[MAX_PATH];
        wchar_t dir[1024];
        wchar_t path[1024];
        DWORD got = GetEnvironmentVariableW(L"LOCALAPPDATA", save,
                                            RICE_ARRAY_LEN(save));

        GetTempPathW(MAX_PATH, tmp);
        SetEnvironmentVariableW(L"LOCALAPPDATA", tmp);
        transition_count = 0;
        transition_seq = 0;
        transitions_loaded = true;
        last_command[0] = 0;
        /* Off by default: an untouched line shows no ghost. */
        transitions_record("git", 3);
        transitions_record("status", 6);
        transitions_record("git", 3);
        transitions_record("status", 6);
        transitions_record("git", 3);
        read_one("", 0, line, sizeof(line));
        if (strstr(captured, "status")) {
            printf("FAIL %-44s\n", "no empty-line ghost by default");
            failures++;
        } else {
            printf("ok   %-44s\n", "no empty-line ghost by default");
        }
        /* Opt in, then the learned pair is offered on the empty line. */
        router_config.transitions = true;
        last_command[0] = 0;
        transition_count = 0;
        transition_seq = 0;
        transitions_record("git", 3);
        transitions_record("status", 6);
        transitions_record("git", 3);
        transitions_record("status", 6);
        transitions_record("git", 3); /* git -> status twice, now on git */
        /* the ghost is painted with the cursor put back before it */
        read_one("", 0, line, sizeof(line));
        if (!strstr(captured, "status") || !strstr(captured, "\x1b[6D")) {
            printf("FAIL %-44s\n", "empty ghost keeps the cursor");
            failures++;
        } else {
            printf("ok   %-44s\n", "empty ghost keeps the cursor");
        }
        run("transition ghost on empty line", "\x1b[C\r", "status", 0);
        router_config.transitions = false;
        last_command[0] = 0;
        transition_count = 0;
        transition_seq = 0;
        _snwprintf(dir, RICE_ARRAY_LEN(dir), L"%s\\rice\\config", tmp);
        dir[RICE_ARRAY_LEN(dir) - 1] = 0;
        _snwprintf(path, RICE_ARRAY_LEN(path), L"%s\\transitions", dir);
        path[RICE_ARRAY_LEN(path) - 1] = 0;
        DeleteFileW(path);
        RemoveDirectoryW(dir);
        {
            wchar_t sub[1024];

            _snwprintf(sub, RICE_ARRAY_LEN(sub), L"%s\\rice", tmp);
            sub[RICE_ARRAY_LEN(sub) - 1] = 0;
            RemoveDirectoryW(sub);
        }
        if (got)
            SetEnvironmentVariableW(L"LOCALAPPDATA", save);
        else
            SetEnvironmentVariableW(L"LOCALAPPDATA", NULL);
    }

    /* routing extras from config, and shell prefixes in the command word */
    {
        char word[64];

        strcpy(router_config.cmd_extra, "mytool");
        strcpy(router_config.pwsh_extra, "deploy");
        if (classify("mytool run") != SHELL_CMD ||
            classify("deploy now") != SHELL_PWSH ||
            command_word("pwsh: git status", 16, word, sizeof(word)) != 3 ||
            strcmp(word, "git") != 0) {
            printf("FAIL %-44s kind %d %d word %s\n", "config routing words",
                   classify("mytool run"), classify("deploy now"), word);
            failures++;
        } else {
            printf("ok   %-44s\n", "config routing words");
        }
        router_config.cmd_extra[0] = 0;
        router_config.pwsh_extra[0] = 0;
    }

    /* theme colour "default" keeps the terminal's own colour */
    {
        char before[16];

        strcpy(before, router_config.color_prompt);
        strcpy(router_config.color_prompt, "default");
        read_one("x", 0, line, sizeof(line));
        strcpy(router_config.color_prompt, before);
        if (strstr(captured, "\x1b[36m")) {
            printf("FAIL %-44s\n", "default theme colour");
            failures++;
        } else {
            printf("ok   %-44s\n", "default theme colour");
        }
    }

    /* cursor style: shape and blink map to DECSCUSR parameters */
    {
        int block_blink, block_steady, under_steady, under_blink, bar_blink;

        strcpy(router_config.cursor_shape, "block");
        router_config.blink_ms = 530;
        block_blink = cursor_style_param();
        router_config.blink_ms = 0;
        block_steady = cursor_style_param();
        strcpy(router_config.cursor_shape, "underline");
        under_steady = cursor_style_param();
        router_config.blink_ms = 530;
        under_blink = cursor_style_param();
        strcpy(router_config.cursor_shape, "bar");
        bar_blink = cursor_style_param();
        strcpy(router_config.cursor_shape, "block");
        router_config.blink_ms = 530;
        if (block_blink != 1 || block_steady != 2 || under_steady != 4 ||
            under_blink != 3 || bar_blink != 5) {
            printf("FAIL %-44s %d %d %d %d %d\n", "cursor style parameters",
                   block_blink, block_steady, under_steady, under_blink,
                   bar_blink);
            failures++;
        } else {
            printf("ok   %-44s\n", "cursor style parameters");
        }
    }

    /* prompt format segments */
    {
        char text[256];

        strcpy(router_config.prompt_format, "%cwd%> ");
        if (!rice_router_prompt_text(text, sizeof(text)) ||
            strlen(text) < 2 ||
            strcmp(text + strlen(text) - 2, "> ") != 0) {
            printf("FAIL %-44s got \"%s\"\n", "prompt default format", text);
            failures++;
        } else {
            printf("ok   %-44s\n", "prompt default format");
        }
        strcpy(router_config.prompt_format, "%exit%%dur%%git%%nope%");
        strcpy(router_last_exit, "7");
        router_last_ms = 1500;
        rice_router_prompt_text(text, sizeof(text));
        strcpy(router_last_exit, "0");
        router_last_ms = 0;
        strcpy(router_config.prompt_format, "%cwd%> ");
        if (strcmp(text, "[7] 1.5s %nope%") != 0) {
            printf("FAIL %-44s got \"%s\"\n", "prompt segments", text);
            failures++;
        } else {
            printf("ok   %-44s\n", "prompt segments");
        }
    }

    /* history toggles: dedupe off and failed lines suggested */
    {
        char suffix[64];

        router_config.history_dedupe = false;
        router_history_count = 0;
        router_history_add("dup", 3, true);
        router_history_add("dup", 3, true);
        router_config.history_dedupe = true;
        router_history_count = 0;
        router_history_add("bad one", 7, false);
        router_config.suggest_failed = true;
        if (router_history_count != 1 ||
            router_history_suggest("bad", 3, suffix, sizeof(suffix)) == 0) {
            printf("FAIL %-44s count %d\n", "history toggles",
                   (int)router_history_count);
            failures++;
        } else {
            printf("ok   %-44s\n", "history toggles");
        }
        router_config.suggest_failed = false;
        router_history_count = 0;
    }

    /* multi-line paste with confirmation: the next line is prefilled */
    {
        char got[64];
        sink out = { (rice_console *)1, NULL, 0, true };

        router_config.confirm_multiline = true;
        stash_len = 0;
        swallow_lf = false;
        script = "one\r\ntwo\r\n";
        script_len = strlen(script);
        script_pos = 0;
        timeout_at = (size_t)-1;
        chunk_limit = 0;
        captured_len = 0;
        captured[0] = 0;
        memset(got, 0, sizeof(got));
        read_line(&out, (rice_console *)1, "C:\\t> ", got, sizeof(got));
        script = "!\r";
        script_len = 2;
        script_pos = 0;
        memset(got, 0, sizeof(got));
        read_line(&out, (rice_console *)1, "C:\\t> ", got, sizeof(got));
        router_config.confirm_multiline = false;
        if (strcmp(got, "two!") != 0) {
            printf("FAIL %-44s got \"%s\"\n", "pasted line is prefilled", got);
            failures++;
        } else {
            printf("ok   %-44s\n", "pasted line is prefilled");
        }
    }

    /* kill_presses = 1 stops an attached child on the first Ctrl+C */
    {
        router_config.kill_presses = 1;
        if (!foreground_exits(false, 1, 2000)) {
            printf("FAIL %-44s\n", "one press is enough when configured");
            failures++;
        } else {
            printf("ok   %-44s\n", "one press is enough when configured");
        }
        router_config.kill_presses = 2;
    }

    /* hidden entries are only listed on request */
    {
        wchar_t p[MAX_PATH];
        dir_menu menu;
        int hidden_off;
        int hidden_on;

        _snwprintf(p, MAX_PATH, L"%s\\zzhidden.txt", root);
        p[MAX_PATH - 1] = 0;
        touch(p);
        SetFileAttributesW(p, FILE_ATTRIBUTE_HIDDEN);
        enter(L"");
        dir_menu_update(&menu, L"zzhidden");
        hidden_off = menu.count;
        router_config.show_hidden = true;
        dir_menu_update(&menu, L"zzhidden");
        hidden_on = menu.count;
        router_config.show_hidden = false;
        DeleteFileW(p);
        if (hidden_off != 0 || hidden_on != 1) {
            printf("FAIL %-44s off %d on %d\n", "hidden files follow config",
                   hidden_off, hidden_on);
            failures++;
        } else {
            printf("ok   %-44s\n", "hidden files follow config");
        }
    }

    /* backspace over a line brings the rest back as gray ghost text */
    {
        wchar_t gp[MAX_PATH];

        _snwprintf(gp, MAX_PATH, L"%s\\ghostfile.txt", root);
        gp[MAX_PATH - 1] = 0;
        touch(gp);
        enter(L"");
        router_history_count = 0;
        router_history_add("ghostfile.txt", 13, true);
        read_one("ghostfile.tx\x7f", 0, line, sizeof(line));
        if (count_in_last_frame("\x1b[90mxt") != 1) {
            printf("FAIL %-44s\n", "backspace restores the ghost");
            failures++;
        } else {
            printf("ok   %-44s\n", "backspace restores the ghost");
        }
        DeleteFileW(gp);
        router_history_count = 0;
    }
    /* the ghost of a path keeps its color */
    {
        enter(L"");
        router_history_count = 0;
        router_history_add(".\\build\\rice.exe", 16, true);
        read_one(".\\", 0, line, sizeof(line));
        if (count_in_last_frame("\x1b[90mbuild") != 1) {
            printf("FAIL %-44s\n", "path ghost is gray");
            failures++;
        } else {
            printf("ok   %-44s\n", "path ghost is gray");
        }
        router_history_count = 0;
    }

    /* [keys] rebinds the line editor; defaults stay for keys not overridden */
    {
        rice_config_defaults(&router_config);
        router_history_count = 0;
        router_history_add("first", 5, true);
        router_history_add("second", 6, true);

        strcpy(router_config.keys[0].action, "history-prev");
        strcpy(router_config.keys[0].key, "ctrl-y");
        router_config.key_count = 1;
        run("keys: ctrl+y recalls history", "\x19\r", "second", 0);

        rice_config_defaults(&router_config);
        strcpy(router_config.keys[0].action, "history-search");
        strcpy(router_config.keys[0].key, "ctrl-s");
        strcpy(router_config.keys[1].action, "move-left");
        strcpy(router_config.keys[1].key, "ctrl-r");
        router_config.key_count = 2;
        run("keys: ctrl+s searches", "\x13\r", "second", 0);
        run("keys: ctrl+r rebound", "\x12\r", "", 0);

        rice_config_defaults(&router_config);
        strcpy(router_config.keys[0].action, "move-left");
        strcpy(router_config.keys[0].key, "right");
        router_config.key_count = 1;
        run("keys: right moves left", "ab\x1b[CX\r", "aXb", 0);

        rice_config_defaults(&router_config);
        router_history_count = 0;
    }

    printf("\n%s (%d failure%s)\n", failures ? "FAILED" : "PASSED", failures,
           failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}