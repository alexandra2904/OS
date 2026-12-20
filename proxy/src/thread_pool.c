#include "thread_pool.h"

#include <pthread.h>
#include <stdlib.h>

#include "logger.h"

typedef struct task {
    void (*fn)(void *);
    void *arg;
    struct task *next;
} task_t;

struct pool {
    pthread_t *threads;
    int nthreads;
    task_t *head, *tail;
    size_t qlen, qcap;
    int stopping;
    void (*cleanup)(void *);
    pthread_mutex_t mu;
    pthread_cond_t cv;
};

/* Тело воркера: ждёт задачу на условной переменной, берёт её из очереди. */
static void *worker(void *arg) {
    pool_t *p = arg;
    pthread_mutex_lock(&p->mu);
    for (;;) {
        while (!p->stopping && !p->head)
            pthread_cond_wait(&p->cv, &p->mu);
        if (p->stopping)
            break;
        task_t *t = p->head;
        p->head = t->next;
        if (!p->head)
            p->tail = NULL;
        p->qlen--;
        pthread_mutex_unlock(&p->mu);
        t->fn(t->arg);
        free(t);
        pthread_mutex_lock(&p->mu);
    }
    pthread_mutex_unlock(&p->mu);
    return NULL;
}

/*Создаёт пул из threads потоков с очередью до queue_cap задач.
 * cleanup освобождает arg задач, не успевших стартовать.*/
pool_t *pool_create(int threads, size_t queue_cap, void (*cleanup)(void *)) {
    pool_t *p = calloc(1, sizeof *p);
    if (!p)
        return NULL;
    p->qcap = queue_cap;
    p->cleanup = cleanup;
    p->threads = calloc((size_t)threads, sizeof(pthread_t));
    if (!p->threads) {
        free(p);
        return NULL;
    }
    if (pthread_mutex_init(&p->mu, NULL) != 0) {
        free(p->threads);
        free(p);
        return NULL;
    }
    if (pthread_cond_init(&p->cv, NULL) != 0) {
        pthread_mutex_destroy(&p->mu);
        free(p->threads);
        free(p);
        return NULL;
    }
    for (int i = 0; i < threads; i++) {
        if (pthread_create(&p->threads[i], NULL, worker, p) != 0) {
            log_msg(L_ERROR, "pthread_create failed for pool worker %d", i);
            p->nthreads = i;
            pool_destroy(p);
            return NULL;
        }
    }
    p->nthreads = threads;
    return p;
}

/* Ставит задачу в очередь и будит один воркер.
 * Возвращает PS_OK (задача принята), PS_FULL (переполнена), PS_STOPPED (пул остановлен новые задачи
 * не принимаются) или PS_NOMEM (не хватило памяти на узел). */
int pool_submit(pool_t *p, void (*fn)(void *), void *arg) {
    task_t *t = malloc(sizeof *t);
    if (!t)
        return PS_NOMEM;
    t->fn = fn;
    t->arg = arg;
    t->next = NULL;

    pthread_mutex_lock(&p->mu);
    int rc = PS_OK;
    if (p->stopping)
        rc = PS_STOPPED;
    else if (p->qcap && p->qlen >= p->qcap)
        rc = PS_FULL;
    if (rc != PS_OK) {
        pthread_mutex_unlock(&p->mu);
        free(t);
        return rc;
    }
    if (p->tail)
        p->tail->next = t;
    else
        p->head = t;
    p->tail = t;
    p->qlen++;
    pthread_cond_signal(&p->cv);
    pthread_mutex_unlock(&p->mu);
    return PS_OK;
}

/* Останавливает пул: запрещает новые задачи, будит воркеров, сбрасывает очередь
 * через cleanup. */
void pool_stop(pool_t *p) {
    pthread_mutex_lock(&p->mu);
    p->stopping = 1;
    task_t *t = p->head;
    p->head = p->tail = NULL;
    p->qlen = 0;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mu);

    while (t) {
        task_t *next = t->next;
        if (p->cleanup)
            p->cleanup(t->arg);
        free(t);
        t = next;
    }
}

/* Останавливает пул, ждёт завершения потоков и освобождает память. */
void pool_destroy(pool_t *p) {
    if (!p)
        return;
    pool_stop(p);
    for (int i = 0; i < p->nthreads; i++) {
        if (pthread_join(p->threads[i], NULL) != 0)
            log_msg(L_ERROR, "pthread_join failed");
    }
    pthread_mutex_destroy(&p->mu);
    pthread_cond_destroy(&p->cv);
    free(p->threads);
    free(p);
}
