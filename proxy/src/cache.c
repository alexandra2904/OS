#define _GNU_SOURCE
#include "cache.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "logger.h"

#define NBUCKETS 1024
#define HIGH_PCT 80
#define LOW_PCT 60

struct cache {
    pthread_mutex_t mu;
    pthread_cond_t gc_cv;
    pthread_t gc;
    cache_entry_t *buckets[NBUCKETS];
    cache_entry_t *lru_head, *lru_tail;
    size_t count, used, capacity, max;
    int ttl, stopping;
};

static long now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec;
}

static unsigned hash_key(const char *s) {
    unsigned h = 5381;
    while (*s)
        h = h * 33 + (unsigned char)*s++;
    return h;
}

/* Вынимает запись из LRU-списка под cache->mu. */
static void lru_unlink(cache_t *c, cache_entry_t *e) {
    if (e->lru_prev)
        e->lru_prev->lru_next = e->lru_next;
    else
        c->lru_head = e->lru_next;
    if (e->lru_next)
        e->lru_next->lru_prev = e->lru_prev;
    else
        c->lru_tail = e->lru_prev;
    e->lru_prev = e->lru_next = NULL;
}

/* Ставит запись в голову LRU под cache->mu. */
static void lru_push(cache_t *c, cache_entry_t *e) {
    e->lru_prev = NULL;
    e->lru_next = c->lru_head;
    if (c->lru_head)
        c->lru_head->lru_prev = e;
    else
        c->lru_tail = e;
    c->lru_head = e;
}

/* Убирает запись из таблицы и LRU (linked = 0). */
static void unlink_entry(cache_t *c, cache_entry_t *e) {
    if (!e->linked)
        return;
    cache_entry_t **pp = &c->buckets[e->hash % NBUCKETS];
    while (*pp != e)
        pp = &(*pp)->hnext;
    *pp = e->hnext;
    lru_unlink(c, e);
    e->linked = 0;
    c->count--;
}

/* Освобождает запись: чанки, заголовок, ключ, неиспользованный сокет. */
static void free_entry(cache_t *c, cache_entry_t *e) {
    c->used -= e->mem;
    for (cache_chunk_t *ch = e->first; ch;) {
        cache_chunk_t *next = ch->next;
        free(ch);
        ch = next;
    }
    if (e->bypass_fd >= 0)
        close(e->bypass_fd);
    pthread_mutex_destroy(&e->mu);
    pthread_cond_destroy(&e->cv);
    free(e->head);
    free(e->key);
    free(e);
}

/* Создаёт запись LOADING и вставляет в таблицу и LRU под cache->mu. */
static cache_entry_t *new_entry(cache_t *c, const char *key, unsigned h) {
    cache_entry_t *e = calloc(1, sizeof *e);
    if (!e)
        return NULL;
    e->key = strdup(key);
    if (!e->key) {
        free(e);
        return NULL;
    }
    if (pthread_mutex_init(&e->mu, NULL) != 0) {
        free(e->key);
        free(e);
        return NULL;
    }
    if (pthread_cond_init(&e->cv, NULL) != 0) {
        pthread_mutex_destroy(&e->mu);
        free(e->key);
        free(e);
        return NULL;
    }
    e->cache = c;
    e->hash = h;
    e->state = ENTRY_LOADING;
    e->bypass_fd = -1;
    e->content_length = -1;
    e->tracked = 1;
    e->linked = 1;
    e->hnext = c->buckets[h % NBUCKETS];
    c->buckets[h % NBUCKETS] = e;
    lru_push(c, e);
    if (c->count++ == 0)
        pthread_cond_signal(&c->gc_cv);
    return e;
}

/* Истёк ли TTL у COMPLETE-записи. */
static int is_expired(cache_t *c, cache_entry_t *e) {
    pthread_mutex_lock(&e->mu);
    int r = e->state == ENTRY_COMPLETE && now_s() - e->done_at >= c->ttl;
    pthread_mutex_unlock(&e->mu);
    return r;
}

/* Проход GC: удаляет просроченные записи, расширяет capacity, вытесняет LRU.
 * Трогает только записи без читателей. */
static void sweep(cache_t *c) {
    long now = now_s();
    for (cache_entry_t *e = c->lru_tail, *prev; e; e = prev) {
        prev = e->lru_prev;
        if (e->refs == 0 && e->state == ENTRY_COMPLETE && now - e->done_at >= c->ttl) {
            log_msg(L_DEBUG, "gc: TTL expired, removing %s", e->key);
            unlink_entry(c, e);
            free_entry(c, e);
        }
    }
    while (c->capacity < c->max && c->used * 100 > c->capacity * HIGH_PCT) {
        c->capacity = c->capacity > c->max / 2 ? c->max : c->capacity * 2;
        log_msg(L_NOTICE, "gc: cache capacity grown to %zu bytes (max %zu)", c->capacity, c->max);
    }
    if (c->capacity >= c->max && c->used * 100 > c->max * HIGH_PCT) {
        for (cache_entry_t *e = c->lru_tail, *prev; e && c->used * 100 > c->max * LOW_PCT;
             e = prev) {
            prev = e->lru_prev;
            if (e->refs == 0 && e->state == ENTRY_COMPLETE) {
                log_msg(L_LOG, "gc: LRU eviction of %s (%zu bytes)", e->key, e->mem);
                unlink_entry(c, e);
                free_entry(c, e);
            }
        }
    }
}

/* Тело GC-потока: спит (без таймера при пустом кэше, иначе до ttl). */
static void *gc_main(void *arg) {
    cache_t *c = arg;
    pthread_mutex_lock(&c->mu);
    while (!c->stopping) {
        if (c->count == 0) {
            pthread_cond_wait(&c->gc_cv, &c->mu);
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_sec += c->ttl;
            pthread_cond_timedwait(&c->gc_cv, &c->mu, &ts);
        }
        if (c->stopping)
            break;
        sweep(c);
    }
    pthread_mutex_unlock(&c->mu);
    return NULL;
}

/* Создаёт кэш и запускает GC-поток. */
cache_t *cache_create(size_t initial_size, size_t max_size, int ttl_sec) {
    cache_t *c = calloc(1, sizeof *c);
    if (!c)
        return NULL;
    c->max = max_size;
    c->capacity = initial_size < max_size ? initial_size : max_size;
    c->ttl = ttl_sec;

    pthread_condattr_t ca;
    if (pthread_mutex_init(&c->mu, NULL) != 0) {
        free(c);
        return NULL;
    }
    if (pthread_condattr_init(&ca) != 0) {
        pthread_mutex_destroy(&c->mu);
        free(c);
        return NULL;
    }
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    int rc = pthread_cond_init(&c->gc_cv, &ca);
    pthread_condattr_destroy(&ca);
    if (rc != 0) {
        pthread_mutex_destroy(&c->mu);
        free(c);
        return NULL;
    }
    if (pthread_create(&c->gc, NULL, gc_main, c) != 0) {
        pthread_cond_destroy(&c->gc_cv);
        pthread_mutex_destroy(&c->mu);
        free(c);
        return NULL;
    }
    log_msg(L_NOTICE, "cache: initial=%zu max=%zu ttl=%ds", c->capacity, c->max, c->ttl);
    return c;
}

/* Останавливает GC, освобождает все записи и кэш. */
void cache_destroy(cache_t *c) {
    if (!c)
        return;
    pthread_mutex_lock(&c->mu);
    c->stopping = 1;
    pthread_cond_signal(&c->gc_cv);
    pthread_mutex_unlock(&c->mu);
    if (pthread_join(c->gc, NULL) != 0)
        log_msg(L_ERROR, "failed to join gc thread");

    while (c->lru_head) {
        cache_entry_t *e = c->lru_head;
        unlink_entry(c, e);
        free_entry(c, e);
    }
    pthread_mutex_destroy(&c->mu);
    pthread_cond_destroy(&c->gc_cv);
    free(c);
}

/* Максимальный размер кэша. */
size_t cache_max_size(const cache_t *c) {
    return c->max;
}

/* Находит запись по ключу или создаёт новую (*created = 1, тогда вызывающий запускает загрузку).
 * Просроченную запись заменяет. Возвращает запись с +1 ссылкой. */
cache_entry_t *cache_acquire(cache_t *c, const char *key, int *created) {
    unsigned h = hash_key(key);
    pthread_mutex_lock(&c->mu);
    cache_entry_t *e = c->buckets[h % NBUCKETS];
    while (e && strcmp(e->key, key) != 0)
        e = e->hnext;
    if (e && is_expired(c, e)) {
        unlink_entry(c, e);
        if (e->refs == 0)
            free_entry(c, e);
        e = NULL;
    }
    *created = (e == NULL);
    if (!e) {
        e = new_entry(c, key, h);
        if (!e) {
            pthread_mutex_unlock(&c->mu);
            return NULL;
        }
    } else {
        lru_unlink(c, e);
        lru_push(c, e);
    }
    e->refs++;
    pthread_mutex_unlock(&c->mu);
    return e;
}

/* +1 ссылка на запись. */
void cache_retain(cache_entry_t *e) {
    pthread_mutex_lock(&e->cache->mu);
    e->refs++;
    pthread_mutex_unlock(&e->cache->mu);
}

/* -1 ссылка; запись вне таблицы без ссылок освобождается. */
void cache_release(cache_entry_t *e) {
    cache_t *c = e->cache;
    pthread_mutex_lock(&c->mu);
    if (--e->refs == 0 && !e->linked)
        free_entry(c, e);
    pthread_mutex_unlock(&c->mu);
}

/* Записывает заголовок, MIME и Content-Length под entry->mu. */
static void set_head_locked(cache_entry_t *e, char *head, size_t len, const char *mime,
                            size_t mime_len, long long cl) {
    e->head = head;
    e->head_len = len;
    if (mime_len >= sizeof e->mime)
        mime_len = sizeof e->mime - 1;
    if (mime)
        memcpy(e->mime, mime, mime_len);
    e->mime[mime ? mime_len : 0] = '\0';
    e->content_length = cl;
}

/* Копия заголовка в новой памяти. */
static char *dup_head(const char *head, size_t len) {
    char *copy = malloc(len);
    if (copy)
        memcpy(copy, head, len);
    return copy;
}

/* Публикует заголовок ответа и будит клиентов. */
int cache_publish_head(cache_entry_t *e, const char *head, size_t len, const char *mime,
                       size_t mime_len, long long cl) {
    char *copy = dup_head(head, len);
    if (!copy)
        return -1;
    pthread_mutex_lock(&e->mu);
    set_head_locked(e, copy, len, mime, mime_len, cl);
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->mu);
    return 0;
}

/* Резервирует n байт в лимите max и -1, если лимит превышен. */
static int reserve(cache_entry_t *e, size_t n) {
    cache_t *c = e->cache;
    int rc = 0;
    pthread_mutex_lock(&c->mu);
    if (e->tracked) {
        if (n > c->max - c->used) {
            rc = -1;
        } else {
            c->used += n;
            e->mem += n;
            if (c->used * 100 > c->capacity * HIGH_PCT)
                pthread_cond_signal(&c->gc_cv);
        }
    }
    pthread_mutex_unlock(&c->mu);
    return rc;
}

/* Запись перестаёт кэшироваться (выросла выше max): убирается из таблицы, учёт снимается. */
static void demote(cache_entry_t *e) {
    cache_t *c = e->cache;
    pthread_mutex_lock(&c->mu);
    unlink_entry(c, e);
    c->used -= e->mem;
    e->mem = 0;
    e->tracked = 0;
    pthread_mutex_unlock(&c->mu);
    log_msg(
        L_WARN,
        "url=%s exceeds cache max size, not cached (served from memory to current clients only)",
        e->key);
}

/* Добавляет данные в конец записи чанками по 16 КБ и будит читателей. */
int cache_append(cache_entry_t *e, const char *data, size_t len) {
    if (len == 0)
        return 0;
    if (e->tracked && reserve(e, len) != 0)
        demote(e);
    while (len > 0) {
        cache_chunk_t *nc = NULL;
        if (!e->last || e->last->size == CACHE_CHUNK_SIZE) {
            nc = malloc(sizeof *nc);
            if (!nc)
                return -1;
            nc->next = NULL;
            nc->size = 0;
        }
        pthread_mutex_lock(&e->mu);
        if (nc) {
            if (e->last)
                e->last->next = nc;
            else
                e->first = nc;
            e->last = nc;
        }
        size_t n = CACHE_CHUNK_SIZE - e->last->size;
        if (n > len)
            n = len;
        memcpy(e->last->data + e->last->size, data, n);
        e->last->size += n;
        e->total += n;
        pthread_cond_broadcast(&e->cv);
        pthread_mutex_unlock(&e->mu);
        data += n;
        len -= n;
    }
    return 0;
}

/* Завершает загрузку (COMPLETE или FAILED), будит всех. Для COMPLETE запоминает время (старт TTL),
 * для остальных состояний сначала убирает запись из таблицы. */
void cache_finish(cache_entry_t *e, entry_state_t st, int err_status) {
    if (st != ENTRY_COMPLETE) {
        pthread_mutex_lock(&e->cache->mu);
        unlink_entry(e->cache, e);
        pthread_mutex_unlock(&e->cache->mu);
    }
    pthread_mutex_lock(&e->mu);
    e->state = st;
    e->err_status = err_status;
    if (st == ENTRY_COMPLETE)
        e->done_at = now_s();
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->mu);
}

/* Атомарно публикует заголовок, передаёт сокет origin и переводит запись в BYPASS. */
int cache_finish_bypass(cache_entry_t *e, int server_fd, const char *head, size_t len,
                        const char *mime, size_t mime_len, long long cl) {
    char *copy = dup_head(head, len);
    if (!copy)
        return -1;
    pthread_mutex_lock(&e->cache->mu);
    unlink_entry(e->cache, e);
    pthread_mutex_unlock(&e->cache->mu);
    pthread_mutex_lock(&e->mu);
    set_head_locked(e, copy, len, mime, mime_len, cl);
    e->bypass_fd = server_fd;
    e->state = ENTRY_BYPASS;
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->mu);
    return 0;
}

/* Блокируется, пока запись LOADING и нет заголовка (want_head) или новых байт после off.
 * Возвращает состояние записи. */
entry_state_t cache_wait(cache_entry_t *e, size_t off, int want_head) {
    pthread_mutex_lock(&e->mu);
    while (e->state == ENTRY_LOADING && (want_head ? e->head == NULL : e->total <= off))
        pthread_cond_wait(&e->cv, &e->mu);
    entry_state_t st = e->state;
    pthread_mutex_unlock(&e->mu);
    return st;
}

/* Копирует до cap байт с позиции курсора и сдвигает его. Возвращает 0, если данных пока нет. */
size_t cache_read(cache_entry_t *e, cache_cursor_t *cur, char *buf, size_t cap) {
    size_t n = 0;
    pthread_mutex_lock(&e->mu);
    if (!cur->chunk) {
        cur->chunk = e->first;
        cur->pos = 0;
    }
    while (cur->chunk && n < cap) {
        cache_chunk_t *ch = cur->chunk;
        if (cur->pos == ch->size) {
            if (!ch->next)
                break;
            cur->chunk = ch->next;
            cur->pos = 0;
            continue;
        }
        size_t k = ch->size - cur->pos;
        if (k > cap - n)
            k = cap - n;
        memcpy(buf + n, ch->data + cur->pos, k);
        cur->pos += k;
        n += k;
    }
    cur->off += n;
    pthread_mutex_unlock(&e->mu);
    return n;
}

/* Забирает сокет origin у BYPASS-записи (-1, если уже забрал другой клиент). */
int cache_take_bypass(cache_entry_t *e) {
    pthread_mutex_lock(&e->mu);
    int fd = e->bypass_fd;
    e->bypass_fd = -1;
    pthread_mutex_unlock(&e->mu);
    return fd;
}
