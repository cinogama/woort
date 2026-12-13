#include "woort_threads.h"
#include "woort_log.h"

#include <stdlib.h>
#include <string.h>
#include <assert.h>

/* ============================================================================
 * Platform/Compiler detection for threads support
 * ============================================================================ */

/*
 * Check for C11 threads support:
 * - __STDC_NO_THREADS__ is defined if C11 threads are NOT supported
 * - Some compilers (like MSVC) may not define this but still not support C11 threads
 */

/* ============================================================================
 * Include platform-specific headers
 * ============================================================================ */

#if defined(WOORT_PLATFORM_OS_WINDOWS)
#   define WIN32_LEAN_AND_MEAN
#   include <windows.h>
#elif defined(WOORT_PLATFORM_OS_POSIX)
#   include <pthread.h>
#endif

#if defined(WOORT_THREADS_USE_C11)
#   include <threads.h>
#   include <time.h>
#elif defined(WOORT_THREADS_USE_WIN32)
    /* Nothing to include. */
#elif defined(WOORT_THREADS_USE_PTHREAD)
#   include <unistd.h>
#   include <errno.h>
#   include <sys/time.h>
#   include <time.h>
#endif

/* ============================================================================
  * Thread ID (OS-level, independent of threading backend)
  * ============================================================================ */

WOORT_NODISCARD uint64_t _woort_thread_current_id(void)
{
#if defined(WOORT_PLATFORM_OS_WINDOWS)
    return (uint64_t)GetCurrentThreadId();
#elif defined(WOORT_PLATFORM_OS_APPLE)
    uint64_t tid = 0;
    pthread_threadid_np(NULL, &tid);
    return tid;
#else
    return (uint64_t)(uintptr_t)pthread_self();
#endif
}

/* ============================================================================
 * C11 Threads Implementation
 * ============================================================================ */

#if defined(WOORT_THREADS_USE_C11)

static void _get_abs_timeout(struct timespec* ts, uint32_t timeout_ms)
{
#if defined(WOORT_PLATFORM_OS_POSIX)
    clock_gettime(CLOCK_REALTIME, ts);
#else
    (void)timespec_get(ts, TIME_UTC);
#endif
    ts->tv_sec += timeout_ms / 1000;
    ts->tv_nsec += (timeout_ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L)
    {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

/* ----------- Thread ----------- */

typedef struct _woort_ThreadData_t
{
    woort_ThreadJobFunc m_job;
    void*               m_user_data;
} _woort_ThreadData_t;

struct woort_Thread_t
{
    thrd_t            m_handle;
    _woort_ThreadData_t* m_data;
};

WOORT_NODISCARD static int _thread_entry_c11(void* arg)
{
    _woort_ThreadData_t* data = (_woort_ThreadData_t*)arg;
    data->m_job(data->m_user_data);
    return 0;
}

WOORT_NODISCARD bool _woort_thread_start(
    woort_ThreadJobFunc job,
    void* user_data,
    woort_Thread_t** out_thread)
{
    assert(NULL != job);
    assert(NULL != out_thread);

    woort_Thread_t* thread = malloc(sizeof(woort_Thread_t));
    if (!thread)
    {
        WOORT_DEBUG("failed to allocate woort_Thread_t");
        return false;
    }

    thread->m_data = malloc(sizeof(_woort_ThreadData_t));
    if (!thread->m_data)
    {
        WOORT_DEBUG("failed to allocate _woort_ThreadData_t");
        free(thread);
        return false;
    }

    thread->m_data->m_job = job;
    thread->m_data->m_user_data = user_data;

    if (thrd_create(&thread->m_handle, _thread_entry_c11, thread->m_data) != thrd_success)
    {
        free(thread->m_data);
        free(thread);
        return false;
    }

    *out_thread = thread;
    return true;
}

void _woort_thread_join(woort_Thread_t* thread)
{
    assert(NULL != thread);

    int result;
    if (thrd_join(thread->m_handle, &result) != thrd_success)
    {
        WOORT_DEBUG("thrd_join failed");
        abort();
    }

    free(thread->m_data);
    free(thread);
}

void _woort_thread_sleep_ms(uint32_t ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    thrd_sleep(&ts, NULL);
}

void _woort_thread_yield(void)
{
    thrd_yield();
}

/* ----------- Mutex ----------- */

struct woort_Mutex_t
{
    mtx_t m_handle;
};

WOORT_NODISCARD bool _woort_mutex_create(woort_Mutex_t** out_mutex)
{
    assert(NULL != out_mutex);

    woort_Mutex_t* mutex = malloc(sizeof(woort_Mutex_t));
    if (!mutex)
    {
        WOORT_DEBUG("failed to allocate woort_Mutex_t");
        return false;
    }

    if (mtx_init(&mutex->m_handle, mtx_plain) != thrd_success)
    {
        free(mutex);
        return false;
    }

    *out_mutex = mutex;
    return true;
}

void _woort_mutex_destroy(woort_Mutex_t* mutex)
{
    assert(NULL != mutex);
    mtx_destroy(&mutex->m_handle);
    free(mutex);
}

void _woort_mutex_lock(woort_Mutex_t* mutex)
{
    assert(NULL != mutex);
    mtx_lock(&mutex->m_handle);
}

WOORT_NODISCARD bool _woort_mutex_trylock(woort_Mutex_t* mutex)
{
    assert(NULL != mutex);
    return mtx_trylock(&mutex->m_handle) == thrd_success;
}

void _woort_mutex_unlock(woort_Mutex_t* mutex)
{
    assert(NULL != mutex);
    mtx_unlock(&mutex->m_handle);
}

/* ----------- Timed Mutex ----------- */

struct woort_TimeMutex_t
{
    mtx_t m_handle;
};

WOORT_NODISCARD bool _woort_time_mutex_create(woort_TimeMutex_t** out_mutex)
{
    assert(NULL != out_mutex);

    woort_TimeMutex_t* mutex = malloc(sizeof(woort_TimeMutex_t));
    if (!mutex)
    {
        WOORT_DEBUG("failed to allocate woort_TimeMutex_t");
        return false;
    }

    if (mtx_init(&mutex->m_handle, mtx_timed) != thrd_success)
    {
        free(mutex);
        return false;
    }

    *out_mutex = mutex;
    return true;
}

void _woort_time_mutex_destroy(woort_TimeMutex_t* mutex)
{
    assert(NULL != mutex);
    mtx_destroy(&mutex->m_handle);
    free(mutex);
}

void _woort_time_mutex_lock(woort_TimeMutex_t* mutex)
{
    assert(NULL != mutex);
    mtx_lock(&mutex->m_handle);
}

WOORT_NODISCARD bool _woort_time_mutex_trylock(woort_TimeMutex_t* mutex, uint32_t timeout_ms)
{
    assert(NULL != mutex);

    struct timespec ts;
    _get_abs_timeout(&ts, timeout_ms);

    return mtx_timedlock(&mutex->m_handle, &ts) == thrd_success;
}

void _woort_time_mutex_unlock(woort_TimeMutex_t* mutex)
{
    assert(NULL != mutex);
    mtx_unlock(&mutex->m_handle);
}

/* ----------- Recursive Mutex ----------- */

struct woort_RecursiveMutex_t
{
    mtx_t m_handle;
};

WOORT_NODISCARD bool _woort_recursive_mutex_create(woort_RecursiveMutex_t** out_mutex)
{
    assert(NULL != out_mutex);

    woort_RecursiveMutex_t* mutex = malloc(sizeof(woort_RecursiveMutex_t));
    if (!mutex)
    {
        WOORT_DEBUG("failed to allocate woort_RecursiveMutex_t");
        return false;
    }

    if (mtx_init(&mutex->m_handle, mtx_plain | mtx_recursive) != thrd_success)
    {
        free(mutex);
        return false;
    }

    *out_mutex = mutex;
    return true;
}

void _woort_recursive_mutex_destroy(woort_RecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    mtx_destroy(&mutex->m_handle);
    free(mutex);
}

void _woort_recursive_mutex_lock(woort_RecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    mtx_lock(&mutex->m_handle);
}

WOORT_NODISCARD bool _woort_recursive_mutex_trylock(woort_RecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    return mtx_trylock(&mutex->m_handle) == thrd_success;
}

void _woort_recursive_mutex_unlock(woort_RecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    mtx_unlock(&mutex->m_handle);
}

/* ----------- Timed Recursive Mutex ----------- */

struct woort_TimeRecursiveMutex_t
{
    mtx_t m_handle;
};

WOORT_NODISCARD bool _woort_time_recursive_mutex_create(woort_TimeRecursiveMutex_t** out_mutex)
{
    assert(NULL != out_mutex);

    woort_TimeRecursiveMutex_t* mutex = malloc(sizeof(woort_TimeRecursiveMutex_t));
    if (!mutex)
    {
        WOORT_DEBUG("failed to allocate woort_TimeRecursiveMutex_t");
        return false;
    }

    if (mtx_init(&mutex->m_handle, mtx_timed | mtx_recursive) != thrd_success)
    {
        free(mutex);
        return false;
    }

    *out_mutex = mutex;
    return true;
}

void _woort_time_recursive_mutex_destroy(woort_TimeRecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    mtx_destroy(&mutex->m_handle);
    free(mutex);
}

WOORT_NODISCARD bool _woort_time_recursive_mutex_lock(woort_TimeRecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    return mtx_lock(&mutex->m_handle) == thrd_success;
}

WOORT_NODISCARD bool _woort_time_recursive_mutex_trylock(woort_TimeRecursiveMutex_t* mutex, uint32_t timeout_ms)
{
    assert(NULL != mutex);

    struct timespec ts;
    _get_abs_timeout(&ts, timeout_ms);

    return mtx_timedlock(&mutex->m_handle, &ts) == thrd_success;
}

void _woort_time_recursive_mutex_unlock(woort_TimeRecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    mtx_unlock(&mutex->m_handle);
}

/* ----------- Condition Variable ----------- */

struct woort_ConditionVariable_t
{
    cnd_t m_handle;
};

WOORT_NODISCARD bool _woort_condition_variable_create(woort_ConditionVariable_t** out_cv)
{
    assert(NULL != out_cv);

    woort_ConditionVariable_t* cv = malloc(sizeof(woort_ConditionVariable_t));
    if (!cv)
    {
        WOORT_DEBUG("failed to allocate woort_ConditionVariable_t");
        return false;
    }

    if (cnd_init(&cv->m_handle) != thrd_success)
    {
        free(cv);
        return false;
    }

    *out_cv = cv;
    return true;
}

void _woort_condition_variable_destroy(woort_ConditionVariable_t* cv)
{
    assert(NULL != cv);
    cnd_destroy(&cv->m_handle);
    free(cv);
}

void _woort_condition_variable_wait(woort_ConditionVariable_t* cv, woort_Mutex_t* mutex)
{
    assert(NULL != cv);
    assert(NULL != mutex);
    cnd_wait(&cv->m_handle, &mutex->m_handle);
}

WOORT_NODISCARD bool _woort_condition_variable_timed_wait(woort_ConditionVariable_t* cv, woort_Mutex_t* mutex, uint32_t timeout_ms)
{
    assert(NULL != cv);
    assert(NULL != mutex);

    struct timespec ts;
    _get_abs_timeout(&ts, timeout_ms);

    return cnd_timedwait(&cv->m_handle, &mutex->m_handle, &ts) == thrd_success;
}

void _woort_condition_variable_signal(woort_ConditionVariable_t* cv)
{
    assert(NULL != cv);
    cnd_signal(&cv->m_handle);
}

void _woort_condition_variable_broadcast(woort_ConditionVariable_t* cv)
{
    assert(NULL != cv);
    cnd_broadcast(&cv->m_handle);
}

/* ============================================================================
 * Win32 Threads Implementation
 * ============================================================================ */

#elif defined(WOORT_THREADS_USE_WIN32)

/* ----------- Thread ----------- */

typedef struct _woort_ThreadData_t
{
    woort_ThreadJobFunc m_job;
    void*               m_user_data;
} _woort_ThreadData_t;

struct woort_Thread_t
{
    HANDLE            m_handle;
    _woort_ThreadData_t* m_data;
};

WOORT_NODISCARD static DWORD WINAPI _thread_entry_win32(LPVOID arg)
{
    _woort_ThreadData_t* data = (_woort_ThreadData_t*)arg;
    data->m_job(data->m_user_data);
    return 0;
}

WOORT_NODISCARD bool _woort_thread_start(
    woort_ThreadJobFunc job,
    void* user_data,
    woort_Thread_t** out_thread)
{
    assert(NULL != job);
    assert(NULL != out_thread);

    woort_Thread_t* thread = malloc(sizeof(woort_Thread_t));
    if (!thread)
    {
        WOORT_DEBUG("failed to allocate woort_Thread_t");
        return false;
    }

    thread->m_data = malloc(sizeof(_woort_ThreadData_t));
    if (!thread->m_data)
    {
        WOORT_DEBUG("failed to allocate _woort_ThreadData_t");
        free(thread);
        return false;
    }

    thread->m_data->m_job = job;
    thread->m_data->m_user_data = user_data;

    thread->m_handle = CreateThread(
        NULL,                       /* default security attributes */
        0,                          /* default stack size */
        _thread_entry_win32,  /* thread function */
        thread->m_data,               /* argument to thread function */
        0,                          /* default creation flags */
        NULL);                      /* don't need thread ID */

    if (thread->m_handle == NULL)
    {
        free(thread->m_data);
        free(thread);
        return false;
    }

    *out_thread = thread;
    return true;
}

void _woort_thread_join(woort_Thread_t* thread)
{
    assert(NULL != thread);

    DWORD result = WaitForSingleObject(thread->m_handle, INFINITE);
    if (result != WAIT_OBJECT_0)
    {
        WOORT_DEBUG("WaitForSingleObject failed with result %lu", (unsigned long)result);
        abort();
    }

    CloseHandle(thread->m_handle);
    free(thread->m_data);
    free(thread);
}

void _woort_thread_sleep_ms(uint32_t ms)
{
    Sleep((DWORD)ms);
}

void _woort_thread_yield(void)
{
    SwitchToThread();
}

/* ----------- Mutex ----------- */

struct woort_Mutex_t
{
    SRWLOCK m_lock;
};

WOORT_NODISCARD bool _woort_mutex_create(woort_Mutex_t** out_mutex)
{
    assert(NULL != out_mutex);

    woort_Mutex_t* mutex = malloc(sizeof(woort_Mutex_t));
    if (!mutex)
    {
        WOORT_DEBUG("failed to allocate woort_Mutex_t");
        return false;
    }

    InitializeSRWLock(&mutex->m_lock);

    *out_mutex = mutex;
    return true;
}

void _woort_mutex_destroy(woort_Mutex_t* mutex)
{
    assert(NULL != mutex);
    /* SRWLock does not need explicit destruction */
    free(mutex);
}

void _woort_mutex_lock(woort_Mutex_t* mutex)
{
    assert(NULL != mutex);
    AcquireSRWLockExclusive(&mutex->m_lock);
}

WOORT_NODISCARD bool _woort_mutex_trylock(woort_Mutex_t* mutex)
{
    assert(NULL != mutex);
    return TryAcquireSRWLockExclusive(&mutex->m_lock) != 0;
}

void _woort_mutex_unlock(woort_Mutex_t* mutex)
{
    assert(NULL != mutex);
    ReleaseSRWLockExclusive(&mutex->m_lock);
}

/* ----------- Timed Mutex ----------- */

/*
 * Win32 does not have a native timed mutex, so we use CRITICAL_SECTION
 * combined with a manual timeout mechanism using WaitForSingleObjectEx.
 * Alternatively, we use a simpler approach with spinning and Sleep.
 */
struct woort_TimeMutex_t
{
    CRITICAL_SECTION m_cs;
    HANDLE           m_event;
};

WOORT_NODISCARD bool _woort_time_mutex_create(woort_TimeMutex_t** out_mutex)
{
    assert(NULL != out_mutex);

    woort_TimeMutex_t* mutex = malloc(sizeof(woort_TimeMutex_t));
    if (!mutex)
    {
        WOORT_DEBUG("failed to allocate woort_TimeMutex_t");
        return false;
    }

    InitializeCriticalSection(&mutex->m_cs);
    mutex->m_event = CreateEventW(NULL, FALSE, TRUE, NULL);
    if (mutex->m_event == NULL)
    {
        DeleteCriticalSection(&mutex->m_cs);
        free(mutex);
        return false;
    }

    *out_mutex = mutex;
    return true;
}

void _woort_time_mutex_destroy(woort_TimeMutex_t* mutex)
{
    assert(NULL != mutex);
    DeleteCriticalSection(&mutex->m_cs);
    CloseHandle(mutex->m_event);
    free(mutex);
}

void _woort_time_mutex_lock(woort_TimeMutex_t* mutex)
{
    assert(NULL != mutex);
    WaitForSingleObject(mutex->m_event, INFINITE);
    EnterCriticalSection(&mutex->m_cs);
}

WOORT_NODISCARD bool _woort_time_mutex_trylock(woort_TimeMutex_t* mutex, uint32_t timeout_ms)
{
    assert(NULL != mutex);

    DWORD result = WaitForSingleObject(mutex->m_event, (DWORD)timeout_ms);
    if (result == WAIT_OBJECT_0)
    {
        EnterCriticalSection(&mutex->m_cs);
        return true;
    }
    return false;
}

void _woort_time_mutex_unlock(woort_TimeMutex_t* mutex)
{
    assert(NULL != mutex);
    LeaveCriticalSection(&mutex->m_cs);
    SetEvent(mutex->m_event);
}

/* ----------- Recursive Mutex ----------- */

struct woort_RecursiveMutex_t
{
    CRITICAL_SECTION m_cs;
};

WOORT_NODISCARD bool _woort_recursive_mutex_create(woort_RecursiveMutex_t** out_mutex)
{
    assert(NULL != out_mutex);

    woort_RecursiveMutex_t* mutex = malloc(sizeof(woort_RecursiveMutex_t));
    if (!mutex)
    {
        WOORT_DEBUG("failed to allocate woort_RecursiveMutex_t");
        return false;
    }

    InitializeCriticalSection(&mutex->m_cs);

    *out_mutex = mutex;
    return true;
}

void _woort_recursive_mutex_destroy(woort_RecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    DeleteCriticalSection(&mutex->m_cs);
    free(mutex);
}

void _woort_recursive_mutex_lock(woort_RecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    EnterCriticalSection(&mutex->m_cs);
}

WOORT_NODISCARD bool _woort_recursive_mutex_trylock(woort_RecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    return TryEnterCriticalSection(&mutex->m_cs) != 0;
}

void _woort_recursive_mutex_unlock(woort_RecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    LeaveCriticalSection(&mutex->m_cs);
}

/* ----------- Timed Recursive Mutex ----------- */

struct woort_TimeRecursiveMutex_t
{
    CRITICAL_SECTION m_cs;
    HANDLE           m_event;
    DWORD            m_owner_thread;
    int              m_lock_count;
};

WOORT_NODISCARD bool _woort_time_recursive_mutex_create(woort_TimeRecursiveMutex_t** out_mutex)
{
    assert(NULL != out_mutex);

    woort_TimeRecursiveMutex_t* mutex = malloc(sizeof(woort_TimeRecursiveMutex_t));
    if (!mutex)
    {
        WOORT_DEBUG("failed to allocate woort_TimeRecursiveMutex_t");
        return false;
    }

    InitializeCriticalSection(&mutex->m_cs);
    mutex->m_event = CreateEventW(NULL, FALSE, TRUE, NULL);
    if (mutex->m_event == NULL)
    {
        DeleteCriticalSection(&mutex->m_cs);
        free(mutex);
        return false;
    }
    mutex->m_owner_thread = 0;
    mutex->m_lock_count = 0;

    *out_mutex = mutex;
    return true;
}

void _woort_time_recursive_mutex_destroy(woort_TimeRecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    DeleteCriticalSection(&mutex->m_cs);
    CloseHandle(mutex->m_event);
    free(mutex);
}

WOORT_NODISCARD bool _woort_time_recursive_mutex_lock(woort_TimeRecursiveMutex_t* mutex)
{
    assert(NULL != mutex);

    DWORD current_thread = GetCurrentThreadId();

    EnterCriticalSection(&mutex->m_cs);
    if (mutex->m_owner_thread == current_thread)
    {
        mutex->m_lock_count++;
        LeaveCriticalSection(&mutex->m_cs);
        return true;
    }
    LeaveCriticalSection(&mutex->m_cs);

    WaitForSingleObject(mutex->m_event, INFINITE);

    EnterCriticalSection(&mutex->m_cs);
    mutex->m_owner_thread = current_thread;
    mutex->m_lock_count = 1;
    LeaveCriticalSection(&mutex->m_cs);

    return true;
}

WOORT_NODISCARD bool _woort_time_recursive_mutex_trylock(woort_TimeRecursiveMutex_t* mutex, uint32_t timeout_ms)
{
    assert(NULL != mutex);

    DWORD current_thread = GetCurrentThreadId();

    EnterCriticalSection(&mutex->m_cs);
    if (mutex->m_owner_thread == current_thread)
    {
        mutex->m_lock_count++;
        LeaveCriticalSection(&mutex->m_cs);
        return true;
    }
    LeaveCriticalSection(&mutex->m_cs);

    DWORD result = WaitForSingleObject(mutex->m_event, (DWORD)timeout_ms);
    if (result != WAIT_OBJECT_0)
    {
        return false;
    }

    EnterCriticalSection(&mutex->m_cs);
    mutex->m_owner_thread = current_thread;
    mutex->m_lock_count = 1;
    LeaveCriticalSection(&mutex->m_cs);

    return true;
}

void _woort_time_recursive_mutex_unlock(woort_TimeRecursiveMutex_t* mutex)
{
    assert(NULL != mutex);

    EnterCriticalSection(&mutex->m_cs);
    if (mutex->m_lock_count > 0)
    {
        mutex->m_lock_count--;
        if (mutex->m_lock_count == 0)
        {
            mutex->m_owner_thread = 0;
            SetEvent(mutex->m_event);
        }
    }
    LeaveCriticalSection(&mutex->m_cs);
}

/* ----------- Condition Variable ----------- */

struct woort_ConditionVariable_t
{
    CONDITION_VARIABLE m_cv;
};

WOORT_NODISCARD bool _woort_condition_variable_create(woort_ConditionVariable_t** out_cv)
{
    assert(NULL != out_cv);

    woort_ConditionVariable_t* cv = malloc(sizeof(woort_ConditionVariable_t));
    if (!cv)
    {
        WOORT_DEBUG("failed to allocate woort_ConditionVariable_t");
        return false;
    }

    InitializeConditionVariable(&cv->m_cv);

    *out_cv = cv;
    return true;
}

void _woort_condition_variable_destroy(woort_ConditionVariable_t* cv)
{
    assert(NULL != cv);
    /* CONDITION_VARIABLE does not need explicit destruction */
    free(cv);
}

void _woort_condition_variable_wait(woort_ConditionVariable_t* cv, woort_Mutex_t* mutex)
{
    assert(NULL != cv);
    assert(NULL != mutex);
    SleepConditionVariableSRW(&cv->m_cv, &mutex->m_lock, INFINITE, 0);
}

WOORT_NODISCARD bool _woort_condition_variable_timed_wait(woort_ConditionVariable_t* cv, woort_Mutex_t* mutex, uint32_t timeout_ms)
{
    assert(NULL != cv);
    assert(NULL != mutex);
    return SleepConditionVariableSRW(&cv->m_cv, &mutex->m_lock, (DWORD)timeout_ms, 0) != 0;
}

void _woort_condition_variable_signal(woort_ConditionVariable_t* cv)
{
    assert(NULL != cv);
    WakeConditionVariable(&cv->m_cv);
}

void _woort_condition_variable_broadcast(woort_ConditionVariable_t* cv)
{
    assert(NULL != cv);
    WakeAllConditionVariable(&cv->m_cv);
}

/* ============================================================================
 * POSIX Threads (pthread) Implementation
 * ============================================================================ */

#elif defined(WOORT_THREADS_USE_PTHREAD)

/* ----------- Thread ----------- */

typedef struct _woort_ThreadData_t
{
    woort_ThreadJobFunc m_job;
    void*               m_user_data;
} _woort_ThreadData_t;

struct woort_Thread_t
{
    pthread_t         m_handle;
    _woort_ThreadData_t* m_data;
};

WOORT_NODISCARD static void* _thread_entry_pthread(void* arg)
{
    _woort_ThreadData_t* data = (_woort_ThreadData_t*)arg;
    data->m_job(data->m_user_data);
    return NULL;
}

WOORT_NODISCARD bool _woort_thread_start(
    woort_ThreadJobFunc job,
    void* user_data,
    woort_Thread_t** out_thread)
{
    assert(NULL != job);
    assert(NULL != out_thread);

    woort_Thread_t* thread = malloc(sizeof(woort_Thread_t));
    if (!thread)
    {
        WOORT_DEBUG("failed to allocate woort_Thread_t");
        return false;
    }

    thread->m_data = malloc(sizeof(_woort_ThreadData_t));
    if (!thread->m_data)
    {
        WOORT_DEBUG("failed to allocate _woort_ThreadData_t");
        free(thread);
        return false;
    }

    thread->m_data->m_job = job;
    thread->m_data->m_user_data = user_data;

    if (pthread_create(&thread->m_handle, NULL, _thread_entry_pthread, thread->m_data) != 0)
    {
        free(thread->m_data);
        free(thread);
        return false;
    }

    *out_thread = thread;
    return true;
}

void _woort_thread_join(woort_Thread_t* thread)
{
    assert(NULL != thread);

    int ret = pthread_join(thread->m_handle, NULL);
    if (ret != 0)
    {
        WOORT_DEBUG("pthread_join failed with error %d", ret);
        abort();
    }

    free(thread->m_data);
    free(thread);
}

void _woort_thread_sleep_ms(uint32_t ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

void _woort_thread_yield(void)
{
    sched_yield();
}

/* ----------- Mutex ----------- */

struct woort_Mutex_t
{
    pthread_mutex_t m_handle;
};

WOORT_NODISCARD bool _woort_mutex_create(woort_Mutex_t** out_mutex)
{
    assert(NULL != out_mutex);

    woort_Mutex_t* mutex = malloc(sizeof(woort_Mutex_t));
    if (!mutex)
    {
        WOORT_DEBUG("failed to allocate woort_Mutex_t");
        return false;
    }

    if (pthread_mutex_init(&mutex->m_handle, NULL) != 0)
    {
        free(mutex);
        return false;
    }

    *out_mutex = mutex;
    return true;
}

void _woort_mutex_destroy(woort_Mutex_t* mutex)
{
    assert(NULL != mutex);
    pthread_mutex_destroy(&mutex->m_handle);
    free(mutex);
}

void _woort_mutex_lock(woort_Mutex_t* mutex)
{
    assert(NULL != mutex);
    pthread_mutex_lock(&mutex->m_handle);
}

WOORT_NODISCARD bool _woort_mutex_trylock(woort_Mutex_t* mutex)
{
    assert(NULL != mutex);
    return pthread_mutex_trylock(&mutex->m_handle) == 0;
}

void _woort_mutex_unlock(woort_Mutex_t* mutex)
{
    assert(NULL != mutex);
    pthread_mutex_unlock(&mutex->m_handle);
}

/* ----------- Timed Mutex ----------- */

struct woort_TimeMutex_t
{
    pthread_mutex_t m_handle;
};

static void _get_abs_timeout(struct timespec* ts, uint32_t timeout_ms)
{
#if defined(WOORT_PLATFORM_OS_APPLE)
    struct timeval tv;
    gettimeofday(&tv, NULL);
    ts->tv_sec = tv.tv_sec + (timeout_ms / 1000);
    ts->tv_nsec = tv.tv_usec * 1000 + (timeout_ms % 1000) * 1000000L;
#else
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += timeout_ms / 1000;
    ts->tv_nsec += (timeout_ms % 1000) * 1000000L;
#endif
    if (ts->tv_nsec >= 1000000000L)
    {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

WOORT_NODISCARD bool _woort_time_mutex_create(woort_TimeMutex_t** out_mutex)
{
    assert(NULL != out_mutex);

    woort_TimeMutex_t* mutex = malloc(sizeof(woort_TimeMutex_t));
    if (!mutex)
    {
        WOORT_DEBUG("failed to allocate woort_TimeMutex_t");
        return false;
    }

    if (pthread_mutex_init(&mutex->m_handle, NULL) != 0)
    {
        free(mutex);
        return false;
    }

    *out_mutex = mutex;
    return true;
}

void _woort_time_mutex_destroy(woort_TimeMutex_t* mutex)
{
    assert(NULL != mutex);
    pthread_mutex_destroy(&mutex->m_handle);
    free(mutex);
}

void _woort_time_mutex_lock(woort_TimeMutex_t* mutex)
{
    assert(NULL != mutex);
    pthread_mutex_lock(&mutex->m_handle);
}

WOORT_NODISCARD bool _woort_time_mutex_trylock(woort_TimeMutex_t* mutex, uint32_t timeout_ms)
{
    assert(NULL != mutex);

#if defined(WOORT_PLATFORM_OS_APPLE)
    /* macOS doesn't have pthread_mutex_timedlock, use polling */
    uint32_t elapsed = 0;
    const uint32_t sleep_interval = 1; /* 1 ms */
    while (elapsed < timeout_ms)
    {
        if (pthread_mutex_trylock(&mutex->m_handle) == 0)
        {
            return true;
        }
        usleep(sleep_interval * 1000);
        elapsed += sleep_interval;
    }
    return pthread_mutex_trylock(&mutex->m_handle) == 0;
#else
    struct timespec ts;
    _get_abs_timeout(&ts, timeout_ms);
    return pthread_mutex_timedlock(&mutex->m_handle, &ts) == 0;
#endif
}

void _woort_time_mutex_unlock(woort_TimeMutex_t* mutex)
{
    assert(NULL != mutex);
    pthread_mutex_unlock(&mutex->m_handle);
}

/* ----------- Recursive Mutex ----------- */

struct woort_RecursiveMutex_t
{
    pthread_mutex_t m_handle;
};

WOORT_NODISCARD bool _woort_recursive_mutex_create(woort_RecursiveMutex_t** out_mutex)
{
    assert(NULL != out_mutex);

    woort_RecursiveMutex_t* mutex = malloc(sizeof(woort_RecursiveMutex_t));
    if (!mutex)
    {
        WOORT_DEBUG("failed to allocate woort_RecursiveMutex_t");
        return false;
    }

    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);

    if (pthread_mutex_init(&mutex->m_handle, &attr) != 0)
    {
        pthread_mutexattr_destroy(&attr);
        free(mutex);
        return false;
    }

    pthread_mutexattr_destroy(&attr);
    *out_mutex = mutex;
    return true;
}

void _woort_recursive_mutex_destroy(woort_RecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    pthread_mutex_destroy(&mutex->m_handle);
    free(mutex);
}

void _woort_recursive_mutex_lock(woort_RecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    pthread_mutex_lock(&mutex->m_handle);
}

WOORT_NODISCARD bool _woort_recursive_mutex_trylock(woort_RecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    return pthread_mutex_trylock(&mutex->m_handle) == 0;
}

void _woort_recursive_mutex_unlock(woort_RecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    pthread_mutex_unlock(&mutex->m_handle);
}

/* ----------- Timed Recursive Mutex ----------- */

struct woort_TimeRecursiveMutex_t
{
    pthread_mutex_t m_handle;
};

WOORT_NODISCARD bool _woort_time_recursive_mutex_create(woort_TimeRecursiveMutex_t** out_mutex)
{
    assert(NULL != out_mutex);

    woort_TimeRecursiveMutex_t* mutex = malloc(sizeof(woort_TimeRecursiveMutex_t));
    if (!mutex)
    {
        WOORT_DEBUG("failed to allocate woort_TimeRecursiveMutex_t");
        return false;
    }

    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);

    if (pthread_mutex_init(&mutex->m_handle, &attr) != 0)
    {
        pthread_mutexattr_destroy(&attr);
        free(mutex);
        return false;
    }

    pthread_mutexattr_destroy(&attr);
    *out_mutex = mutex;
    return true;
}

void _woort_time_recursive_mutex_destroy(woort_TimeRecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    pthread_mutex_destroy(&mutex->m_handle);
    free(mutex);
}

WOORT_NODISCARD bool _woort_time_recursive_mutex_lock(woort_TimeRecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    return pthread_mutex_lock(&mutex->m_handle) == 0;
}

WOORT_NODISCARD bool _woort_time_recursive_mutex_trylock(woort_TimeRecursiveMutex_t* mutex, uint32_t timeout_ms)
{
    assert(NULL != mutex);

#if defined(WOORT_PLATFORM_OS_APPLE)
    /* macOS doesn't have pthread_mutex_timedlock, use polling */
    uint32_t elapsed = 0;
    const uint32_t sleep_interval = 1; /* 1 ms */
    while (elapsed < timeout_ms)
    {
        if (pthread_mutex_trylock(&mutex->m_handle) == 0)
        {
            return true;
        }
        usleep(sleep_interval * 1000);
        elapsed += sleep_interval;
    }
    return pthread_mutex_trylock(&mutex->m_handle) == 0;
#else
    struct timespec ts;
    _get_abs_timeout(&ts, timeout_ms);
    return pthread_mutex_timedlock(&mutex->m_handle, &ts) == 0;
#endif
}

void _woort_time_recursive_mutex_unlock(woort_TimeRecursiveMutex_t* mutex)
{
    assert(NULL != mutex);
    pthread_mutex_unlock(&mutex->m_handle);
}

/* ----------- Condition Variable ----------- */

struct woort_ConditionVariable_t
{
    pthread_cond_t m_handle;
};

WOORT_NODISCARD bool _woort_condition_variable_create(woort_ConditionVariable_t** out_cv)
{
    assert(NULL != out_cv);

    woort_ConditionVariable_t* cv = malloc(sizeof(woort_ConditionVariable_t));
    if (!cv)
    {
        WOORT_DEBUG("failed to allocate woort_ConditionVariable_t");
        return false;
    }

    if (pthread_cond_init(&cv->m_handle, NULL) != 0)
    {
        free(cv);
        return false;
    }

    *out_cv = cv;
    return true;
}

void _woort_condition_variable_destroy(woort_ConditionVariable_t* cv)
{
    assert(NULL != cv);
    pthread_cond_destroy(&cv->m_handle);
    free(cv);
}

void _woort_condition_variable_wait(woort_ConditionVariable_t* cv, woort_Mutex_t* mutex)
{
    assert(NULL != cv);
    assert(NULL != mutex);
    pthread_cond_wait(&cv->m_handle, &mutex->m_handle);
}

WOORT_NODISCARD bool _woort_condition_variable_timed_wait(woort_ConditionVariable_t* cv, woort_Mutex_t* mutex, uint32_t timeout_ms)
{
    assert(NULL != cv);
    assert(NULL != mutex);

    struct timespec ts;
    _get_abs_timeout(&ts, timeout_ms);

    return pthread_cond_timedwait(&cv->m_handle, &mutex->m_handle, &ts) == 0;
}

void _woort_condition_variable_signal(woort_ConditionVariable_t* cv)
{
    assert(NULL != cv);
    pthread_cond_signal(&cv->m_handle);
}

void _woort_condition_variable_broadcast(woort_ConditionVariable_t* cv)
{
    assert(NULL != cv);
    pthread_cond_broadcast(&cv->m_handle);
}
#endif /* Platform selection */
