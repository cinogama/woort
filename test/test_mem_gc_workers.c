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

The collector then runs rounds in which every worker meets the same
long-lived units through a root of its own. A unit goes gray once a round,
so its mark callback runs exactly once in each round, whatever the workers
read of it and when: a marker that met a unit before another one took it
gray must not take it gray again once it has been scanned. Whether a marker
is delayed between reading a unit and making it gray is up to the machine,
so there are many rounds: one that compares the life it read with the life
it finds, and nothing else, is caught by them in most runs.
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
#include <string.h>

enum
{
    WORKERS = 4,

    /* A page or two is all that is allocated here */
    RESERVED_SIZE = 4 * 1024 * 1024,

    /* Gives up after this long, so that a collector that no longer behaves
       as this test expects fails visibly instead of hanging the suite */
    WAIT_LIMIT_MS = 10000,

    /* Units that every worker meets in every round, one root per worker
       holding all of them */
    SHARED = 64,
    HOLDERS = WORKERS,
    ROUNDS = 3000,
};

static void _noop(void) {}

static void _ignore_unit(void* unit)
{
    (void)unit;
}

/* How often the mark callback of each shared unit has run */
static woort_AtomicUInt32_t s_shared_mark_runs[SHARED];

static void _count_shared_mark(void* unit)
{
    const size_t index = *(const size_t*)unit;
    (void)_woort_atomic_fetch_add_explicit(
        &s_shared_mark_runs[index], 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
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

WOORT_NODISCARD static bool _shared_units_marked_once_a_round(void)
{
    /* Each shared unit carries its own number, by which the mark callback
       counts */
    void* shared[SHARED] = { NULL };
    bool ok = true;
    for (size_t i = 0; i < SHARED && ok; ++i)
    {
        shared[i] = _woort_mem_allocate_begin(sizeof(size_t));
        if (shared[i] == NULL)
        {
            printf("  [FAIL] allocation of shared unit %zu.\n", i);
            ok = false;
        }
        else
        {
            *(size_t*)shared[i] = i;
            _woort_mem_allocate_end(
                shared[i],
                WOORT_MEM_ATTRIB_NEED_SWEEP | WOORT_MEM_ATTRIB_MARK_CALLBACK);
            _woort_atomic_init(&s_shared_mark_runs[i], 0);
        }
    }

    /* The roots are handed out to the workers in turn, one each; the
       references are written before a root is visible to the collector */
    void* holders[HOLDERS] = { NULL };
    for (size_t i = 0; i < HOLDERS && ok; ++i)
    {
        holders[i] = _woort_mem_allocate_begin(SHARED * sizeof(void*));
        if (holders[i] == NULL)
        {
            printf("  [FAIL] allocation of holder %zu.\n", i);
            ok = false;
        }
        else
        {
            /* The automatic scan reads the whole unit, so the slots past the
               references must be readable as well */
            memset(
                holders[i],
                0,
                _woort_mem_get_capacity_of_addr_head(holders[i]));
            memcpy(holders[i], shared, sizeof(shared));
            _woort_mem_allocate_end_as_root(
                holders[i],
                WOORT_MEM_ATTRIB_NEED_SWEEP | WOORT_MEM_ATTRIB_AUTO_MARK);
        }
    }

    for (int round = 0; ok && round < ROUNDS; ++round)
    {
        _woort_mem_trigger_gc(false);

        for (size_t i = 0; i < SHARED; ++i)
        {
            const uint32_t runs = _woort_atomic_load_explicit(
                &s_shared_mark_runs[i], WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
            if (runs != (uint32_t)round + 1)
            {
                printf("  [FAIL] after round %d the mark callback of shared "
                       "unit %zu had run %u times in all, expected %d.\n",
                       round + 1, i, runs, round + 1);
                ok = false;
                break;
            }
        }
    }

    /* The holders are no longer roots; the collector is dropped as a whole
       afterwards, so the units need no reclamation of their own */
    for (size_t i = 0; i < HOLDERS; ++i)
    {
        if (holders[i] != NULL)
            _woort_mem_remove_from_root_set(holders[i]);
    }
    return ok;
}

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    int failed = 0;

    if (_make_collector(&_count_shared_mark) == NULL)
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

    if (!_shared_units_marked_once_a_round())
        failed = 1;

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
