#include "logger.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <strings.h>
#include <time.h>

static log_level_t g_max = L_LOG;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static const char *const g_names[] = {"ERROR", "WARN", "NOTICE", "LOG", "DEBUG"};

void log_init(log_level_t max_level) {
    g_max = max_level;
}

int log_level_parse(const char *name, log_level_t *out) {
    for (int i = 0; i < 5; i++) {
        if (strcasecmp(name, g_names[i]) == 0) {
            *out = (log_level_t)i;
            return 0;
        }
    }
    return -1;
}

void log_msg(log_level_t level, const char *fmt, ...) {
    if (level > g_max)
        return;

    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);

    char ts[32] = "";
    time_t now = time(NULL);
    struct tm tm;
    if (localtime_r(&now, &tm))
        strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);

    pthread_mutex_lock(&g_mu);
    fprintf(stdout, "[%s] [%-6s] %s\n", ts, g_names[level], msg);
    fflush(stdout);
    pthread_mutex_unlock(&g_mu);
}
