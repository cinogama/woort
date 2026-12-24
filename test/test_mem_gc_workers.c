/*
test_mem_gc_workers.c

A collector with several GC workers, made by the test before the runtime
starts: the runtime's collector takes one worker per eight logical
processors, so below sixteen it has a single one and no two workers meet.

A worker thread's context names the worker whose thread it is before it
enters the thread table. The collector walks that table at the end of its
construction and hands a marking worker to every thread that is not a worker
itself; a context that entered the table as an ordinary one and turned into
a worker's afterwards could be handed another worker there, and its thread
would then push into that worker's work list without the lock.

Checked: the contexts of the worker threads name the workers, each once.
*/

#ifdef WOORT_STATIC_LIB

/* 混含内部头（woort_mem_gc.h）需要完整版 woort_Value，
   与库内编译单元一致地声明 WOORT_IMPL；静态库下 WOORT_API 为空，链接不受影响 */
#define WOORT_IMPL 1

#include "woort.h"

#include "woort_hashmap.h"
#include "woort_mem.h"
#include "woort_mem_gc.h"
#include "woort_mem_global_context.h"
#include "woort_mem_thread_context.h"
#include "woort_spin.h"
#include "woort_threads.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

enum
{
    WORKERS = 4,

    /* No more than a few pages are allocated here */
    RESERVED_SIZE = 4 * 1024 * 1024,

    /* Gives up after this long, so that a collector that no longer behaves
       as this test expects fails visibly instead of hanging the suite */
    WAIT_LIMIT_MS = 10000,
};

static void _noop(void) {}

static void _ignore_unit(void* unit)
{
    (void)unit;
}

/* The runtime sets g_woort_mem_gc once its collector is made, and allocation
   and the trigger read it: the collector made here stands in for it until it
   is dropped. */
WOORT_NODISCARD static /* OPTIONAL */ woort_MemGC_t* _make_collector(
    woort_mem_MarkCallback mark_callback)
{
    if (!_woort_mem_global_context_init(RESERVED_SIZE))
        return NULL;

    g_woort_mem_gc = _woort_mem_gc_create(
        WORKERS,
        &_noop, &_noop, &_noop,
        mark_callback, &_ignore_unit,
        &_noop, &_noop);

    if (g_woort_mem_gc == NULL)
        _woort_mem_global_context_deinit();

    return g_woort_mem_gc;
}

static void _drop_collector(void)
{
    _woort_mem_gc_destroy(g_woort_mem_gc);
    g_woort_mem_gc = NULL;

    _woort_mem_global_context_deinit();
}

typedef struct _woort_WorkerOwners_t
{
    /* The marking worker named by the context of each worker thread */
    const woort_MemGCWorker_t* m_named[WORKERS];
    size_t                     m_count;
} _woort_WorkerOwners_t;

WOORT_NODISCARD static bool _collect_worker_owner(
    const void* key, void* value, void* user_data)
{
    (void)value;
    const woort_MemThreadContext_t* const thread_ctx =
        *(woort_MemThreadContext_t* const*)key;
    _woort_WorkerOwners_t* const owners =
        (_woort_WorkerOwners_t*)user_data;

    if (thread_ctx->m_is_gc_worker_context)
    {
        assert(owners->m_count < WORKERS);
        owners->m_named[owners->m_count] = thread_ctx->m_gc_marking_context;
        ++owners->m_count;
    }

    return true;
}

/* Collects what the worker threads' contexts name, and tells whether every
   worker thread has put its context into the table */
WOORT_NODISCARD static bool _worker_contexts_collected(
    _woort_WorkerOwners_t* owners)
{
    owners->m_count = 0;

    _woort_spinlock_lock(&g_woort_mem_global_context.m_thread_entries_mx);
    (void)_woort_hashmap_foreach(
        &g_woort_mem_global_context.m_thread_entries,
        &_collect_worker_owner,
        owners);
    _woort_spinlock_unlock(&g_woort_mem_global_context.m_thread_entries_mx);

    return owners->m_count == WORKERS;
}

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    int failed = 0;

    if (_make_collector(&_ignore_unit) == NULL)
    {
        printf("test_mem_gc_workers: FAILED (collector)\n");
        return 1;
    }

    /* A worker thread that has not run yet has no context in the table */
    static _woort_WorkerOwners_t s_owners;
    bool collected = false;
    for (int waited = 0; waited < WAIT_LIMIT_MS && !collected; ++waited)
    {
        collected = _worker_contexts_collected(&s_owners);
        if (!collected)
            _woort_thread_sleep_ms(1);
    }

    if (!collected)
    {
        printf("  [FAIL] not every worker thread put its context into the "
               "table: %zu of %d.\n",
               s_owners.m_count, WORKERS);
        failed = 1;
    }

    for (size_t worker = 0; worker < WORKERS; ++worker)
    {
        const woort_MemGCWorker_t* const expected =
            &g_woort_mem_gc->m_gc_worker_threads[worker];
        size_t naming = 0;

        for (size_t i = 0; i < s_owners.m_count; ++i)
        {
            if (s_owners.m_named[i] == expected)
                ++naming;
        }

        if (collected && naming != 1)
        {
            printf("  [FAIL] %zu worker threads name worker %zu, "
                   "expected 1.\n",
                   naming, worker);
            failed = 1;
        }
    }

    _drop_collector();

    printf("checks done (failed=%d).\n", failed);
    fflush(stdout);

    /* The runtime starts on the memory layer the collector above used */
    woort_init(0, NULL);
    woort_shutdown();

    if (failed == 0)
        printf("test_mem_gc_workers: PASS\n");
    else
        printf("test_mem_gc_workers: FAILED\n");
    return failed;
}

#else

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;
}

#endif
