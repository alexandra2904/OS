#ifndef PROXY_H
#define PROXY_H

#include <stddef.h>

#include "cache.h"
#include "thread_pool.h"

typedef struct {
    int port;
    int threads;
    size_t queue_size;
    size_t cache_initial, cache_max;
    int cache_ttl;
} proxy_config_t;

typedef struct {
    cache_t *cache;
    pool_t *server_pool;
} proxy_ctx_t;

int proxy_run(const proxy_config_t *cfg);

#endif
