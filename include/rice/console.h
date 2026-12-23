/* Console: the terminal rice itself runs inside.
 *
 * Opens the host terminal with VT processing enabled. RAW mode leaves input
 * unprocessed: the router runs its own line editor on top of it (echo,
 * editing, Tab completion) and the shell relay forwards bytes unchanged.
 * LINE mode keeps the host console's editing for the one-shot -x path.
 */
#ifndef RICE_CONSOLE_H
#define RICE_CONSOLE_H

#include "rice/rice.h"

typedef enum {
    RICE_CONSOLE_RAW = 0,
    RICE_CONSOLE_LINE = 1,
} rice_console_mode;

typedef struct rice_console rice_console;

/* Optional tee of everything that crosses the terminal: output as written
 * (UTF-8) and input as read. Used by the session journal. */
typedef void (*rice_console_journal_fn)(void *user, bool input,
                                        const char *data, size_t len);
void rice_console_set_journal(rice_console *console,
                              rice_console_journal_fn fn, void *user);

/* NULL when stdin/stdout are not a terminal. interactive mode may adopt
 * CONIN$/CONOUT$ for ConPTY sessions; batch mode (-x/-c) only runs when the
 * standard handles are already consoles, so redirection keeps working. */
rice_console *rice_console_open(rice_console_mode mode, bool interactive);

/* Restores the original console modes. */
void rice_console_close(rice_console *console);

/* UTF-8 in, rendered by the host terminal. Safe to call from one writer
 * thread while the main thread reads or polls the size. */
void rice_console_write(rice_console *console, const char *data, size_t len);

/* Returns bytes read, 0 on timeout, -1 when the console is gone. */
int rice_console_read(rice_console *console, char *buf, size_t cap, int timeout_ms);

bool rice_console_size(rice_console *console, int *cols, int *rows);

/* Restores the console modes rice saved when it opened the terminal, so an
 * interactive child (node, python, ssh) sees a normal console. */
void rice_console_suspend(rice_console *console);

/* Re-applies rice's modes after the child exits. */
void rice_console_resume(rice_console *console);

/* Cursor column; 0 when the cursor sits at the start of a line. */
int rice_console_column(rice_console *console);

/* Cursor position inside the visible window, 0-based. False when the
 * console cannot be queried. */
bool rice_console_position(rice_console *console, int *col, int *row);

/* Ctrl+C key records waiting in the input buffer. They only land there
 * when processed input is off, so Ctrl+C is a record and not an event.
 * Peeks: the records stay in the buffer for the child. */
int rice_console_ctrl_c_pending(rice_console *console);

/* True when rice adopted CONIN$/CONOUT$ because its standard handles were
 * pty handles, not the terminal itself (ConPTY). There Ctrl+C typed in the
 * terminal only reaches the console as a raw record. */
bool rice_console_adopted(rice_console *console);

/* Drops whatever is waiting in the input buffer. Used after a forced
 * Ctrl+C kill so the stale records do not cancel the next line. */
void rice_console_flush_input(rice_console *console);

#endif /* RICE_CONSOLE_H */
