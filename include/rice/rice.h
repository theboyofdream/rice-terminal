/* rice - a small, fast terminal emulator
 *
 * Shared primitives: version and small helpers.
 */
#ifndef RICE_RICE_H
#define RICE_RICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RICE_VERSION_MAJOR 0
#define RICE_VERSION_MINOR 4
#define RICE_VERSION_PATCH 0
#define RICE_VERSION_STRING "0.4.0"

#define RICE_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define RICE_MIN(a, b) ((a) < (b) ? (a) : (b))
#define RICE_MAX(a, b) ((a) > (b) ? (a) : (b))

#endif /* RICE_RICE_H */
