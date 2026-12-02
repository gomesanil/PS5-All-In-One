#include "util.h"
#include "log.h"

#include <stdlib.h>
#include <time.h>
#include <unistd.h>

long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void sleep_ms(int ms)
{
    if (ms > 0) usleep((useconds_t)ms * 1000);
}

#define THREAD_STACK (512 * 1024)

typedef struct {
    void *(*fn)(void *);
    void *arg;
    const char *name;
} thread_boot_t;

static void *thread_boot(void *p)
{
    thread_boot_t b = *(thread_boot_t *)p;
    free(p);
    log_thread_name(b.name);
    return b.fn(b.arg);
}

int thread_start(pthread_t *t, void *(*fn)(void *), void *arg, const char *name)
{
    thread_boot_t *b = malloc(sizeof(*b));
    if (!b) return 0;
    b->fn = fn;
    b->arg = arg;
    b->name = name;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, THREAD_STACK);
    int err = pthread_create(t, &attr, thread_boot, b);
    pthread_attr_destroy(&attr);
    if (err != 0) {
        free(b);
        log_line("thread: %s not started (error %d)", name, err);
        return 0;
    }
    return 1;
}
