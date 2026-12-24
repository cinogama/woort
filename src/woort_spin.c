#include "woort_spin.h"
#include "woort_atomic.h"
#include "woort_threads.h"
#include "woort_platform.h"

void _woort_spin_loop_hint(void)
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

/* ============================================== */
/*                  Spinlock                      */
/* ============================================== */

void _woort_spinlock_init(woort_Spinlock_t* lock)
{
    _woort_atomic_init(&lock->m_state, 0);
}
void _woort_spinlock_deinit(const woort_Spinlock_t* lock)
{
    /* Nothing to do for deinitialization. */
    (void)lock;
}

void _woort_spinlock_lock(woort_Spinlock_t* lock)
{
    for (;;)
    {
        /* Spin on a load until the lock looks free: the waiters then share
           the cache line instead of fighting for it. */
        while (_woort_atomic_load_explicit(
            &lock->m_state,
            WOORT_ATOMIC_MEMORY_ORDER_RELAXED) != 0)
        {
            _woort_spin_loop_hint();
        }

        /* Take the lock only once it looks free. */
        uint32_t expected = 0;
        if (_woort_atomic_compare_exchange_strong_explicit(
            &lock->m_state,
            &expected,
            1,
            WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE,
            WOORT_ATOMIC_MEMORY_ORDER_RELAXED))
        {
            return;
        }
    }
}

WOORT_NODISCARD bool _woort_spinlock_trylock(woort_Spinlock_t* lock)
{
    uint32_t expected = 0;
    return _woort_atomic_compare_exchange_strong_explicit(
        &lock->m_state,
        &expected,
        1,
        WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE,
        WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
}

void _woort_spinlock_unlock(woort_Spinlock_t* lock)
{
    _woort_atomic_store_explicit(
        &lock->m_state,
        0,
        WOORT_ATOMIC_MEMORY_ORDER_RELEASE);
}

/* ============================================== */
/*             Read-Write Spinlock                */
/* ============================================== */

void _woort_rwspinlock_init(woort_RWSpinlock_t* lock)
{
    _woort_atomic_init(&lock->m_state, 0);
}
void _woort_rwspinlock_deinit(const woort_RWSpinlock_t* lock)
{
      /* Nothing to do for deinitialization. */
    (void)lock;
}

void _woort_rwspinlock_read_lock(woort_RWSpinlock_t* lock)
{
    for (;;)
    {
        /* Raise the reader count with one read-modify-write: readers do not
           disturb each other. */
        uint32_t prev = _woort_atomic_fetch_add_explicit(
            &lock->m_state,
            1,
            WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE);

        if (!(prev & WOORT_RWSPIN_WRITE_BIT))
        {
            /* No writer holds or waits for the lock: read lock acquired */
            return;
        }

        /* A writer holds or waits for the lock: give the count back */
        _woort_atomic_fetch_sub_explicit(
            &lock->m_state,
            1,
            WOORT_ATOMIC_MEMORY_ORDER_RELEASE);

        /* Spin on a load until the write bit is gone */
        do
        {
            _woort_spin_loop_hint();
            prev = _woort_atomic_load_explicit(
                &lock->m_state,
                WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
        } while (prev & WOORT_RWSPIN_WRITE_BIT);
    }
}

WOORT_NODISCARD bool _woort_rwspinlock_try_read_lock(woort_RWSpinlock_t* lock)
{
    uint32_t expected = _woort_atomic_load_explicit(
        &lock->m_state,
        WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

    /* If a writer holds the lock (write bit is set), fail immediately. */
    if (expected & WOORT_RWSPIN_WRITE_BIT)
    {
        return false;
    }

    /* Try to increment the reader count. */
    return _woort_atomic_compare_exchange_strong_explicit(
        &lock->m_state,
        &expected,
        expected + 1,
        WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE,
        WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
}

void _woort_rwspinlock_read_unlock(woort_RWSpinlock_t* lock)
{
    _woort_atomic_fetch_sub_explicit(&lock->m_state, 1, WOORT_ATOMIC_MEMORY_ORDER_RELEASE);
}

void _woort_rwspinlock_write_lock(woort_RWSpinlock_t* lock)
{
    do
    {
        /* Phase 1: Set write bit atomically (prevents new readers)
           Acquire is enough: nothing is published here, the hand-over is
           the previous holder's release. */
        uint32_t prev_status =
            _woort_atomic_fetch_or_explicit(
                &lock->m_state,
                WOORT_RWSPIN_WRITE_BIT,
                WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE);

        if (!(prev_status & WOORT_RWSPIN_WRITE_BIT))
        {
            /* Successfully set write bit
               Phase 2: Wait for all readers to finish */
            if (prev_status != 0)
            {
                /* Still have other readers */
                do
                {
                    _woort_spin_loop_hint();
                    prev_status = _woort_atomic_load_explicit(
                        &lock->m_state,
                        WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE);

                } while (prev_status != WOORT_RWSPIN_WRITE_BIT);
            }
            break; /* Lock acquired */
        }

        /* Another writer is holding the lock: spin on a load until the
           write bit is gone, then try again. */
        do
        {
            _woort_spin_loop_hint();
            prev_status = _woort_atomic_load_explicit(
                &lock->m_state,
                WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
        } while (prev_status & WOORT_RWSPIN_WRITE_BIT);
    } while (true);
}

WOORT_NODISCARD bool _woort_rwspinlock_try_write_lock(woort_RWSpinlock_t* lock)
{
    uint32_t expected = 0;

    /* Try to acquire the write lock (set write bit) only if it's completely free. */
    return _woort_atomic_compare_exchange_strong_explicit(
        &lock->m_state,
        &expected,
        WOORT_RWSPIN_WRITE_BIT,
        WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE,
        WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
}

void _woort_rwspinlock_write_unlock(woort_RWSpinlock_t* lock)
{
    /* Only the write bit is cleared: a reader that arrived during the write
       section has raised the reader count and takes it back afterwards. */
    (void)_woort_atomic_fetch_and_explicit(
        &lock->m_state,
        ~WOORT_RWSPIN_WRITE_BIT,
        WOORT_ATOMIC_MEMORY_ORDER_RELEASE);
}
