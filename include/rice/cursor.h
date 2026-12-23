/* Cursor: mouse cursor themes for the windows rice owns.
 *
 * Native Windows cursor files only (.cur and .ani); PNG, SVG and custom
 * image rendering are deliberately unsupported. rice.exe runs inside
 * someone else's terminal and never touches its cursor - only rice-gui
 * applies a theme, and only to its own window.
 *
 * A theme is a directory of arrow.cur, ibeam.cur, hand.cur and resize.cur
 * (either extension), under %LOCALAPPDATA%\rice\themes\<theme>\. Individual
 * overrides from [cursor.overrides] win over the theme, and a missing file
 * falls back to the system cursor for that role.
 *
 * This header is the platform seam: another OS gets its own
 * cursor_<platform>.c behind the same functions.
 */
#ifndef RICE_CURSOR_H
#define RICE_CURSOR_H

#include <windows.h>

#define RICE_CURSOR_COUNT 4

typedef enum {
    RICE_CURSOR_DEFAULT = 0, /* arrow: the window at rest */
    RICE_CURSOR_TEXT,       /* ibeam: over the terminal grid */
    RICE_CURSOR_LINK,       /* hand */
    RICE_CURSOR_RESIZE,     /* window borders */
} rice_cursor_role;

typedef struct {
    HCURSOR handles[RICE_CURSOR_COUNT];
} rice_cursors;

/* (Re)loads the configured theme and overrides; safe to call again. */
void rice_cursors_load(rice_cursors *cursors);

/* Destroys what was loaded. System cursors are never touched, so nothing
 * else has to be restored. */
void rice_cursors_free(rice_cursors *cursors);

/* Cursor for a role, or NULL when the system default should be kept. */
HCURSOR rice_cursors_get(const rice_cursors *cursors, rice_cursor_role role);

#endif /* RICE_CURSOR_H */
