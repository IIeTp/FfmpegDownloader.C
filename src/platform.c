#include "platform.h"
#include "profile.h"

#ifdef _WIN32
#include <process.h>
#include <stdint.h>
#include <ws2tcpip.h>

bool fmd_ipv6_address(const char *text)
{
    IN6_ADDR address;
    return InetPtonA(AF_INET6, text, &address) == 1;
}

bool fmd_sync_init(fmd_mutex *mutex, fmd_condition *condition)
{
    InitializeSRWLock(mutex);
    return fmd_condition_init(condition);
}

void fmd_sync_destroy(fmd_mutex *mutex, fmd_condition *condition)
{
    (void)mutex;
    fmd_condition_destroy(condition);
}

bool fmd_condition_init(fmd_condition *condition)
{
    InitializeConditionVariable(condition);
    return true;
}

void fmd_condition_destroy(fmd_condition *condition)
{
    (void)condition;
}

void fmd_lock(fmd_mutex *mutex) { AcquireSRWLockExclusive(mutex); }
void fmd_unlock(fmd_mutex *mutex) { ReleaseSRWLockExclusive(mutex); }
void fmd_signal(fmd_condition *condition) { WakeAllConditionVariable(condition); }
void fmd_notify_one(fmd_condition *condition) { WakeConditionVariable(condition); }
void fmd_wait(fmd_condition *condition, fmd_mutex *mutex)
{
    (void)SleepConditionVariableSRW(condition, mutex, INFINITE, 0);
}
bool fmd_wait_ms(fmd_condition *condition, fmd_mutex *mutex, uint32_t milliseconds)
{
    return !SleepConditionVariableSRW(condition, mutex, milliseconds, 0) && GetLastError() == ERROR_TIMEOUT;
}

uint64_t fmd_clock_us(void)
{
    LARGE_INTEGER ticks;
    LARGE_INTEGER frequency;
    if (!QueryPerformanceCounter(&ticks) || !QueryPerformanceFrequency(&frequency)) {
        return GetTickCount64() * 1000;
    }
    return (uint64_t)((long double)ticks.QuadPart * 1000000 / frequency.QuadPart);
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
#include <arpa/inet.h>
#include <errno.h>
#include <time.h>

bool fmd_ipv6_address(const char *text)
{
    struct in6_addr address;
    return inet_pton(AF_INET6, text, &address) == 1;
}

bool fmd_sync_init(fmd_mutex *mutex, fmd_condition *condition)
{
    if (pthread_mutex_init(mutex, NULL) != 0) {
        return false;
    }
    if (!fmd_condition_init(condition)) {
        (void)pthread_mutex_destroy(mutex);
        return false;
    }
    return true;
}

void fmd_sync_destroy(fmd_mutex *mutex, fmd_condition *condition)
{
    fmd_condition_destroy(condition);
    (void)pthread_mutex_destroy(mutex);
}

bool fmd_condition_init(fmd_condition *condition) { return pthread_cond_init(condition, NULL) == 0; }
void fmd_condition_destroy(fmd_condition *condition) { (void)pthread_cond_destroy(condition); }
#ifdef FMD_PROFILE
void fmd_lock_at(fmd_mutex *mutex, const char *function)
{
    struct fmd_scope scope = fmd_profile_lock_enter(function);
    if (scope.event == NULL) {
        (void)pthread_mutex_lock(mutex);
        return;
    }
    /* Only the opt-in diagnostic changes the acquisition path. All FMD
     * mutexes use default attributes, without recursive or robust mode. */
    int result = pthread_mutex_trylock(mutex);
    if (result != 0) {
        (void)pthread_mutex_lock(mutex);
    }
    fmd_profile_leave(&scope);
    fmd_profile_values(scope, 0, result == EBUSY);
}
#else
void fmd_lock(fmd_mutex *mutex) { (void)pthread_mutex_lock(mutex); }
#endif
void fmd_unlock(fmd_mutex *mutex) { (void)pthread_mutex_unlock(mutex); }
void fmd_signal(fmd_condition *condition) { (void)pthread_cond_broadcast(condition); }
void fmd_notify_one(fmd_condition *condition) { (void)pthread_cond_signal(condition); }
void fmd_wait(fmd_condition *condition, fmd_mutex *mutex) { (void)pthread_cond_wait(condition, mutex); }

bool fmd_wait_ms(fmd_condition *condition, fmd_mutex *mutex, uint32_t milliseconds)
{
    struct timespec deadline;
    if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
        return false;
    }
    deadline.tv_sec += milliseconds / 1000;
    deadline.tv_nsec += milliseconds % 1000 * 1000000L;
    if (deadline.tv_nsec >= 1000000000) {
        deadline.tv_nsec -= 1000000000;
        ++deadline.tv_sec;
    }
    return pthread_cond_timedwait(condition, mutex, &deadline) == ETIMEDOUT;
}

uint64_t fmd_clock_us(void)
{
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) {
        return 0;
    }
    return (uint64_t)value.tv_sec * 1000000 + (uint64_t)value.tv_nsec / 1000;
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

bool fmd_poll_wait(fmd_condition *condition, fmd_mutex *mutex)
{
    return fmd_wait_ms(condition, mutex, 50);
}
