#pragma once

/*
woort_mem_chunk.h
Chunk: manages a large reserved virtual memory region with a
buddy-list-style page allocator.
*/

#include "woort_mem_page.h"
#include "woort_spin.h"
#include "woort_atomic.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define WOORT_MEM_CHUNK_INDEX_NULL     UINT32_MAX
#define WOORT_MEM_CHUNK_ALLOCATED_FLAG 0x80000000u
#define WOORT_MEM_CHUNK_COUNT_MASK     0x7FFFFFFFu

typedef struct woort_MemChunk_t
{
    void*                 m_base;
    size_t                m_reserved_size;
    size_t                m_total_pages;

    /* One entry per page. The first page of a block carries the page count of
       the block, with WOORT_MEM_CHUNK_ALLOCATED_FLAG while the block is handed
       out and without it while the block is free, or only reserved between the
       two locked sections of an allocation whose memory is still to be
       committed; the other pages of the block carry zero. Only a writer that
       holds m_metadata_mx changes it: _woort_mem_chunk_validate reads it
       without the lock and keeps a reading only when m_sequence stayed the
       same. */
    woort_AtomicUInt32_t* m_count_arr;
    /* One flag per page, saying whether its memory is committed; changed
       under m_metadata_mx, and not read by _woort_mem_chunk_validate */
    uint8_t*              m_commit_arr;

    uint32_t*             m_free_prev;
    uint32_t*             m_free_next;
    uint32_t              m_free_head;

    /* Serializes the writers. m_sequence is odd while a writer changes the
       tables above: _woort_mem_chunk_validate reads them without the lock and
       takes its reading only when the sequence stayed the same. */
    woort_Spinlock_t      m_metadata_mx;
    woort_AtomicUInt32_t  m_sequence;

} woort_MemChunk_t;

WOORT_NODISCARD bool _woort_mem_chunk_init(woort_MemChunk_t* self, size_t reserved_size);
void _woort_mem_chunk_deinit(woort_MemChunk_t* self);

WOORT_NODISCARD bool _woort_mem_chunk_is_init_failed(const woort_MemChunk_t* self);

WOORT_NODISCARD  /* OPTIONAL */ woort_MemPageHead_t* _woort_mem_chunk_allocate_page(woort_MemChunk_t* self);
WOORT_NODISCARD  /* OPTIONAL */ woort_MemPageHead_t* _woort_mem_chunk_allocate_huge_page(
    woort_MemChunk_t* self, size_t size);
void _woort_mem_chunk_free_page(
    woort_MemChunk_t* self, woort_MemPageHead_t* page);

WOORT_NODISCARD  /* OPTIONAL */ woort_MemPageHead_t* _woort_mem_chunk_validate(
    woort_MemChunk_t* self, const void* ptr);

WOORT_NODISCARD size_t _woort_mem_chunk_get_total_size(const woort_MemChunk_t* self);
WOORT_NODISCARD size_t _woort_mem_chunk_get_total_page_count(const woort_MemChunk_t* self);
