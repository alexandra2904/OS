#ifndef LOGGER_H
#define LOGGER_H

typedef enum { L_ERROR, L_WARN, L_NOTICE, L_LOG, L_DEBUG } log_level_t;

void log_init(log_level_t max_level);
int log_level_parse(const char *name, log_level_t *out);
void log_msg(log_level_t level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#endif
