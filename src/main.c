/* rice - a small, fast terminal emulator
 *
 * Default mode is a router: one prompt that runs each command in the shell
 * that understands it. -s / -c pin a single shell instead.
 */

#include "rice/console.h"
#include "rice/install.h"
#include "rice/pty.h"
#include "rice/rice.h"
#include "rice/router.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#else
#include <time.h>
#endif

typedef struct {
    rice_console *console;
    rice_pty *pty;
    atomic_int exited;
} app;

#ifdef _WIN32
/* argv from the CRT is decoded with the ANSI codepage; rebuild it from the
 * UTF-16 command line so non-ASCII arguments survive. */
static char **platform_args(int argc, char **argv, int *count)
{
    int wide_count = 0;
    LPWSTR *wide = CommandLineToArgvW(GetCommandLineW(), &wide_count);
    char **out;
    int i;

    if (!wide || wide_count <= 0) {
        *count = argc;
        return argv;
    }

    out = calloc((size_t)wide_count + 1, sizeof(*out));
    if (!out) {
        LocalFree(wide);
        *count = argc;
        return argv;
    }

    for (i = 0; i < wide_count; i++) {
        int bytes = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, NULL, 0, NULL, NULL);

        out[i] = bytes > 0 ? malloc((size_t)bytes) : NULL;
        if (out[i])
            WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, out[i], bytes, NULL, NULL);
        else
            out[i] = "";
    }

    LocalFree(wide);
    *count = wide_count;
    return out;
}
#else
static char **platform_args(int argc, char **argv, int *count)
{
    *count = argc;
    return argv;
}
#endif

static void sleep_ms(int ms)
{
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts;

    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
#endif
}

static void on_output(void *user, const char *data, size_t len)
{
    app *ctx = user;

    if (len == 0) {
        atomic_store(&ctx->exited, 1);
        return;
    }

    if (ctx->console)
        rice_console_write(ctx->console, data, len);
    else {
        fwrite(data, 1, len, stdout);
        fflush(stdout);
    }
}

static void usage(FILE *stream, const char *program)
{
    fprintf(stream,
            "rice %s - a small terminal emulator\n"
            "\n"
            "usage: %s [options]\n"
            "\n"
            "options:\n"
            "  -x, --exec CMD      auto-route one command (cmd or pwsh) and exit\n"
            "  -s, --shell PATH    pin one shell instead of routing\n"
            "  -c, --command CMD   run CMD in the pinned shell and exit\n"
            "      --banner        show the version banner at the router prompt\n"
            "  -h, --help          show this help\n"
            "  -v, --version       show version\n"
            "\n"
            "commands:\n"
            "  install [--no-path] [--dir PATH]\n"
            "                      install for this user under %%LOCALAPPDATA%%\n"
            "  setup               alias for install\n"
            "  uninstall [--purge] remove it again (--purge drops cache too)\n"
            "\n"
            "with no options, rice starts a router prompt: cmd syntax runs in\n"
            "cmd.exe, PowerShell cmdlets run in pwsh. `exit` leaves the router.\n"
            "\n"
            "examples:\n"
            "  %s                      router prompt\n"
            "  %s -x \"Get-ChildItem\"   run one PowerShell command\n"
            "  %s -s pwsh              pin PowerShell for the whole session\n"
            "  %s -c \"echo hi\"         one command in the pinned shell\n",
            RICE_VERSION_STRING, program, program, program, program, program);
}

int main(int argc, char **argv)
{
    const char *shell = NULL;
    const char *command = NULL;
    const char *exec_line = NULL;
    const char *install_dir = NULL;
    bool do_install = false;
    bool do_uninstall = false;
    bool purge = false;
    bool no_path = false;
    bool banner = false;
    char **args;
    int arg_count;
    int i;

    args = platform_args(argc, argv, &arg_count);

    for (i = 1; i < arg_count; i++) {
        const char *arg = args[i];

        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            usage(stdout, args[0]);
            return 0;
        }
        if (strcmp(arg, "-v") == 0 || strcmp(arg, "--version") == 0) {
            printf("rice %s (%s)\n", RICE_VERSION_STRING,
                   sizeof(void *) == 8 ? "x86_64" : "x86");
            return 0;
        }
        if (strcmp(arg, "-s") == 0 || strcmp(arg, "--shell") == 0) {
            if (++i >= arg_count) {
                fprintf(stderr, "rice: %s needs a value\n", arg);
                return 2;
            }
            shell = args[i];
            continue;
        }
        if (strncmp(arg, "--shell=", 8) == 0) {
            shell = arg + 8;
            continue;
        }
        if (strcmp(arg, "-c") == 0 || strcmp(arg, "--command") == 0) {
            if (++i >= arg_count) {
                fprintf(stderr, "rice: %s needs a value\n", arg);
                return 2;
            }
            command = args[i];
            continue;
        }
        if (strncmp(arg, "--command=", 10) == 0) {
            command = arg + 10;
            continue;
        }
        if (strcmp(arg, "-x") == 0 || strcmp(arg, "--exec") == 0) {
            if (++i >= arg_count) {
                fprintf(stderr, "rice: %s needs a value\n", arg);
                return 2;
            }
            exec_line = args[i];
            continue;
        }
        if (strncmp(arg, "--exec=", 7) == 0) {
            exec_line = arg + 7;
            continue;
        }
        if (strcmp(arg, "install") == 0 || strcmp(arg, "setup") == 0) {
            do_install = true;
            continue;
        }
        if (strcmp(arg, "uninstall") == 0) {
            do_uninstall = true;
            continue;
        }
        if (strcmp(arg, "--dir") == 0) {
            if (++i >= arg_count) {
                fprintf(stderr, "rice: %s needs a value\n", arg);
                return 2;
            }
            install_dir = args[i];
            continue;
        }
        if (strncmp(arg, "--dir=", 6) == 0) {
            install_dir = arg + 6;
            continue;
        }
        if (strcmp(arg, "--purge") == 0) {
            purge = true;
            continue;
        }
        if (strcmp(arg, "--no-path") == 0) {
            no_path = true;
            continue;
        }
        if (strcmp(arg, "--banner") == 0) {
            banner = true;
            continue;
        }
        fprintf(stderr, "rice: unknown option '%s'\n\n", arg);
        usage(stderr, args[0]);
        return 2;
    }

    if (do_install)
        return rice_install(install_dir, no_path);
    if (do_uninstall)
        return rice_uninstall(purge);

    if (exec_line) {
        rice_console *console = rice_console_open(RICE_CONSOLE_LINE, false);
        int code = rice_router_exec(console, exec_line);

        rice_console_close(console);
        return code;
    }

    if (!shell && !command) {
        /* The router runs its own raw-mode line editor (editing, echo and
         * Tab completion); the host line editor cannot be intercepted. */
        rice_console *console = rice_console_open(RICE_CONSOLE_RAW, true);
        int code;

        if (!console) {
            fprintf(stderr, "rice: not running in a console; use -x or -c\n");
            return 1;
        }
        code = rice_router_run(console, banner);
        rice_console_close(console);
        return code;
    }

    {
        rice_console *console = rice_console_open(RICE_CONSOLE_RAW, command == NULL);
        app ctx;
        rice_pty_options options;
        int cols = 120, rows = 30;
        int exit_code = 0;

        if (console)
            rice_console_size(console, &cols, &rows);
        else if (!command) {
            fprintf(stderr, "rice: not running in a console; use -c to run a command\n");
            return 1;
        }

        memset(&ctx, 0, sizeof(ctx));
        ctx.console = console;
        atomic_init(&ctx.exited, 0);

        memset(&options, 0, sizeof(options));
        options.shell = shell;
        options.command = command;
        options.cols = cols;
        options.rows = rows;
        options.on_output = on_output;
        options.user = &ctx;

        ctx.pty = rice_pty_spawn(&options);
        if (!ctx.pty) {
            fprintf(stderr, "rice: failed to start %s\n", shell ? shell : "the shell");
            rice_console_close(console);
            return 1;
        }

        if (console) {
            char buf[4096];

            while (!atomic_load(&ctx.exited)) {
                int new_cols, new_rows;

                /* The child exiting is the reliable end signal: ConPTY does
                 * not close its output pipe on its own. */
                rice_pty_wait(ctx.pty, NULL, 0);

                if (rice_console_size(console, &new_cols, &new_rows) &&
                    (new_cols != cols || new_rows != rows)) {
                    cols = new_cols;
                    rows = new_rows;
                    rice_pty_resize(ctx.pty, cols, rows);
                }

                {
                    int got = rice_console_read(console, buf, sizeof(buf), 30);

                    if (got < 0)
                        break;
                    if (got > 0 && rice_pty_write(ctx.pty, buf, (size_t)got) != 0)
                        break;
                }
            }
        } else {
            while (!atomic_load(&ctx.exited)) {
                rice_pty_wait(ctx.pty, NULL, 0);
                sleep_ms(5);
            }
        }

        if (!rice_pty_wait(ctx.pty, &exit_code, 2000))
            exit_code = 0;

        rice_pty_free(ctx.pty);
        rice_console_close(console);
        return exit_code;
    }
}
