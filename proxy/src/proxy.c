#define _GNU_SOURCE
#include "proxy.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include "fetcher.h"
#include "http.h"
#include "logger.h"
#include "net.h"
#include "session.h"

/* Обработчик SIGINT/SIGTERM: только пишет байт в стоп-пайп (async-signal-safe). */
static void on_signal(int sig) {
    (void)sig;
    net_stop_trigger();
}

/* Создаёт слушающий TCP-сокет. */
static int listen_on(int port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        log_msg(L_ERROR, "socket: %s", strerror(errno));
        return -1;
    }
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0)
        log_msg(L_WARN, "SO_REUSEADDR: %s", strerror(errno));
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, SOMAXCONN) < 0) {
        log_msg(L_ERROR, "bind/listen on port %d: %s", port, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

/* Отвечает клиенту ошибкой (без блокировки) и закрывает сокет. Для отказов до создания сессии. */
static void reject(int fd, int status, const char *why) {
    char buf[768];
    size_t n = http_build_error(status, buf, sizeof buf);
    log_msg(L_WARN, "client fd=%d rejected: %d %s (%s)", fd, status, http_reason(status), why);
    (void)send(fd, buf, n, MSG_NOSIGNAL | MSG_DONTWAIT);
    close(fd);
}

/* Принимает одно соединение и ставит сессию в клиентский пул. Очередь полна или идёт
 * остановка - 503, нет памяти - 500. При нехватке дескрипторов отвечает 503 через
 * запасной fd, чтобы poll не зацикливался на непринятом соединении. */
static void accept_one(int lfd, proxy_ctx_t *px, pool_t *clients, int *spare_fd) {
    int fd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) {
        if (errno == EMFILE || errno == ENFILE) {
            log_msg(L_ERROR, "accept: out of file descriptors");
            if (*spare_fd >= 0) {
                close(*spare_fd);
                int c = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (c >= 0)
                    reject(c, 503, "out of file descriptors");
                *spare_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
            }
        } else if (errno != EINTR && errno != EAGAIN && errno != ECONNABORTED) {
            log_msg(L_ERROR, "accept: %s", strerror(errno));
        }
        return;
    }
    client_job_t *job = malloc(sizeof *job);
    if (!job) {
        reject(fd, 500, "out of memory");
        return;
    }
    job->fd = fd;
    job->px = px;
    int rc = pool_submit(clients, client_task, job);
    if (rc == PS_OK)
        return;
    free(job);
    if (rc == PS_NOMEM)
        reject(fd, 500, "out of memory");
    else
        reject(fd, 503, rc == PS_FULL ? "session queue is full" : "shutting down");
}

/* Запускает прокси: кэш, пулы, слушающий сокет, цикл accept на poll без таймаута.
 * После SIGINT/SIGTERM выполняет graceful shutdown (стоп приёма, остановка пулов,
 * join потоков, освобождение памяти) и возвращает 0. */
int proxy_run(const proxy_config_t *cfg) {
    int ret = -1, lfd = -1, spare_fd = -1;
    proxy_ctx_t px = {NULL, NULL};
    pool_t *clients = NULL;

    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < rl.rlim_max) {
        rl.rlim_cur = rl.rlim_max;
        if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
            log_msg(L_WARN, "setrlimit(NOFILE): %s", strerror(errno));
    }
    if (net_stop_init() != 0) {
        log_msg(L_ERROR, "pipe2: %s", strerror(errno));
        return -1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) != 0 || sigaction(SIGTERM, &sa, NULL) != 0) {
        log_msg(L_ERROR, "sigaction: %s", strerror(errno));
        goto out;
    }
    signal(SIGPIPE, SIG_IGN);
    spare_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);

    px.cache = cache_create(cfg->cache_initial, cfg->cache_max, cfg->cache_ttl);
    if (!px.cache) {
        log_msg(L_ERROR, "cannot create cache");
        goto out;
    }
    px.server_pool = pool_create(cfg->threads, 0, fetch_job_cleanup);
    clients = pool_create(cfg->threads, cfg->queue_size, client_cleanup);
    if (!px.server_pool || !clients) {
        log_msg(L_ERROR, "cannot create thread pools");
        goto out;
    }
    lfd = listen_on(cfg->port);
    if (lfd < 0)
        goto out;

    log_msg(L_NOTICE, "Proxy listening on port %d: %d client + %d server threads, queue %zu",
            cfg->port, cfg->threads, cfg->threads, cfg->queue_size);

    struct pollfd p[2] = {{lfd, POLLIN, 0}, {net_stop_fd(), POLLIN, 0}};
    for (;;) {
        if (poll(p, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            log_msg(L_ERROR, "poll: %s", strerror(errno));
            break;
        }
        if (p[1].revents)
            break;
        if (p[0].revents & POLLIN)
            accept_one(lfd, &px, clients, &spare_fd);
    }
    ret = 0;

out:
    log_msg(L_NOTICE, "Received shutdown signal");
    net_stop_trigger();
    if (lfd >= 0) {
        close(lfd);
        log_msg(L_NOTICE, "Stopped accepting new connections");
    }
    if (clients)
        pool_stop(clients);
    if (px.server_pool)
        pool_stop(px.server_pool);
    pool_destroy(clients);
    log_msg(L_NOTICE, "All connections closed");
    pool_destroy(px.server_pool);
    cache_destroy(px.cache);
    log_msg(L_NOTICE, "All threads have finished");
    if (spare_fd >= 0)
        close(spare_fd);
    net_stop_close();
    log_msg(L_NOTICE, "Proxy finished");
    return ret;
}
