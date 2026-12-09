#include "platform.h"

#ifdef _WIN32
#include <process.h>
#include <stdint.h>

bool fmd_sync_init(fmd_mutex *mutex, fmd_condition *condition)
{
    InitializeSRWLock(mutex);
    InitializeConditionVariable(condition);
    return true;
}

void fmd_sync_destroy(fmd_mutex *mutex, fmd_condition *condition)
{
    (void)mutex;
    (void)condition;
}

void fmd_lock(fmd_mutex *mutex) { AcquireSRWLockExclusive(mutex); }
void fmd_unlock(fmd_mutex *mutex) { ReleaseSRWLockExclusive(mutex); }
void fmd_signal(fmd_condition *condition) { WakeAllConditionVariable(condition); }
void fmd_wait(fmd_condition *condition, fmd_mutex *mutex)
{
    (void)SleepConditionVariableSRW(condition, mutex, INFINITE, 0);
}
void fmd_poll_wait(fmd_condition *condition, fmd_mutex *mutex)
{
    (void)SleepConditionVariableSRW(condition, mutex, 50, 0);
}

// _beginthreadex specifies a void * callback parameter.
// cppcheck-suppress constParameterCallback
static unsigned int __stdcall thread_entry(void *opaque)
{
    const struct fmd_thread_call *call = opaque;
    call->run(call->context);
    return 0;
}

bool fmd_thread_start(fmd_thread *thread, struct fmd_thread_call *call)
{
    uintptr_t native = _beginthreadex(NULL, 0, thread_entry, call, 0, NULL);
    if (native == 0) {
        return false;
    }
    *thread = (HANDLE)native;
    return true;
}

void fmd_thread_join(fmd_thread thread)
{
    (void)WaitForSingleObject(thread, INFINITE);
    (void)CloseHandle(thread);
}
#else
#include <time.h>

bool fmd_sync_init(fmd_mutex *mutex, fmd_condition *condition)
{
    if (pthread_mutex_init(mutex, NULL) != 0) {
        return false;
    }
    if (pthread_cond_init(condition, NULL) != 0) {
        (void)pthread_mutex_destroy(mutex);
        return false;
    }
    return true;
}

void fmd_sync_destroy(fmd_mutex *mutex, fmd_condition *condition)
{
    (void)pthread_cond_destroy(condition);
    (void)pthread_mutex_destroy(mutex);
}

void fmd_lock(fmd_mutex *mutex) { (void)pthread_mutex_lock(mutex); }
void fmd_unlock(fmd_mutex *mutex) { (void)pthread_mutex_unlock(mutex); }
void fmd_signal(fmd_condition *condition) { (void)pthread_cond_broadcast(condition); }
void fmd_wait(fmd_condition *condition, fmd_mutex *mutex) { (void)pthread_cond_wait(condition, mutex); }
void fmd_poll_wait(fmd_condition *condition, fmd_mutex *mutex)
{
    struct timespec deadline;
    if (timespec_get(&deadline, TIME_UTC) != TIME_UTC) {
        return;
    }
    deadline.tv_nsec += 50000000;
    if (deadline.tv_nsec >= 1000000000) {
        deadline.tv_nsec -= 1000000000;
        ++deadline.tv_sec;
    }
    (void)pthread_cond_timedwait(condition, mutex, &deadline);
}

// pthread_create specifies a void * callback parameter.
// cppcheck-suppress constParameterCallback
static void *thread_entry(void *opaque)
{
    const struct fmd_thread_call *call = opaque;
    call->run(call->context);
    return NULL;
}

bool fmd_thread_start(fmd_thread *thread, struct fmd_thread_call *call)
{
    return pthread_create(thread, NULL, thread_entry, call) == 0;
}

void fmd_thread_join(fmd_thread thread)
{
    (void)pthread_join(thread, NULL);
}
#endif
