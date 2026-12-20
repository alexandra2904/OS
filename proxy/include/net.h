#ifndef NET_H
#define NET_H

#include <sys/types.h>

#define IO_TIMEOUT_MS 10000

enum { IO_ERR = -1, IO_TIMEOUT = -2, IO_STOP = -3 };

int net_stop_init(void);
void net_stop_trigger(void);
int net_stop_fd(void);
void net_stop_close(void);

int net_wait(int fd, short events, int timeout_ms);
ssize_t net_recv(int fd, void *buf, size_t n, int timeout_ms);
int net_send_all(int fd, const void *buf, size_t n, int timeout_ms);
int net_connect(const char *host, int port, int timeout_ms, int *http_status);

static inline int net_status(int rc) {
    return rc == IO_TIMEOUT ? 504 : rc == IO_STOP ? 503 : 502;
}

#endif
