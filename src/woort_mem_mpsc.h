#pragma once

/*
woort_mem_mpsc.h
Lock-free bounded MPSC (multi-producer, single-consumer) ring buffer
for gray GC unit queue. Sequence-based; capacity must be power of 2.
*/

#include "woort_mem_unit.h"
#include "woort_atomic.h"

#include <stddef.h>
#include <stdbool.h>

#define WOORT_MEM_GRAY_QUEUE_CAPACITY ((size_t)8192)
#define WOORT_MEM_GRAY_QUEUE_MASK     (WOORT_MEM_GRAY_QUEUE_CAPACITY - 1)

_Static_assert(
    WOORT_MEM_GRAY_QUEUE_CAPACITY > 0
        && (WOORT_MEM_GRAY_QUEUE_CAPACITY
            & (WOORT_MEM_GRAY_QUEUE_CAPACITY - 1)) == 0,
    "Capacity must be power of 2");

typedef struct woort_MemMpscSlot_t
{
    woort_AtomicUInt64_t  m_sequence;
    woort_MemUnitHead_t* m_item;

} woort_MemMpscSlot_t;

typedef struct woort_MemMpscGrayQueue_t
{
    _Alignas(64) woort_MemMpscSlot_t m_slots[WOORT_MEM_GRAY_QUEUE_CAPACITY];

    _Alignas(64) woort_AtomicUInt64_t m_enqueue_pos;
    _Alignas(64) woort_AtomicUInt64_t m_dequeue_pos;

} woort_MemMpscGrayQueue_t;

static inline void _woort_mem_mpsc_init(woort_MemMpscGrayQueue_t* self)
{
    for (size_t i = 0; i < WOORT_MEM_GRAY_QUEUE_CAPACITY; ++i)
        _woort_atomic_init(&self->m_slots[i].m_sequence, i);
    _woort_atomic_init(&self->m_enqueue_pos, 0);
    _woort_atomic_init(&self->m_dequeue_pos, 0);
}

WOORT_NODISCARD static inline bool _woort_mem_mpsc_try_enqueue(
    woort_MemMpscGrayQueue_t* self, woort_MemUnitHead_t* item)
{
    uint64_t pos = _woort_atomic_load_explicit(
        &self->m_enqueue_pos, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
    for (;;)
    {
        woort_MemMpscSlot_t* slot = &self->m_slots[pos & WOORT_MEM_GRAY_QUEUE_MASK];

        if (_woort_atomic_load_explicit(
                &slot->m_sequence, WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE)
            < pos)
            return false;

        if (_woort_atomic_compare_exchange_weak_explicit(
                &self->m_enqueue_pos, &pos, pos + 1,
                WOORT_ATOMIC_MEMORY_ORDER_RELAXED,
                WOORT_ATOMIC_MEMORY_ORDER_RELAXED))
        {
            slot->m_item = item;
            _woort_atomic_store_explicit(
                &slot->m_sequence, pos + 1,
                WOORT_ATOMIC_MEMORY_ORDER_RELEASE);
            return true;
        }
    }
}

WOORT_NODISCARD static inline size_t _woort_mem_mpsc_drain(
    woort_MemMpscGrayQueue_t* self,
    woort_MemUnitHead_t** output, size_t max_count)
{
    size_t count = 0;
    for (; count < max_count; ++count)
    {
        const uint64_t pos = _woort_atomic_load_explicit(
            &self->m_dequeue_pos, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

        woort_MemMpscSlot_t* slot =
            &self->m_slots[pos & WOORT_MEM_GRAY_QUEUE_MASK];

        if (_woort_atomic_load_explicit(
                &slot->m_sequence, WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE)
            != pos + 1)
            break;

        output[count] = slot->m_item;
        _woort_atomic_store_explicit(
            &slot->m_sequence, pos + WOORT_MEM_GRAY_QUEUE_CAPACITY,
            WOORT_ATOMIC_MEMORY_ORDER_RELEASE);
        _woort_atomic_store_explicit(
            &self->m_dequeue_pos, pos + 1,
            WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
    }
    return count;
}

/* NOTE: 不能用 const 形参——atomic 泛型宏对 const 限定的原子指针没有兼容分支，
   任何未启用 /experimental:c11atomics 的编译单元（如测试）包含本头都会失败。 */
WOORT_NODISCARD static inline bool _woort_mem_mpsc_empty(woort_MemMpscGrayQueue_t* self)
{
    const uint64_t pos = _woort_atomic_load_explicit(
        &self->m_dequeue_pos, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

    const woort_MemMpscSlot_t* slot =
        &self->m_slots[pos & WOORT_MEM_GRAY_QUEUE_MASK];

    return _woort_atomic_load_explicit(
        (woort_AtomicUInt64_t*)&slot->m_sequence, WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE) != pos + 1;
}
