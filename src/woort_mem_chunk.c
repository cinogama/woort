/*
woort_mem_chunk.c
*/

#include "woort_mem_chunk.h"
#include "woort_mem_os.h"
#include "woort_log.h"

#include <stdlib.h>
#include <string.h>
#include <assert.h>

WOORT_NODISCARD static size_t _mem_chunk_page_to_index(
    const woort_MemChunk_t* self, const woort_MemPageHead_t* page)
{
    return (size_t)(
        ((uintptr_t)page - (uintptr_t)self->m_base)
        / WOORT_MEM_NORMAL_PAGE_SIZE);
}

WOORT_NODISCARD static woort_MemPageHead_t* _mem_chunk_index_to_page(
    const woort_MemChunk_t* self, size_t idx)
{
    return (woort_MemPageHead_t*)(
        (uintptr_t)self->m_base
        + idx * WOORT_MEM_NORMAL_PAGE_SIZE);
}

WOORT_NODISCARD static /* OPTIONAL */ woort_MemPageHead_t* _mem_chunk_commit_page(
    woort_MemChunk_t* self, size_t idx)
{
    woort_MemPageHead_t* const p = _mem_chunk_index_to_page(self, idx);
    if (!self->m_commit_arr[idx])
    {
        if (_woort_mem_os_commit_memory(p, WOORT_MEM_NORMAL_PAGE_SIZE) != 0)
        {
            WOORT_DEBUG("_woort_mem_os_commit_memory failed");
            return NULL;
        }
        self->m_commit_arr[idx] = 1;
    }
    return p;
}

static void _mem_chunk_free_list_remove(
    woort_MemChunk_t* self, uint32_t idx)
{
    uint32_t prev = self->m_free_prev[idx];
    uint32_t next = self->m_free_next[idx];

    if (prev != WOORT_MEM_CHUNK_INDEX_NULL)
        self->m_free_next[prev] = next;
    else
        self->m_free_head = next;

    if (next != WOORT_MEM_CHUNK_INDEX_NULL)
        self->m_free_prev[next] = prev;

    self->m_free_prev[idx] = WOORT_MEM_CHUNK_INDEX_NULL;
    self->m_free_next[idx] = WOORT_MEM_CHUNK_INDEX_NULL;
}

static void _mem_chunk_free_list_insert(
    woort_MemChunk_t* self, uint32_t idx, uint32_t count)
{
restart:
    {
        uint32_t prev = WOORT_MEM_CHUNK_INDEX_NULL;
        uint32_t next = self->m_free_head;
        while (next != WOORT_MEM_CHUNK_INDEX_NULL && next < idx)
        {
            prev = next;
            next = self->m_free_next[next];
        }

        if (prev != WOORT_MEM_CHUNK_INDEX_NULL)
        {
            uint32_t prev_count = self->m_count_arr[prev];
            if (prev + prev_count == idx)
            {
                _mem_chunk_free_list_remove(self, prev);
                count = prev_count + count;
                idx = prev;
                goto restart;
            }
        }

        if (next != WOORT_MEM_CHUNK_INDEX_NULL)
        {
            const uint32_t next_count = self->m_count_arr[next];
            if (idx + count == next)
            {
                _mem_chunk_free_list_remove(self, next);
                count = count + next_count;
                goto restart;
            }
        }

        self->m_free_prev[idx] = prev;
        self->m_free_next[idx] = next;

        if (prev != WOORT_MEM_CHUNK_INDEX_NULL)
            self->m_free_next[prev] = idx;
        else
            self->m_free_head = idx;

        if (next != WOORT_MEM_CHUNK_INDEX_NULL)
            self->m_free_prev[next] = idx;

        self->m_count_arr[idx] = count;
    }
}

WOORT_NODISCARD static uint32_t _mem_chunk_free_list_find_block(
    const woort_MemChunk_t* self, uint32_t required)
{
    uint32_t curr = self->m_free_head;
    while (curr != WOORT_MEM_CHUNK_INDEX_NULL)
    {
        if ((self->m_count_arr[curr] & WOORT_MEM_CHUNK_COUNT_MASK) >= required)
            return curr;
        curr = self->m_free_next[curr];
    }
    return WOORT_MEM_CHUNK_INDEX_NULL;
}

WOORT_NODISCARD static  /* OPTIONAL */ woort_MemPageHead_t* _mem_chunk_allocate_pages(
    woort_MemChunk_t* self, uint32_t required_pages)
{
    _woort_rwspinlock_write_lock(&self->m_rwlock);
    {
        const uint32_t idx = _mem_chunk_free_list_find_block(self, required_pages);
        if (idx == WOORT_MEM_CHUNK_INDEX_NULL)
        {
            _woort_rwspinlock_write_unlock(&self->m_rwlock);
            return NULL;
        }

        for (uint32_t j = 0; j < required_pages; ++j)
        {
            if (!_mem_chunk_commit_page(self, idx + j))
            {
                _woort_rwspinlock_write_unlock(&self->m_rwlock);
                return NULL;
            }
        }

        const uint32_t block_count = self->m_count_arr[idx]
            & WOORT_MEM_CHUNK_COUNT_MASK;

        _mem_chunk_free_list_remove(self, idx);

        if (block_count > required_pages)
        {
            const uint32_t left_idx = idx + required_pages;
            const uint32_t left_count = block_count - required_pages;

            self->m_count_arr[left_idx] = left_count;
            for (uint32_t j = 1; j < left_count; ++j)
                self->m_count_arr[left_idx + j] = 0;

            _mem_chunk_free_list_insert(self, left_idx, left_count);
        }

        self->m_count_arr[idx] = required_pages
            | WOORT_MEM_CHUNK_ALLOCATED_FLAG;
        for (uint32_t j = 1; j < required_pages; ++j)
            self->m_count_arr[idx + j] = 0;

        woort_MemPageHead_t* const page =
            _mem_chunk_index_to_page(self, idx);
        _woort_atomic_store_explicit(
            &page->m_page_just_allocated,
            true,
            WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

        _woort_rwspinlock_write_unlock(&self->m_rwlock);
        return page;
    }
}

WOORT_NODISCARD bool _woort_mem_chunk_init(woort_MemChunk_t* self, size_t reserved_size)
{
    self->m_base = NULL;
    self->m_reserved_size = 0;
    self->m_total_pages = 0;

    self->m_count_arr = NULL;
    self->m_commit_arr = NULL;

    self->m_free_prev = NULL;
    self->m_free_next = NULL;
    self->m_free_head = WOORT_MEM_CHUNK_INDEX_NULL;

    _woort_rwspinlock_init(&self->m_rwlock);

    if (reserved_size == 0)
        return true;

    self->m_total_pages =
        (reserved_size + WOORT_MEM_NORMAL_PAGE_SIZE - 1)
        / WOORT_MEM_NORMAL_PAGE_SIZE;
    self->m_reserved_size = self->m_total_pages * WOORT_MEM_NORMAL_PAGE_SIZE;

    self->m_base = _woort_mem_os_reserve_memory(self->m_reserved_size);
    if (!self->m_base)
        return false;

    const size_t u32_bytes = self->m_total_pages * sizeof(uint32_t);
    const size_t u8_bytes  = self->m_total_pages * sizeof(uint8_t);
    const size_t meta_size = u32_bytes * 3 + u8_bytes;

    uint8_t* const meta = (uint8_t*)malloc(meta_size);
    if (!meta)
        return false;

    self->m_count_arr  = (uint32_t*)(meta);
    self->m_free_prev  = (uint32_t*)(meta + u32_bytes);
    self->m_free_next  = (uint32_t*)(meta + u32_bytes * 2);
    self->m_commit_arr = (uint8_t*)(meta + u32_bytes * 3);

    memset(self->m_count_arr, 0, u32_bytes);
    memset(self->m_commit_arr, 0, u8_bytes);

    for (size_t i = 0; i < self->m_total_pages; ++i)
    {
        self->m_free_prev[i] = WOORT_MEM_CHUNK_INDEX_NULL;
        self->m_free_next[i] = WOORT_MEM_CHUNK_INDEX_NULL;
    }

    self->m_count_arr[0] = (uint32_t)self->m_total_pages;
    self->m_free_head = 0;

    return true;
}

void _woort_mem_chunk_deinit(woort_MemChunk_t* self)
{
    free(self->m_count_arr);
    if (self->m_base)
    {
        if (_woort_mem_os_release_memory(self->m_base, self->m_reserved_size) != 0)
        {
            WOORT_DEBUG("_woort_mem_os_release_memory failed");
            abort();
        }
    }
    _woort_rwspinlock_deinit(&self->m_rwlock);

    self->m_count_arr = NULL;
    self->m_commit_arr = NULL;
    self->m_free_prev = NULL;
    self->m_free_next = NULL;

    self->m_base = NULL;
}

WOORT_NODISCARD bool _woort_mem_chunk_is_init_failed(const woort_MemChunk_t* self)
{
    return self->m_base == NULL && self->m_total_pages == 0;
}

WOORT_NODISCARD  /* OPTIONAL */ woort_MemPageHead_t* _woort_mem_chunk_allocate_page(woort_MemChunk_t* self)
{
    woort_MemPageHead_t* const page = _mem_chunk_allocate_pages(self, 1);
    if (page != NULL)
        page->m_page_count_if_huge = 0;
    return page;
}

WOORT_NODISCARD  /* OPTIONAL */ woort_MemPageHead_t* _woort_mem_chunk_allocate_huge_page(
    woort_MemChunk_t* self, size_t size)
{
    assert(self->m_base != NULL && size != 0);

    const size_t required_pages =
        (size + WOORT_MEM_NORMAL_PAGE_SIZE - 1)
        / WOORT_MEM_NORMAL_PAGE_SIZE;

    if (required_pages > self->m_total_pages)
        return NULL;

    woort_MemPageHead_t* const page =
        _mem_chunk_allocate_pages(self, (uint32_t)required_pages);
    if (page != NULL)
        page->m_page_count_if_huge = required_pages;
    return page;
}

void _woort_mem_chunk_free_page(
    woort_MemChunk_t* self, woort_MemPageHead_t* page)
{
    assert(self->m_base != NULL
        && page != NULL
        && _woort_mem_chunk_validate(self, page) == page);

    _woort_rwspinlock_write_lock(&self->m_rwlock);
    {
        const size_t idx = _mem_chunk_page_to_index(self, page);
        const uint32_t c = self->m_count_arr[idx];

        if (!(c & WOORT_MEM_CHUNK_ALLOCATED_FLAG))
        {
            _woort_rwspinlock_write_unlock(&self->m_rwlock);
            return;
        }

        const uint32_t block_count = c & WOORT_MEM_CHUNK_COUNT_MASK;

        for (uint32_t j = 0; j < block_count; ++j)
            self->m_count_arr[idx + j] = 0;

        self->m_count_arr[idx] = block_count;

        _mem_chunk_free_list_insert(self, (uint32_t)idx, block_count);
    }
    _woort_rwspinlock_write_unlock(&self->m_rwlock);
}

WOORT_NODISCARD woort_MemPageHead_t* _woort_mem_chunk_validate(
    woort_MemChunk_t* self, const void* ptr)
{
    assert(self->m_base != NULL);

    const uintptr_t addr = (uintptr_t)ptr;
    const uintptr_t base_addr = (uintptr_t)self->m_base;

    if (addr < base_addr || addr >= base_addr + self->m_reserved_size)
        return NULL;

    size_t idx = (addr - base_addr) / WOORT_MEM_NORMAL_PAGE_SIZE;

    _woort_rwspinlock_read_lock(&self->m_rwlock);
    {
        size_t head_idx = idx;
        while (self->m_count_arr[head_idx] == 0)
        {
            if (head_idx == 0)
            {
                _woort_rwspinlock_read_unlock(&self->m_rwlock);
                return NULL;
            }
            --head_idx;
        }

        uint32_t c = self->m_count_arr[head_idx];

        if ((c & WOORT_MEM_CHUNK_ALLOCATED_FLAG) == 0)
        {
            _woort_rwspinlock_read_unlock(&self->m_rwlock);
            return NULL;
        }

        uint32_t block_count = c & WOORT_MEM_CHUNK_COUNT_MASK;
        if (idx >= head_idx + block_count)
        {
            _woort_rwspinlock_read_unlock(&self->m_rwlock);
            return NULL;
        }

        woort_MemPageHead_t* result = _mem_chunk_index_to_page(self, head_idx);
        _woort_rwspinlock_read_unlock(&self->m_rwlock);
        return result;
    }
}

WOORT_NODISCARD size_t _woort_mem_chunk_get_total_size(const woort_MemChunk_t* self)
{
    return self->m_reserved_size;
}

WOORT_NODISCARD size_t _woort_mem_chunk_get_total_page_count(const woort_MemChunk_t* self)
{
    return self->m_total_pages;
}
