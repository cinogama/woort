#pragma once

/*
woort_mem_chunk.h
Chunk: manages a large reserved virtual memory region with a
buddy-list-style page allocator.
*/

#include "woort_mem_page.h"
#include "woort_spin.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define WOORT_MEM_CHUNK_INDEX_NULL     UINT32_MAX
#define WOORT_MEM_CHUNK_ALLOCATED_FLAG 0x80000000u
#define WOORT_MEM_CHUNK_COUNT_MASK     0x7FFFFFFFu

typedef struct woort_MemChunk_t
{
    void*            m_base;
    size_t           m_reserved_size;
    size_t           m_total_pages;

    uint32_t*        m_count_arr;
    uint8_t*         m_commit_arr;

    uint32_t*        m_free_prev;
    uint32_t*        m_free_next;
    uint32_t         m_free_head;

    woort_RWSpinlock_t m_rwlock;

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
