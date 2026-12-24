/* Config: user settings read from config.ini under rice's config dir.
 *
 * One file, flat INI style, every key optional:
 *
 *   [prompt]
 *   suggestion = on       inline history ghost
 *   syntax     = on       usage hint under the line
 *   fuzzy      = on       fuzzy command matching
 *   transitions= off      next-command ghost on an empty line (opt-in)
 *   menu_rows  = 8        rows the suggestion list shows
 *   menu_arrows = on      left/right navigate the open list (yazi-style)
 *   format     = %cwd%>   prompt segments: %cwd% %exit% %dur% %time% %git%
 *   line_max   = 4096     editor buffer size (256..65536)
 *   confirm_multiline = off  pasted lines are prefilled, not run
 *   kill_presses = 2      Ctrl+C presses that stop a child
 *
 *   [history]
 *   max    = 256          entries kept in the ring and the file
 *   dedupe = on           skip a repeated line
 *   failed = off          failed commands may be suggested too
 *
 *   [syntax]              help probes cached behind hints and `help`
 *   timeout_ms = 400      help probe deadline
 *   skip       = foo,bar  commands never probed
 *
 *   [completion]
 *   hidden = off          hidden and system files in the lists
 *
 *   [keys]                line editor bindings: action = key
 *   history-search = ctrl-s
 *                         actions: accept-line cancel-line complete
 *                         backspace delete-char kill-line kill-word
 *                         kill-before clear-screen paste transpose
 *                         history-prev history-next history-search
 *                         move-home move-end move-left move-right
 *                         move-word-left move-word-right
 *                         keys: ctrl-a..ctrl-z, ctrl-?, tab, enter, esc,
 *                         backspace, space, up, down, left, right, home,
 *                         end, delete, ctrl-left, ctrl-right
 *                         Unknown actions and keys are ignored.
 *
 *   [theme]
 *   prompt     = 36       SGR parameters, e.g. 36 = cyan; empty or
 *   suggestion = 90       "default" keeps the terminal's own colour
 *   menu       = 90
 *   hint       = 90
 *
 *   [shell]
 *   cmd  = C:\Windows\System32\cmd.exe
 *   pwsh = C:\Program Files\PowerShell\7\pwsh.exe
 *
 *   [routing]             extra words for the classifier
 *   cmd_extra  = mytool,other
 *   pwsh_extra = deploy,watch
 *
 *   [window]
 *   zoom = 100            rice-gui text zoom percentage
 *
 *   [cursor]
 *   shape    = block      caret: block, underline or bar
 *   blink_ms = 530        caret: 0 = steady; rice-gui blinks at this rate,
 *                         the host terminal chooses its own for rice.exe
 *   enabled  = on         mouse cursor theme for rice-gui's window
 *   theme    = default    %LOCALAPPDATA%\rice\themes\<theme>\
 *   scale    = 1.0        cursor scale where the platform allows it
 *
 *   [cursor.overrides]    individual files, .cur or .ani; relative paths
 *                         are under %LOCALAPPDATA%\rice\
 *   default  = my.cur
 *   text     = ibeam.cur
 *   link     = hand.cur
 *   resize   = resize.cur
 *
 * Anything missing keeps its default; a malformed file is ignored line by
 * line, never fatal.
 */
#ifndef RICE_CONFIG_H
#define RICE_CONFIG_H

#include "rice/rice.h"

#define RICE_KEY_PAIRS 32
#define RICE_KEY_ACTION_MAX 32
#define RICE_KEY_NAME_MAX 16

/* One [keys] line: an action name and the key it is bound to. */
typedef struct {
    char action[RICE_KEY_ACTION_MAX];
    char key[RICE_KEY_NAME_MAX];
} rice_key_binding;

typedef struct {
    /* [prompt] */
    bool suggestion;
    bool syntax;
    bool fuzzy;
    bool transitions;
    int menu_rows;
    bool menu_arrows;        /* left/right navigate the open list */
    char prompt_format[128]; /* %cwd% %exit% %dur% %time% %git% */
    int line_max;            /* editor buffer size */
    bool confirm_multiline;  /* pasted lines are prefilled, not run */
    int kill_presses;        /* Ctrl+C presses that stop a child */

    /* [history] */
    int history_max;
    bool history_dedupe;
    bool suggest_failed;

    /* [syntax] */
    int probe_timeout_ms;
    char syntax_skip[256];

    /* [completion] */
    bool show_hidden;

    /* [keys] line editor bindings, in file order */
    rice_key_binding keys[RICE_KEY_PAIRS];
    int key_count;

    /* [theme] SGR parameter text, empty means the default */
    char color_prompt[16];
    char color_suggestion[16];
    char color_menu[16];
    char color_hint[16];

    /* [shell] overrides; empty means COMSPEC / PATH lookup */
    char cmd_shell[1024];
    char pwsh_shell[1024];

    /* [routing] extra first words, comma separated */
    char cmd_extra[256];
    char pwsh_extra[256];

    /* [window] */
    int zoom;

    /* [cursor] */
    char cursor_shape[12]; /* block, underline or bar */
    int blink_ms;          /* 0 = steady */
    bool cursor_enabled;   /* mouse cursor theme */
    char cursor_theme[64];
    double cursor_scale;
    char cursor_default[512];
    char cursor_text[512];
    char cursor_link[512];
    char cursor_resize[512];

    /* [session] */
    bool session_journal;
    unsigned long long session_retention_ms;
    unsigned long long session_max_total;
    unsigned long long session_max_session;
} rice_config;

/* Fills `config` with the built-in defaults. */
void rice_config_defaults(rice_config *config);

/* rice's config directory (%LOCALAPPDATA%\rice\config); false when the
 * environment has no home. */
bool rice_config_dir(wchar_t *out, size_t cap);

/* Defaults, then config.ini overrides. Never fails: a missing or broken
 * file just leaves the defaults. */
void rice_config_load(rice_config *config);

#endif /* RICE_CONFIG_H */
