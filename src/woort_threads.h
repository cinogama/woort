#pragma once

/*
woort_threads.h
*/

#include "woort_diagnosis.h"
#include "woort_platform.h"

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef struct woort_Thread_t woort_Thread_t;
typedef void (*woort_ThreadJobFunc)(void*);

WOORT_NODISCARD bool _woort_thread_start(
    woort_ThreadJobFunc job,
    void* user_data,
    woort_Thread_t** out_thread);
void _woort_thread_join(woort_Thread_t* thread);

void _woort_thread_sleep_ms(uint32_t ms);
void _woort_thread_yield(void);
WOORT_NODISCARD uint64_t _woort_thread_current_id(void);

typedef struct woort_Mutex_t woort_Mutex_t;
typedef struct woort_TimeMutex_t woort_TimeMutex_t;
typedef struct woort_RecursiveMutex_t woort_RecursiveMutex_t;
typedef struct woort_TimeRecursiveMutex_t woort_TimeRecursiveMutex_t;

WOORT_NODISCARD bool _woort_mutex_create(woort_Mutex_t** out_mutex);
void _woort_mutex_destroy(woort_Mutex_t* mutex);
void _woort_mutex_lock(woort_Mutex_t* mutex);
WOORT_NODISCARD bool _woort_mutex_trylock(woort_Mutex_t* mutex);
void _woort_mutex_unlock(woort_Mutex_t* mutex);

WOORT_NODISCARD bool _woort_time_mutex_create(woort_TimeMutex_t** out_mutex);
void _woort_time_mutex_destroy(woort_TimeMutex_t* mutex);
void _woort_time_mutex_lock(woort_TimeMutex_t* mutex);
WOORT_NODISCARD bool _woort_time_mutex_trylock(woort_TimeMutex_t* mutex, uint32_t timeout_ms);
void _woort_time_mutex_unlock(woort_TimeMutex_t* mutex);

WOORT_NODISCARD bool _woort_recursive_mutex_create(woort_RecursiveMutex_t** out_mutex);
void _woort_recursive_mutex_destroy(woort_RecursiveMutex_t* mutex);
void _woort_recursive_mutex_lock(woort_RecursiveMutex_t* mutex);
WOORT_NODISCARD bool _woort_recursive_mutex_trylock(woort_RecursiveMutex_t* mutex);
void _woort_recursive_mutex_unlock(woort_RecursiveMutex_t* mutex);

WOORT_NODISCARD bool _woort_time_recursive_mutex_create(woort_TimeRecursiveMutex_t** out_mutex);
void _woort_time_recursive_mutex_destroy(woort_TimeRecursiveMutex_t* mutex);
WOORT_NODISCARD bool _woort_time_recursive_mutex_lock(woort_TimeRecursiveMutex_t* mutex);
WOORT_NODISCARD bool _woort_time_recursive_mutex_trylock(woort_TimeRecursiveMutex_t* mutex, uint32_t timeout_ms);
void _woort_time_recursive_mutex_unlock(woort_TimeRecursiveMutex_t* mutex);

typedef struct woort_ConditionVariable_t woort_ConditionVariable_t;
WOORT_NODISCARD bool _woort_condition_variable_create(woort_ConditionVariable_t** out_cv);
void _woort_condition_variable_destroy(woort_ConditionVariable_t* cv);
void _woort_condition_variable_wait(woort_ConditionVariable_t* cv, woort_Mutex_t* mutex);
WOORT_NODISCARD bool _woort_condition_variable_timed_wait(woort_ConditionVariable_t* cv, woort_Mutex_t* mutex, uint32_t timeout_ms);
void _woort_condition_variable_signal(woort_ConditionVariable_t* cv);
void _woort_condition_variable_broadcast(woort_ConditionVariable_t* cv);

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
