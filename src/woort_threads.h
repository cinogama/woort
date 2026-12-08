#pragma once

/*
woort_threads.h
*/

#include "woort_diagnosis.h"
#include "woort_platform.h"

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef struct woort_Thread woort_Thread;
typedef void (*woort_ThreadJobFunc)(void*);

WOORT_NODISCARD bool _woort_thread_start(
    woort_ThreadJobFunc job,
    void* user_data,
    woort_Thread** out_thread);
void _woort_thread_join(woort_Thread* thread);

void _woort_thread_sleep_ms(uint32_t ms);
void _woort_thread_yield(void);
WOORT_NODISCARD uint64_t _woort_thread_current_id(void);

typedef struct woort_Mutex woort_Mutex;
typedef struct woort_TimeMutex woort_TimeMutex;
typedef struct woort_RecursiveMutex woort_RecursiveMutex;
typedef struct woort_TimeRecursiveMutex woort_TimeRecursiveMutex;

WOORT_NODISCARD bool _woort_mutex_create(woort_Mutex** out_mutex);
void _woort_mutex_destroy(woort_Mutex* mutex);
void _woort_mutex_lock(woort_Mutex* mutex);
WOORT_NODISCARD bool _woort_mutex_trylock(woort_Mutex* mutex);
void _woort_mutex_unlock(woort_Mutex* mutex);

WOORT_NODISCARD bool _woort_time_mutex_create(woort_TimeMutex** out_mutex);
void _woort_time_mutex_destroy(woort_TimeMutex* mutex);
void _woort_time_mutex_lock(woort_TimeMutex* mutex);
WOORT_NODISCARD bool _woort_time_mutex_trylock(woort_TimeMutex* mutex, uint32_t timeout_ms);
void _woort_time_mutex_unlock(woort_TimeMutex* mutex);

WOORT_NODISCARD bool _woort_recursive_mutex_create(woort_RecursiveMutex** out_mutex);
void _woort_recursive_mutex_destroy(woort_RecursiveMutex* mutex);
void _woort_recursive_mutex_lock(woort_RecursiveMutex* mutex);
WOORT_NODISCARD bool _woort_recursive_mutex_trylock(woort_RecursiveMutex* mutex);
void _woort_recursive_mutex_unlock(woort_RecursiveMutex* mutex);

WOORT_NODISCARD bool _woort_time_recursive_mutex_create(woort_TimeRecursiveMutex** out_mutex);
void _woort_time_recursive_mutex_destroy(woort_TimeRecursiveMutex* mutex);
WOORT_NODISCARD bool _woort_time_recursive_mutex_lock(woort_TimeRecursiveMutex* mutex);
WOORT_NODISCARD bool _woort_time_recursive_mutex_trylock(woort_TimeRecursiveMutex* mutex, uint32_t timeout_ms);
void _woort_time_recursive_mutex_unlock(woort_TimeRecursiveMutex* mutex);

typedef struct woort_ConditionVariable woort_ConditionVariable;
WOORT_NODISCARD bool _woort_condition_variable_create(woort_ConditionVariable** out_cv);
void _woort_condition_variable_destroy(woort_ConditionVariable* cv);
void _woort_condition_variable_wait(woort_ConditionVariable* cv, woort_Mutex* mutex);
WOORT_NODISCARD bool _woort_condition_variable_timed_wait(woort_ConditionVariable* cv, woort_Mutex* mutex, uint32_t timeout_ms);
void _woort_condition_variable_signal(woort_ConditionVariable* cv);
void _woort_condition_variable_broadcast(woort_ConditionVariable* cv);

#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) && !defined(__STDC_NO_THREADS__)
#   define WOORT_THREADS_USE_C11 1
#elif defined(WOORT_PLATFORM_OS_WINDOWS)
#   define WOORT_THREADS_USE_WIN32 1
#elif defined(WOORT_PLATFORM_OS_POSIX)
#   define WOORT_THREADS_USE_PTHREAD 1
#else
#   error "Unsupported platform for threading"
#endif

#ifdef WOORT_THREADS_USE_C11
#   define WOORT_THREAD_LOCAL _Thread_local
#elif defined(WOORT_THREADS_USE_WIN32)
#   define WOORT_THREAD_LOCAL __declspec(thread)
#elif defined(WOORT_THREADS_USE_PTHREAD)
#   define WOORT_THREAD_LOCAL __thread
#else
#   define WOORT_THREAD_LOCAL
#endif
