/*
woort_mem_gc.c
*/

#include "woort_mem_gc.h"
#include "woort_mem_global_context.h"
#include "woort_mem_thread_context.h"
#include "woort_mem.h"
#include "woort_platform.h"
#include "woort_log.h"
#include "woort_util.h"

#include <stdlib.h>
#include <string.h>
#include <assert.h>

#if defined(WOORT_PLATFORM_OS_WINDOWS)
#   define WIN32_LEAN_AND_MEAN
#   include <windows.h>
#elif defined(WOORT_PLATFORM_OS_POSIX)
#   include <time.h>
#   include <unistd.h>
#endif

uint8_t g_woort_mem_gc_marking_round_counter = 0;
bool    g_woort_mem_gc_marking_state_flag = false;
size_t  g_woort_mem_gc_memory_size_after_last_round_sweep = 0;

woort_MemGC_t* g_woort_mem_gc = NULL;

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

WOORT_NODISCARD static size_t _mem_hardware_concurrency(void)
{
#if defined(WOORT_PLATFORM_OS_WINDOWS)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (size_t)si.dwNumberOfProcessors;
#elif defined(WOORT_PLATFORM_OS_POSIX)
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (size_t)n : 1;
#else
    return 1;
#endif
}

WOORT_NODISCARD static uint64_t _mem_monotonic_ms(void)
{
#if defined(WOORT_PLATFORM_OS_WINDOWS)
    static LARGE_INTEGER freq = { 0 };
    if (freq.QuadPart == 0)
        QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (uint64_t)(now.QuadPart * 1000 / freq.QuadPart);
#elif defined(WOORT_PLATFORM_OS_POSIX)
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
#else
    return 0;
#endif
}

WOORT_NODISCARD static size_t _mem_default_gc_worker_count(void)
{
    const size_t count = _mem_hardware_concurrency() / 8;
    return count == 0 ? 1 : count;
}

/* ============================================================ */
/* GC synchronization primitives                                 */
/* ============================================================ */

static void _mem_gc_launch_worker_and_wait_until_done(
    woort_MemGC_t* self, woort_MemWorkerThresholdState_t expected_state)
{
    _woort_mutex_lock(self->m_gc_worker_threshold_mx);
    self->m_gc_worker_threshold_finish_counter = 0;
    self->m_gc_worker_threshold_launch_state = expected_state;
    _woort_condition_variable_broadcast(self->m_gc_worker_threshold_cv);

    while (self->m_gc_worker_count
        != self->m_gc_worker_threshold_finish_counter)
    {
        _woort_condition_variable_wait(
            self->m_gc_worker_threshold_cv,
            self->m_gc_worker_threshold_mx);
    }
    _woort_mutex_unlock(self->m_gc_worker_threshold_mx);
}

static void _mem_gc_wait_for_worker_launch(
    woort_MemGC_t* self, woort_MemWorkerThresholdState_t expected_state)
{
    _woort_mutex_lock(self->m_gc_worker_threshold_mx);
    while (expected_state != self->m_gc_worker_threshold_launch_state)
    {
        _woort_condition_variable_wait(
            self->m_gc_worker_threshold_cv,
            self->m_gc_worker_threshold_mx);
    }
    _woort_mutex_unlock(self->m_gc_worker_threshold_mx);
}

WOORT_NODISCARD static bool _mem_gc_wait_for_worker_launch_or_shutdown(
    woort_MemGC_t* self, woort_MemWorkerThresholdState_t expected_state)
{
    _woort_mutex_lock(self->m_gc_worker_threshold_mx);
    while (expected_state != self->m_gc_worker_threshold_launch_state
        && !_woort_atomic_load_explicit(
            &self->m_worker_shutdown,
            WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE))
    {
        _woort_condition_variable_wait(
            self->m_gc_worker_threshold_cv,
            self->m_gc_worker_threshold_mx);
    }
    _woort_mutex_unlock(self->m_gc_worker_threshold_mx);

    return !_woort_atomic_load_explicit(
        &self->m_worker_shutdown,
        WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE);
}

static void _mem_gc_signal_worker_shutdown(woort_MemGC_t* self)
{
    _woort_mutex_lock(self->m_gc_worker_threshold_mx);
    _woort_mutex_unlock(self->m_gc_worker_threshold_mx);
    _woort_condition_variable_broadcast(self->m_gc_worker_threshold_cv);
}

static void _mem_gc_worker_done_and_notify(woort_MemGC_t* self)
{
    _woort_mutex_lock(self->m_gc_worker_threshold_mx);
    {
        if (++self->m_gc_worker_threshold_finish_counter
            == self->m_gc_worker_count)
        {
            _woort_condition_variable_broadcast(
                self->m_gc_worker_threshold_cv);
        }
    }
    _woort_mutex_unlock(self->m_gc_worker_threshold_mx);
}

/* ============================================================ */
/* GC root set + marking                                         */
/* ============================================================ */

void _woort_mem_gc_register_root_unit_head(
    woort_MemGC_t* self, const woort_MemUnitHead_t* unit_head)
{
    _woort_spinlock_lock(&self->m_root_gc_unit_set_mx);
    (void)_woort_hashmap_insert(&self->m_root_gc_unit_set, &unit_head, NULL);
    _woort_spinlock_unlock(&self->m_root_gc_unit_set_mx);
}

void _woort_mem_gc_unregister_root_unit_head(
    woort_MemGC_t* self, const woort_MemUnitHead_t* unit_head)
{
    _woort_spinlock_lock(&self->m_root_gc_unit_set_mx);
    (void)_woort_hashmap_remove(&self->m_root_gc_unit_set, &unit_head);
    _woort_spinlock_unlock(&self->m_root_gc_unit_set_mx);
}

/* Makes the unit gray for the current marking round and tells whether it was
   this call that did so. */
WOORT_NODISCARD static bool _mem_gc_turn_unit_gray(woort_MemUnitHead_t* unit_head)
{
    const uint16_t state = _woort_atomic_load_explicit(
        &unit_head->m_mark_state,
        WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE);
    const woort_MemUnitLife_t life = WOORT_MEM_UNIT_STATE_LIFE(state);
    const uint8_t round = g_woort_mem_gc_marking_round_counter;

    if (life == WOORT_MEM_UNIT_LIFE_SELF_MARKED)
    {
        /* gray already: it sits in a queue and is scanned in this round */
        return false;
    }

    if (life == WOORT_MEM_UNIT_LIFE_FULL_MARKED)
    {
        if (WOORT_MEM_UNIT_STATE_ROUND(state) == round)
            return false;   /* marked in this round already */
    }
    else if (life != WOORT_MEM_UNIT_LIFE_UNMARKED)
    {
        return false;   /* released, or still being built */
    }

    /* The round arrives with the life: a marker that read the unit before
       another one took it gray finds the word changed once that one's scan
       is over, and does not take it gray a second time. */
    uint16_t expected = state;
    return _woort_atomic_compare_exchange_strong_explicit(
        &unit_head->m_mark_state, &expected,
        WOORT_MEM_UNIT_STATE(WOORT_MEM_UNIT_LIFE_SELF_MARKED, round),
        WOORT_ATOMIC_MEMORY_ORDER_RELEASE,
        WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
}

void _woort_mem_gc_mark_root_unit_to_gray(
    woort_MemGC_t* self, woort_MemUnitHead_t* unit_head)
{
    if (_mem_gc_turn_unit_gray(unit_head))
    {
        assert(g_woort_mem_gc_marking_state_flag);

        const size_t assigned_worker_id =
            _woort_atomic_fetch_add_explicit(
                &self->m_gc_assigned_thread_idx,
                1,
                WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

        woort_MemGCWorker_t* worker =
            &self->m_gc_worker_threads[
                assigned_worker_id % self->m_gc_worker_count];

        _woort_spinlock_lock(&worker->m_local_work_spin_for_root);
        if (!_woort_vector_push_back(&worker->m_local_work, 1, &unit_head))
        {
            WOORT_DEBUG("_woort_vector_push_back failed for GC root mark");
            abort();
        }
        _woort_spinlock_unlock(&worker->m_local_work_spin_for_root);
    }
}

WOORT_NODISCARD woort_MemGCWorker_t* _woort_mem_gc_fetch_thread_worker(woort_MemGC_t* self)
{
    const size_t assigned_worker_id =
        _woort_atomic_fetch_add_explicit(
            &self->m_gc_assigned_thread_idx,
            1,
            WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

    return &self->m_gc_worker_threads[
        assigned_worker_id % self->m_gc_worker_count];
}

void _woort_mem_gc_trigger_gc(woort_MemGC_t* self, bool async)
{
    if (async)
    {
        _woort_atomic_store_explicit(
            &self->m_force_trigger_gc, true,
            WOORT_ATOMIC_MEMORY_ORDER_RELEASE);
        _woort_condition_variable_signal(self->m_trigger_cv);
    }
    else
    {
        const size_t prev_count = _woort_atomic_load_explicit(
            &self->m_gc_cycle_count,
            WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE);

        _woort_atomic_store_explicit(
            &self->m_force_trigger_gc, true,
            WOORT_ATOMIC_MEMORY_ORDER_RELEASE);
        _woort_condition_variable_signal(self->m_trigger_cv);

        _woort_mutex_lock(self->m_trigger_mx);
        while (_woort_atomic_load_explicit(
            &self->m_gc_cycle_count,
            WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE)
            <= prev_count
            && !_woort_atomic_load_explicit(
                &self->m_shutdown,
                WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE))
        {
            _woort_condition_variable_wait(
                self->m_trigger_cv, self->m_trigger_mx);
        }
        _woort_mutex_unlock(self->m_trigger_mx);
    }
}

/* ============================================================ */
/* GCWorker                                                      */
/* ============================================================ */

void _woort_mem_gcworker_mark_unit_to_gray(
    woort_MemGCWorker_t* self,
    woort_MemUnitHead_t* unit_head,
    bool from_worker_thread)
{
    /* A unit is met through every reference to it but goes gray once: for the
       rest a plain load answers, while the compare-exchange would take the
       line for writing even when it fails. */
    if (_mem_gc_turn_unit_gray(unit_head))
    {
        if (from_worker_thread)
        {
            if (!_woort_vector_push_back(&self->m_local_work, 1, &unit_head))
            {
                WOORT_DEBUG("_woort_vector_push_back failed for GC worker mark");
                abort();
            }
        }
        else
        {
            while (!_woort_mem_mpsc_try_enqueue(
                &self->m_gray_queue, unit_head))
            {
                if (!_woort_atomic_load_explicit(
                    &self->m_is_draining,
                    WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE))
                {
                    _woort_spinlock_lock(&self->m_local_work_spin_for_root);
                    if (!_woort_atomic_load_explicit(
                        &self->m_is_draining,
                        WOORT_ATOMIC_MEMORY_ORDER_RELAXED))
                    {
                        if (!_woort_vector_push_back(
                            &self->m_local_work, 1, &unit_head))
                        {
                            WOORT_DEBUG(
                                "_woort_vector_push_back failed "
                                "for GC worker fallback mark");
                            abort();
                        }
                        _woort_spinlock_unlock(
                            &self->m_local_work_spin_for_root);
                        break;
                    }
                    _woort_spinlock_unlock(
                        &self->m_local_work_spin_for_root);
                }
            }
        }
    }
}

WOORT_NODISCARD static bool _mem_gcworker_check_and_free_unmarked_unit(
    woort_MemGCWorker_t* self,
    woort_MemUnitHead_t* unit, const woort_MemPageHead_t* page_may_null)
{
    const uint16_t state = _woort_atomic_load_explicit(
        &unit->m_mark_state, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
    const woort_MemUnitLife_t life = WOORT_MEM_UNIT_STATE_LIFE(state);

    if (life == WOORT_MEM_UNIT_LIFE_RELEASED)
        return false;

    if (life == WOORT_MEM_UNIT_LIFE_PENDING)
        return true;

    /* A unit keeps the mark of the round that marked it, so the mark of an
       earlier round is met here as well and counts as no mark. */
    const bool marked_this_round =
        (life == WOORT_MEM_UNIT_LIFE_SELF_MARKED
            || life == WOORT_MEM_UNIT_LIFE_FULL_MARKED)
        && WOORT_MEM_UNIT_STATE_ROUND(state)
            == g_woort_mem_gc_marking_round_counter;

    const bool allocated_since_last_sweep =
        unit->m_alloc_cycle == (uint16_t)_woort_atomic_load_explicit(
            &g_woort_mem_gc->m_gc_cycle_count,
            WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

    if (!marked_this_round
        && (!allocated_since_last_sweep
            || unit->m_timing != g_woort_mem_gc_marking_round_counter)
        && 0 != (unit->m_attribute & WOORT_MEM_ATTRIB_NEED_SWEEP))
    {
        if (unit->m_attribute & WOORT_MEM_ATTRIB_FREE_CALLBACK)
            self->m_gc_ctx->m_user_free_callback(unit + 1);

        _woort_mem_unit_set_life(
            unit, WOORT_MEM_UNIT_LIFE_RELEASED);

        if (page_may_null != NULL)
            _woort_mem_drop_freed_unit_into_page(page_may_null, unit);

        return false;
    }

    /* A gray that is still here at the sweep was parked by a write barrier of
       a thread outside the GC scope, after the final mark had drained the
       queues. A new unit may have been grayed by one; in any other unit that
       is a late mark, which the collector stops here in Debug on purpose. */
    assert(life != WOORT_MEM_UNIT_LIFE_SELF_MARKED
        /* Might be new unit, it has been self-marked by write-barrier. */
        || allocated_since_last_sweep);

    /* Nothing is written to a survivor: it keeps the mark of this round. */
    return true;
}

static void _mem_gcworker_sweep_units_in_page(
    woort_MemGCWorker_t* self, woort_MemPageHead_t* page)
{
    bool drop_page = false;
    assert(!_woort_atomic_load_explicit(
        &page->m_page_just_allocated,
        WOORT_ATOMIC_MEMORY_ORDER_RELAXED));

    if (page->m_page_count_if_huge == 0)
    {
        woort_MemPageUnitAlloc_t* const page_alloc_head =
            (woort_MemPageUnitAlloc_t*)(page + 1);

        const size_t unit_size_with_head =
            page_alloc_head->m_unit_size_in_page
            + sizeof(woort_MemUnitHead_t);

        char* unit_storage =
            (char*)(page_alloc_head + 1);

        const size_t unit_count =
            (WOORT_MEM_NORMAL_PAGE_SIZE
                - sizeof(woort_MemPageHead_t)
                - sizeof(woort_MemPageUnitAlloc_t))
            / unit_size_with_head;

        bool has_survivor = false, has_free_space = false;

        const bool current_running_out =
            (bool)_woort_atomic_load_explicit(
                &page_alloc_head->m_run_out,
                WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE);

        for (size_t i = 0; i < unit_count; ++i)
        {
            woort_MemUnitHead_t* unit =
                (woort_MemUnitHead_t*)(
                    unit_storage + i * unit_size_with_head);

            if (_woort_mem_unit_get_life(unit) == WOORT_MEM_UNIT_LIFE_RELEASED)
                continue;

            if (_mem_gcworker_check_and_free_unmarked_unit(
                self, unit, page))
            {
                has_survivor = true;
                self->m_alive_memory_size_counter += unit_size_with_head;
            }
            else
                has_free_space = true;
        }

        if (current_running_out && has_free_space)
        {
            if (!has_survivor)
                drop_page = true;
            else
            {
                _woort_atomic_store_explicit(
                    &page_alloc_head->m_run_out,
                    0,
                    WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

                _woort_mem_gpc_return_page(
                    &g_woort_mem_global_context.m_gpc,
                    page,
                    _woort_mem_eval_group_by_small_unit_size(
                        page_alloc_head->m_unit_size_in_page));
            }
        }

        if (has_survivor)
        {
            self->m_alive_memory_size_counter +=
                sizeof(woort_MemPageHead_t)
                + sizeof(woort_MemPageUnitAlloc_t);
        }
        else
        {
            if (!current_running_out)
                page_alloc_head->m_mark_as_run_out_in_global_pool = true;
        }
    }
    else
    {
        if (!_mem_gcworker_check_and_free_unmarked_unit(
            self, (woort_MemUnitHead_t*)(page + 1), NULL))
        {
            drop_page = true;
        }
        else
        {
            self->m_alive_memory_size_counter +=
                page->m_page_count_if_huge * WOORT_MEM_NORMAL_PAGE_SIZE;
        }
    }

    if (drop_page)
        _woort_mem_chunk_free_page(
            &g_woort_mem_global_context.m_chunk, page);
    else
        _woort_mem_global_context_add_page_back_to_into_chain(page);
}

static void _mem_gcworker_drain_queue_into_local(
    woort_MemGCWorker_t* self)
{
    const size_t count = _woort_mem_mpsc_drain(
        &self->m_gray_queue,
        self->m_drain_buf, WOORT_MEM_GRAY_QUEUE_CAPACITY);

    if (count != 0)
    {
        for (size_t i = 0; i < count; ++i)
        {
            if (!_woort_vector_push_back(
                &self->m_local_work, 1, &self->m_drain_buf[i]))
            {
                WOORT_DEBUG(
                    "_woort_vector_push_back failed during GC queue drain");
                abort();
            }
        }
    }
}

static void _mem_gcworker_process_gray_units(woort_MemGCWorker_t* self)
{
    _woort_spinlock_lock(&self->m_local_work_spin_for_root);
    _woort_atomic_store_explicit(
        &self->m_is_draining, true, WOORT_ATOMIC_MEMORY_ORDER_RELEASE);
    _woort_spinlock_unlock(&self->m_local_work_spin_for_root);

    while (true)
    {
        if (_woort_vector_size(&self->m_local_work) == 0)
            _mem_gcworker_drain_queue_into_local(self);

        if (_woort_vector_size(&self->m_local_work) == 0)
        {
            _woort_atomic_store_explicit(
                &self->m_is_draining,
                false,
                WOORT_ATOMIC_MEMORY_ORDER_RELEASE);
            return;
        }

        woort_MemUnitHead_t* const unit =
            *(woort_MemUnitHead_t**)_woort_vector_at(
                &self->m_local_work, _woort_vector_size(&self->m_local_work) - 1);

        (void)_woort_vector_pop_back(&self->m_local_work);

        assert(WOORT_MEM_UNIT_LIFE_SELF_MARKED
            == _woort_mem_unit_get_life(unit));

        /* A gray parked from an earlier round counts for this one: the markers
           that met it in the meantime left it as it was. The round it is
           scanned in is written with the life when the scan is over. */
        if (unit->m_attribute & WOORT_MEM_ATTRIB_MARK_CALLBACK)
        {
            self->m_gc_ctx->m_user_mark_callback(unit + 1);
        }
        if (unit->m_attribute & WOORT_MEM_ATTRIB_AUTO_MARK)
        {
            const size_t auto_mark_step =
                _woort_mem_unit_get_available_size(unit) / sizeof(void*);

            void** const p = (void**)(unit + 1);
            for (size_t i = 0; i < auto_mark_step; ++i)
                _woort_mem_mark_fuzzy_unit(p[i]);
        }

        _woort_atomic_store_explicit(
            &unit->m_mark_state,
            WOORT_MEM_UNIT_STATE(
                WOORT_MEM_UNIT_LIFE_FULL_MARKED,
                g_woort_mem_gc_marking_round_counter),
            WOORT_ATOMIC_MEMORY_ORDER_RELEASE);
    }
}

static void _mem_gcworker_thread_entry(void* user_data)
{
    woort_MemGCWorker_t* self = (woort_MemGCWorker_t*)user_data;

    (void)_woort_mem_get_thread_context(self);

    self->m_gc_ctx->m_worker_entry_callback();

    do
    {
        if (!_mem_gc_wait_for_worker_launch_or_shutdown(
            self->m_gc_ctx, WOORT_MEM_WORKER_THRESHOLD_PARALLEL_MARK))
        {
            return;
        }
        else
            _mem_gcworker_process_gray_units(self);

        _mem_gc_worker_done_and_notify(self->m_gc_ctx);
        _mem_gc_wait_for_worker_launch(
            self->m_gc_ctx, WOORT_MEM_WORKER_THRESHOLD_FINAL_MARK);
        {
            _mem_gcworker_process_gray_units(self);
        }
        _mem_gc_worker_done_and_notify(self->m_gc_ctx);
        _mem_gc_wait_for_worker_launch(
            self->m_gc_ctx, WOORT_MEM_WORKER_THRESHOLD_SWEEP);
        {
            self->m_alive_memory_size_counter = 0;

            for (woort_MemPageHead_t* page = self->m_sweep_page_list;
                page != NULL;)
            {
                woort_MemPageHead_t* const next_page = page->m_next_page;
                _mem_gcworker_sweep_units_in_page(self, page);
                page = next_page;
            }
        }
        _mem_gc_worker_done_and_notify(self->m_gc_ctx);

    } while (1);
}

static void _mem_gcworker_init(
    woort_MemGCWorker_t* self, woort_MemGC_t* gc_ctx)
{
    self->m_gc_ctx = gc_ctx;
    self->m_sweep_page_list = NULL;
    self->m_alive_memory_size_counter = 0;

    _woort_mem_mpsc_init(&self->m_gray_queue);
    _woort_spinlock_init(&self->m_local_work_spin_for_root);
    _woort_vector_init(&self->m_local_work, sizeof(woort_MemUnitHead_t*));
    _woort_atomic_init(&self->m_is_draining, 0);
    (void)_woort_vector_reserve(
        &self->m_local_work, WOORT_MEM_GRAY_QUEUE_CAPACITY);

    if (!_woort_thread_start(
        _mem_gcworker_thread_entry, self, &self->m_gc_worker_thread))
    {
        WOORT_DEBUG("failed to start GC worker thread");
        abort();
    }
}

static void _mem_gcworker_deinit(
    woort_MemGCWorker_t* self, woort_MemGC_t* gc_ctx)
{
    _mem_gc_signal_worker_shutdown(gc_ctx);
    _woort_thread_join(self->m_gc_worker_thread);

    _woort_vector_deinit(&self->m_local_work);
    _woort_spinlock_deinit(&self->m_local_work_spin_for_root);
}

/* ============================================================ */
/* Root marking callback for main thread                         */
/* ============================================================ */

typedef struct _woort_MemRootMarkCtx_t
{
    woort_MemGC_t* m_gc;
} _woort_MemRootMarkCtx_t;

WOORT_NODISCARD static bool _mem_root_mark_callback(
    const void* key, void* value, void* user_data)
{
    (void)value;
    woort_MemUnitHead_t* root_unit =
        *(woort_MemUnitHead_t* const*)key;
    _woort_MemRootMarkCtx_t* ctx =
        (_woort_MemRootMarkCtx_t*)user_data;

    _woort_mem_gc_mark_root_unit_to_gray(ctx->m_gc, root_unit);
    return true;
}

/* ============================================================ */
/* GC trigger policy                                             */
/* ============================================================ */

/*
The GC main thread starts a concurrent cycle once the bytes allocated
since the previous cycle (m_new_allocated_size_since_last_gc) reach a
size-dependent fraction of the live heap left by the last sweep:

    trigger when:  new_allocated >= max(min_edge, live) / ratio

The ratio shrinks as the heap grows: small heaps collect less eagerly
(frequent cycles on a tiny live set are pure overhead), while large
heaps collect more eagerly (bounding how far the heap may balloon above
its live set). min_edge floors the live size so tiny-live but
allocation-heavy programs do not thrash the collector; its value
(4MB, aligned with Go's minimum heap size) is a compile-time constant.
*/

typedef struct _woort_MemGCTriggerTier_t
{
    size_t m_alive_limit;   /* tier applies when alive <= m_alive_limit */
    size_t m_ratio_den;     /* threshold = alive / m_ratio_den          */
} _woort_MemGCTriggerTier_t;

static const size_t WOORT_MEM_GC_TRIGGER_MIN_EDGE_DEFAULT =
    4ull * 1024 * 1024;

static const _woort_MemGCTriggerTier_t WOORT_MEM_GC_TRIGGER_TIERS[] = {
    { 16ull * 1024 * 1024,   1 },  /* alive <= 16MB  -> 1/1 */
    { 64ull * 1024 * 1024,   2 },  /* alive <= 64MB  -> 1/2 */
    { 256ull * 1024 * 1024,  4 },  /* alive <= 256MB -> 1/4 */
    { SIZE_MAX,              8 },  /* otherwise      -> 1/8 */
};

WOORT_NODISCARD static size_t _mem_gc_compute_trigger_threshold(
    size_t live_bytes, size_t min_edge_bytes)
{
    const size_t alive =
        live_bytes > min_edge_bytes ? live_bytes : min_edge_bytes;

    for (size_t i = 0;
        i < sizeof(WOORT_MEM_GC_TRIGGER_TIERS)
            / sizeof(WOORT_MEM_GC_TRIGGER_TIERS[0]);
        ++i)
    {
        if (alive <= WOORT_MEM_GC_TRIGGER_TIERS[i].m_alive_limit)
            return alive / WOORT_MEM_GC_TRIGGER_TIERS[i].m_ratio_den;
    }

    return alive / 8; /* unreachable: the last tier covers SIZE_MAX */
}

/* ============================================================ */
/* GC main thread                                                */
/* ============================================================ */

static void _mem_gc_main_thread_entry(void* user_data)
{
    woort_MemGC_t* self = (woort_MemGC_t*)user_data;

    self->m_main_entry_callback();

    do
    {
        /* Step 0: Wait with ratio-based early triggering */
        {
            const uint64_t cycle_start = _mem_monotonic_ms();

            while (true)
            {
                {
                    _woort_mutex_lock(self->m_trigger_mx);
                    while (!_woort_atomic_load_explicit(
                        &self->m_force_trigger_gc,
                        WOORT_ATOMIC_MEMORY_ORDER_RELAXED)
                        && !_woort_atomic_load_explicit(
                            &self->m_shutdown,
                            WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE))
                    {
                        if (!_woort_condition_variable_timed_wait(
                            self->m_trigger_cv, self->m_trigger_mx, 100))
                            break;
                    }
                    _woort_mutex_unlock(self->m_trigger_mx);
                }

                if (_woort_atomic_load_explicit(
                    &self->m_shutdown,
                    WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE))
                    return;

                const uint64_t elapsed =
                    _mem_monotonic_ms() - cycle_start;
                if (elapsed >= 10000)
                    break;

                if (_woort_atomic_load_explicit(
                    &self->m_force_trigger_gc,
                    WOORT_ATOMIC_MEMORY_ORDER_RELAXED))
                    break;

                const size_t trigger_threshold =
                    _mem_gc_compute_trigger_threshold(
                        g_woort_mem_gc_memory_size_after_last_round_sweep,
                        WOORT_MEM_GC_TRIGGER_MIN_EDGE_DEFAULT);

                const size_t new_alloc = (size_t)_woort_atomic_load_explicit(
                    &self->m_new_allocated_size_since_last_gc,
                    WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

                if (new_alloc >= trigger_threshold)
                    break;
            }
        }

        _woort_atomic_store_explicit(
            &self->m_force_trigger_gc,
            false,
            WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
        _woort_atomic_store_explicit(
            &self->m_new_allocated_size_since_last_gc,
            0,
            WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

        /* Step 1: Update GC round and state.
           Both stores are plain, and a thread of the GC scope may read the
           old round for a while after them. That is harmless: no scan begins
           before the callbacks of the next step have synchronized with every
           such thread, so whatever one of them leaves unmarked is still found
           by the scans that follow, and whatever it takes gray is stamped
           with the round its scan ends in. */
        ++g_woort_mem_gc_marking_round_counter;
        g_woort_mem_gc_marking_state_flag = true;

        /* Step 2: GC start callback */
        self->m_gc_callback_at_begin();

        /* Mark all root units */
        _woort_spinlock_lock(&self->m_root_gc_unit_set_mx);
        {
            _woort_MemRootMarkCtx_t ctx = { .m_gc = self };
            (void)_woort_hashmap_foreach(
                &self->m_root_gc_unit_set,
                _mem_root_mark_callback,
                &ctx);
        }
        _woort_spinlock_unlock(&self->m_root_gc_unit_set_mx);

        /* Step 3: Parallel mark */
        _mem_gc_launch_worker_and_wait_until_done(
            self, WOORT_MEM_WORKER_THRESHOLD_PARALLEL_MARK);

        /* Step 4: Stop marking callback */
        g_woort_mem_gc_marking_state_flag = false;
        self->m_gc_callback_at_stop_marking();

        /* Step 5: Final mark */
        _mem_gc_launch_worker_and_wait_until_done(
            self, WOORT_MEM_WORKER_THRESHOLD_FINAL_MARK);

        /* Step 5.5: After final mark callback
           Final mark drains the grays that mutators enqueued after their
           assigned workers had finished the parallel mark; callbacks that
           only run here (e.g. weak-vm termination verdicts) must not be
           judged earlier. */
        self->m_gc_callback_after_final_mark();

        /* Step 6: Distribute pages for sweep */
        {
            void* old = _woort_atomic_exchange_explicit(
                &g_woort_mem_global_context.m_all_page_list,
                NULL,
                WOORT_ATOMIC_MEMORY_ORDER_ACQ_REL);

            woort_MemPageHead_t* all_pages = (woort_MemPageHead_t*)old;

            if (all_pages != NULL)
            {
                size_t total_pages = 0;
                for (woort_MemPageHead_t* p = all_pages;
                    p != NULL; p = p->m_next_page)
                    ++total_pages;

                const size_t base_count =
                    total_pages / self->m_gc_worker_count;
                const size_t remainder =
                    total_pages % self->m_gc_worker_count;

                woort_MemPageHead_t* current = all_pages;
                for (size_t i = 0; i < self->m_gc_worker_count; ++i)
                {
                    const size_t n =
                        base_count + (i < remainder ? 1 : 0);

                    if (n == 0)
                    {
                        self->m_gc_worker_threads[i]
                            .m_sweep_page_list = NULL;
                        continue;
                    }

                    self->m_gc_worker_threads[i].m_sweep_page_list
                        = current;

                    woort_MemPageHead_t* prev = NULL;
                    for (size_t j = 0; j < n; ++j)
                    {
                        prev = current;
                        current = current->m_next_page;
                    }
                    prev->m_next_page = NULL;
                }
            }
        }
        _mem_gc_launch_worker_and_wait_until_done(
            self, WOORT_MEM_WORKER_THRESHOLD_SWEEP);

        /* Step 7: Sum alive memory */
        {
            size_t total_alive_memory_size = 0;
            for (size_t i = 0; i < self->m_gc_worker_count; ++i)
            {
                total_alive_memory_size +=
                    self->m_gc_worker_threads[i]
                    .m_alive_memory_size_counter;
            }
            g_woort_mem_gc_memory_size_after_last_round_sweep =
                total_alive_memory_size;
        }

        _woort_mem_gpc_remove_marked_run_out_pages(
            &g_woort_mem_global_context.m_gpc);

        self->m_gc_worker_threshold_launch_state =
            WOORT_MEM_WORKER_THRESHOLD_PENDING;

        _woort_atomic_fetch_add_explicit(
            &self->m_gc_cycle_count, 1, WOORT_ATOMIC_MEMORY_ORDER_RELEASE);
        _woort_condition_variable_broadcast(self->m_trigger_cv);

    } while (1);
}

/* ============================================================ */
/* GC create / destroy                                           */
/* ============================================================ */

WOORT_NODISCARD woort_MemGC_t* _woort_mem_gc_create(
    size_t worker_count,
    void (*callback_for_marking_root)(void),
    void (*callback_stop_marking)(void),
    void (*callback_after_final_mark)(void),
    void (*user_mark_callback)(void*),
    void (*user_free_callback)(void*),
    void (*main_entry_callback)(void),
    void (*worker_entry_callback)(void))
{
    woort_MemGC_t* self =
        (woort_MemGC_t*)malloc(sizeof(woort_MemGC_t));
    if (self == NULL)
        return NULL;

    self->m_gc_worker_count =
        worker_count != 0 ? worker_count
        : _mem_default_gc_worker_count();

    _woort_atomic_init(&self->m_gc_assigned_thread_idx, 0);
    _woort_atomic_init(&self->m_shutdown, false);
    _woort_atomic_init(&self->m_worker_shutdown, false);

    self->m_gc_callback_at_begin = callback_for_marking_root;
    self->m_gc_callback_at_stop_marking = callback_stop_marking;
    self->m_gc_callback_after_final_mark = callback_after_final_mark;
    self->m_user_mark_callback = user_mark_callback;
    self->m_user_free_callback = user_free_callback;
    self->m_main_entry_callback = main_entry_callback;
    self->m_worker_entry_callback = worker_entry_callback;

    self->m_gc_worker_threshold_launch_state =
        WOORT_MEM_WORKER_THRESHOLD_PENDING;
    self->m_gc_worker_threshold_finish_counter = 0;

    _woort_atomic_init(&self->m_force_trigger_gc, false);
    _woort_atomic_init(&self->m_gc_cycle_count, 0);
    _woort_atomic_init(&self->m_new_allocated_size_since_last_gc, 0);

    _woort_spinlock_init(&self->m_root_gc_unit_set_mx);
    _woort_hashmap_init(
        &self->m_root_gc_unit_set,
        sizeof(woort_MemUnitHead_t*),
        0,
        _woort_util_ptr_hash,
        _woort_util_ptr_equal);

    if (!_woort_mutex_create(&self->m_gc_worker_threshold_mx))
    {
        _woort_hashmap_deinit(&self->m_root_gc_unit_set);
        _woort_spinlock_deinit(&self->m_root_gc_unit_set_mx);
        free(self);
        return NULL;
    }
    if (!_woort_condition_variable_create(
        &self->m_gc_worker_threshold_cv))
    {
        _woort_mutex_destroy(self->m_gc_worker_threshold_mx);
        _woort_hashmap_deinit(&self->m_root_gc_unit_set);
        _woort_spinlock_deinit(&self->m_root_gc_unit_set_mx);
        free(self);
        return NULL;
    }

    if (!_woort_mutex_create(&self->m_trigger_mx))
    {
        _woort_condition_variable_destroy(self->m_gc_worker_threshold_cv);
        _woort_mutex_destroy(self->m_gc_worker_threshold_mx);
        _woort_hashmap_deinit(&self->m_root_gc_unit_set);
        _woort_spinlock_deinit(&self->m_root_gc_unit_set_mx);
        free(self);
        return NULL;
    }
    if (!_woort_condition_variable_create(&self->m_trigger_cv))
    {
        _woort_mutex_destroy(self->m_trigger_mx);
        _woort_condition_variable_destroy(self->m_gc_worker_threshold_cv);
        _woort_mutex_destroy(self->m_gc_worker_threshold_mx);
        _woort_hashmap_deinit(&self->m_root_gc_unit_set);
        _woort_spinlock_deinit(&self->m_root_gc_unit_set_mx);
        free(self);
        return NULL;
    }

    self->m_gc_worker_threads = (woort_MemGCWorker_t*)malloc(
        self->m_gc_worker_count * sizeof(woort_MemGCWorker_t));
    if (self->m_gc_worker_threads == NULL)
        abort();

    for (size_t i = 0; i < self->m_gc_worker_count; ++i)
        _mem_gcworker_init(&self->m_gc_worker_threads[i], self);

    if (!_woort_thread_start(
        _mem_gc_main_thread_entry, self, &self->m_gc_main_thread))
    {
        WOORT_DEBUG("failed to start GC main thread");
        abort();
    }

    _woort_mem_global_context_assign_marking_contexts(self);

    return self;
}

void _woort_mem_gc_destroy(woort_MemGC_t* self)
{
    _woort_atomic_store_explicit(
        &self->m_shutdown, true, WOORT_ATOMIC_MEMORY_ORDER_RELEASE);
    _woort_thread_join(self->m_gc_main_thread);

    _woort_mem_global_context_clear_marking_contexts();

    _woort_atomic_store_explicit(
        &self->m_worker_shutdown, true,
        WOORT_ATOMIC_MEMORY_ORDER_RELEASE);

    for (size_t i = 0; i < self->m_gc_worker_count; ++i)
        _mem_gcworker_deinit(&self->m_gc_worker_threads[i], self);

    free(self->m_gc_worker_threads);

    _woort_condition_variable_destroy(self->m_trigger_cv);
    _woort_mutex_destroy(self->m_trigger_mx);
    _woort_condition_variable_destroy(self->m_gc_worker_threshold_cv);
    _woort_mutex_destroy(self->m_gc_worker_threshold_mx);

    _woort_hashmap_deinit(&self->m_root_gc_unit_set);
    _woort_spinlock_deinit(&self->m_root_gc_unit_set_mx);

    free(self);
}

/* ============================================================ */
/* Global context marking context helpers                        */
/* ============================================================ */

typedef struct _woort_MemAssignMcCtx_t
{
    woort_MemGC_t* m_gc;
} _woort_MemAssignMcCtx_t;

WOORT_NODISCARD static bool _mem_assign_mc_callback(
    const void* key, void* value, void* user_data)
{
    (void)value;
    woort_MemThreadContext_t* thread_ctx =
        *(woort_MemThreadContext_t* const*)key;
    _woort_MemAssignMcCtx_t* ctx =
        (_woort_MemAssignMcCtx_t*)user_data;

    if (!thread_ctx->m_is_gc_worker_context)
        thread_ctx->m_gc_marking_context =
        _woort_mem_gc_fetch_thread_worker(ctx->m_gc);

    return true;
}

void _woort_mem_global_context_assign_marking_contexts(
    woort_MemGC_t* gc)
{
    _woort_spinlock_lock(
        &g_woort_mem_global_context.m_thread_entries_mx);
    {
        _woort_MemAssignMcCtx_t ctx = { .m_gc = gc };
        (void)_woort_hashmap_foreach(
            &g_woort_mem_global_context.m_thread_entries,
            _mem_assign_mc_callback,
            &ctx);
    }
    _woort_spinlock_unlock(
        &g_woort_mem_global_context.m_thread_entries_mx);
}

WOORT_NODISCARD static bool _mem_clear_mc_callback(
    const void* key, void* value, void* user_data)
{
    (void)value;
    (void)user_data;
    woort_MemThreadContext_t* thread_ctx =
        *(woort_MemThreadContext_t* const*)key;
    thread_ctx->m_gc_marking_context = NULL;
    return true;
}

void _woort_mem_global_context_clear_marking_contexts(void)
{
    _woort_spinlock_lock(
        &g_woort_mem_global_context.m_thread_entries_mx);
    {
        (void)_woort_hashmap_foreach(
            &g_woort_mem_global_context.m_thread_entries,
            _mem_clear_mc_callback,
            NULL);
    }
    _woort_spinlock_unlock(
        &g_woort_mem_global_context.m_thread_entries_mx);
}
