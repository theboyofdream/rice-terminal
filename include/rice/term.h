/* Terminal core: a cell grid driven by a small VT parser.
 *
 * This is the part of a terminal that turns bytes into screen state. It has
 * no Windows dependency and no renderer: feed it UTF-8, then read the cells
 * and draw them however the host likes.
 */
#ifndef RICE_TERM_H
#define RICE_TERM_H

#include "rice/rice.h"

typedef struct rice_term rice_term;

enum {
    RICE_CELL_BOLD = 1 << 0,
    RICE_CELL_DIM = 1 << 1,
    RICE_CELL_ITALIC = 1 << 2,
    RICE_CELL_UNDERLINE = 1 << 3,
    RICE_CELL_REVERSE = 1 << 4,
    RICE_CELL_FG_DEFAULT = 1 << 5,
    RICE_CELL_BG_DEFAULT = 1 << 6,
};

typedef struct {
    uint32_t codepoint;
    uint32_t fg; /* 0xRRGGBB, ignored when RICE_CELL_FG_DEFAULT */
    uint32_t bg; /* 0xRRGGBB, ignored when RICE_CELL_BG_DEFAULT */
    uint16_t flags;
    uint8_t width; /* 1 = normal, 2 = wide lead, 0 = wide continuation */
} rice_term_cell;

/* Called when the terminal itself must answer the program (cursor position
 * reports, device attributes). The host forwards the bytes to the child. */
typedef void (*rice_term_write_fn)(void *user, const char *data, size_t len);

rice_term *rice_term_new(int cols, int rows);
void rice_term_free(rice_term *term);

/* Clears the screen and resets attributes, cursor and scroll region. */
void rice_term_reset(rice_term *term);

/* Keeps the top-left region of the screen when the grid is re-shaped. */
void rice_term_resize(rice_term *term, int cols, int rows);
void rice_term_feed(rice_term *term, const char *data, size_t len);

int rice_term_cols(const rice_term *term);
int rice_term_rows(const rice_term *term);
int rice_term_cursor_x(const rice_term *term);
int rice_term_cursor_y(const rice_term *term);
bool rice_term_cursor_visible(const rice_term *term);
bool rice_term_alt_screen(const rice_term *term);

/* Incremented whenever the main screen scrolls, so a host can keep its own
 * prompt marker attached to the right line. */
int rice_term_scroll_count(const rice_term *term);

/* Scrollback: lines that left the top of the screen, oldest first. A host
 * draws row `y` of a view scrolled back `n` lines from the live screen as
 * history[history_lines - n + y], or the live grid when that index is past
 * the end of the history. */
int rice_term_history_lines(const rice_term *term);
const rice_term_cell *rice_term_history_cell_at(const rice_term *term, int line,
                                                int x);

/* NULL when x or y is outside the grid. */
const rice_term_cell *rice_term_cell_at(const rice_term *term, int x, int y);

/* Last OSC 0/2 title, or "" when the program has not set one. */
const char *rice_term_title(const rice_term *term);

void rice_term_set_writer(rice_term *term, rice_term_write_fn write, void *user);

/* Display width of UTF-8 text in cells (wide characters count as two). */
int rice_text_width(const char *text, size_t len);

#endif /* RICE_TERM_H */
