#ifndef _UTILS_LOG_H
#define _UTILS_LOG_H

#include <utils/base.h>

/* Logging levels shared across the host runtime and helper libraries. */
enum gflux_log_level {
	GFLUX_LOG_CRIT = 1,
	GFLUX_LOG_ERR = 2,
	GFLUX_LOG_WARN = 3,
	GFLUX_LOG_NOTICE = 4,
	GFLUX_LOG_INFO = 5,
	GFLUX_LOG_DEBUG = 6,
};

extern void logk(int level, const char *fmt, ...)
	__attribute__((__format__(__printf__, 2, 3)));
extern void logk_backtrace(void);
extern bool gflux_stdout_needs_crlf(void);

#if defined(LOG_LEVEL_DEBUG) || defined(DEBUG)
#define MAX_LOG_LEVEL GFLUX_LOG_DEBUG
#elif defined(LOG_LEVEL_INFO)
#define MAX_LOG_LEVEL GFLUX_LOG_INFO
#elif defined(LOG_LEVEL_NOTICE)
#define MAX_LOG_LEVEL GFLUX_LOG_NOTICE
#elif defined(LOG_LEVEL_WARN)
#define MAX_LOG_LEVEL GFLUX_LOG_WARN
#elif defined(LOG_LEVEL_ERR)
#define MAX_LOG_LEVEL GFLUX_LOG_ERR
#elif defined(LOG_LEVEL_CRIT)
#define MAX_LOG_LEVEL GFLUX_LOG_CRIT
#else
#define MAX_LOG_LEVEL GFLUX_LOG_INFO
#endif

/*
 * Per-translation-unit log prefix. Source files may override GFLUX_FMT before
 * including a public umbrella header.
 */
#ifndef GFLUX_FMT
#define GFLUX_FMT ""
#endif

#define GFLUX_LOG(level, fmt, ...)                                      \
	do {                                                          \
		if (level <= MAX_LOG_LEVEL)                           \
			logk(level, "<%s:%d> " GFLUX_FMT fmt, __FILE__, \
			     __LINE__, ##__VA_ARGS__);                \
	} while (0)

#endif /* _UTILS_LOG_H */
