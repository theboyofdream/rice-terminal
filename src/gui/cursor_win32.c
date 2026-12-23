#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN

#include "rice/cursor.h"

#include "rice/config.h"
#include "rice/path.h"

#include <stdio.h>
#include <string.h>

/* File name per role inside a theme directory. */
static const wchar_t *const role_files[RICE_CURSOR_COUNT] = {
    L"arrow.cur",
    L"ibeam.cur",
    L"hand.cur",
    L"resize.cur",
};

/* %LOCALAPPDATA%\rice: themes live under it, relative overrides too. */
static bool rice_root(wchar_t *out, size_t cap)
{
    wchar_t local[1024];

    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", local,
                                 RICE_ARRAY_LEN(local)))
        return false;
    rice_path_join(out, cap, local, L"rice");

    return true;
}

/* Absolute paths (drive or root) stay, everything else is under `root`. */
static void resolve_path(const wchar_t *root, const wchar_t *path, wchar_t *out,
                         size_t cap)
{
    if ((iswalpha(path[0]) && path[1] == L':') || path[0] == L'\\' ||
        (path[0] == L'\\' && path[1] == L'\\')) {
        wcsncpy(out, path, cap - 1);
        out[cap - 1] = 0;
    } else {
        rice_path_join(out, cap, root, path);
    }
}

/* Loads one .cur/.ani. Scaling uses LoadImage, which may not keep .ani
 * animation: then the unscaled cursor is kept instead. */
static HCURSOR load_cursor_file(const wchar_t *path, double scale)
{
    HCURSOR cursor;

    if (scale > 0.0 && scale != 1.0) {
        int cx = (int)(GetSystemMetrics(SM_CXCURSOR) * scale);
        int cy = (int)(GetSystemMetrics(SM_CYCURSOR) * scale);

        cursor = (HCURSOR)LoadImageW(NULL, path, IMAGE_CURSOR, cx, cy,
                                    LR_LOADFROMFILE);
        if (cursor)
            return cursor;
    }
    return LoadCursorFromFileW(path);
}

static HCURSOR load_role(const wchar_t *root, const wchar_t *theme_dir,
                         const wchar_t *override, const wchar_t *file,
                         double scale)
{
    wchar_t path[1024];

    if (override[0]) {
        resolve_path(root, override, path, RICE_ARRAY_LEN(path));
        if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
            return load_cursor_file(path, scale);
    }
    if (theme_dir[0]) {
        const wchar_t *dot = wcsrchr(file, L'.');
        size_t len = dot ? (size_t)(dot - file) : wcslen(file);
        wchar_t stem[32];

        if (len >= RICE_ARRAY_LEN(stem))
            len = RICE_ARRAY_LEN(stem) - 1;
        memcpy(stem, file, len * sizeof(*stem));
        stem[len] = 0;
        _snwprintf(path, RICE_ARRAY_LEN(path), L"%s\\%ls.cur", theme_dir, stem);
        path[RICE_ARRAY_LEN(path) - 1] = 0;
        if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
            return load_cursor_file(path, scale);
        _snwprintf(path, RICE_ARRAY_LEN(path), L"%s\\%ls.ani", theme_dir, stem);
        path[RICE_ARRAY_LEN(path) - 1] = 0;
        if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
            return load_cursor_file(path, scale);
    }
    return NULL;
}

void rice_cursors_load(rice_cursors *cursors)
{
    rice_config config;
    wchar_t root[1024];
    wchar_t theme_dir[1200];
    const char *overrides[RICE_CURSOR_COUNT];
    size_t i;

    for (i = 0; i < RICE_CURSOR_COUNT; i++) {
        if (cursors->handles[i]) {
            DestroyCursor(cursors->handles[i]);
            cursors->handles[i] = NULL;
        }
    }
    rice_config_load(&config);
    if (!config.cursor_enabled || !rice_root(root, RICE_ARRAY_LEN(root)))
        return;

    theme_dir[0] = 0;
    if (config.cursor_theme[0]) {
        wchar_t theme[64];

        if (MultiByteToWideChar(CP_UTF8, 0, config.cursor_theme, -1, theme,
                                RICE_ARRAY_LEN(theme)) > 0) {
            _snwprintf(theme_dir, RICE_ARRAY_LEN(theme_dir),
                       L"%s\\themes\\%ls", root, theme);
            theme_dir[RICE_ARRAY_LEN(theme_dir) - 1] = 0;
        }
    }

    overrides[RICE_CURSOR_DEFAULT] = config.cursor_default;
    overrides[RICE_CURSOR_TEXT] = config.cursor_text;
    overrides[RICE_CURSOR_LINK] = config.cursor_link;
    overrides[RICE_CURSOR_RESIZE] = config.cursor_resize;

    for (i = 0; i < RICE_CURSOR_COUNT; i++) {
        wchar_t wide[512];

        wide[0] = 0;
        if (overrides[i][0])
            MultiByteToWideChar(CP_UTF8, 0, overrides[i], -1, wide,
                                RICE_ARRAY_LEN(wide));
        cursors->handles[i] = load_role(root, theme_dir, wide, role_files[i],
                                        config.cursor_scale);
    }
}

void rice_cursors_free(rice_cursors *cursors)
{
    size_t i;

    for (i = 0; i < RICE_CURSOR_COUNT; i++) {
        if (!cursors->handles[i])
            continue;
        DestroyCursor(cursors->handles[i]);
        cursors->handles[i] = NULL;
    }
}

HCURSOR rice_cursors_get(const rice_cursors *cursors, rice_cursor_role role)
{
    if (!cursors || (size_t)role >= RICE_CURSOR_COUNT)
        return NULL;
    return cursors->handles[role];
}
