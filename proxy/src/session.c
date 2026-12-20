#include "session.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "fetcher.h"
#include "http.h"
#include "logger.h"
#include "net.h"
#include "origin.h"

#define CLIENT_TIMEOUT_MS 30000
#define MAX_ATTEMPTS 3

/* Отправляет клиенту ответ-ошибку и пишет её в лог (fd, URL, причина). */
static void reply_error(int fd, int status, const char *url, const char *why) {
    log_msg(status >= 500 ? L_ERROR : L_WARN, "client fd=%d url=%s: %d %s (%s)", fd, url, status,
            http_reason(status), why);
    char buf[768];
    size_t n = http_build_error(status, buf, sizeof buf);
    (void)net_send_all(fd, buf, n, CLIENT_TIMEOUT_MS);
}

/* Читает и разбирает запрос (до 16 КБ). 0 - готов, 400 - ошибка/слишком большой,
 * -1 - закрыть молча (EOF, таймаут, остановка). */
static int read_request(int fd, char *buf, size_t *len, http_request_t *rq) {
    *len = 0;
    for (;;) {
        if (*len == HTTP_MAX_HEAD)
            return 400;
        ssize_t n = net_recv(fd, buf + *len, HTTP_MAX_HEAD - *len, CLIENT_TIMEOUT_MS);
        if (n <= 0)
            return -1;
        *len += (size_t)n;
        int p = http_parse_request(buf, *len, rq);
        if (p < 0)
            return 400;
        if (p > 0)
            return 0;
    }
}

/* Ставит загрузку записи в серверный пул. */
static void start_fetch(proxy_ctx_t *px, cache_entry_t *e, const http_request_t *rq) {
    size_t rl;
    char *req = http_build_request(rq, &rl);
    if (!req) {
        cache_finish(e, ENTRY_FAILED, 500);
        return;
    }
    fetch_job_t *j = fetch_job_new(e, rq->host, rq->port, req, rl);
    if (!j) {
        free(req);
        cache_finish(e, ENTRY_FAILED, 500);
        return;
    }
    int rc = pool_submit(px->server_pool, fetch_job_run, j);
    if (rc != PS_OK)
        fetch_job_abort(j, rc == PS_NOMEM ? 500 : 503);
}

/* Отдаёт запись клиенту: ждёт заголовки origin, затем стримит тело по мере появления
 * в кэше (или напрямую с сокета origin для BYPASS).
 * 0 - готово, 1 - повторить с новой записью, -1 - ошибка или обрыв. */
static int stream_entry(int fd, cache_entry_t *e) {
    entry_state_t st = cache_wait(e, 0, 1);
    if (st == ENTRY_FAILED) {
        reply_error(fd, e->err_status, e->key, "download failed");
        return -1;
    }
    int sfd = -1;
    if (st == ENTRY_BYPASS && (sfd = cache_take_bypass(e)) < 0)
        return 1;

    int rc = net_send_all(fd, e->head, e->head_len, CLIENT_TIMEOUT_MS);
    char buf[65536];
    cache_cursor_t cur = {NULL, 0, 0};
    while (rc == 0) {
        size_t n = cache_read(e, &cur, buf, sizeof buf);
        if (n > 0) {
            rc = net_send_all(fd, buf, n, CLIENT_TIMEOUT_MS);
            continue;
        }
        if (st == ENTRY_BYPASS)
            break;
        st = cache_wait(e, cur.off, 0);
        if (st == ENTRY_LOADING)
            continue;
        if (st == ENTRY_FAILED) {
            rc = IO_ERR;
            log_msg(L_WARN, "client fd=%d url=%s: download aborted mid-body, closing", fd, e->key);
            break;
        }
        while (rc == 0 && (n = cache_read(e, &cur, buf, sizeof buf)) > 0)
            rc = net_send_all(fd, buf, n, CLIENT_TIMEOUT_MS);
        break;
    }
    if (sfd >= 0) {
        if (rc == 0) {
            long long rest = e->content_length < 0 ? -1 : e->content_length - (long long)cur.off;
            rc = relay_body(sfd, fd, rest, CLIENT_TIMEOUT_MS);
        }
        close(sfd);
    }
    if (rc != 0)
        log_msg(L_LOG, "client fd=%d url=%s: transfer interrupted (%d)", fd, e->key, rc);
    return rc == 0 ? 0 : -1;
}

/* GET: находит или создаёт запись по ключу host:port/path?query, запускает загрузку
 * при промахе, отдаёт ответ. До MAX_ATTEMPTS попыток при передаче сокета другому клиенту. */
static void serve_get(int fd, proxy_ctx_t *px, const http_request_t *rq) {
    char *key = malloc(rq->path_len + 300);
    if (!key) {
        reply_error(fd, 500, "-", "out of memory");
        return;
    }
    snprintf(key, rq->path_len + 300, "%s:%d%.*s", rq->host, rq->port, (int)rq->path_len, rq->path);

    for (int attempt = 0; attempt < MAX_ATTEMPTS; attempt++) {
        int created;
        cache_entry_t *e = cache_acquire(px->cache, key, &created);
        if (!e) {
            reply_error(fd, 500, key, "cannot allocate cache entry");
            break;
        }
        if (created) {
            log_msg(L_LOG, "client fd=%d url=%s: cache miss, starting download", fd, key);
            start_fetch(px, e, rq);
        } else {
            log_msg(L_LOG, "client fd=%d url=%s: cache hit / joining running download", fd, key);
        }
        int rc = stream_entry(fd, e);
        cache_release(e);
        if (rc <= 0) {
            free(key);
            return;
        }
    }
    reply_error(fd, 502, key, "origin response could not be shared, retries exhausted");
    free(key);
}

/* POST/PUT/DELETE: без кэша, проксирует запрос с телом и ответ напрямую. */
static void serve_forward(int fd, const char *buf, size_t len, const http_request_t *rq) {
    char url[512];
    snprintf(url, sizeof url, "%s:%d%.*s", rq->host, rq->port,
             (int)(rq->path_len > 200 ? 200 : rq->path_len), rq->path);
    long long cl = rq->content_length;
    if (http_find_header(rq->h, rq->nh, "Transfer-Encoding")) {
        reply_error(fd, 501, url, "chunked request body");
        return;
    }
    if (cl < 0) {
        if (strcmp(rq->method, "DELETE") != 0) {
            reply_error(fd, 411, url, "no Content-Length");
            return;
        }
        cl = 0;
    }
    size_t rl;
    char *req = http_build_request(rq, &rl);
    if (!req) {
        reply_error(fd, 500, url, "out of memory");
        return;
    }
    int status = 500;
    int sfd = net_connect(rq->host, rq->port, IO_TIMEOUT_MS, &status);
    if (sfd < 0) {
        free(req);
        reply_error(fd, status, url, "connect failed");
        return;
    }

    int rc = net_send_all(sfd, req, rl, IO_TIMEOUT_MS);
    free(req);
    size_t have = len - rq->head_len;
    if ((long long)have > cl)
        have = (size_t)cl;
    if (rc == 0 && have > 0)
        rc = net_send_all(sfd, buf + rq->head_len, have, IO_TIMEOUT_MS);
    long long left = cl - (long long)have;
    char tmp[16384];
    while (rc == 0 && left > 0) {
        size_t want = left < (long long)sizeof tmp ? (size_t)left : sizeof tmp;
        ssize_t n = net_recv(fd, tmp, want, CLIENT_TIMEOUT_MS);
        if (n <= 0) {
            log_msg(L_WARN, "client fd=%d url=%s: request body interrupted", fd, url);
            close(sfd);
            return;
        }
        rc = net_send_all(sfd, tmp, (size_t)n, IO_TIMEOUT_MS);
        left -= n;
    }
    char *hb = rc == 0 ? malloc(HTTP_MAX_RESP_HEAD) : NULL;
    http_response_t rs;
    size_t hl = 0;
    if (rc != 0)
        status = net_status(rc);
    else if (!hb)
        status = 500;
    else
        status = origin_read_head(sfd, hb, &hl, &rs);
    if (status != 0) {
        reply_error(fd, status, url, "forwarding failed");
        free(hb);
        close(sfd);
        return;
    }

    size_t headl;
    char *head = http_build_response_head(&rs, &headl);
    if (!head) {
        reply_error(fd, 500, url, "out of memory");
        free(hb);
        close(sfd);
        return;
    }
    size_t body = hl - rs.head_len;
    if (rs.content_length >= 0 && (long long)body > rs.content_length)
        body = (size_t)rs.content_length;
    rc = net_send_all(fd, head, headl, CLIENT_TIMEOUT_MS);
    if (rc == 0 && body > 0)
        rc = net_send_all(fd, hb + rs.head_len, body, CLIENT_TIMEOUT_MS);
    if (rc == 0)
        rc = relay_body(sfd, fd, rs.content_length < 0 ? -1 : rs.content_length - (long long)body,
                        CLIENT_TIMEOUT_MS);
    if (rc != 0)
        log_msg(L_LOG, "client fd=%d url=%s: forwarded response interrupted (%d)", fd, url, rc);
    free(head);
    free(hb);
    close(sfd);
}

/* Задача клиентского пула: читает запрос, вызывает обработчик по методу, закрывает сокет. */
void client_task(void *arg) {
    client_job_t *job = arg;
    int fd = job->fd;
    proxy_ctx_t *px = job->px;
    free(job);

    char buf[HTTP_MAX_HEAD];
    size_t len;
    http_request_t rq;
    int rc = read_request(fd, buf, &len, &rq);
    if (rc > 0) {
        reply_error(fd, rc, "-", "malformed request");
    } else if (rc < 0) {
        log_msg(L_LOG, "client fd=%d: closed or timed out before a full request", fd);
    } else {
        log_msg(L_LOG, "client fd=%d: %s %s:%d%.*s HTTP/1.%d", fd, rq.method, rq.host, rq.port,
                (int)rq.path_len, rq.path, rq.minor);
        if (strcmp(rq.method, "GET") == 0)
            serve_get(fd, px, &rq);
        else if (!strcmp(rq.method, "POST") || !strcmp(rq.method, "PUT") ||
                 !strcmp(rq.method, "DELETE"))
            serve_forward(fd, buf, len, &rq);
        else
            reply_error(fd, 501, rq.host, "unsupported method");
    }
    close(fd);
}

/* cleanup пула: сессия не стартовала (остановка) - закрыть сокет, освободить job. */
void client_cleanup(void *arg) {
    client_job_t *job = arg;
    close(job->fd);
    free(job);
}
