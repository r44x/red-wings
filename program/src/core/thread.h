/* Host threads, mutexes and condition variables (Win32 or POSIX), and a monotonic clock. */
#ifndef RW_CORE_THREAD_H
#define RW_CORE_THREAD_H

#include <stdbool.h>
#include <stdint.h>

#ifdef _WIN32
typedef struct { void *p; } rw_mutex;          /* SRWLOCK */
typedef struct { void *p; } rw_cond;           /* CONDITION_VARIABLE */
typedef void *rw_thread;
#else
#include <pthread.h>
typedef pthread_mutex_t rw_mutex;
typedef pthread_cond_t rw_cond;
typedef pthread_t rw_thread;
#endif

void rw_mutex_init(rw_mutex *m);
void rw_mutex_lock(rw_mutex *m);
void rw_mutex_unlock(rw_mutex *m);
void rw_cond_init(rw_cond *c);
void rw_cond_wait(rw_cond *c, rw_mutex *m);
/* false on timeout */
bool rw_cond_wait_ns(rw_cond *c, rw_mutex *m, uint64_t ns);
void rw_cond_signal(rw_cond *c);
void rw_cond_broadcast(rw_cond *c);

bool rw_thread_start(rw_thread *t, void (*fn)(void *), void *arg, const char *name);
void rw_thread_join(rw_thread t);
void rw_sleep_ns(uint64_t ns);
void rw_yield(void);
/* Logical processors (at least 1). */
int rw_cpu_count(void);
/* Monotonic nanoseconds since the first call. */
uint64_t rw_now_ns(void);

#endif
