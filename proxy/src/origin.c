#include "origin.h"

#include "net.h"

/* Читает статус и заголовки ответа origin в buf (HTTP_MAX_RESP_HEAD). *len - всего прочитано
 * (заголовки + возможное начало тела). 0 при успехе, иначе HTTP-статус ошибки:
 * 502 (разрыв до конца заголовков, невалидный ответ, слишком большие заголовки),
 * 504 (таймаут 10 с), 503 (остановка прокси). */
int origin_read_head(int fd, char *buf, size_t *len, http_response_t *resp) {
    *len = 0;
    for (;;) {
        if (*len == HTTP_MAX_RESP_HEAD)
            return 502;
        ssize_t n = net_recv(fd, buf + *len, HTTP_MAX_RESP_HEAD - *len, IO_TIMEOUT_MS);
        if (n <= 0)
            return n == 0 ? 502 : net_status((int)n);
        *len += (size_t)n;
        int p = http_parse_response(buf, *len, resp);
        if (p < 0)
            return 502;
        if (p > 0)
            return 0;
    }
}

/* Пересылает тело from -> to без кэширования. remaining < 0 - до EOF источника,
 * иначе ровно remaining байт (EOF раньше - ошибка). 0 или код IO_*. */
int relay_body(int from, int to, long long remaining, int to_timeout_ms) {
    char buf[65536];
    while (remaining != 0) {
        size_t want = sizeof buf;
        if (remaining > 0 && (long long)want > remaining)
            want = (size_t)remaining;
        ssize_t n = net_recv(from, buf, want, IO_TIMEOUT_MS);
        if (n == 0)
            return remaining < 0 ? 0 : IO_ERR;
        if (n < 0)
            return (int)n;
        int rc = net_send_all(to, buf, (size_t)n, to_timeout_ms);
        if (rc != 0)
            return rc;
        if (remaining > 0)
            remaining -= n;
    }
    return 0;
}
