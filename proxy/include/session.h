#ifndef SESSION_H
#define SESSION_H

#include "proxy.h"

typedef struct {
    int fd;
    proxy_ctx_t *px;
} client_job_t;

void client_task(void *job);
void client_cleanup(void *job);

#endif
