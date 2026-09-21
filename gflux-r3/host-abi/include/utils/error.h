#ifndef _UTILS_ERROR_H
#define _UTILS_ERROR_H

#include <utils/base.h>

/* Convert gFlux-style negative errno values into readable diagnostics. */
const char *gflux_strerror(int err);

/* Emit a prefixed error message through the common runtime logger. */
void gflux_perror(char *msg, int err);

#endif /* _UTILS_ERROR_H */
