/* Router: one prompt, commands dispatched to cmd or PowerShell.
 *
 * Rice inspects each line, runs it in the shell that understands it, and
 * streams the output back. The working directory is tracked by rice so
 * `cd` persists across both shells.
 */
#ifndef RICE_ROUTER_H
#define RICE_ROUTER_H

#include "rice/console.h"

#define RICE_ROUTER_EXIT (-2)

/* The host side of the router. The console build writes to a real console;
 * the GUI writes into its terminal grid and feeds keyboard bytes back. */
typedef struct rice_router_io rice_router_io;
struct rice_router_io {
    void *user;

    /* UTF-8 output. May be called from the PTY reader thread. */
    void (*write)(void *user, const char *data, size_t len);

    /* Blocking read with a timeout: >0 bytes, 0 on timeout, <0 when the
     * host is going away. Only used for interactive commands. */
    int (*read)(void *user, char *buf, size_t cap, int timeout_ms);

    /* Current terminal size, used when spawning an interactive command. */
    bool (*size)(void *user, int *cols, int *rows);

    /* Called before and after an interactive child takes the terminal. */
    void (*tty)(void *user, bool interactive);

    /* Lets the host resize the PTY while the child is running; NULL
     * detaches. The pointer is a rice_pty. */
    void (*attach)(void *user, void *pty);

    /* Reports the running non-interactive child as a job handle the host
     * may terminate to interrupt it, then NULL when it finishes. Optional. */
    void (*child)(void *user, void *job);
};

/* Interactive loop. console may be NULL only for rice_router_exec().
 * `banner` prints the version line before the first prompt. */
int rice_router_run(rice_console *console, bool banner);

/* Runs a single auto-detected command (used by -x). Returns its exit code. */
int rice_router_exec(rice_console *console, const char *line);

/* Runs one line through the router using a host-provided terminal. Returns
 * the exit code, or RICE_ROUTER_EXIT for `exit`/`quit`. When allow_tty is
 * true, interactive programs run under a pseudo terminal. */
int rice_router_exec_io(const char *line, const rice_router_io *io,
                        bool allow_tty);

/* UTF-8 "cwd> " prompt text for hosts with their own line editor. */
bool rice_router_prompt_text(char *buf, size_t cap);

#endif /* RICE_ROUTER_H */
