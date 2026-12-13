/*
woort_mem_global_context.c
*/

#include "woort_mem_global_context.h"
#include "woort_mem_thread_context.h"
#include "woort_util.h"

#include <stdlib.h>
#include <assert.h>

woort_MemGlobalContext_t g_woort_mem_global_context;

void _woort_mem_global_context_thread_entries_insert(
    const woort_MemThreadContext_t* ctx)
{
    _woort_spinlock_lock(
        &g_woort_mem_global_context.m_thread_entries_mx);
    {
        (void)_woort_hashmap_insert(
            &g_woort_mem_global_context.m_thread_entries,
            &ctx, NULL);
    }
    _woort_spinlock_unlock(
        &g_woort_mem_global_context.m_thread_entries_mx);
}

void _woort_mem_global_context_thread_entries_remove(
    const woort_MemThreadContext_t* ctx)
{
    _woort_spinlock_lock(
        &g_woort_mem_global_context.m_thread_entries_mx);
    {
        (void)_woort_hashmap_remove(
            &g_woort_mem_global_context.m_thread_entries,
            &ctx);
    }
    _woort_spinlock_unlock(
        &g_woort_mem_global_context.m_thread_entries_mx);
}

typedef struct _woort_MemInitTeCtx_t
{
    woort_MemGlobalPageCollection_t* m_gpc;
} _woort_MemInitTeCtx_t;

WOORT_NODISCARD static bool _mem_init_te_callback(
    const void* key, void* value, void* user_data)
{
    (void)value;
    woort_MemThreadContext_t* thread_ctx =
        *(woort_MemThreadContext_t* const*)key;
    _woort_MemInitTeCtx_t* ctx =
        (_woort_MemInitTeCtx_t*)user_data;

    _woort_mem_tpc_init_manually(
        &thread_ctx->m_thread_page_collection,
        ctx->m_gpc);
    return true;
}

typedef struct _woort_MemShutdownTeCtx_t
{
    int m_unused;
} _woort_MemShutdownTeCtx_t;

WOORT_NODISCARD static bool _mem_shutdown_te_callback(
    const void* key, void* value, void* user_data)
{
    (void)value;
    (void)user_data;
    woort_MemThreadContext_t* thread_ctx =
        *(woort_MemThreadContext_t* const*)key;

    _woort_mem_tpc_shutdown_manually(
        &thread_ctx->m_thread_page_collection);

    /* reset tls ptr when global shutdown. */
    *thread_ctx->m_this_tls_storage_ptr = NULL;

    return true;
}

WOORT_NODISCARD bool _woort_mem_global_context_init(size_t reserved_chunk_size)
{
    assert(NULL == _woort_atomic_load_explicit(
        &g_woort_mem_global_context.m_all_page_list,
        WOORT_ATOMIC_MEMORY_ORDER_RELAXED));

    if (!_woort_mem_chunk_init(
        &g_woort_mem_global_context.m_chunk, reserved_chunk_size))
    {
        _woort_mem_chunk_deinit(&g_woort_mem_global_context.m_chunk);
        return false;
    }

    _woort_mem_gpc_init(
        &g_woort_mem_global_context.m_gpc,
        &g_woort_mem_global_context.m_chunk);

    _woort_spinlock_init(&g_woort_mem_global_context.m_thread_entries_mx);
    _woort_hashmap_init(
        &g_woort_mem_global_context.m_thread_entries,
        sizeof(woort_MemThreadContext_t*),
        0,
        _woort_util_ptr_hash,
        _woort_util_ptr_equal);

    return true;
}

void _woort_mem_global_context_deinit(void)
{
    _woort_spinlock_lock(
        &g_woort_mem_global_context.m_thread_entries_mx);
    {
        _woort_MemShutdownTeCtx_t ctx = { .m_unused = 0 };
        (void)_woort_hashmap_foreach(
            &g_woort_mem_global_context.m_thread_entries,
            _mem_shutdown_te_callback,
            &ctx);
    }
    _woort_spinlock_unlock(
        &g_woort_mem_global_context.m_thread_entries_mx);

    _woort_mem_gpc_deinit(&g_woort_mem_global_context.m_gpc);
    _woort_mem_chunk_deinit(&g_woort_mem_global_context.m_chunk);

    _woort_atomic_store_explicit(
        &g_woort_mem_global_context.m_all_page_list,
        NULL,
        WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

    _woort_hashmap_deinit(
        &g_woort_mem_global_context.m_thread_entries);
    _woort_spinlock_deinit(
        &g_woort_mem_global_context.m_thread_entries_mx);
}

void _woort_mem_global_context_add_new_page_into_chain(
    woort_MemPageHead_t* page)
{
    assert(_woort_atomic_load_explicit(
        &page->m_page_just_allocated,
        WOORT_ATOMIC_MEMORY_ORDER_RELAXED));

    _woort_atomic_store_explicit(
        &page->m_page_just_allocated,
        false,
        WOORT_ATOMIC_MEMORY_ORDER_RELEASE);

    _woort_mem_global_context_add_page_back_to_into_chain(page);
}

void _woort_mem_global_context_add_page_back_to_into_chain(
    woort_MemPageHead_t* page)
{
    void* expected = _woort_atomic_load_explicit(
        &g_woort_mem_global_context.m_all_page_list,
        WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

    page->m_next_page = (woort_MemPageHead_t*)expected;

    while (!_woort_atomic_compare_exchange_weak_explicit(
        &g_woort_mem_global_context.m_all_page_list,
        &expected,
        page,
        WOORT_ATOMIC_MEMORY_ORDER_RELEASE,
        WOORT_ATOMIC_MEMORY_ORDER_RELAXED))
    {
        page->m_next_page = (woort_MemPageHead_t*)expected;
    }
}

WOORT_NODISCARD woort_MemPageHead_t* _woort_mem_global_context_allocate_huge_page(
    size_t size)
{
    return _woort_mem_chunk_allocate_huge_page(
        &g_woort_mem_global_context.m_chunk, size);
}
