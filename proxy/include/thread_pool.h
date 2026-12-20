#ifndef THREAD_POOL_H
#define THREAD_POOL_H

#include <stddef.h>

typedef struct pool pool_t;

enum { PS_OK = 0, PS_FULL = -1, PS_STOPPED = -2, PS_NOMEM = -3 };

pool_t *pool_create(int threads, size_t queue_cap, void (*cleanup)(void *));
int pool_submit(pool_t *p, void (*fn)(void *), void *arg);
void pool_stop(pool_t *p);
void pool_destroy(pool_t *p);

#endif
