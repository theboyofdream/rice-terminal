/* Path: small helpers shared by the Windows modules.
 *
 * One implementation instead of a join function per module: rice_dir-like
 * paths and file paths are built the same way everywhere.
 */
#ifndef RICE_PATH_H
#define RICE_PATH_H

#include "rice/rice.h"

#include <wchar.h>

/* Joins `name` onto `base` with a separator unless base already ends in
 * one (or name starts with one). Always bounded and terminated. */
void rice_path_join(wchar_t *out, size_t cap, const wchar_t *base,
                    const wchar_t *name);

#endif /* RICE_PATH_H */
