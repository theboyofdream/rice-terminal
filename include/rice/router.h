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

/* Interactive loop. console may be NULL only for rice_router_exec(). */
int rice_router_run(rice_console *console);

/* Runs a single auto-detected command (used by -x). Returns its exit code. */
int rice_router_exec(rice_console *console, const char *line);

#endif /* RICE_ROUTER_H */
