/* Config: user settings read from config.ini under rice's config dir.
 *
 * One file, flat INI style, every key optional:
 *
 *   [prompt]
 *   suggestion = on       inline history ghost
 *   syntax     = on       usage hint under the line
 *   fuzzy      = on       fuzzy command matching
 *   transitions= on       next-command ghost from command history
 *   menu_rows  = 8        rows the suggestion list shows
 *
 *   [theme]               SGR parameters, e.g. 36 for cyan
 *   prompt     = 36
 *   suggestion = 90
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
 * Anything missing keeps its default; a malformed file is ignored line by
 * line, never fatal.
 */
#ifndef RICE_CONFIG_H
#define RICE_CONFIG_H

#include "rice/rice.h"

typedef struct {
    /* [prompt] */
    bool suggestion;
    bool syntax;
    bool fuzzy;
    bool transitions;
    int menu_rows;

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

    /* [session] */
    bool session_journal;
    unsigned long long session_retention_ms;
    unsigned long long session_max_total;
    unsigned long long session_max_session;
} rice_config;

/* Fills `config` with the built-in defaults. */
void rice_config_defaults(rice_config *config);

/* Defaults, then config.ini overrides. Never fails: a missing or broken
 * file just leaves the defaults. */
void rice_config_load(rice_config *config);

#endif /* RICE_CONFIG_H */
