/**
 * @file common.c
 * @brief Thread-safe logging implementation (see common.h).
 */
#include "common.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>

static int             g_verbose = 0;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

void log_init(int verbose)
{
    g_verbose = verbose;
}

void log_msg(log_level level, const char *fmt, ...)
{
    static const char *tags[] = { "ERROR", "WARN", "INFO", "DEBUG" };

    if (level == LOG_DEBUG && !g_verbose)
        return;

    /* Build a human-readable timestamp. localtime_r keeps this thread-safe. */
    char       stamp[32] = "0000-00-00 00:00:00";
    time_t     now = time(NULL);
    struct tm  tmv;
    if (localtime_r(&now, &tmv))
        strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &tmv);

    va_list ap;
    va_start(ap, fmt);

    pthread_mutex_lock(&g_log_lock);
    fprintf(stderr, "[%s] %-5s ", stamp, tags[level]);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
    pthread_mutex_unlock(&g_log_lock);

    va_end(ap);
}
