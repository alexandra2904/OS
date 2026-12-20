#include "fetcher.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "http.h"
#include "logger.h"
#include "net.h"
#include "origin.h"

struct fetch_job {
    cache_entry_t *e;
    char host[256];
    int port;
    char *req;
    size_t req_len;
};

/* Создаёт задачу загрузки: берёт свою ссылку на запись и забирает req
 * (только при успехе). */
fetch_job_t *fetch_job_new(cache_entry_t *e, const char *host, int port, char *req,
                           size_t req_len) {
    fetch_job_t *j = calloc(1, sizeof *j);
    if (!j)
        return NULL;
    cache_retain(e);
    j->e = e;
    snprintf(j->host, sizeof j->host, "%s", host);
    j->port = port;
    j->req = req;
    j->req_len = req_len;
    return j;
}

/* Освобождает задачу: запрос, ссылку на запись, структуру. */
static void job_free(fetch_job_t *j) {
    free(j->req);
    cache_release(j->e);
    free(j);
}

/* Задача не запустилась: запись -> FAILED(status), задача освобождается. */
void fetch_job_abort(fetch_job_t *j, int status) {
    cache_finish(j->e, ENTRY_FAILED, status);
    job_free(j);
}

/* cleanup для пула: незапущенная задача при остановке (503). */
void fetch_job_cleanup(void *job) {
    fetch_job_abort(job, 503);
}

/* Ошибка загрузки: пишет в лог (fd, URL, статус), закрывает сокет, запись -> FAILED. */
static void fail(fetch_job_t *j, int fd, int status, const char *what) {
    log_msg(status == 503 ? L_WARN : L_ERROR, "server fd=%d url=%s: %s (status %d)", fd, j->e->key,
            what, status);
    if (fd >= 0)
        close(fd);
    cache_finish(j->e, ENTRY_FAILED, status);
}

/* Загрузка: connect -> запрос -> заголовки -> (кэш: публикация + цикл тела -> COMPLETE |
 * bypass: передача сокета клиенту). */
static void do_fetch(fetch_job_t *j) {
    cache_entry_t *e = j->e;
    int status = 500;

    int fd = net_connect(j->host, j->port, IO_TIMEOUT_MS, &status);
    if (fd < 0) {
        fail(j, -1, status, "connect failed");
        return;
    }

    int rc = net_send_all(fd, j->req, j->req_len, IO_TIMEOUT_MS);
    if (rc != 0) {
        fail(j, fd, net_status(rc), "sending request failed");
        return;
    }

    char *buf = malloc(HTTP_MAX_RESP_HEAD);
    if (!buf) {
        fail(j, fd, 500, "out of memory");
        return;
    }
    size_t got_len;
    http_response_t rs;
    status = origin_read_head(fd, buf, &got_len, &rs);
    if (status != 0) {
        fail(j, fd, status, "no valid response head from origin");
        free(buf);
        return;
    }

    long long cl = rs.content_length;
    int cacheable =
        rs.status == 200 && (cl < 0 || (unsigned long long)cl <= cache_max_size(e->cache));

    size_t hl;
    char *head = http_build_response_head(&rs, &hl);
    if (!head) {
        fail(j, fd, 500, "out of memory");
        free(buf);
        return;
    }
    const struct phr_header *ct = http_find_header(rs.h, rs.nh, "Content-Type");
    const char *mime = ct ? ct->value : NULL;
    size_t mime_len = ct ? ct->value_len : 0;

    size_t got = got_len - rs.head_len;
    if (cl >= 0 && (unsigned long long)got > (unsigned long long)cl)
        got = (size_t)cl;

    if (!cacheable) {
        log_msg(L_LOG, "url=%s status=%d not cached, passing through", e->key, rs.status);
        if (cache_append(e, buf + rs.head_len, got) != 0 ||
            cache_finish_bypass(e, fd, head, hl, mime, mime_len, cl) != 0) {
            fail(j, fd, 500, "out of memory");
        }
        free(head);
        free(buf);
        return;
    }
    rc = cache_publish_head(e, head, hl, mime, mime_len, cl);
    free(head);
    if (rc != 0 || cache_append(e, buf + rs.head_len, got) != 0) {
        fail(j, fd, 500, "out of memory");
        free(buf);
        return;
    }

    for (;;) {
        size_t want = HTTP_MAX_RESP_HEAD;
        if (cl >= 0) {
            if ((unsigned long long)got >= (unsigned long long)cl)
                break;
            if ((unsigned long long)(cl - (long long)got) < want)
                want = (size_t)(cl - (long long)got);
        }
        ssize_t n = net_recv(fd, buf, want, IO_TIMEOUT_MS);
        if (n == 0) {
            if (cl >= 0) {
                fail(j, fd, 502, "origin closed connection before full response");
                free(buf);
                return;
            }
            break;
        }
        if (n < 0) {
            fail(j, fd, net_status((int)n), "receive from origin failed");
            free(buf);
            return;
        }
        if (cache_append(e, buf, (size_t)n) != 0) {
            fail(j, fd, 500, "out of memory");
            free(buf);
            return;
        }
        got += (size_t)n;
    }
    free(buf);
    close(fd);
    cache_finish(e, ENTRY_COMPLETE, 0);
    log_msg(L_LOG, "cached url=%s (%zu bytes, %s)", e->key, got, e->mime);
}

/* Тело задачи пула: загрузка и освобождение. */
void fetch_job_run(void *job) {
    fetch_job_t *j = job;
    do_fetch(j);
    job_free(j);
}
