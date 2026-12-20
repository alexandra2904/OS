#ifndef ORIGIN_H
#define ORIGIN_H

#include <stddef.h>

#include "http.h"

int origin_read_head(int fd, char *buf, size_t *len, http_response_t *resp);
int relay_body(int from, int to, long long remaining, int to_timeout_ms);

#endif
