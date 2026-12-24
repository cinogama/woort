#pragma once

/*
woort_mem_thread_context.h
Per-thread allocator context. Lazily initialized via TLS.
*/

#include "woort_mem_thread_page_collection.h"

#include <stdbool.h>

struct woort_MemGCWorker_t;

typedef struct woort_MemThreadContext_t
{
    woort_MemThreadPageCollection_t m_thread_page_collection;
    struct woort_MemThreadContext_t** m_this_tls_storage_ptr;

    /* OPTIONAL */ struct woort_MemGCWorker_t* m_gc_marking_context;
    bool m_is_gc_worker_context;

} woort_MemThreadContext_t;

void _woort_mem_thread_context_init(
    woort_MemThreadContext_t** pself,
    /* OPTIONAL */ struct woort_MemGCWorker_t* gc_worker);
void _woort_mem_thread_context_deinit(woort_MemThreadContext_t* self);

/*
 * Returns the current thread's ThreadContext, initializing it lazily
 * on first call. The C++ thread_guard ensures _woort_mem_thread_context_on_exit
 * is invoked at thread exit.
 *
 * gc_worker is the GC worker whose thread this is, NULL for every other
 * thread. The context carries that from its beginning: the collector goes
 * through the thread table at the end of its construction, and a context that
 * entered the table as an ordinary one could be handed another worker there.
 */
WOORT_NODISCARD woort_MemThreadContext_t* _woort_mem_get_thread_context(
    /* OPTIONAL */ struct woort_MemGCWorker_t* gc_worker);

/* Called by the C++ thread_guard destructor at thread exit. */
void _woort_mem_thread_context_on_exit(void);

/* Touches the C++ thread_local guard to ensure its destructor runs. */
void _woort_mem_thread_guard_touch(void);
