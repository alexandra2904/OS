#ifndef FETCHER_H
#define FETCHER_H

#include <stddef.h>

#include "cache.h"

typedef struct fetch_job fetch_job_t;

fetch_job_t *fetch_job_new(cache_entry_t *e, const char *host, int port, char *req, size_t req_len);
void fetch_job_run(void *job);
void fetch_job_abort(fetch_job_t *j, int status);
void fetch_job_cleanup(void *job);

#endif
