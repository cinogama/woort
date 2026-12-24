#pragma once

/*
woort_spin.h
Spinlock and Read-Write Spinlock implementation using C11 atomics.
*/

#include "woort_diagnosis.h"
#include "woort_platform.h"
#include "woort_atomic.h"
#include "woort_threads.h"

#include <stdbool.h>

/* TODO: The lock word shares a cache line with the other members of the object
   that holds the lock (the three locks of the GC context sit side by side, the
   root set lock next to its map), so taking the lock and touching those members
   invalidate each other across cores. Keeping each lock on a line of its own is
   worth a try; it was left alone on the feeling that it would not pay, without
   measuring. C11 gives no cache line size constant, and alignas on the lock
   types would ask the heap-allocated owners for an aligned allocation. */
typedef struct woort_Spinlock_t
{
    /* 0: lock is free, 1: lock is held */
    woort_AtomicUInt32_t m_state;
} woort_Spinlock_t;

/* Initialize a spinlock. */
void _woort_spinlock_init(woort_Spinlock_t* lock);
void _woort_spinlock_deinit(const woort_Spinlock_t* lock);

/* Acquire the spinlock (blocking). */
void _woort_spinlock_lock(woort_Spinlock_t* lock);

/* Try to acquire the spinlock (non-blocking).
   Returns true if the lock was acquired, false otherwise. */
WOORT_NODISCARD bool _woort_spinlock_trylock(woort_Spinlock_t* lock);

/* Release the spinlock. */
void _woort_spinlock_unlock(woort_Spinlock_t* lock);

/* Pause hint for one turn of a spin loop. */
static inline void _woort_spin_loop_hint(void)
{
    /* If in msvc */
#if defined(WOORT_COMPILER_MSVC) && _MSC_VER >= 1900
#   if defined(WOORT_PLATFORM_ARM64) || defined(WOORT_PLATFORM_ARM)
    __yield();
#   elif defined(WOORT_PLATFORM_X64) || defined(WOORT_PLATFORM_X86)
    _mm_pause();
#   else
    _woort_thread_yield();
#   endif
#elif defined(WOORT_COMPILER_GCC_COMPAT)
#   if defined(WOORT_PLATFORM_ARM64) || (defined(WOORT_PLATFORM_ARM) && __ARM_ARCH >= 7)
    __asm__ __volatile__("yield");
#   elif defined(WOORT_PLATFORM_X64) || defined(WOORT_PLATFORM_X86)
    __asm__ __volatile__("pause");
#   else
    _woort_thread_yield();
#   endif
#else
    /* No specific pause instruction available, use a generic hint */
    _woort_thread_yield();
#endif
}

/* Bit 31 (0x80000000): Write lock indicator - set when a writer holds or waits for the lock
   Bits 0-30: Reader count - number of readers currently holding the lock
   0: lock is free
   0x80000000u: writer holds the lock
   Other values: readers holding the lock */
#define WOORT_RWSPIN_WRITE_BIT 0x80000000u

typedef struct woort_RWSpinlock_t
{
    woort_AtomicUInt32_t m_state;
} woort_RWSpinlock_t;

/* Initialize a read-write spinlock. */
void _woort_rwspinlock_init(woort_RWSpinlock_t* lock);
void _woort_rwspinlock_deinit(const woort_RWSpinlock_t* lock);

/* Acquire read lock (blocking).
   Multiple readers can hold the lock simultaneously. */
void _woort_rwspinlock_read_lock(woort_RWSpinlock_t* lock);

/* Try to acquire read lock (non-blocking).
   Returns true if the lock was acquired, false otherwise. */
WOORT_NODISCARD bool _woort_rwspinlock_try_read_lock(woort_RWSpinlock_t* lock);

/* Release read lock. */
void _woort_rwspinlock_read_unlock(woort_RWSpinlock_t* lock);

/* Acquire write lock (blocking).
   Only one writer can hold the lock, and no readers can hold it. */
void _woort_rwspinlock_write_lock(woort_RWSpinlock_t* lock);

/* Try to acquire write lock (non-blocking).
   Returns true if the lock was acquired, false otherwise. */
WOORT_NODISCARD bool _woort_rwspinlock_try_write_lock(woort_RWSpinlock_t* lock);

/* Release write lock. */
void _woort_rwspinlock_write_unlock(woort_RWSpinlock_t* lock);
