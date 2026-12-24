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
            const uint32_t prev_count = _woort_atomic_load_explicit(
                &self->m_count_arr[prev],
                WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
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
            const uint32_t next_count = _woort_atomic_load_explicit(
                &self->m_count_arr[next],
                WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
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

        _woort_atomic_store_explicit(
            &self->m_count_arr[idx],
            count,
            WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
    }
}

WOORT_NODISCARD static uint32_t _mem_chunk_free_list_find_block(
    const woort_MemChunk_t* self, uint32_t required)
{
    uint32_t curr = self->m_free_head;
    while (curr != WOORT_MEM_CHUNK_INDEX_NULL)
    {
        if ((_woort_atomic_load_explicit(
                &self->m_count_arr[curr],
                WOORT_ATOMIC_MEMORY_ORDER_RELAXED)
                & WOORT_MEM_CHUNK_COUNT_MASK) >= required)
            return curr;
        curr = self->m_free_next[curr];
    }
    return WOORT_MEM_CHUNK_INDEX_NULL;
}

WOORT_NODISCARD static  /* OPTIONAL */ woort_MemPageHead_t* _mem_chunk_allocate_pages(
    woort_MemChunk_t* self, uint32_t required_pages)
{
    /* Committing memory is a system call, so it is made outside the lock. A
       block that still needs it is only reserved by the first locked section:
       it is in no free list and not entered as allocated, so nobody reads a
       page whose memory is not there yet. The second locked section enters it. */
    woort_MemPageHead_t* page;
    uint32_t idx;
    bool to_commit;

    _woort_spinlock_lock(&self->m_metadata_mx);
    {
        idx = _mem_chunk_free_list_find_block(self, required_pages);
        if (idx == WOORT_MEM_CHUNK_INDEX_NULL)
        {
            _woort_spinlock_unlock(&self->m_metadata_mx);
            return NULL;
        }

        to_commit = false;
        for (uint32_t j = 0; j < required_pages; ++j)
        {
            if (!self->m_commit_arr[idx + j])
            {
                to_commit = true;
                break;
            }
        }

        const uint32_t block_count = _woort_atomic_load_explicit(
            &self->m_count_arr[idx],
            WOORT_ATOMIC_MEMORY_ORDER_RELAXED)
            & WOORT_MEM_CHUNK_COUNT_MASK;

        /* The page table changes from here on: readers retry until the
           sequence is even again. */
        (void)_woort_atomic_fetch_add_explicit(
            &self->m_sequence,
            1,
            WOORT_ATOMIC_MEMORY_ORDER_ACQ_REL);

        _mem_chunk_free_list_remove(self, idx);

        if (block_count > required_pages)
        {
            const uint32_t left_idx = idx + required_pages;
            const uint32_t left_count = block_count - required_pages;

            _woort_atomic_store_explicit(
                &self->m_count_arr[left_idx],
                left_count,
                WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
            for (uint32_t j = 1; j < left_count; ++j)
            {
                _woort_atomic_store_explicit(
                    &self->m_count_arr[left_idx + j],
                    0,
                    WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
            }

            _mem_chunk_free_list_insert(self, left_idx, left_count);
        }

        const uint32_t allocated_flag =
            to_commit ? 0u : WOORT_MEM_CHUNK_ALLOCATED_FLAG;
        _woort_atomic_store_explicit(
            &self->m_count_arr[idx],
            required_pages | allocated_flag,
            WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
        for (uint32_t j = 1; j < required_pages; ++j)
        {
            _woort_atomic_store_explicit(
                &self->m_count_arr[idx + j],
                0,
                WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
        }

        page = _mem_chunk_index_to_page(self, idx);
        if (!to_commit)
        {
            _woort_atomic_store_explicit(
                &page->m_page_just_allocated,
                true,
                WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
        }

        (void)_woort_atomic_fetch_add_explicit(
            &self->m_sequence,
            1,
            WOORT_ATOMIC_MEMORY_ORDER_RELEASE);
    }
    _woort_spinlock_unlock(&self->m_metadata_mx);

    if (!to_commit)
        return page;

    /* One call commits the whole block */
    if (_woort_mem_os_commit_memory(
            page,
            (size_t)required_pages * WOORT_MEM_NORMAL_PAGE_SIZE) != 0)
    {
        WOORT_DEBUG("_woort_mem_os_commit_memory failed");

        /* The reserved block goes back to the free list */
        _woort_spinlock_lock(&self->m_metadata_mx);
        (void)_woort_atomic_fetch_add_explicit(
            &self->m_sequence,
            1,
            WOORT_ATOMIC_MEMORY_ORDER_ACQ_REL);
        _mem_chunk_free_list_insert(self, idx, required_pages);
        (void)_woort_atomic_fetch_add_explicit(
            &self->m_sequence,
            1,
            WOORT_ATOMIC_MEMORY_ORDER_RELEASE);
        _woort_spinlock_unlock(&self->m_metadata_mx);
        return NULL;
    }

    _woort_spinlock_lock(&self->m_metadata_mx);
    {
        memset(self->m_commit_arr + idx, 1, required_pages);

        (void)_woort_atomic_fetch_add_explicit(
            &self->m_sequence,
            1,
            WOORT_ATOMIC_MEMORY_ORDER_ACQ_REL);

        _woort_atomic_store_explicit(
            &self->m_count_arr[idx],
            required_pages | WOORT_MEM_CHUNK_ALLOCATED_FLAG,
            WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
        _woort_atomic_store_explicit(
            &page->m_page_just_allocated,
            true,
            WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

        (void)_woort_atomic_fetch_add_explicit(
            &self->m_sequence,
            1,
            WOORT_ATOMIC_MEMORY_ORDER_RELEASE);
    }
    _woort_spinlock_unlock(&self->m_metadata_mx);
    return page;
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

    _woort_spinlock_init(&self->m_metadata_mx);
    _woort_atomic_init(&self->m_sequence, 0u);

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

    /* The page table and the commit flags start out all zero */
    memset(meta, 0, meta_size);

    self->m_count_arr  = (woort_AtomicUInt32_t*)(meta);
    self->m_free_prev  = (uint32_t*)(meta + u32_bytes);
    self->m_free_next  = (uint32_t*)(meta + u32_bytes * 2);
    self->m_commit_arr = (uint8_t*)(meta + u32_bytes * 3);

    for (size_t i = 0; i < self->m_total_pages; ++i)
    {
        self->m_free_prev[i] = WOORT_MEM_CHUNK_INDEX_NULL;
        self->m_free_next[i] = WOORT_MEM_CHUNK_INDEX_NULL;
    }

    _woort_atomic_store_explicit(
        &self->m_count_arr[0],
        (uint32_t)self->m_total_pages,
        WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
    self->m_free_head = 0;

    return true;
}

void _woort_mem_chunk_deinit(woort_MemChunk_t* self)
{
    free((uint8_t*)self->m_count_arr);
    if (self->m_base)
    {
        if (_woort_mem_os_release_memory(self->m_base, self->m_reserved_size) != 0)
        {
            WOORT_DEBUG("_woort_mem_os_release_memory failed");
            abort();
        }
    }
    _woort_spinlock_deinit(&self->m_metadata_mx);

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

    _woort_spinlock_lock(&self->m_metadata_mx);
    {
        const size_t idx = _mem_chunk_page_to_index(self, page);
        const uint32_t c = _woort_atomic_load_explicit(
            &self->m_count_arr[idx],
            WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

        if (!(c & WOORT_MEM_CHUNK_ALLOCATED_FLAG))
        {
            _woort_spinlock_unlock(&self->m_metadata_mx);
            return;
        }

        const uint32_t block_count = c & WOORT_MEM_CHUNK_COUNT_MASK;

        /* The page table changes from here on: readers retry until the
           sequence is even again. */
        (void)_woort_atomic_fetch_add_explicit(
            &self->m_sequence,
            1,
            WOORT_ATOMIC_MEMORY_ORDER_ACQ_REL);

        for (uint32_t j = 0; j < block_count; ++j)
        {
            _woort_atomic_store_explicit(
                &self->m_count_arr[idx + j],
                0,
                WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
        }

        _woort_atomic_store_explicit(
            &self->m_count_arr[idx],
            block_count,
            WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

        _mem_chunk_free_list_insert(self, (uint32_t)idx, block_count);

        (void)_woort_atomic_fetch_add_explicit(
            &self->m_sequence,
            1,
            WOORT_ATOMIC_MEMORY_ORDER_RELEASE);
    }
    _woort_spinlock_unlock(&self->m_metadata_mx);
}

WOORT_NODISCARD woort_MemPageHead_t* _woort_mem_chunk_validate(
    woort_MemChunk_t* self, const void* ptr)
{
    assert(self->m_base != NULL);

    const uintptr_t addr = (uintptr_t)ptr;
    const uintptr_t base_addr = (uintptr_t)self->m_base;

    if (addr < base_addr || addr >= base_addr + self->m_reserved_size)
        return NULL;

    const size_t idx = (addr - base_addr) / WOORT_MEM_NORMAL_PAGE_SIZE;

    /* Every fuzzy mark of the runtime comes through here, from every thread
       at once, so this takes no lock: the page table is read as it lies and
       read again when a writer changed it in the meantime. */
    for (;;)
    {
        const uint32_t sequence = _woort_atomic_load_explicit(
            &self->m_sequence,
            WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE);

        if ((sequence & 1u) == 0)
        {
            woort_MemPageHead_t* page = NULL;

            size_t head_idx = idx;
            while (_woort_atomic_load_explicit(
                    &self->m_count_arr[head_idx],
                    WOORT_ATOMIC_MEMORY_ORDER_RELAXED) == 0)
            {
                if (head_idx == 0)
                    break;
                --head_idx;
            }

            const uint32_t c = _woort_atomic_load_explicit(
                &self->m_count_arr[head_idx],
                WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

            if ((c & WOORT_MEM_CHUNK_ALLOCATED_FLAG) != 0
                && idx < head_idx + (c & WOORT_MEM_CHUNK_COUNT_MASK))
            {
                page = _mem_chunk_index_to_page(self, head_idx);
            }

            _woort_atomic_thread_fence(WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE);

            /* The table did not change while it was read: the page holds */
            if (sequence == _woort_atomic_load_explicit(
                    &self->m_sequence,
                    WOORT_ATOMIC_MEMORY_ORDER_RELAXED))
                return page;
        }

        _woort_spin_loop_hint();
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
