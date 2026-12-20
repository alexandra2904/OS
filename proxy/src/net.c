#define _GNU_SOURCE
#include "net.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "logger.h"

static int g_stop[2] = {-1, -1};

/* Стоп-пайп: обработчик сигнала пишет в него байт, читающий конец никто не
 * вычитывает, поэтому остановку видят все потоки, ждущие в poll. */
int net_stop_init(void) {
    return pipe2(g_stop, O_CLOEXEC | O_NONBLOCK);
}

/* Будит все ожидания. Только write(): безопасно вызывать из обработчика сигнала. */
void net_stop_trigger(void) {
    int saved = errno;
    if (g_stop[1] >= 0) {
        ssize_t r = write(g_stop[1], "x", 1);
        (void)r;
    }
    errno = saved;
}

/* Читающий конец стоп-пайпа. */
int net_stop_fd(void) {
    return g_stop[0];
}

/* Закрывает оба конца стоп-пайпа. */
void net_stop_close(void) {
    for (int i = 0; i < 2; i++) {
        if (g_stop[i] >= 0)
            close(g_stop[i]);
        g_stop[i] = -1;
    }
}

/* Ждёт готовности fd (events) до timeout_ms, одновременно следит за стоп-пайпом.
 * Возвращает 1 (готов), IO_TIMEOUT, IO_STOP или IO_ERR. */
int net_wait(int fd, short events, int timeout_ms) {
    struct pollfd p[2] = {{fd, events, 0}, {g_stop[0], POLLIN, 0}};
    for (;;) {
        int r = poll(p, 2, timeout_ms);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return IO_ERR;
        }
        if (r == 0)
            return IO_TIMEOUT;
        if (p[1].revents)
            return IO_STOP;
        return 1;
    }
}

/* Читает до n байт. Возвращает число байт, 0 (EOF) или IO_*. */
ssize_t net_recv(int fd, void *buf, size_t n, int timeout_ms) {
    for (;;) {
        ssize_t r = recv(fd, buf, n, 0);
        if (r >= 0)
            return r;
        if (errno == EINTR)
            continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            return IO_ERR;
        int w = net_wait(fd, POLLIN, timeout_ms);
        if (w != 1)
            return w;
    }
}

/* Отправляет весь буфер (с ожиданием POLLOUT). 0 при успехе, иначе IO_*. */
int net_send_all(int fd, const void *buf, size_t n, int timeout_ms) {
    const char *p = buf;
    while (n > 0) {
        ssize_t r = send(fd, p, n, MSG_NOSIGNAL);
        if (r >= 0) {
            p += r;
            n -= (size_t)r;
            continue;
        }
        if (errno == EINTR)
            continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            return IO_ERR;
        int w = net_wait(fd, POLLOUT, timeout_ms);
        if (w != 1)
            return w;
    }
    return 0;
}

/* Подключается к host:port с таймаутом, перебирая адреса из getaddrinfo.
 * Возвращает неблокирующий сокет или -1 и HTTP-статус ошибки в *http_status
 * (502 DNS/отказ, 504 таймаут, 500 нехватка ресурсов, 503 остановка). */
int net_connect(const char *host, int port, int timeout_ms, int *http_status) {
    struct addrinfo hints, *res, *ai;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char ps[16];
    snprintf(ps, sizeof ps, "%d", port);

    int rc = getaddrinfo(host, ps, &hints, &res);
    if (rc != 0) {
        log_msg(L_ERROR, "getaddrinfo(%s): %s", host, gai_strerror(rc));
        *http_status = (rc == EAI_MEMORY || rc == EAI_SYSTEM) ? 500 : 502;
        return -1;
    }

    int fd = -1, status = 502;
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) {
            if (errno == EMFILE || errno == ENFILE || errno == ENOMEM || errno == ENOBUFS)
                status = 500;
            continue;
        }
        int err = 0;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) < 0) {
            if (errno != EINPROGRESS) {
                err = errno;
                status = 502;
            } else {
                int w = net_wait(fd, POLLOUT, timeout_ms);
                if (w == 1) {
                    socklen_t l = sizeof err;
                    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l) < 0)
                        err = errno;
                    status = 502;
                } else {
                    err = ECANCELED;
                    status = net_status(w);
                }
            }
        }
        if (err == 0)
            break;
        log_msg(L_DEBUG, "connect to %s:%d failed: %s", host, port, strerror(err));
        close(fd);
        fd = -1;
        if (status == 503)
            break;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        log_msg(L_ERROR, "cannot connect to %s:%d (status %d)", host, port, status);
        *http_status = status;
    }
    return fd;
}
