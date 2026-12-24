#pragma once

/*
woort_mem_unit.h
Unit allocation groups, page-unit allocator header, unit header,
and inline allocation helpers.
*/

#include "woort.h"
#include "woort_mem_page.h"
#include "woort_atomic.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <assert.h>

typedef enum woort_MemUnitAllocGroup_t
{
    WOORT_MEM_SMALL_16,
    WOORT_MEM_SMALL_40,
    WOORT_MEM_SMALL_88,
    WOORT_MEM_SMALL_168,
    WOORT_MEM_SMALL_344,
    WOORT_MEM_SMALL_520,
    WOORT_MEM_SMALL_736,
    WOORT_MEM_SMALL_1048,
    WOORT_MEM_MAX_SMALL_GROUP = WOORT_MEM_SMALL_1048,

    WOORT_MEM_MEDIUM_2720,
    WOORT_MEM_MEDIUM_5448,
    WOORT_MEM_MEDIUM_8176,
    WOORT_MEM_MEDIUM_10904,
    WOORT_MEM_MEDIUM_16360,

    WOORT_MEM_MAX_GROUP

} woort_MemUnitAllocGroup_t;

#define WOORT_MEM_MAX_SMALL_UNIT_SIZE   ((size_t)1048)
#define WOORT_MEM_MAX_IN_PAGE_UNIT_SIZE ((size_t)16360)

static const size_t WOORT_MEM_GROUP_SIZE_LOOKUP_TABLE[WOORT_MEM_MAX_GROUP] = {
    16, 40, 88, 168, 344, 520, 736, 1048, 2720, 5448, 8176, 10904, 16360
};
_Static_assert(
    WOORT_MEM_MEDIUM_16360 + 1 == WOORT_MEM_MAX_GROUP,
    "medium_16360 must be the last group");
_Static_assert(
    16360u == WOORT_MEM_MAX_IN_PAGE_UNIT_SIZE,
    "medium 16360 group size mismatch");

static const woort_MemUnitAllocGroup_t
WOORT_MEM_SMALL_UNIT_GROUP_FAST_LOOKUP_TABLE[] = {
    /* 0 */
    WOORT_MEM_SMALL_16,
    /* 1~16(2) */
    WOORT_MEM_SMALL_16, WOORT_MEM_SMALL_16,
    /* 17~40(5) */
    WOORT_MEM_SMALL_40, WOORT_MEM_SMALL_40, WOORT_MEM_SMALL_40,
    /* 41~88(11) */
    WOORT_MEM_SMALL_88, WOORT_MEM_SMALL_88, WOORT_MEM_SMALL_88, WOORT_MEM_SMALL_88, WOORT_MEM_SMALL_88,
    WOORT_MEM_SMALL_88,
    /* 89~168(21) */
    WOORT_MEM_SMALL_168, WOORT_MEM_SMALL_168, WOORT_MEM_SMALL_168, WOORT_MEM_SMALL_168, WOORT_MEM_SMALL_168,
    WOORT_MEM_SMALL_168, WOORT_MEM_SMALL_168, WOORT_MEM_SMALL_168,
    WOORT_MEM_SMALL_168, WOORT_MEM_SMALL_168,
    /* 169~344(43) */
    WOORT_MEM_SMALL_344, WOORT_MEM_SMALL_344, WOORT_MEM_SMALL_344, WOORT_MEM_SMALL_344, WOORT_MEM_SMALL_344,
    WOORT_MEM_SMALL_344, WOORT_MEM_SMALL_344, WOORT_MEM_SMALL_344,
    WOORT_MEM_SMALL_344, WOORT_MEM_SMALL_344, WOORT_MEM_SMALL_344, WOORT_MEM_SMALL_344, WOORT_MEM_SMALL_344,
    WOORT_MEM_SMALL_344, WOORT_MEM_SMALL_344, WOORT_MEM_SMALL_344,
    WOORT_MEM_SMALL_344, WOORT_MEM_SMALL_344, WOORT_MEM_SMALL_344, WOORT_MEM_SMALL_344, WOORT_MEM_SMALL_344,
    WOORT_MEM_SMALL_344,
    /* 345~520(65) */
    WOORT_MEM_SMALL_520, WOORT_MEM_SMALL_520, WOORT_MEM_SMALL_520, WOORT_MEM_SMALL_520, WOORT_MEM_SMALL_520,
    WOORT_MEM_SMALL_520, WOORT_MEM_SMALL_520, WOORT_MEM_SMALL_520,
    WOORT_MEM_SMALL_520, WOORT_MEM_SMALL_520, WOORT_MEM_SMALL_520, WOORT_MEM_SMALL_520, WOORT_MEM_SMALL_520,
    WOORT_MEM_SMALL_520, WOORT_MEM_SMALL_520, WOORT_MEM_SMALL_520,
    WOORT_MEM_SMALL_520, WOORT_MEM_SMALL_520, WOORT_MEM_SMALL_520, WOORT_MEM_SMALL_520, WOORT_MEM_SMALL_520,
    WOORT_MEM_SMALL_520,
    /* 521~736(92) */
    WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736,
    WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736,
    WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736,
    WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736,
    WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736,
    WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736,
    WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736, WOORT_MEM_SMALL_736,
    /* 737~1048(131) */
    WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048,
    WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048,
    WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048,
    WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048,
    WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048,
    WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048,
    WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048,
    WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048,
    WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048,
    WOORT_MEM_SMALL_1048, WOORT_MEM_SMALL_1048,
};

#define WOORT_MEM_FAST_LOOKUP_GROUP_INDEX(SIZE) (((SIZE) + 7) >> 3)

_Static_assert(
    sizeof(WOORT_MEM_SMALL_UNIT_GROUP_FAST_LOOKUP_TABLE)
        / sizeof(woort_MemUnitAllocGroup_t)
    == WOORT_MEM_FAST_LOOKUP_GROUP_INDEX(WOORT_MEM_MAX_SMALL_UNIT_SIZE) + 1,
    "fast lookup table size mismatch");

/*
 * Page layout: [PageHead(24)] [PageUnitAlloc(8)] [[UnitHead(8)][payload(x)]]...
 * Available per page: 32768 - 24 - 8 = 32736 bytes.
 */

typedef struct woort_MemPageUnitAlloc_t
{
    uint16_t            m_next_allocate_unit_offset;
    woort_AtomicUInt16_t  m_freed_unit_offset;
    woort_AtomicUInt8_t   m_run_out;
    bool                m_mark_as_run_out_in_global_pool;
    uint16_t            m_unit_size_in_page;

} woort_MemPageUnitAlloc_t;

_Static_assert(sizeof(woort_MemPageUnitAlloc_t) == 8,
    "PageUnitAlloc must be 8 bytes");

/* A unit that was marked keeps its mark: the sweep writes nothing to a
   survivor. Whether the mark is this round's is told by the round stored with
   the life, so a mark left by an earlier round counts as unmarked, and the
   marker of a new round takes such a unit gray again. A gray parked from an
   earlier round is counted for the round that scans it.

   Life and round make one word, and a marker compares both when it takes a
   unit gray: the mark an earlier round left and the one this round left after
   scanning the unit are then different words, so a marker that read the unit
   before it was taken gray does not take it gray again once it has been
   scanned. A unit goes gray once a round, however many markers meet it. */
typedef enum woort_MemUnitLife_t
{
    WOORT_MEM_UNIT_LIFE_RELEASED,
    WOORT_MEM_UNIT_LIFE_PENDING,
    WOORT_MEM_UNIT_LIFE_UNMARKED,
    WOORT_MEM_UNIT_LIFE_SELF_MARKED,
    WOORT_MEM_UNIT_LIFE_FULL_MARKED,

} woort_MemUnitLife_t;

/* The life in the low byte of the state word, the marking round in the high
   one */
#define WOORT_MEM_UNIT_STATE_LIFE(STATE)  ((woort_MemUnitLife_t)((STATE) & 0xFFu))
#define WOORT_MEM_UNIT_STATE_ROUND(STATE) ((uint8_t)((STATE) >> 8))
#define WOORT_MEM_UNIT_STATE(LIFE, ROUND) \
    ((uint16_t)(LIFE) | ((uint16_t)(ROUND) << 8))

typedef struct woort_MemUnitHead_t
{
    uint16_t            m_next_free_unit_offset;
    /* The round counts only while the life says marked */
    woort_AtomicUInt16_t  m_mark_state;
    /* g_woort_mem_gc->m_gc_cycle_count at allocation, its low 16 bits: equal
       to the current count until the first sweep after the allocation. A unit
       that lives exactly 65536 cycles is taken for new once more and outlives
       that sweep by one round. */
    uint16_t            m_alloc_cycle;
    uint8_t             m_timing;
    uint8_t             m_attribute;

} woort_MemUnitHead_t;

_Static_assert(sizeof(woort_MemUnitHead_t) == 8,
    "UnitHead must be 8 bytes");

/* The life alone, read and written without ordering: a new unit is published
   by the release store of _woort_mem_allocate_end. */
WOORT_NODISCARD static inline woort_MemUnitLife_t _woort_mem_unit_get_life(
    woort_MemUnitHead_t* unit)
{
    return WOORT_MEM_UNIT_STATE_LIFE(_woort_atomic_load_explicit(
        &unit->m_mark_state,
        WOORT_ATOMIC_MEMORY_ORDER_RELAXED));
}

/* The round drops with the life: it counts for a marked unit only. */
static inline void _woort_mem_unit_set_life(
    woort_MemUnitHead_t* unit, woort_MemUnitLife_t life)
{
    _woort_atomic_store_explicit(
        &unit->m_mark_state,
        (uint16_t)life,
        WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
}

void _woort_mem_init_page_for_unit_allocating(
    woort_MemPageHead_t* page, woort_MemUnitAllocGroup_t group_type);

WOORT_NODISCARD static inline woort_MemUnitAllocGroup_t
_woort_mem_eval_group_by_small_unit_size(size_t unit_size)
{
    if (unit_size <= WOORT_MEM_MAX_SMALL_UNIT_SIZE)
    {
        return WOORT_MEM_SMALL_UNIT_GROUP_FAST_LOOKUP_TABLE[
            WOORT_MEM_FAST_LOOKUP_GROUP_INDEX(unit_size)];
    }
    else
    {
        if (unit_size
            <= WOORT_MEM_GROUP_SIZE_LOOKUP_TABLE[WOORT_MEM_MEDIUM_2720])
            return WOORT_MEM_MEDIUM_2720;
        else if (unit_size
            <= WOORT_MEM_GROUP_SIZE_LOOKUP_TABLE[WOORT_MEM_MEDIUM_5448])
            return WOORT_MEM_MEDIUM_5448;
        else if (unit_size
            <= WOORT_MEM_GROUP_SIZE_LOOKUP_TABLE[WOORT_MEM_MEDIUM_8176])
            return WOORT_MEM_MEDIUM_8176;
        else if (unit_size
            <= WOORT_MEM_GROUP_SIZE_LOOKUP_TABLE[WOORT_MEM_MEDIUM_10904])
            return WOORT_MEM_MEDIUM_10904;
        else
            return WOORT_MEM_MEDIUM_16360;
    }
}

WOORT_NODISCARD static inline size_t
_woort_mem_unit_get_available_size(const woort_MemUnitHead_t* self)
{
    if (self->m_next_free_unit_offset != 0)
    {
        const woort_MemPageUnitAlloc_t* const unit_alloc_page =
            (const woort_MemPageUnitAlloc_t*)(
                (const char*)self - self->m_next_free_unit_offset);

        return unit_alloc_page->m_unit_size_in_page;
    }
    else
    {
        const woort_MemPageHead_t* const huge_page =
            (const woort_MemPageHead_t*)self - 1;

        assert(huge_page->m_page_count_if_huge != 0);
        return huge_page->m_page_count_if_huge * WOORT_MEM_NORMAL_PAGE_SIZE
            - (sizeof(woort_MemPageHead_t) + sizeof(woort_MemUnitHead_t));
    }
}

WOORT_NODISCARD static inline woort_MemUnitHead_t*
_woort_mem_pick_unit_from_page_without_init(const woort_MemPageHead_t* page)
{
    const uint16_t UNIT_PAGE_HEAD_SIZE = (uint16_t)(
        sizeof(woort_MemPageHead_t) + sizeof(woort_MemPageUnitAlloc_t));

    (void)UNIT_PAGE_HEAD_SIZE;

    woort_MemPageUnitAlloc_t* const page_alloc_head =
        (woort_MemPageUnitAlloc_t*)(page + 1);

    uint16_t current_offset = page_alloc_head->m_next_allocate_unit_offset;
    do
    {
        if (current_offset != 0)
        {
            woort_MemUnitHead_t* const allocating_unit =
                (woort_MemUnitHead_t*)(
                    (char*)page_alloc_head + current_offset);

            page_alloc_head->m_next_allocate_unit_offset =
                allocating_unit->m_next_free_unit_offset;
            allocating_unit->m_next_free_unit_offset =
                current_offset;

            assert(WOORT_MEM_UNIT_LIFE_RELEASED
                == _woort_mem_unit_get_life(allocating_unit));

            _woort_mem_unit_set_life(
                allocating_unit, WOORT_MEM_UNIT_LIFE_PENDING);
            return allocating_unit;
        }

        current_offset = (uint16_t)_woort_atomic_exchange_explicit(
            &page_alloc_head->m_freed_unit_offset,
            0,
            WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE);

        if (current_offset == 0)
        {
            _woort_atomic_store_explicit(
                &page_alloc_head->m_run_out,
                1,
                WOORT_ATOMIC_MEMORY_ORDER_RELEASE);

            return NULL;
        }

        page_alloc_head->m_next_allocate_unit_offset = current_offset;

    } while (1);
}

static inline void
_woort_mem_drop_freed_unit_into_page(
    const woort_MemPageHead_t* page, woort_MemUnitHead_t* unit)
{
    woort_MemPageUnitAlloc_t* const page_alloc_head =
        (woort_MemPageUnitAlloc_t*)(page + 1);

    const uint16_t unit_offset = (uint16_t)(
        (char*)unit - (char*)page_alloc_head);

    assert(WOORT_MEM_UNIT_LIFE_RELEASED
        == _woort_mem_unit_get_life(unit));

    unit->m_next_free_unit_offset = (uint16_t)_woort_atomic_load_explicit(
        &page_alloc_head->m_freed_unit_offset,
        WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

    while (!_woort_atomic_compare_exchange_weak_explicit(
        &page_alloc_head->m_freed_unit_offset,
        &unit->m_next_free_unit_offset,
        unit_offset,
        WOORT_ATOMIC_MEMORY_ORDER_RELEASE,
        WOORT_ATOMIC_MEMORY_ORDER_RELAXED))
        /* Atomic retry */;
}
