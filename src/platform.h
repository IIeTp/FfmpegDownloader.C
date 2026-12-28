#ifndef FMD_PLATFORM_H
#define FMD_PLATFORM_H

#include <stdbool.h>
#include <stdint.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef SRWLOCK fmd_mutex;
typedef CONDITION_VARIABLE fmd_condition;
typedef HANDLE fmd_thread;
#else
#include <pthread.h>
typedef pthread_mutex_t fmd_mutex;
typedef pthread_cond_t fmd_condition;
typedef pthread_t fmd_thread;
#endif

struct fmd_thread_call {
    void (*run)(void *);
    void *context;
};

bool fmd_sync_init(fmd_mutex *mutex, fmd_condition *condition);
void fmd_sync_destroy(fmd_mutex *mutex, fmd_condition *condition);
bool fmd_condition_init(fmd_condition *condition);
void fmd_condition_destroy(fmd_condition *condition);
#if defined(FMD_PROFILE) && !defined(_WIN32)
void fmd_lock_at(fmd_mutex *mutex, const char *function);
#define fmd_lock(mutex) fmd_lock_at((mutex), __func__)
#else
void fmd_lock(fmd_mutex *mutex);
#endif
void fmd_unlock(fmd_mutex *mutex);
void fmd_signal(fmd_condition *condition);
void fmd_notify_one(fmd_condition *condition);
void fmd_wait(fmd_condition *condition, fmd_mutex *mutex);
/* True only if the platform reported a timeout. Always recheck the predicate. */
bool fmd_poll_wait(fmd_condition *condition, fmd_mutex *mutex);
bool fmd_wait_ms(fmd_condition *condition, fmd_mutex *mutex, uint32_t milliseconds);
uint64_t fmd_clock_us(void);
bool fmd_ipv6_address(const char *text);
bool fmd_thread_start(fmd_thread *thread, struct fmd_thread_call *call);
void fmd_thread_join(fmd_thread thread);

#endif
