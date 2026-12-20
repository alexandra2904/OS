#include "http.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* Совпадает ли имя заголовка с name (без учёта регистра). */
static int name_is(const struct phr_header *h, const char *name) {
    size_t n = strlen(name);
    return h->name && h->name_len == n && strncasecmp(h->name, name, n) == 0;
}

/* Ищет заголовок по имени. */
const struct phr_header *http_find_header(const struct phr_header *h, size_t n, const char *name) {
    for (size_t i = 0; i < n; i++)
        if (name_is(&h[i], name))
            return &h[i];
    return NULL;
}

/* Content-Length: значение, -1 если заголовка нет, -2 если некорректен. */
static long long parse_content_length(const struct phr_header *h, size_t n) {
    const struct phr_header *c = http_find_header(h, n, "Content-Length");
    if (!c)
        return -1;
    if (c->value_len == 0 || c->value_len > 18)
        return -2;
    long long v = 0;
    for (size_t i = 0; i < c->value_len; i++) {
        if (!isdigit((unsigned char)c->value[i]))
            return -2;
        v = v * 10 + (c->value[i] - '0');
    }
    return v;
}

/* Разбирает host[:port] (в т.ч. [ipv6]:port). Порт по умолчанию 80. */
static int parse_authority(const char *s, size_t n, char *host, size_t hsz, int *port) {
    const char *hp = s, *rest;
    size_t hl;
    if (n > 0 && s[0] == '[') {
        const char *cl = memchr(s, ']', n);
        if (!cl)
            return -1;
        hp = s + 1;
        hl = (size_t)(cl - hp);
        rest = cl + 1;
    } else {
        const char *colon = memchr(s, ':', n);
        hl = colon ? (size_t)(colon - s) : n;
        rest = colon ? colon : s + n;
    }
    if (hl == 0 || hl >= hsz)
        return -1;
    memcpy(host, hp, hl);
    host[hl] = '\0';
    *port = 80;
    if (rest < s + n) {
        if (*rest != ':' || rest + 1 >= s + n)
            return -1;
        int v = 0;
        for (const char *p = rest + 1; p < s + n; p++) {
            if (!isdigit((unsigned char)*p) || (v = v * 10 + (*p - '0')) > 65535)
                return -1;
        }
        if (v == 0)
            return -1;
        *port = v;
    }
    return 0;
}

/* Разбирает запрос клиента: абсолютный URL http://... или путь + Host.
 * >0 длина заголовков, 0 - нужно больше данных, -1 - ошибка (-> 400). */
int http_parse_request(const char *buf, size_t len, http_request_t *r) {
    const char *m, *p;
    size_t ml, pl;
    r->nh = HTTP_MAX_HEADERS;
    int rc = phr_parse_request(buf, len, &m, &ml, &p, &pl, &r->minor, r->h, &r->nh, 0);
    if (rc == -2)
        return 0;
    if (rc < 0 || ml == 0 || ml >= sizeof r->method || pl == 0)
        return -1;
    memcpy(r->method, m, ml);
    r->method[ml] = '\0';
    r->head_len = (size_t)rc;

    if (pl >= 7 && strncasecmp(p, "http://", 7) == 0) {
        const char *a = p + 7;
        size_t rest = pl - 7;
        const char *sl = memchr(a, '/', rest);
        if (parse_authority(a, sl ? (size_t)(sl - a) : rest, r->host, sizeof r->host, &r->port) !=
            0)
            return -1;
        r->path = sl ? sl : "/";
        r->path_len = sl ? pl - (size_t)(sl - p) : 1;
    } else if (p[0] == '/') {
        const struct phr_header *hh = http_find_header(r->h, r->nh, "Host");
        if (!hh ||
            parse_authority(hh->value, hh->value_len, r->host, sizeof r->host, &r->port) != 0)
            return -1;
        r->path = p;
        r->path_len = pl;
    } else {
        return -1;
    }
    r->content_length = parse_content_length(r->h, r->nh);
    if (r->content_length == -2)
        return -1;
    return rc;
}

/* Разбирает ответ сервера. Transfer-Encoding и некорректный Content-Length - ошибка.
 * >0 длина заголовков, 0 - нужно больше данных, -1 - ошибка (-> 502). */
int http_parse_response(const char *buf, size_t len, http_response_t *r) {
    r->nh = HTTP_MAX_HEADERS;
    int rc =
        phr_parse_response(buf, len, &r->minor, &r->status, &r->msg, &r->msg_len, r->h, &r->nh, 0);
    if (rc == -2)
        return 0;
    if (rc < 0)
        return -1;
    r->head_len = (size_t)rc;
    r->content_length = parse_content_length(r->h, r->nh);
    if (r->content_length == -2 || http_find_header(r->h, r->nh, "Transfer-Encoding"))
        return -1;
    return rc;
}

/* Заголовки, которые не пересылаются (относятся к соединению, прокси задаёт свои). */
static int hop_by_hop(const struct phr_header *h) {
    return name_is(h, "Host") || name_is(h, "Connection") || name_is(h, "Proxy-Connection") ||
           name_is(h, "Keep-Alive") || name_is(h, "Proxy-Authorization") ||
           name_is(h, "Transfer-Encoding");
}

/* Запрос к origin: HTTP/1.0, Host, Connection: close, остальные заголовки клиента. */
char *http_build_request(const http_request_t *r, size_t *out_len) {
    size_t cap = 512 + strlen(r->method) + r->path_len;
    for (size_t i = 0; i < r->nh; i++)
        cap += r->h[i].name_len + r->h[i].value_len + 4;
    char *b = malloc(cap);
    if (!b)
        return NULL;

    char hp[300];
    const char *lb = strchr(r->host, ':') ? "[" : "", *rb = *lb ? "]" : "";
    if (r->port == 80)
        snprintf(hp, sizeof hp, "%s%s%s", lb, r->host, rb);
    else
        snprintf(hp, sizeof hp, "%s%s%s:%d", lb, r->host, rb, r->port);

    size_t n = (size_t)snprintf(b, cap, "%s %.*s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n",
                                r->method, (int)r->path_len, r->path, hp);
    for (size_t i = 0; i < r->nh; i++) {
        if (!r->h[i].name || hop_by_hop(&r->h[i]))
            continue;
        n += (size_t)snprintf(b + n, cap - n, "%.*s: %.*s\r\n", (int)r->h[i].name_len, r->h[i].name,
                              (int)r->h[i].value_len, r->h[i].value);
    }
    memcpy(b + n, "\r\n", 2);
    *out_len = n + 2;
    return b;
}

/* Заголовок ответа для клиента. */
char *http_build_response_head(const http_response_t *r, size_t *out_len) {
    size_t cap = 128 + r->msg_len;
    for (size_t i = 0; i < r->nh; i++)
        cap += r->h[i].name_len + r->h[i].value_len + 4;
    char *b = malloc(cap);
    if (!b)
        return NULL;
    size_t n = (size_t)snprintf(b, cap, "HTTP/1.0 %d %.*s\r\n", r->status, (int)r->msg_len, r->msg);
    for (size_t i = 0; i < r->nh; i++) {
        if (!r->h[i].name || hop_by_hop(&r->h[i]))
            continue;
        n += (size_t)snprintf(b + n, cap - n, "%.*s: %.*s\r\n", (int)r->h[i].name_len, r->h[i].name,
                              (int)r->h[i].value_len, r->h[i].value);
    }
    n += (size_t)snprintf(b + n, cap - n, "Connection: close\r\n\r\n");
    *out_len = n;
    return b;
}

/* Текст причины по коду статуса. */
const char *http_reason(int status) {
    switch (status) {
    case 400:
        return "Bad Request";
    case 411:
        return "Length Required";
    case 500:
        return "Internal Server Error";
    case 501:
        return "Not Implemented";
    case 502:
        return "Bad Gateway";
    case 503:
        return "Service Unavailable";
    case 504:
        return "Gateway Timeout";
    default:
        return "Error";
    }
}

/* Пояснение для тела ответа-ошибки. */
static const char *explain(int status) {
    switch (status) {
    case 400:
        return "The proxy could not parse the request.";
    case 411:
        return "Content-Length is required for this method.";
    case 500:
        return "Internal proxy error.";
    case 501:
        return "This method or transfer encoding is not supported by the proxy.";
    case 502:
        return "The target server is unreachable or returned an invalid response.";
    case 503:
        return "The proxy is overloaded or shutting down, try again later.";
    case 504:
        return "The target server did not respond in time.";
    default:
        return "Request failed.";
    }
}

/* Собирает полный ответ-ошибку (text/plain) в buf, возвращает его длину. */
size_t http_build_error(int status, char *buf, size_t size) {
    char body[256];
    int bl =
        snprintf(body, sizeof body, "%d %s\n%s\n", status, http_reason(status), explain(status));
    int n = snprintf(buf, size,
                     "HTTP/1.0 %d %s\r\nContent-Type: text/plain\r\nContent-Length: "
                     "%d\r\nConnection: close\r\n\r\n%s",
                     status, http_reason(status), bl, body);
    return (size_t)n;
}
