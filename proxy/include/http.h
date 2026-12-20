#ifndef HTTP_H
#define HTTP_H

#include <stddef.h>

#include "picohttpparser.h"

#define HTTP_MAX_HEAD 16384
#define HTTP_MAX_RESP_HEAD 65536
#define HTTP_MAX_HEADERS 100

typedef struct {
    char method[16];
    int minor;
    char host[256];
    int port;
    const char *path;
    size_t path_len;
    struct phr_header h[HTTP_MAX_HEADERS];
    size_t nh;
    size_t head_len;
    long long content_length;
} http_request_t;

typedef struct {
    int status;
    int minor;
    const char *msg;
    size_t msg_len;
    struct phr_header h[HTTP_MAX_HEADERS];
    size_t nh;
    size_t head_len;
    long long content_length;
} http_response_t;

int http_parse_request(const char *buf, size_t len, http_request_t *r);
int http_parse_response(const char *buf, size_t len, http_response_t *r);

const struct phr_header *http_find_header(const struct phr_header *h, size_t n, const char *name);

char *http_build_request(const http_request_t *r, size_t *out_len);
char *http_build_response_head(const http_response_t *r, size_t *out_len);
size_t http_build_error(int status, char *buf, size_t size);
const char *http_reason(int status);

#endif
