#include "rice/term.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RICE_CSI_PARAMS 16
#define RICE_OSC_MAX 255

/* Scrollback budget, in lines and in cells (16 bytes each). The cell limit is
 * what actually bounds memory: 262144 cells is about 4 MiB at any width. */
#define RICE_HISTORY_MAX_LINES 2000
#define RICE_HISTORY_MAX_CELLS 262144

typedef struct {
    rice_term_cell *cells;
    int cols; /* cells of valid content */
    int cap;  /* cells allocated */
} rice_history_line;

enum parser_state {
    PS_GROUND = 0,
    PS_ESCAPE,
    PS_CSI,
    PS_OSC,
    PS_OSC_ESC,
    PS_IGNORE,
    PS_IGNORE_ESC,
    PS_CHARSET,
};

struct rice_term {
    int cols, rows;
    rice_term_cell *cells;

    int cx, cy;
    bool wrap_pending;
    bool autowrap;
    bool cursor_visible;
    int scroll_top, scroll_bottom;
    int scroll_count;

    /* Scrollback. Oldest line first: history[history_head] is the top of the
     * buffer, and the ring wraps at RICE_HISTORY_MAX_LINES. */
    rice_history_line *history;
    int history_len;
    int history_head;
    int history_cells;

    uint32_t fg, bg;
    uint16_t flags;

    /* DECSC */
    int saved_x, saved_y;
    uint32_t saved_fg, saved_bg;
    uint16_t saved_flags;

    /* Alternate screen (CSI ? 1049 h). The primary screen is parked here. */
    bool alt;
    rice_term_cell *parked_cells;
    int parked_cols, parked_rows;
    int parked_x, parked_y;
    uint32_t parked_fg, parked_bg;
    uint16_t parked_flags;
    int parked_top, parked_bottom;

    int state;
    int params[RICE_CSI_PARAMS];
    int param_count;
    int param;
    bool param_seen;
    char prefix;
    char intermediate;

    char osc[RICE_OSC_MAX + 1];
    size_t osc_len;
    char title[RICE_OSC_MAX + 1];

    uint32_t utf_cp;
    int utf_need;

    rice_term_write_fn writer;
    void *writer_user;
};

/* ---------------------------------------------------------------- */
/* colours                                                          */
/* ---------------------------------------------------------------- */

static const uint32_t base_palette[16] = {
    0x0C0C0C, 0xC50F1F, 0x13A10E, 0xC19C00,
    0x0037DA, 0x881798, 0x3A96DD, 0xCCCCCC,
    0x767676, 0xE74856, 0x16C60C, 0xF9F1A5,
    0x3B78FF, 0xB4009E, 0x61D6D6, 0xF2F2F2,
};

static uint32_t palette_color(int index)
{
    static const int steps[6] = { 0, 95, 135, 175, 215, 255 };

    if (index < 0)
        index = 0;
    if (index < 16)
        return base_palette[index];
    if (index < 232) {
        int cube = index - 16;

        return ((uint32_t)steps[cube / 36] << 16) |
               ((uint32_t)steps[(cube / 6) % 6] << 8) |
               (uint32_t)steps[cube % 6];
    }
    if (index < 256) {
        uint32_t level = (uint32_t)(8 + (index - 232) * 10);

        return (level << 16) | (level << 8) | level;
    }
    return base_palette[7];
}

/* ---------------------------------------------------------------- */
/* width                                                            */
/* ---------------------------------------------------------------- */

static int codepoint_width(uint32_t cp)
{
    if (cp == 0 || cp < 0x20)
        return 1;
    if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x0483 && cp <= 0x0489) ||
        (cp >= 0x0591 && cp <= 0x05BD) || (cp >= 0x0610 && cp <= 0x061A) ||
        (cp >= 0x064B && cp <= 0x065F) || (cp >= 0x0670 && cp <= 0x0670) ||
        (cp >= 0x06D6 && cp <= 0x06DC) || (cp >= 0x0730 && cp <= 0x074A) ||
        (cp >= 0x07A6 && cp <= 0x07B0) || (cp >= 0x0900 && cp <= 0x0903) ||
        (cp >= 0x093A && cp <= 0x094F) || (cp >= 0x0951 && cp <= 0x0957) ||
        (cp >= 0x0E31 && cp <= 0x0E31) || (cp >= 0x0E34 && cp <= 0x0E3A) ||
        (cp >= 0x0E47 && cp <= 0x0E4E) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x20D0 && cp <= 0x20FF) ||
        (cp >= 0xFE20 && cp <= 0xFE2F))
        return 0;

    if ((cp >= 0x1100 && cp <= 0x115F) || cp == 0x2329 || cp == 0x232A ||
        (cp >= 0x2E80 && cp <= 0xA4CF && cp != 0x303F) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE19) || (cp >= 0xFE30 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) || (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1F300 && cp <= 0x1F64F) || (cp >= 0x1F900 && cp <= 0x1F9FF) ||
        (cp >= 0x20000 && cp <= 0x3FFFD))
        return 2;
    return 1;
}

int rice_text_width(const char *text, size_t len)
{
    size_t i = 0;
    int width = 0;

    while (i < len) {
        unsigned char b = (unsigned char)text[i++];
        uint32_t cp;

        if (b < 0x80) {
            cp = b;
        } else if (b >= 0xC2 && b <= 0xDF && i < len) {
            cp = (uint32_t)(b & 0x1F) << 6;
            cp |= (uint32_t)((unsigned char)text[i++] & 0x3F);
        } else if (b >= 0xE0 && b <= 0xEF && i + 1 < len) {
            cp = (uint32_t)(b & 0x0F) << 12;
            cp |= (uint32_t)((unsigned char)text[i++] & 0x3F) << 6;
            cp |= (uint32_t)((unsigned char)text[i++] & 0x3F);
        } else if (b >= 0xF0 && b <= 0xF4 && i + 2 < len) {
            cp = (uint32_t)(b & 0x07) << 18;
            cp |= (uint32_t)((unsigned char)text[i++] & 0x3F) << 12;
            cp |= (uint32_t)((unsigned char)text[i++] & 0x3F) << 6;
            cp |= (uint32_t)((unsigned char)text[i++] & 0x3F);
        } else {
            cp = 0xFFFD;
        }
        width += codepoint_width(cp);
    }
    return width;
}

/* ---------------------------------------------------------------- */
/* grid helpers                                                     */
/* ---------------------------------------------------------------- */

static rice_term_cell blank_cell(const rice_term *term)
{
    rice_term_cell cell;

    memset(&cell, 0, sizeof(cell));
    cell.fg = term->fg;
    cell.bg = term->bg;
    cell.flags = (uint16_t)((term->flags & RICE_CELL_BG_DEFAULT) |
                            RICE_CELL_FG_DEFAULT);
    cell.width = 1;
    return cell;
}

static void fill_cells(const rice_term *term, rice_term_cell *cells, int count)
{
    rice_term_cell blank = blank_cell(term);
    int i;

    for (i = 0; i < count; i++)
        cells[i] = blank;
}

static void clear_row(rice_term *term, int y, int x0, int x1)
{
    if (y < 0 || y >= term->rows)
        return;
    if (x0 < 0)
        x0 = 0;
    if (x1 > term->cols)
        x1 = term->cols;
    if (x0 < x1)
        fill_cells(term, term->cells + y * term->cols + x0, x1 - x0);
}

static void clear_screen(rice_term *term)
{
    fill_cells(term, term->cells, term->cols * term->rows);
}

static void move_to(rice_term *term, int x, int y)
{
    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    if (x >= term->cols)
        x = term->cols - 1;
    if (y >= term->rows)
        y = term->rows - 1;
    term->cx = x;
    term->cy = y;
    term->wrap_pending = false;
}

/* ---------------------------------------------------------------- */
/* scrollback                                                       */
/* ---------------------------------------------------------------- */

static void history_clear(rice_term *term)
{
    int i;

    if (!term->history)
        return;
    for (i = 0; i < RICE_HISTORY_MAX_LINES; i++) {
        free(term->history[i].cells);
        term->history[i].cells = NULL;
        term->history[i].cols = 0;
        term->history[i].cap = 0;
    }
    term->history_len = 0;
    term->history_head = 0;
    term->history_cells = 0;
}

/* Drops the oldest line but keeps its buffer: a long session reuses the ring
 * slots instead of allocating once per scrolled line. */
static void history_drop_oldest(rice_term *term)
{
    rice_history_line *line;

    if (term->history_len <= 0)
        return;
    line = &term->history[term->history_head];
    term->history_cells -= line->cols;
    line->cols = 0;
    term->history_head = (term->history_head + 1) % RICE_HISTORY_MAX_LINES;
    term->history_len--;
}

static void history_push_line(rice_term *term, const rice_term_cell *cells)
{
    rice_history_line *slot;
    rice_term_cell *grown;

    if (!term->history || term->cols <= 0 || term->cols > RICE_HISTORY_MAX_CELLS)
        return;
    while (term->history_len == RICE_HISTORY_MAX_LINES ||
           term->history_cells + term->cols > RICE_HISTORY_MAX_CELLS)
        history_drop_oldest(term);
    slot = &term->history[(term->history_head + term->history_len) %
                          RICE_HISTORY_MAX_LINES];
    if (slot->cap < term->cols) {
        grown = realloc(slot->cells, (size_t)term->cols * sizeof(*grown));
        if (!grown)
            return;
        slot->cells = grown;
        slot->cap = term->cols;
    }
    memcpy(slot->cells, cells, (size_t)term->cols * sizeof(*cells));
    slot->cols = term->cols;
    term->history_len++;
    term->history_cells += term->cols;
}

static bool row_is_blank(const rice_term *term, int y)
{
    const rice_term_cell *row = term->cells + (size_t)y * (size_t)term->cols;
    int x;

    for (x = 0; x < term->cols; x++)
        if (row[x].codepoint != 0 && row[x].codepoint != ' ')
            return false;
    return true;
}

/* A full-screen clear (ED 2) is how `cls` and every ConPTY child starts. Keep
 * the visible lines in scrollback instead of dropping them, so a TUI that
 * clears on startup does not take the shell history with it. ED 3 also drops
 * the scrollback, which is what rice's own `cls` asks for. */
static void history_push_screen(rice_term *term)
{
    int last = term->rows - 1, y;

    if (term->alt)
        return;
    while (last >= 0 && row_is_blank(term, last))
        last--;
    for (y = 0; y <= last; y++)
        history_push_line(term, term->cells + (size_t)y * (size_t)term->cols);
}

static void scroll_up_region(rice_term *term, int top, int bottom, int count)
{
    int height = bottom - top + 1;

    if (count <= 0 || height <= 0)
        return;
    if (count > height)
        count = height;
    if (count < height) {
        if (!term->alt && top == 0 && bottom == term->rows - 1) {
            int y;

            for (y = 0; y < count; y++)
                history_push_line(term,
                                  term->cells + (size_t)y * (size_t)term->cols);
        }
        memmove(term->cells + top * term->cols,
                term->cells + (top + count) * term->cols,
                (size_t)(height - count) * (size_t)term->cols *
                    sizeof(rice_term_cell));
    }
    fill_cells(term, term->cells + (bottom - count + 1) * term->cols,
               count * term->cols);
    if (!term->alt && top == 0 && bottom == term->rows - 1)
        term->scroll_count += count;
}

static void scroll_down_region(rice_term *term, int top, int bottom, int count)
{
    int height = bottom - top + 1;

    if (count <= 0 || height <= 0)
        return;
    if (count > height)
        count = height;
    if (count < height)
        memmove(term->cells + (top + count) * term->cols,
                term->cells + top * term->cols,
                (size_t)(height - count) * (size_t)term->cols *
                    sizeof(rice_term_cell));
    fill_cells(term, term->cells + top * term->cols, count * term->cols);
}

static void linefeed(rice_term *term)
{
    term->wrap_pending = false;
    if (term->cy == term->scroll_bottom) {
        scroll_up_region(term, term->scroll_top, term->scroll_bottom, 1);
    } else if (term->cy < term->rows - 1) {
        term->cy++;
    }
}

static void reverse_index(rice_term *term)
{
    term->wrap_pending = false;
    if (term->cy == term->scroll_top)
        scroll_down_region(term, term->scroll_top, term->scroll_bottom, 1);
    else if (term->cy > 0)
        term->cy--;
}

static void save_cursor(rice_term *term)
{
    term->saved_x = term->cx;
    term->saved_y = term->cy;
    term->saved_fg = term->fg;
    term->saved_bg = term->bg;
    term->saved_flags = term->flags;
}

static void restore_cursor(rice_term *term)
{
    move_to(term, term->saved_x, term->saved_y);
    term->fg = term->saved_fg;
    term->bg = term->saved_bg;
    term->flags = term->saved_flags;
}

/* ---------------------------------------------------------------- */
/* alternate screen                                                 */
/* ---------------------------------------------------------------- */

static rice_term_cell *grid_alloc(int cols, int rows)
{
    size_t count = (size_t)cols * (size_t)rows;

    if (count == 0)
        count = 1;
    return malloc(count * sizeof(rice_term_cell));
}

static rice_term_cell *grid_resize(rice_term_cell *cells, int old_cols,
                                   int old_rows, int cols, int rows,
                                   const rice_term *term)
{
    rice_term_cell *next = grid_alloc(cols, rows);
    int y, copy_cols;

    if (!next)
        return NULL;
    fill_cells(term, next, cols * rows);
    copy_cols = old_cols < cols ? old_cols : cols;
    for (y = 0; y < old_rows && y < rows; y++)
        memcpy(next + (size_t)y * (size_t)cols,
               cells + (size_t)y * (size_t)old_cols,
               (size_t)copy_cols * sizeof(rice_term_cell));
    free(cells);
    return next;
}

static void enter_alt_screen(rice_term *term)
{
    rice_term_cell *next;

    if (term->alt)
        return;
    next = grid_alloc(term->cols, term->rows);
    if (!next)
        return;

    term->parked_cells = term->cells;
    term->parked_cols = term->cols;
    term->parked_rows = term->rows;
    term->parked_x = term->cx;
    term->parked_y = term->cy;
    term->parked_fg = term->fg;
    term->parked_bg = term->bg;
    term->parked_flags = term->flags;
    term->parked_top = term->scroll_top;
    term->parked_bottom = term->scroll_bottom;

    term->cells = next;
    fill_cells(term, term->cells, term->cols * term->rows);
    term->alt = true;
    term->cx = 0;
    term->cy = 0;
    term->wrap_pending = false;
    term->scroll_top = 0;
    term->scroll_bottom = term->rows - 1;
    term->cursor_visible = true;
}

static void leave_alt_screen(rice_term *term)
{
    if (!term->alt || !term->parked_cells)
        return;

    free(term->cells);
    term->cells = term->parked_cells;
    term->parked_cells = NULL;
    term->alt = false;
    term->cx = term->parked_x;
    term->cy = term->parked_y;
    term->fg = term->parked_fg;
    term->bg = term->parked_bg;
    term->flags = term->parked_flags;
    term->scroll_top = term->parked_top;
    term->scroll_bottom = term->parked_bottom;
    term->wrap_pending = false;
    move_to(term, term->cx, term->cy);
}

/* ---------------------------------------------------------------- */
/* writing characters                                               */
/* ---------------------------------------------------------------- */

static void put_codepoint(rice_term *term, uint32_t cp)
{
    int width;
    rice_term_cell *cell;

    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        cp = 0xFFFD;
    width = codepoint_width(cp);
    if (width == 0)
        return;

    if (term->wrap_pending && term->autowrap) {
        term->cx = 0;
        linefeed(term);
    }

    if (width == 2 && term->cx >= term->cols - 1) {
        if (term->autowrap) {
            term->cx = 0;
            linefeed(term);
        } else {
            term->cx = term->cols > 1 ? term->cols - 2 : 0;
        }
    }

    cell = &term->cells[(size_t)term->cy * (size_t)term->cols +
                        (size_t)term->cx];
    cell->codepoint = cp;
    cell->fg = term->fg;
    cell->bg = term->bg;
    cell->flags = term->flags;
    cell->width = (uint8_t)width;

    if (width == 2 && term->cx + 1 < term->cols) {
        rice_term_cell *next = cell + 1;

        *next = blank_cell(term);
        next->width = 0;
        next->codepoint = 0;
    }

    term->cx += width;
    if (term->cx >= term->cols) {
        term->cx = term->cols - 1;
        if (term->autowrap)
            term->wrap_pending = true;
    }
}

/* ---------------------------------------------------------------- */
/* CSI                                                              */
/* ---------------------------------------------------------------- */

static int csi_value(const rice_term *term, int index, int fallback)
{
    int value;

    if (index >= term->param_count)
        return fallback;
    value = term->params[index];
    return value ? value : fallback;
}

static int csi_param(const rice_term *term, int index, int fallback)
{
    return index < term->param_count ? term->params[index] : fallback;
}

static void set_default_colors(rice_term *term)
{
    term->fg = 0;
    term->bg = 0;
    term->flags = RICE_CELL_FG_DEFAULT | RICE_CELL_BG_DEFAULT;
}

static void sgr_dispatch(rice_term *term)
{
    int i;

    if (term->param_count == 0) {
        set_default_colors(term);
        return;
    }

    for (i = 0; i < term->param_count; i++) {
        int value = term->params[i];

        switch (value) {
        case 0:
            set_default_colors(term);
            break;
        case 1:
            term->flags |= RICE_CELL_BOLD;
            break;
        case 2:
            term->flags |= RICE_CELL_DIM;
            break;
        case 3:
            term->flags |= RICE_CELL_ITALIC;
            break;
        case 4:
        case 21:
            term->flags |= RICE_CELL_UNDERLINE;
            break;
        case 7:
            term->flags |= RICE_CELL_REVERSE;
            break;
        case 22:
            term->flags &= (uint16_t)~(RICE_CELL_BOLD | RICE_CELL_DIM);
            break;
        case 23:
            term->flags &= (uint16_t)~RICE_CELL_ITALIC;
            break;
        case 24:
            term->flags &= (uint16_t)~RICE_CELL_UNDERLINE;
            break;
        case 27:
            term->flags &= (uint16_t)~RICE_CELL_REVERSE;
            break;
        case 39:
            term->fg = 0;
            term->flags |= RICE_CELL_FG_DEFAULT;
            break;
        case 49:
            term->bg = 0;
            term->flags |= RICE_CELL_BG_DEFAULT;
            break;
        case 38:
        case 48: {
            uint32_t color = 0;
            bool have = false;

            if (i + 1 < term->param_count) {
                int mode = term->params[++i];

                if (mode == 5 && i + 1 < term->param_count) {
                    color = palette_color(term->params[++i]);
                    have = true;
                } else if (mode == 2 && i + 3 < term->param_count) {
                    uint32_t r = (uint32_t)csi_param(term, ++i, 0);
                    uint32_t g = (uint32_t)csi_param(term, ++i, 0);
                    uint32_t b = (uint32_t)csi_param(term, ++i, 0);

                    if (r > 255)
                        r = 255;
                    if (g > 255)
                        g = 255;
                    if (b > 255)
                        b = 255;
                    color = (r << 16) | (g << 8) | b;
                    have = true;
                }
            }
            if (have) {
                if (value == 38) {
                    term->fg = color;
                    term->flags &= (uint16_t)~RICE_CELL_FG_DEFAULT;
                } else {
                    term->bg = color;
                    term->flags &= (uint16_t)~RICE_CELL_BG_DEFAULT;
                }
            }
            break;
        }
        default:
            if (value >= 30 && value <= 37) {
                term->fg = palette_color(value - 30);
                term->flags &= (uint16_t)~RICE_CELL_FG_DEFAULT;
            } else if (value >= 90 && value <= 97) {
                term->fg = palette_color(value - 90 + 8);
                term->flags &= (uint16_t)~RICE_CELL_FG_DEFAULT;
            } else if (value >= 40 && value <= 47) {
                term->bg = palette_color(value - 40);
                term->flags &= (uint16_t)~RICE_CELL_BG_DEFAULT;
            } else if (value >= 100 && value <= 107) {
                term->bg = palette_color(value - 100 + 8);
                term->flags &= (uint16_t)~RICE_CELL_BG_DEFAULT;
            }
            break;
        }
    }
}

static void erase_display(rice_term *term, int mode)
{
    int y;

    switch (mode) {
    case 0:
        clear_row(term, term->cy, term->cx, term->cols);
        for (y = term->cy + 1; y < term->rows; y++)
            clear_row(term, y, 0, term->cols);
        break;
    case 1:
        for (y = 0; y < term->cy; y++)
            clear_row(term, y, 0, term->cols);
        clear_row(term, term->cy, 0, term->cx + 1);
        break;
    case 2: {
        FILE *log = fopen("C:\\Users\\abhishek.c\\AppData\\Local\\Temp\\opencode\\ed.log", "a");

        if (log) {
            fprintf(log, "ed2 alt=%d rows=%d hist=%d\n", term->alt ? 1 : 0,
                    term->rows, term->history_len);
            fclose(log);
        }
        history_push_screen(term);
        clear_screen(term);
        if (log = fopen("C:\\Users\\abhishek.c\\AppData\\Local\\Temp\\opencode\\ed.log", "a")) {
            fprintf(log, "after push hist=%d\n", term->history_len);
            fclose(log);
        }
        break;
    }
    case 3:
        history_clear(term);
        break;
    default:
        break;
    }
}

static void erase_line(rice_term *term, int mode)
{
    switch (mode) {
    case 0:
        clear_row(term, term->cy, term->cx, term->cols);
        break;
    case 1:
        clear_row(term, term->cy, 0, term->cx + 1);
        break;
    default:
        clear_row(term, term->cy, 0, term->cols);
        break;
    }
}

static void insert_lines(rice_term *term, int count)
{
    int height, move;

    if (term->cy < term->scroll_top || term->cy > term->scroll_bottom)
        return;
    height = term->scroll_bottom - term->cy + 1;
    if (count > height)
        count = height;
    if (count <= 0)
        return;
    move = height - count;
    if (move > 0)
        memmove(term->cells + (size_t)(term->cy + count) * (size_t)term->cols,
                term->cells + (size_t)term->cy * (size_t)term->cols,
                (size_t)move * (size_t)term->cols * sizeof(rice_term_cell));
    fill_cells(term, term->cells + (size_t)term->cy * (size_t)term->cols,
               count * term->cols);
    term->wrap_pending = false;
}

static void delete_lines(rice_term *term, int count)
{
    int height, move;

    if (term->cy < term->scroll_top || term->cy > term->scroll_bottom)
        return;
    height = term->scroll_bottom - term->cy + 1;
    if (count > height)
        count = height;
    if (count <= 0)
        return;
    move = height - count;
    if (move > 0)
        memmove(term->cells + (size_t)term->cy * (size_t)term->cols,
                term->cells + (size_t)(term->cy + count) * (size_t)term->cols,
                (size_t)move * (size_t)term->cols * sizeof(rice_term_cell));
    fill_cells(term, term->cells +
                        (size_t)(term->scroll_bottom - count + 1) *
                            (size_t)term->cols,
               count * term->cols);
    term->wrap_pending = false;
}

static void insert_chars(rice_term *term, int count)
{
    rice_term_cell *row;
    int move;

    row = term->cells + (size_t)term->cy * (size_t)term->cols;
    if (count > term->cols - term->cx)
        count = term->cols - term->cx;
    if (count <= 0)
        return;
    move = term->cols - term->cx - count;
    if (move > 0)
        memmove(row + term->cx + count, row + term->cx,
                (size_t)move * sizeof(rice_term_cell));
    fill_cells(term, row + term->cx, count);
    term->wrap_pending = false;
}

static void delete_chars(rice_term *term, int count)
{
    rice_term_cell *row;
    int move;

    row = term->cells + (size_t)term->cy * (size_t)term->cols;
    if (count > term->cols - term->cx)
        count = term->cols - term->cx;
    if (count <= 0)
        return;
    move = term->cols - term->cx - count;
    if (move > 0)
        memmove(row + term->cx, row + term->cx + count,
                (size_t)move * sizeof(rice_term_cell));
    fill_cells(term, row + term->cols - count, count);
    term->wrap_pending = false;
}

static void respond(rice_term *term, const char *text)
{
    if (term->writer)
        term->writer(term->writer_user, text, strlen(text));
}

static void csi_dispatch(rice_term *term, char final)
{
    int n, x, y;

    switch (final) {
    case 'A':
        n = csi_value(term, 0, 1);
        move_to(term, term->cx, term->cy - n);
        break;
    case 'B':
        n = csi_value(term, 0, 1);
        move_to(term, term->cx, term->cy + n);
        break;
    case 'C':
        n = csi_value(term, 0, 1);
        move_to(term, term->cx + n, term->cy);
        break;
    case 'D':
        n = csi_value(term, 0, 1);
        move_to(term, term->cx - n, term->cy);
        break;
    case 'E':
        n = csi_value(term, 0, 1);
        move_to(term, 0, term->cy + n);
        break;
    case 'F':
        n = csi_value(term, 0, 1);
        move_to(term, 0, term->cy - n);
        break;
    case 'G':
    case '`':
        n = csi_value(term, 0, 1);
        move_to(term, n - 1, term->cy);
        break;
    case 'H':
    case 'f':
        y = csi_value(term, 0, 1);
        x = csi_value(term, 1, 1);
        move_to(term, x - 1, y - 1);
        break;
    case 'd':
        n = csi_value(term, 0, 1);
        move_to(term, term->cx, n - 1);
        break;
    case 'e':
        n = csi_value(term, 0, 1);
        move_to(term, term->cx, term->cy + n);
        break;
    case 'a':
        n = csi_value(term, 0, 1);
        move_to(term, term->cx + n, term->cy);
        break;
    case 'I':
        n = csi_value(term, 0, 1);
        while (n-- > 0)
            move_to(term, (term->cx / 8 + 1) * 8, term->cy);
        break;
    case 'Z':
        n = csi_value(term, 0, 1);
        while (n-- > 0)
            move_to(term, term->cx > 0 ? (term->cx - 1) / 8 * 8 : 0, term->cy);
        break;
    case 'J':
        erase_display(term, csi_param(term, 0, 0));
        break;
    case 'K':
        erase_line(term, csi_param(term, 0, 0));
        break;
    case 'L':
        insert_lines(term, csi_value(term, 0, 1));
        break;
    case 'M':
        delete_lines(term, csi_value(term, 0, 1));
        break;
    case 'P':
        delete_chars(term, csi_value(term, 0, 1));
        break;
    case '@':
        insert_chars(term, csi_value(term, 0, 1));
        break;
    case 'X':
        n = csi_value(term, 0, 1);
        clear_row(term, term->cy, term->cx,
                  term->cx + n < term->cols ? term->cx + n : term->cols);
        break;
    case 'S':
        scroll_up_region(term, term->scroll_top, term->scroll_bottom,
                         csi_value(term, 0, 1));
        break;
    case 'T':
        if (term->param_count <= 1)
            scroll_down_region(term, term->scroll_top, term->scroll_bottom,
                               csi_value(term, 0, 1));
        break;
    case 'r': {
        int top = csi_value(term, 0, 1) - 1;
        int bottom = csi_value(term, 1, term->rows) - 1;

        if (bottom > term->rows - 1)
            bottom = term->rows - 1;
        if (top < 0)
            top = 0;
        if (top < bottom) {
            term->scroll_top = top;
            term->scroll_bottom = bottom;
            move_to(term, 0, 0);
        }
        break;
    }
    case 's':
        save_cursor(term);
        break;
    case 'u':
        restore_cursor(term);
        break;
    case 'm':
        sgr_dispatch(term);
        break;
    case 'h':
    case 'l': {
        bool on = final == 'h';
        int i;

        for (i = 0; i < term->param_count; i++) {
            int mode = term->params[i];

            if (term->prefix == '?') {
                if (mode == 25) {
                    term->cursor_visible = on;
                } else if (mode == 7) {
                    term->autowrap = on;
                    if (!on)
                        term->wrap_pending = false;
                } else if (mode == 1049 || mode == 1047 || mode == 47) {
                    if (on)
                        enter_alt_screen(term);
                    else
                        leave_alt_screen(term);
                }
            }
        }
        break;
    }
    case 'n':
        n = csi_param(term, 0, 0);
        if (n == 5) {
            respond(term, "\x1b[0n");
        } else if (n == 6) {
            char buf[32];

            snprintf(buf, sizeof(buf), "\x1b[%d;%dR", term->cy + 1,
                     term->cx + 1);
            respond(term, buf);
        }
        break;
    case 'c':
        if (term->prefix == '>')
            respond(term, "\x1b[>0;1;0c");
        else
            respond(term, "\x1b[?1;2c");
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------------- */
/* parser                                                           */
/* ---------------------------------------------------------------- */

static void osc_finish(rice_term *term)
{
    term->osc[term->osc_len] = 0;
    if (term->osc_len > 2 && term->osc[0] == '0' && term->osc[1] == ';') {
        size_t i, used = 0;

        for (i = 2; i < term->osc_len && used < RICE_OSC_MAX; i++) {
            char c = term->osc[i];

            term->title[used++] = (c >= 0x20 && c != 0x7F) ? c : ' ';
        }
        term->title[used] = 0;
    } else if (term->osc_len > 2 && term->osc[0] == '2' &&
               term->osc[1] == ';') {
        size_t i, used = 0;

        for (i = 2; i < term->osc_len && used < RICE_OSC_MAX; i++) {
            char c = term->osc[i];

            term->title[used++] = (c >= 0x20 && c != 0x7F) ? c : ' ';
        }
        term->title[used] = 0;
    }
}

static void utf8_emit(rice_term *term, uint32_t cp)
{
    put_codepoint(term, cp);
}

static void ground_byte(rice_term *term, unsigned char byte)
{
    if (term->utf_need) {
        if ((byte & 0xC0) == 0x80) {
            term->utf_cp = (term->utf_cp << 6) | (uint32_t)(byte & 0x3F);
            if (--term->utf_need == 0)
                utf8_emit(term, term->utf_cp);
            return;
        }
        term->utf_need = 0;
        utf8_emit(term, 0xFFFD);
    }

    if (byte == 0x1B) {
        term->state = PS_ESCAPE;
        return;
    }
    if (byte < 0x20) {
        switch (byte) {
        case 0x08:
            if (term->wrap_pending) {
                term->wrap_pending = false;
            } else if (term->cx > 0) {
                term->cx--;
            }
            break;
        case 0x09:
            term->cx = RICE_MIN((term->cx / 8 + 1) * 8, term->cols - 1);
            term->wrap_pending = false;
            break;
        case 0x0A:
        case 0x0B:
        case 0x0C:
            linefeed(term);
            break;
        case 0x0D:
            term->cx = 0;
            term->wrap_pending = false;
            break;
        default:
            break;
        }
        return;
    }
    if (byte == 0x7F)
        return;

    if (byte < 0x80) {
        utf8_emit(term, byte);
    } else if (byte >= 0xC2 && byte <= 0xDF) {
        term->utf_cp = (uint32_t)(byte & 0x1F);
        term->utf_need = 1;
    } else if (byte >= 0xE0 && byte <= 0xEF) {
        term->utf_cp = (uint32_t)(byte & 0x0F);
        term->utf_need = 2;
    } else if (byte >= 0xF0 && byte <= 0xF4) {
        term->utf_cp = (uint32_t)(byte & 0x07);
        term->utf_need = 3;
    } else {
        utf8_emit(term, 0xFFFD);
    }
}

static void escape_byte(rice_term *term, unsigned char byte)
{
    term->state = PS_GROUND;

    switch (byte) {
    case '[':
        term->state = PS_CSI;
        term->param_count = 0;
        term->param = 0;
        term->param_seen = false;
        term->prefix = 0;
        term->intermediate = 0;
        break;
    case ']':
        term->state = PS_OSC;
        term->osc_len = 0;
        break;
    case 'P':
    case '^':
    case '_':
        term->state = PS_IGNORE;
        break;
    case '(':
    case ')':
    case '*':
    case '+':
        term->state = PS_CHARSET;
        break;
    case '7':
        save_cursor(term);
        break;
    case '8':
        restore_cursor(term);
        break;
    case 'D':
        linefeed(term);
        break;
    case 'E':
        term->cx = 0;
        linefeed(term);
        break;
    case 'M':
        reverse_index(term);
        break;
    case 'c':
        rice_term_reset(term);
        break;
    default:
        break;
    }
}

static void csi_byte(rice_term *term, unsigned char byte)
{
    if (byte >= '0' && byte <= '9') {
        if (term->param < 100000)
            term->param = term->param * 10 + (byte - '0');
        term->param_seen = true;
        return;
    }
    if (byte == ';' || byte == ':') {
        if (term->param_count < RICE_CSI_PARAMS)
            term->params[term->param_count++] = term->param;
        term->param = 0;
        term->param_seen = false;
        return;
    }
    if ((byte == '?' || byte == '>' || byte == '<' || byte == '=') &&
        term->param_count == 0 && !term->param_seen) {
        term->prefix = (char)byte;
        return;
    }
    if (byte >= 0x40 && byte <= 0x7E) {
        if (term->param_seen || term->param_count > 0) {
            if (term->param_count < RICE_CSI_PARAMS)
                term->params[term->param_count++] = term->param;
        }
        term->state = PS_GROUND;
        csi_dispatch(term, (char)byte);
        return;
    }
    if (byte >= 0x20 && byte <= 0x2F) {
        term->intermediate = (char)byte;
        return;
    }
    if (byte == 0x1B)
        term->state = PS_ESCAPE;
}

void rice_term_feed(rice_term *term, const char *data, size_t len)
{
    size_t i;

    if (!term || !data)
        return;

    for (i = 0; i < len; i++) {
        unsigned char byte = (unsigned char)data[i];

        switch (term->state) {
        case PS_GROUND:
            ground_byte(term, byte);
            break;
        case PS_ESCAPE:
            escape_byte(term, byte);
            break;
        case PS_CSI:
            csi_byte(term, byte);
            break;
        case PS_OSC:
            if (byte == 0x07) {
                osc_finish(term);
                term->state = PS_GROUND;
            } else if (byte == 0x1B) {
                term->state = PS_OSC_ESC;
            } else if (term->osc_len < RICE_OSC_MAX) {
                term->osc[term->osc_len++] = (char)byte;
            }
            break;
        case PS_OSC_ESC:
            if (byte == '\\') {
                osc_finish(term);
                term->state = PS_GROUND;
            } else {
                term->state = PS_OSC;
            }
            break;
        case PS_IGNORE:
            if (byte == 0x1B)
                term->state = PS_IGNORE_ESC;
            break;
        case PS_IGNORE_ESC:
            term->state = byte == '\\' ? PS_GROUND : PS_IGNORE;
            break;
        case PS_CHARSET:
            term->state = PS_GROUND;
            break;
        default:
            term->state = PS_GROUND;
            break;
        }
    }
}

/* ---------------------------------------------------------------- */
/* lifecycle                                                        */
/* ---------------------------------------------------------------- */

rice_term *rice_term_new(int cols, int rows)
{
    rice_term *term;

    if (cols < 1)
        cols = 1;
    if (rows < 1)
        rows = 1;

    term = calloc(1, sizeof(*term));
    if (!term)
        return NULL;

    term->cols = cols;
    term->rows = rows;
    term->cells = grid_alloc(cols, rows);
    if (!term->cells) {
        free(term);
        return NULL;
    }

    term->autowrap = true;
    term->cursor_visible = true;
    term->scroll_top = 0;
    term->scroll_bottom = rows - 1;
    term->history = calloc(RICE_HISTORY_MAX_LINES, sizeof(*term->history));
    set_default_colors(term);
    fill_cells(term, term->cells, cols * rows);
    return term;
}

void rice_term_free(rice_term *term)
{
    if (!term)
        return;
    history_clear(term);
    free(term->history);
    free(term->parked_cells);
    free(term->cells);
    free(term);
}

void rice_term_reset(rice_term *term)
{
    if (!term)
        return;
    if (term->alt)
        leave_alt_screen(term);
    history_clear(term);
    clear_screen(term);
    set_default_colors(term);
    term->cx = 0;
    term->cy = 0;
    term->wrap_pending = false;
    term->autowrap = true;
    term->cursor_visible = true;
    term->scroll_top = 0;
    term->scroll_bottom = term->rows - 1;
    term->state = PS_GROUND;
    term->utf_need = 0;
    term->title[0] = 0;
}

void rice_term_resize(rice_term *term, int cols, int rows)
{
    rice_term_cell *next;

    if (!term || cols < 1 || rows < 1)
        return;
    if (cols == term->cols && rows == term->rows)
        return;

    next = grid_resize(term->cells, term->cols, term->rows, cols, rows, term);
    if (!next)
        return;
    term->cells = next;

    if (term->alt && term->parked_cells) {
        rice_term_cell *parked = grid_resize(term->parked_cells,
                                            term->parked_cols, term->parked_rows,
                                            cols, rows, term);

        if (parked) {
            term->parked_cells = parked;
            term->parked_cols = cols;
            term->parked_rows = rows;
        }
    }

    term->cols = cols;
    term->rows = rows;
    if (term->scroll_bottom >= rows)
        term->scroll_bottom = rows - 1;
    if (term->scroll_top >= rows)
        term->scroll_top = 0;
    if (term->scroll_bottom < term->scroll_top)
        term->scroll_bottom = term->scroll_top;
    move_to(term, term->cx, term->cy);
}

int rice_term_cols(const rice_term *term)
{
    return term ? term->cols : 0;
}

int rice_term_rows(const rice_term *term)
{
    return term ? term->rows : 0;
}

int rice_term_cursor_x(const rice_term *term)
{
    return term ? term->cx : 0;
}

int rice_term_cursor_y(const rice_term *term)
{
    return term ? term->cy : 0;
}

bool rice_term_cursor_visible(const rice_term *term)
{
    return term && term->cursor_visible;
}

bool rice_term_alt_screen(const rice_term *term)
{
    return term && term->alt;
}

int rice_term_scroll_count(const rice_term *term)
{
    return term ? term->scroll_count : 0;
}

int rice_term_history_lines(const rice_term *term)
{
    return term ? term->history_len : 0;
}

/* line 0 is the oldest line still kept. NULL when the line or column is gone
 * (older lines can be narrower than the grid after a resize). */
const rice_term_cell *rice_term_history_cell_at(const rice_term *term, int line,
                                                int x)
{
    const rice_history_line *entry;

    if (!term || !term->history || line < 0 || line >= term->history_len)
        return NULL;
    entry = &term->history[(term->history_head + line) % RICE_HISTORY_MAX_LINES];
    if (x < 0 || x >= entry->cols)
        return NULL;
    return &entry->cells[x];
}

const rice_term_cell *rice_term_cell_at(const rice_term *term, int x, int y)
{
    if (!term || x < 0 || y < 0 || x >= term->cols || y >= term->rows)
        return NULL;
    return &term->cells[(size_t)y * (size_t)term->cols + (size_t)x];
}

const char *rice_term_title(const rice_term *term)
{
    return term ? term->title : "";
}

void rice_term_set_writer(rice_term *term, rice_term_write_fn write, void *user)
{
    if (!term)
        return;
    term->writer = write;
    term->writer_user = user;
}
