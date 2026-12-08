/*
woort_mem_thread_context.c
*/

#include "woort_mem_thread_context.h"
#include "woort_mem_global_context.h"
#include "woort_mem_gc.h"
#include "woort_threads.h"

void _woort_mem_thread_context_init(woort_mem_ThreadContext** pself)
{
    woort_mem_ThreadContext* const self = *pself;

    _woort_mem_tpc_init(
        &self->m_thread_page_collection,
        &g_woort_mem_global_context.m_gpc);

    self->m_this_tls_storage_ptr = pself;
    self->m_is_gc_worker_context = false;

    if (g_woort_mem_gc != NULL)
        self->m_gc_marking_context =
        _woort_mem_gc_fetch_thread_worker(g_woort_mem_gc);
    else
        self->m_gc_marking_context = NULL;

    _woort_mem_global_context_thread_entries_insert(self);
}

void _woort_mem_thread_context_deinit(woort_mem_ThreadContext* self)
{
    _woort_mem_global_context_thread_entries_remove(self);

    _woort_mem_tpc_shutdown_manually(&self->m_thread_page_collection);
}

static WOORT_THREAD_LOCAL woort_mem_ThreadContext t_woort_mem_thread_context;
static WOORT_THREAD_LOCAL woort_mem_ThreadContext* t_woort_mem_thread_context_inited = NULL;

WOORT_NODISCARD woort_mem_ThreadContext* _woort_mem_get_thread_context(void)
{
    woort_mem_ThreadContext* const tls_ctx = t_woort_mem_thread_context_inited;
    if (tls_ctx == NULL)
    {
        t_woort_mem_thread_context_inited = &t_woort_mem_thread_context;
        _woort_mem_thread_context_init(&t_woort_mem_thread_context_inited);

        _woort_mem_thread_guard_touch();

        return t_woort_mem_thread_context_inited;
    }
    return tls_ctx;
}

void _woort_mem_thread_context_on_exit(void)
{
    woort_mem_ThreadContext* const tls_ctx = t_woort_mem_thread_context_inited;
    if (tls_ctx != NULL)
    {
        _woort_mem_thread_context_deinit(tls_ctx);
        t_woort_mem_thread_context_inited = NULL;
    }
}
