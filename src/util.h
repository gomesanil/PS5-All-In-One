#ifndef UTIL_H
#define UTIL_H

#include <pthread.h>

/* Milliseconds from a monotonic clock. */
long long now_ms(void);

/* Sleeps for ms milliseconds. */
void sleep_ms(int ms);

/* Starts a thread with a 512 KB stack, named in log lines. The PS5's default stack is far smaller.
 * Returns 1 on success. */
int thread_start(pthread_t *t, void *(*fn)(void *), void *arg, const char *name);

#endif /* UTIL_H */
