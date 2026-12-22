/* Per-user install: binaries, cache and config under one root, a Start
 * menu entry, the user PATH and an uninstall entry. HKEY_CURRENT_USER
 * only, no administrator rights. */
#ifndef RICE_INSTALL_H
#define RICE_INSTALL_H

#include "rice/rice.h"

/* `dir` NULL or empty installs under %LOCALAPPDATA%\rice; it overrides
 * that root otherwise. Returns a process exit code. */
int rice_install(const char *dir, bool no_path);

/* Removes the PATH entry, Start menu shortcuts, uninstall entry and the
 * binaries. `purge` also deletes cache and config. */
int rice_uninstall(bool purge);

#endif /* RICE_INSTALL_H */
