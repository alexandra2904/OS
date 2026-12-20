#ifndef CACHE_H
#define CACHE_H

#include <pthread.h>
#include <stddef.h>

#define CACHE_CHUNK_SIZE 16384

typedef enum { ENTRY_LOADING, ENTRY_COMPLETE, ENTRY_FAILED, ENTRY_BYPASS } entry_state_t;

typedef struct cache cache_t;

typedef struct cache_chunk {
    struct cache_chunk *next;
    size_t size;
    char data[CACHE_CHUNK_SIZE];
} cache_chunk_t;

typedef struct cache_entry {
    cache_t *cache;
    char *key;
    unsigned hash;

    pthread_mutex_t mu;
    pthread_cond_t cv;
    entry_state_t state;
    int err_status;
    int bypass_fd;
    char *head;
    size_t head_len;
    char mime[96];
    long long content_length;
    cache_chunk_t *first, *last;
    size_t total;
    long done_at;

    int refs, linked, tracked;
    size_t mem;
    struct cache_entry *hnext, *lru_prev, *lru_next;
} cache_entry_t;

typedef struct {
    cache_chunk_t *chunk;
    size_t pos;
    size_t off;
} cache_cursor_t;

cache_t *cache_create(size_t initial_size, size_t max_size, int ttl_sec);
void cache_destroy(cache_t *c);
size_t cache_max_size(const cache_t *c);

cache_entry_t *cache_acquire(cache_t *c, const char *key, int *created);
void cache_retain(cache_entry_t *e);
void cache_release(cache_entry_t *e);

int cache_publish_head(cache_entry_t *e, const char *head, size_t len, const char *mime,
                       size_t mime_len, long long content_length);
int cache_append(cache_entry_t *e, const char *data, size_t len);
void cache_finish(cache_entry_t *e, entry_state_t st, int err_status);
int cache_finish_bypass(cache_entry_t *e, int server_fd, const char *head, size_t len,
                        const char *mime, size_t mime_len, long long content_length);

entry_state_t cache_wait(cache_entry_t *e, size_t off, int want_head);
size_t cache_read(cache_entry_t *e, cache_cursor_t *cur, char *buf, size_t cap);
int cache_take_bypass(cache_entry_t *e);

#endif
