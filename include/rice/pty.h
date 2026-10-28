/* Pseudo terminal: spawns a shell and exposes its byte stream.
 *
 * The child gets a real terminal (ConPTY on Windows), so prompts, colours,
 * line editing and interactive programs all behave normally.
 */
#ifndef RICE_PTY_H
#define RICE_PTY_H

#include "rice/rice.h"

typedef struct rice_pty rice_pty;

/* Called from the reader thread. len == 0 signals end of stream. */
typedef void (*rice_pty_output_fn)(void *user, const char *data, size_t len);

typedef struct {
    const char *shell;   /* NULL = platform default */
    const char *command; /* NULL = interactive shell */
    int cols, rows;
    rice_pty_output_fn on_output;
    void *user;
} rice_pty_options;

rice_pty *rice_pty_spawn(const rice_pty_options *options);
int rice_pty_write(rice_pty *pty, const void *data, size_t len);
int rice_pty_resize(rice_pty *pty, int cols, int rows);

/* Returns true when the child exited. timeout_ms < 0 waits forever. */
bool rice_pty_wait(rice_pty *pty, int *exit_code, int timeout_ms);
void rice_pty_free(rice_pty *pty);

#endif /* RICE_PTY_H */
