#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN

#include "rice/config.h"
#include "rice/path.h"

#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool rice_config_dir(wchar_t *out, size_t cap)
{
    wchar_t local[1024];

    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", local,
                                 RICE_ARRAY_LEN(local)))
        return false;
    rice_path_join(out, cap, local, L"rice\\config");

    return true;
}

static bool config_file_path(wchar_t *out, size_t cap)
{
    wchar_t dir[1024];

    if (!rice_config_dir(dir, RICE_ARRAY_LEN(dir)))
        return false;
    rice_path_join(out, cap, dir, L"config.ini");

    return true;
}

void rice_config_defaults(rice_config *config)
{
    memset(config, 0, sizeof(*config));
    config->suggestion = true;
    config->syntax = true;
    config->fuzzy = true;
    config->transitions = false; /* empty-line ghost is opt-in */
    config->menu_rows = 8;
    config->menu_arrows = true;
    strcpy(config->prompt_format, "%cwd%> ");
    config->line_max = 4096;
    config->kill_presses = 2;
    config->history_max = 256;
    config->history_dedupe = true;
    config->probe_timeout_ms = 400;
    strcpy(config->color_prompt, "36");
    strcpy(config->color_suggestion, "90");
    strcpy(config->color_menu, "90");
    strcpy(config->color_hint, "90");
    config->zoom = 100;
    strcpy(config->cursor_shape, "block");
    config->blink_ms = 530;
    config->cursor_enabled = true;
    strcpy(config->cursor_theme, "default");
    config->cursor_scale = 1.0;
    config->session_journal = true;
}

static bool config_flag(const char *value)
{
    return !(strcmp(value, "off") == 0 || strcmp(value, "false") == 0 ||
             strcmp(value, "no") == 0 || strcmp(value, "0") == 0);
}

static void config_copy(char *dst, size_t cap, const char *value)
{
    size_t len = strlen(value);

    while (len && (value[len - 1] == ' ' || value[len - 1] == '\t'))
        len--;
    if (len >= cap)
        len = cap - 1;
    memcpy(dst, value, len);
    dst[len] = 0;
}

static unsigned long long config_size(const char *text)
{
    char *end = NULL;
    unsigned long long value = _strtoui64(text, &end, 10);
    char suffix = 0;

    while (end && (*end == ' ' || *end == '\t'))
        end++;
    if (end && *end)
        suffix = *end;
    if (suffix == 'k' || suffix == 'K')
        value *= 1024ULL;
    else if (suffix == 'm' || suffix == 'M')
        value *= 1024ULL * 1024ULL;
    else if (suffix == 'g' || suffix == 'G')
        value *= 1024ULL * 1024ULL * 1024ULL;
    return value;
}

static unsigned long long config_duration(const char *text)
{
    char *end = NULL;
    unsigned long long value = _strtoui64(text, &end, 10);
    char suffix = 0;

    if (strcmp(text, "forever") == 0 || value == 0)
        return 0;
    while (end && (*end == ' ' || *end == '\t'))
        end++;
    if (end && *end)
        suffix = *end;
    if (suffix == 'h' || suffix == 'H')
        return value * 60ULL * 60ULL * 1000ULL;
    if (suffix == 'm' || suffix == 'M')
        return value * 60ULL * 1000ULL;
    if (suffix == 's' || suffix == 'S')
        return value * 1000ULL;
    return value * 24ULL * 60ULL * 60ULL * 1000ULL; /* days */
}

void rice_config_load(rice_config *config)
{
    wchar_t path[1200];
    FILE *file;
    char line[1024];
    char section[32] = "";

    rice_config_defaults(config);
    if (!config_file_path(path, RICE_ARRAY_LEN(path)))
        return;
    file = _wfopen(path, L"rb");
    if (!file)
        return;
    while (fgets(line, sizeof(line), file)) {
        char *key = line;
        char *value;
        char *eq;
        size_t len = strlen(line);

        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = 0;
        while (*key == ' ' || *key == '\t')
            key++;
        if (*key == '#' || *key == ';' || !*key)
            continue;
        if (*key == '[') {
            char *close = strchr(key, ']');

            if (close) {
                *close = 0;
                config_copy(section, sizeof(section), key + 1);
            }
            continue;
        }
        eq = strchr(key, '=');
        if (!eq)
            continue;
        *eq = 0;
        value = eq + 1;
        while (*value == ' ' || *value == '\t')
            value++;
        {
            char *end = key + strlen(key);

            while (end > key && (end[-1] == ' ' || end[-1] == '\t'))
                *--end = 0;
        }

        if (strcmp(section, "prompt") == 0) {
            if (strcmp(key, "suggestion") == 0)
                config->suggestion = config_flag(value);
            else if (strcmp(key, "syntax") == 0)
                config->syntax = config_flag(value);
            else if (strcmp(key, "fuzzy") == 0)
                config->fuzzy = config_flag(value);
            else if (strcmp(key, "transitions") == 0)
                config->transitions = config_flag(value);
            else if (strcmp(key, "menu_rows") == 0) {
                int rows = atoi(value);

                if (rows > 0 && rows <= 64)
                    config->menu_rows = rows;
            } else if (strcmp(key, "menu_arrows") == 0) {
                config->menu_arrows = config_flag(value);
            } else if (strcmp(key, "format") == 0)
                config_copy(config->prompt_format,
                            sizeof(config->prompt_format), value);
            else if (strcmp(key, "line_max") == 0) {
                int size = atoi(value);

                if (size >= 256 && size <= 65536)
                    config->line_max = size;
            } else if (strcmp(key, "confirm_multiline") == 0)
                config->confirm_multiline = config_flag(value);
            else if (strcmp(key, "kill_presses") == 0) {
                int presses = atoi(value);

                if (presses >= 1 && presses <= 10)
                    config->kill_presses = presses;
            }
        } else if (strcmp(section, "history") == 0) {
            if (strcmp(key, "max") == 0) {
                int entries = atoi(value);

                if (entries >= 1 && entries <= 1024)
                    config->history_max = entries;
            } else if (strcmp(key, "dedupe") == 0)
                config->history_dedupe = config_flag(value);
            else if (strcmp(key, "failed") == 0)
                config->suggest_failed = config_flag(value);
        } else if (strcmp(section, "syntax") == 0) {
            if (strcmp(key, "timeout_ms") == 0) {
                int ms = atoi(value);

                if (ms >= 50 && ms <= 10000)
                    config->probe_timeout_ms = ms;
            } else if (strcmp(key, "skip") == 0)
                config_copy(config->syntax_skip, sizeof(config->syntax_skip),
                            value);
        } else if (strcmp(section, "completion") == 0) {
            if (strcmp(key, "hidden") == 0)
                config->show_hidden = config_flag(value);
        } else if (strcmp(section, "keys") == 0) {
            if (config->key_count < RICE_KEY_PAIRS) {
                rice_key_binding *binding = &config->keys[config->key_count];

                config_copy(binding->action, sizeof(binding->action), key);
                config_copy(binding->key, sizeof(binding->key), value);
                if (binding->action[0] && binding->key[0])
                    config->key_count++;
            }
        } else if (strcmp(section, "theme") == 0) {
            if (strcmp(key, "prompt") == 0)
                config_copy(config->color_prompt,
                            sizeof(config->color_prompt), value);
            else if (strcmp(key, "suggestion") == 0)
                config_copy(config->color_suggestion,
                            sizeof(config->color_suggestion), value);
            else if (strcmp(key, "menu") == 0)
                config_copy(config->color_menu, sizeof(config->color_menu),
                            value);
            else if (strcmp(key, "hint") == 0)
                config_copy(config->color_hint, sizeof(config->color_hint),
                            value);
        } else if (strcmp(section, "shell") == 0) {
            if (strcmp(key, "cmd") == 0)
                config_copy(config->cmd_shell, sizeof(config->cmd_shell),
                            value);
            else if (strcmp(key, "pwsh") == 0)
                config_copy(config->pwsh_shell, sizeof(config->pwsh_shell),
                            value);
        } else if (strcmp(section, "routing") == 0) {
            if (strcmp(key, "cmd_extra") == 0)
                config_copy(config->cmd_extra, sizeof(config->cmd_extra),
                            value);
            else if (strcmp(key, "pwsh_extra") == 0)
                config_copy(config->pwsh_extra, sizeof(config->pwsh_extra),
                            value);
        } else if (strcmp(section, "window") == 0) {
            if (strcmp(key, "zoom") == 0) {
                int zoom = atoi(value);

                if (zoom >= 25 && zoom <= 800)
                    config->zoom = zoom;
            }
        } else if (strcmp(section, "cursor") == 0) {
            if (strcmp(key, "shape") == 0)
                config_copy(config->cursor_shape,
                            sizeof(config->cursor_shape), value);
            else if (strcmp(key, "blink_ms") == 0) {
                int ms = atoi(value);

                if (ms >= 0 && ms <= 10000)
                    config->blink_ms = ms;
            } else if (strcmp(key, "enabled") == 0)
                config->cursor_enabled = config_flag(value);
            else if (strcmp(key, "theme") == 0)
                config_copy(config->cursor_theme,
                            sizeof(config->cursor_theme), value);
            else if (strcmp(key, "scale") == 0) {
                double scale = atof(value);

                if (scale >= 0.5 && scale <= 4.0)
                    config->cursor_scale = scale;
            }
        } else if (strcmp(section, "cursor.overrides") == 0) {
            if (strcmp(key, "default") == 0)
                config_copy(config->cursor_default,
                            sizeof(config->cursor_default), value);
            else if (strcmp(key, "text") == 0)
                config_copy(config->cursor_text,
                            sizeof(config->cursor_text), value);
            else if (strcmp(key, "link") == 0)
                config_copy(config->cursor_link,
                            sizeof(config->cursor_link), value);
            else if (strcmp(key, "resize") == 0)
                config_copy(config->cursor_resize,
                            sizeof(config->cursor_resize), value);
        } else if (strcmp(section, "session") == 0) {
            if (strcmp(key, "journal") == 0)
                config->session_journal = config_flag(value);
            else if (strcmp(key, "retention") == 0)
                config->session_retention_ms = config_duration(value);
            else if (strcmp(key, "max_total") == 0)
                config->session_max_total = config_size(value);
            else if (strcmp(key, "max_session") == 0)
                config->session_max_session = config_size(value);
        }
    }
    fclose(file);
}
