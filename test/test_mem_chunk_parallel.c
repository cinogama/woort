/*
test_mem_chunk_parallel.c — Parallel stress tests for Chunk allocator.
Ported from woomem/test/test_chunk_parallel.cpp to C11.
*/

#ifdef WOORT_STATIC_LIB

#include "test_mem_chunk_common.h"
#include "woort_spin.h"
#include "woort_hashmap.h"
#include "woort_util.h"

#include <time.h>

int s_failures = 0;

/* ================================================================ */
/* BoundedQueue for producer_consumer_pattern                      */
/* ================================================================ */

typedef struct {
    woort_MemPageHead_t**     m_buf;
    int                      m_head, m_tail, m_count, m_cap;
    bool                     m_closed;
    woort_Mutex_t*             m_mtx;
    woort_ConditionVariable_t* m_not_empty;
    woort_ConditionVariable_t* m_not_full;
} BoundedQueue;

static void _bq_init(BoundedQueue* q, int cap)
{
    q->m_buf = (woort_MemPageHead_t**)calloc((size_t)cap, sizeof(woort_MemPageHead_t*));
    CHECK(q->m_buf != NULL);
    q->m_head = q->m_tail = q->m_count = 0;
    q->m_cap = cap;
    q->m_closed = false;
    CHECK(_woort_mutex_create(&q->m_mtx));
    CHECK(_woort_condition_variable_create(&q->m_not_empty));
    CHECK(_woort_condition_variable_create(&q->m_not_full));
}

static void _bq_deinit(BoundedQueue* q)
{
    _woort_condition_variable_destroy(q->m_not_empty);
    _woort_condition_variable_destroy(q->m_not_full);
    _woort_mutex_destroy(q->m_mtx);
    free(q->m_buf);
}

static void _bq_push(BoundedQueue* q, woort_MemPageHead_t* p)
{
    _woort_mutex_lock(q->m_mtx);
    while (q->m_count >= q->m_cap)
        _woort_condition_variable_wait(q->m_not_full, q->m_mtx);
    q->m_buf[q->m_tail] = p;
    q->m_tail = (q->m_tail + 1) % q->m_cap;
    q->m_count++;
    _woort_condition_variable_signal(q->m_not_empty);
    _woort_mutex_unlock(q->m_mtx);
}

WOORT_NODISCARD static bool _bq_pop(BoundedQueue* q, woort_MemPageHead_t** out)
{
    _woort_mutex_lock(q->m_mtx);
    while (q->m_count == 0 && !q->m_closed)
        _woort_condition_variable_wait(q->m_not_empty, q->m_mtx);
    if (q->m_count == 0)
    {
        _woort_mutex_unlock(q->m_mtx);
        return false;
    }
    *out = q->m_buf[q->m_head];
    q->m_head = (q->m_head + 1) % q->m_cap;
    q->m_count--;
    _woort_condition_variable_signal(q->m_not_full);
    _woort_mutex_unlock(q->m_mtx);
    return true;
}

static void _bq_close(BoundedQueue* q)
{
    _woort_mutex_lock(q->m_mtx);
    q->m_closed = true;
    _woort_condition_variable_broadcast(q->m_not_empty);
    _woort_mutex_unlock(q->m_mtx);
}

/* ================================================================ */
/* Test 1: massive_parallel_alloc_free                              */
/* ================================================================ */

#define T1_K_THREADS 16
#define T1_K_ITERS   2000

typedef struct {
    woort_MemChunk_t*   m_chunk;
    int                m_tid;
    woort_AtomicInt32_t* m_total_ops;
} T1Ctx;

static void _t1_worker(void* user_data)
{
    T1Ctx* ctx = (T1Ctx*)user_data;
    Prng rng;
    _prng_seed(&rng, (uint64_t)(ctx->m_tid + 1000));

    for (int i = 0; i < T1_K_ITERS; i++)
    {
        if (_prng_range(&rng, 0, 1) == 0)
        {
            woort_MemPageHead_t* p = _woort_mem_chunk_allocate_page(ctx->m_chunk);
            if (p)
            {
                CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, p), p);
                _woort_mem_chunk_free_page(ctx->m_chunk, p);
                _woort_atomic_fetch_add_explicit(
                    ctx->m_total_ops, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
            }
        }
        else
        {
            woort_MemPageHead_t* a = _woort_mem_chunk_allocate_page(ctx->m_chunk);
            woort_MemPageHead_t* b = _woort_mem_chunk_allocate_page(ctx->m_chunk);
            if (a && b)
            {
                CHECK_NE(a, b);
                CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, a), a);
                CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, b), b);
                _woort_mem_chunk_free_page(ctx->m_chunk, a);
                _woort_mem_chunk_free_page(ctx->m_chunk, b);
                _woort_atomic_fetch_add_explicit(
                    ctx->m_total_ops, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
            }
            else
            {
                if (a) _woort_mem_chunk_free_page(ctx->m_chunk, a);
                if (b) _woort_mem_chunk_free_page(ctx->m_chunk, b);
            }
        }
    }
}

TEST(massive_parallel_alloc_free)
{
    woort_MemChunk_t chunk;
    CHECK(_woort_mem_chunk_init(&chunk, 32 * 1024 * 1024));

    woort_AtomicInt32_t total_ops;
    _woort_atomic_init(&total_ops, 0);

    T1Ctx ctxs[T1_K_THREADS];
    woort_Thread_t* threads[T1_K_THREADS];

    for (int i = 0; i < T1_K_THREADS; i++)
    {
        ctxs[i] = (T1Ctx){ .m_chunk = &chunk, .m_tid = i, .m_total_ops = &total_ops };
        CHECK(_woort_thread_start(_t1_worker, &ctxs[i], &threads[i]));
    }
    for (int i = 0; i < T1_K_THREADS; i++)
        _woort_thread_join(threads[i]);

    CHECK_GE((int)_woort_atomic_load_explicit(&total_ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED),
             T1_K_THREADS * T1_K_ITERS / 4);
    printf("    total_ops=%d\n",
        (int)_woort_atomic_load_explicit(&total_ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED));

    _woort_mem_chunk_deinit(&chunk);
}

/* ================================================================ */
/* Test 2: multi_chunk_parallel_isolated                            */
/* ================================================================ */

#define T2_K_CHUNKS         4
#define T2_K_THREADS_PER    4
#define T2_K_ITERS          1000

typedef struct {
    woort_MemChunk_t*   m_chunk;
    woort_AtomicInt32_t* m_ops;
} T2Ctx;

static void _t2_worker(void* user_data)
{
    T2Ctx* ctx = (T2Ctx*)user_data;
    for (int i = 0; i < T2_K_ITERS; i++)
    {
        woort_MemPageHead_t* a = _woort_mem_chunk_allocate_page(ctx->m_chunk);
        woort_MemPageHead_t* b = _woort_mem_chunk_allocate_page(ctx->m_chunk);
        if (a && b)
        {
            CHECK_NE(a, b);
            CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, a), a);
            _woort_mem_chunk_free_page(ctx->m_chunk, a);
            _woort_mem_chunk_free_page(ctx->m_chunk, b);
            _woort_atomic_fetch_add_explicit(
                ctx->m_ops, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
        }
        else
        {
            if (a) _woort_mem_chunk_free_page(ctx->m_chunk, a);
            if (b) _woort_mem_chunk_free_page(ctx->m_chunk, b);
        }
    }
}

TEST(multi_chunk_parallel_isolated)
{
    woort_MemChunk_t chunks[T2_K_CHUNKS];
    for (int i = 0; i < T2_K_CHUNKS; i++)
        CHECK(_woort_mem_chunk_init(&chunks[i], 4 * 1024 * 1024));

    woort_AtomicInt32_t ops;
    _woort_atomic_init(&ops, 0);

    int total_threads = T2_K_CHUNKS * T2_K_THREADS_PER;
    T2Ctx ctxs[16];
    woort_Thread_t* threads[16];

    int idx = 0;
    for (int c = 0; c < T2_K_CHUNKS; c++)
    {
        for (int t = 0; t < T2_K_THREADS_PER; t++)
        {
            ctxs[idx] = (T2Ctx){ .m_chunk = &chunks[c], .m_ops = &ops };
            CHECK(_woort_thread_start(_t2_worker, &ctxs[idx], &threads[idx]));
            idx++;
        }
    }
    for (int i = 0; i < total_threads; i++)
        _woort_thread_join(threads[i]);

    CHECK_GE((int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED),
             T2_K_CHUNKS * T2_K_THREADS_PER * T2_K_ITERS / 4);
    printf("    total_ops=%d\n",
        (int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED));

    for (int i = 0; i < T2_K_CHUNKS; i++)
        _woort_mem_chunk_deinit(&chunks[i]);
}

/* ================================================================ */
/* Test 3: producer_consumer_pattern                                */
/* ================================================================ */

#define T3_K_PRODUCERS  6
#define T3_K_CONSUMERS  4
#define T3_K_QUEUE      256
#define T3_K_ITEMS      10000

typedef struct {
    woort_MemChunk_t*   m_chunk;
    BoundedQueue*      m_queue;
    woort_AtomicInt32_t* m_produced;
    woort_AtomicInt32_t* m_consumed;
    woort_AtomicInt32_t* m_active_producers;
    woort_Spinlock_t*    m_alloc_mx;
    woort_HashMap_t*     m_allocated;
} T3Ctx;

static void _t3_producer(void* user_data)
{
    T3Ctx* ctx = (T3Ctx*)user_data;
    for (;;)
    {
        int old = (int)_woort_atomic_fetch_add_explicit(
            ctx->m_produced, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
        if (old >= T3_K_ITEMS) break;

        woort_MemPageHead_t* p = NULL;
        while (!p)
        {
            p = _woort_mem_chunk_allocate_page(ctx->m_chunk);
            if (!p) _spin_yield();
        }

        CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, p), p);

        _woort_spinlock_lock(ctx->m_alloc_mx);
        (void)_woort_hashmap_insert(ctx->m_allocated, &p, NULL);
        _woort_spinlock_unlock(ctx->m_alloc_mx);

        _bq_push(ctx->m_queue, p);
    }
    if (_woort_atomic_fetch_sub_explicit(
        ctx->m_active_producers, 1, WOORT_ATOMIC_MEMORY_ORDER_ACQ_REL) == 1)
        _bq_close(ctx->m_queue);
}

static void _t3_consumer(void* user_data)
{
    T3Ctx* ctx = (T3Ctx*)user_data;
    woort_MemPageHead_t* p;
    while (_bq_pop(ctx->m_queue, &p))
    {
        CHECK_NE(p, NULL);

        _woort_spinlock_lock(ctx->m_alloc_mx);
        bool found = _woort_hashmap_contains(ctx->m_allocated, &p);
        CHECK(found);
        if (found)
            (void)_woort_hashmap_remove(ctx->m_allocated, &p);
        _woort_spinlock_unlock(ctx->m_alloc_mx);

        _woort_mem_chunk_free_page(ctx->m_chunk, p);
        _woort_atomic_fetch_add_explicit(
            ctx->m_consumed, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
    }
}

TEST(producer_consumer_pattern)
{
    woort_MemChunk_t chunk;
    CHECK(_woort_mem_chunk_init(&chunk, 8 * 1024 * 1024));

    BoundedQueue queue;
    _bq_init(&queue, T3_K_QUEUE);

    woort_AtomicInt32_t produced, consumed, active;
    _woort_atomic_init(&produced, 0);
    _woort_atomic_init(&consumed, 0);
    _woort_atomic_init(&active, T3_K_PRODUCERS);

    woort_Spinlock_t alloc_mx;
    _woort_spinlock_init(&alloc_mx);

    woort_HashMap_t allocated;
    _woort_hashmap_init(&allocated, sizeof(woort_MemPageHead_t*), 0,
        _woort_util_ptr_hash, _woort_util_ptr_equal);

    T3Ctx pctxs[T3_K_PRODUCERS], cctxs[T3_K_CONSUMERS];
    woort_Thread_t* threads[T3_K_PRODUCERS + T3_K_CONSUMERS];

    for (int i = 0; i < T3_K_PRODUCERS; i++)
    {
        pctxs[i] = (T3Ctx){
            .m_chunk = &chunk, .m_queue = &queue,
            .m_produced = &produced, .m_consumed = &consumed,
            .m_active_producers = &active,
            .m_alloc_mx = &alloc_mx, .m_allocated = &allocated,
        };
        CHECK(_woort_thread_start(_t3_producer, &pctxs[i], &threads[i]));
    }
    for (int i = 0; i < T3_K_CONSUMERS; i++)
    {
        cctxs[i] = pctxs[0]; /* copy shared fields */
        CHECK(_woort_thread_start(_t3_consumer, &cctxs[i], &threads[T3_K_PRODUCERS + i]));
    }

    for (int i = 0; i < T3_K_PRODUCERS + T3_K_CONSUMERS; i++)
        _woort_thread_join(threads[i]);

    CHECK_EQ((int)_woort_atomic_load_explicit(&consumed, WOORT_ATOMIC_MEMORY_ORDER_RELAXED),
             T3_K_ITEMS);
    printf("    produced=%d consumed=%d\n", T3_K_ITEMS,
        (int)_woort_atomic_load_explicit(&consumed, WOORT_ATOMIC_MEMORY_ORDER_RELAXED));

    _woort_hashmap_deinit(&allocated);
    _woort_spinlock_deinit(&alloc_mx);
    _bq_deinit(&queue);
    _woort_mem_chunk_deinit(&chunk);
}

/* ================================================================ */
/* Test 4: mixed_order_concurrent                                   */
/* ================================================================ */

#define T4_K_THREADS 8
#define T4_K_ITERS   800

typedef struct {
    woort_MemChunk_t*   m_chunk;
    int                m_tid;
    woort_AtomicInt32_t* m_ops;
} T4Ctx;

static void _t4_worker(void* user_data)
{
    T4Ctx* ctx = (T4Ctx*)user_data;
    Prng rng;
    _prng_seed(&rng, (uint64_t)(ctx->m_tid + 42));

    for (int i = 0; i < T4_K_ITERS; i++)
    {
        int choice = _prng_range(&rng, 0, 4);
        woort_MemPageHead_t* p = NULL;

        switch (choice)
        {
        case 0:
            p = _woort_mem_chunk_allocate_page(ctx->m_chunk);
            if (p) CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, p), p);
            break;
        case 1:
            p = _woort_mem_chunk_allocate_huge_page(ctx->m_chunk, K_PAGE_SIZE * 2);
            if (p)
            {
                void* interior = (char*)p + K_PAGE_SIZE + 32;
                CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, interior), p);
            }
            break;
        case 2:
            p = _woort_mem_chunk_allocate_huge_page(ctx->m_chunk, K_PAGE_SIZE * 4);
            if (p)
            {
                void* interior = (char*)p + K_PAGE_SIZE * 3 + 11;
                CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, interior), p);
            }
            break;
        default:
        {
            woort_MemPageHead_t* a = _woort_mem_chunk_allocate_page(ctx->m_chunk);
            woort_MemPageHead_t* b = _woort_mem_chunk_allocate_page(ctx->m_chunk);
            if (a && b)
            {
                CHECK_NE(a, b);
                CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, a), a);
                CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, b), b);
                _woort_mem_chunk_free_page(ctx->m_chunk, b);
                _woort_atomic_fetch_add_explicit(
                    ctx->m_ops, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
            }
            else
            {
                if (b) _woort_mem_chunk_free_page(ctx->m_chunk, b);
            }
            if (a) _woort_mem_chunk_free_page(ctx->m_chunk, a);
            continue;
        }
        }

        if (p)
        {
            _woort_mem_chunk_free_page(ctx->m_chunk, p);
            _woort_atomic_fetch_add_explicit(
                ctx->m_ops, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
        }
    }
}

TEST(mixed_order_concurrent)
{
    woort_MemChunk_t chunk;
    CHECK(_woort_mem_chunk_init(&chunk, 16 * 1024 * 1024));

    woort_AtomicInt32_t ops;
    _woort_atomic_init(&ops, 0);

    T4Ctx ctxs[T4_K_THREADS];
    woort_Thread_t* threads[T4_K_THREADS];

    for (int i = 0; i < T4_K_THREADS; i++)
    {
        ctxs[i] = (T4Ctx){ .m_chunk = &chunk, .m_tid = i, .m_ops = &ops };
        CHECK(_woort_thread_start(_t4_worker, &ctxs[i], &threads[i]));
    }
    for (int i = 0; i < T4_K_THREADS; i++)
        _woort_thread_join(threads[i]);

    CHECK_GE((int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED),
             T4_K_THREADS * T4_K_ITERS / 4);
    printf("    ops=%d\n",
        (int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED));

    _woort_mem_chunk_deinit(&chunk);
}

/* ================================================================ */
/* Test 5: validate_under_pressure (timed)                         */
/* ================================================================ */

#define T5_K_ALLOC    6
#define T5_K_VALIDATE 4
#define T5_DURATION   1500

typedef struct {
    woort_MemChunk_t*   m_chunk;
    woort_AtomicUInt8_t* m_stop;
    woort_AtomicInt32_t* m_validate_ops;
    woort_AtomicInt32_t* m_validate_ok;
    int                m_tid;
    int                m_role;         /* 0=alloc, 1=validate */
} T5Ctx;

static void _t5_worker(void* user_data)
{
    T5Ctx* ctx = (T5Ctx*)user_data;
    Prng rng;
    _prng_seed(&rng, ctx->m_role == 0
        ? (uint64_t)(time(NULL) + ctx->m_tid)
        : (uint64_t)(ctx->m_tid + 5000));

    if (ctx->m_role == 0)
    {
        while (!_woort_atomic_load_explicit(ctx->m_stop, WOORT_ATOMIC_MEMORY_ORDER_RELAXED))
        {
            woort_MemPageHead_t* p;
            if (_prng_range(&rng, 0, 2) == 0)
                p = _woort_mem_chunk_allocate_huge_page(ctx->m_chunk, K_PAGE_SIZE * 2);
            else
                p = _woort_mem_chunk_allocate_page(ctx->m_chunk);

            if (p)
            {
                _spin_yield();
                _woort_mem_chunk_free_page(ctx->m_chunk, p);
            }
        }
    }
    else
    {
        while (!_woort_atomic_load_explicit(ctx->m_stop, WOORT_ATOMIC_MEMORY_ORDER_RELAXED))
        {
            woort_MemPageHead_t* p = _woort_mem_chunk_allocate_page(ctx->m_chunk);
            if (!p)
            {
                _spin_yield();
                continue;
            }

            woort_MemPageHead_t* result = _woort_mem_chunk_validate(ctx->m_chunk, p);
            _woort_atomic_fetch_add_explicit(
                ctx->m_validate_ops, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
            if (result != NULL)
                _woort_atomic_fetch_add_explicit(
                    ctx->m_validate_ok, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

            ptrdiff_t off = (ptrdiff_t)_prng_range(&rng, 1, (int)K_PAGE_SIZE - 1);
            void* interior = (char*)p + off;
            result = _woort_mem_chunk_validate(ctx->m_chunk, interior);
            _woort_atomic_fetch_add_explicit(
                ctx->m_validate_ops, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
            if (result != NULL)
                _woort_atomic_fetch_add_explicit(
                    ctx->m_validate_ok, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

            _woort_mem_chunk_free_page(ctx->m_chunk, p);
        }
    }
}

TEST(validate_under_pressure)
{
    woort_MemChunk_t chunk;
    CHECK(_woort_mem_chunk_init(&chunk, 8 * 1024 * 1024));

    woort_AtomicUInt8_t stop;
    woort_AtomicInt32_t validate_ops, validate_ok;
    _woort_atomic_init(&stop, 0);
    _woort_atomic_init(&validate_ops, 0);
    _woort_atomic_init(&validate_ok, 0);

    T5Ctx ctxs[T5_K_ALLOC + T5_K_VALIDATE];
    woort_Thread_t* threads[T5_K_ALLOC + T5_K_VALIDATE];

    for (int i = 0; i < T5_K_ALLOC; i++)
    {
        ctxs[i] = (T5Ctx){
            .m_chunk = &chunk, .m_stop = &stop,
            .m_validate_ops = &validate_ops, .m_validate_ok = &validate_ok,
            .m_tid = i, .m_role = 0,
        };
        CHECK(_woort_thread_start(_t5_worker, &ctxs[i], &threads[i]));
    }
    for (int i = 0; i < T5_K_VALIDATE; i++)
    {
        int idx = T5_K_ALLOC + i;
        ctxs[idx] = (T5Ctx){
            .m_chunk = &chunk, .m_stop = &stop,
            .m_validate_ops = &validate_ops, .m_validate_ok = &validate_ok,
            .m_tid = i, .m_role = 1,
        };
        CHECK(_woort_thread_start(_t5_worker, &ctxs[idx], &threads[idx]));
    }

    _woort_thread_sleep_ms(T5_DURATION);
    _woort_atomic_store_explicit(&stop, 1, WOORT_ATOMIC_MEMORY_ORDER_RELEASE);

    for (int i = 0; i < T5_K_ALLOC + T5_K_VALIDATE; i++)
        _woort_thread_join(threads[i]);

    int vops = (int)_woort_atomic_load_explicit(&validate_ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
    int vok = (int)_woort_atomic_load_explicit(&validate_ok, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
    CHECK_GE(vops, 1000);
    CHECK_LE(vok, vops);
    printf("    validate_ops=%d validate_ok=%d\n", vops, vok);

    _woort_mem_chunk_deinit(&chunk);
}

/* ================================================================ */
/* Test 6: near_exhaustion_thrash                                   */
/* ================================================================ */

#define T6_K_THREADS 4
#define T6_K_CYCLES  100

typedef struct {
    woort_MemChunk_t*   m_chunk;
    woort_AtomicInt32_t* m_successes;
} T6Ctx;

static void _t6_worker(void* user_data)
{
    T6Ctx* ctx = (T6Ctx*)user_data;
    for (int cycle = 0; cycle < T6_K_CYCLES; cycle++)
    {
        for (int i = 0; i < 32; i++)
        {
            woort_MemPageHead_t* p = _woort_mem_chunk_allocate_page(ctx->m_chunk);
            if (p)
            {
                CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, p), p);
                _woort_atomic_fetch_add_explicit(
                    ctx->m_successes, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
            }
        }
        _spin_yield();
    }
}

TEST(near_exhaustion_thrash)
{
    woort_MemChunk_t chunk;
    CHECK(_woort_mem_chunk_init(&chunk, 1 * 1024 * 1024));

    woort_AtomicInt32_t successes;
    _woort_atomic_init(&successes, 0);

    T6Ctx ctxs[T6_K_THREADS];
    woort_Thread_t* threads[T6_K_THREADS];

    for (int i = 0; i < T6_K_THREADS; i++)
    {
        ctxs[i] = (T6Ctx){ .m_chunk = &chunk, .m_successes = &successes };
        CHECK(_woort_thread_start(_t6_worker, &ctxs[i], &threads[i]));
    }
    for (int i = 0; i < T6_K_THREADS; i++)
        _woort_thread_join(threads[i]);

    CHECK_EQ((int)_woort_atomic_load_explicit(&successes, WOORT_ATOMIC_MEMORY_ORDER_RELAXED), 32);
    printf("    successes=%d\n",
        (int)_woort_atomic_load_explicit(&successes, WOORT_ATOMIC_MEMORY_ORDER_RELAXED));

    _woort_mem_chunk_deinit(&chunk);
}

/* ================================================================ */
/* Test 7: random_power2_allocations                                */
/* ================================================================ */

#define T7_K_THREADS 8
#define T7_K_ITERS   500

typedef struct {
    woort_MemChunk_t*   m_chunk;
    int                m_tid;
    woort_AtomicInt32_t* m_ops;
    woort_AtomicInt32_t* m_huge_ops;
} T7Ctx;

static void _t7_worker(void* user_data)
{
    T7Ctx* ctx = (T7Ctx*)user_data;
    Prng rng;
    _prng_seed(&rng, (uint64_t)(ctx->m_tid * 7919 + 12345));

    for (int i = 0; i < T7_K_ITERS; i++)
    {
        int order = _prng_range(&rng, 0, 5);
        size_t sz = K_PAGE_SIZE * ((size_t)1 << order);
        woort_MemPageHead_t* p = _woort_mem_chunk_allocate_huge_page(ctx->m_chunk, sz);

        if (p)
        {
            if (order > 0)
                _woort_atomic_fetch_add_explicit(
                    ctx->m_huge_ops, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

            ptrdiff_t off = (ptrdiff_t)(_prng_u32(&rng) % (sz > 100 ? 100 : 1));
            void* interior = (char*)p + off;
            CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, interior), p);

            _woort_mem_chunk_free_page(ctx->m_chunk, p);
            _woort_atomic_fetch_add_explicit(
                ctx->m_ops, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
        }
    }
}

TEST(random_power2_allocations)
{
    woort_MemChunk_t chunk;
    CHECK(_woort_mem_chunk_init(&chunk, 32 * 1024 * 1024));

    woort_AtomicInt32_t ops, huge_ops;
    _woort_atomic_init(&ops, 0);
    _woort_atomic_init(&huge_ops, 0);

    T7Ctx ctxs[T7_K_THREADS];
    woort_Thread_t* threads[T7_K_THREADS];

    for (int i = 0; i < T7_K_THREADS; i++)
    {
        ctxs[i] = (T7Ctx){
            .m_chunk = &chunk, .m_tid = i,
            .m_ops = &ops, .m_huge_ops = &huge_ops,
        };
        CHECK(_woort_thread_start(_t7_worker, &ctxs[i], &threads[i]));
    }
    for (int i = 0; i < T7_K_THREADS; i++)
        _woort_thread_join(threads[i]);

    CHECK_GE((int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED),
             T7_K_THREADS * T7_K_ITERS / 4);
    printf("    ops=%d huge_ops=%d\n",
        (int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED),
        (int)_woort_atomic_load_explicit(&huge_ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED));

    _woort_mem_chunk_deinit(&chunk);
}

/* ================================================================ */
/* Test 8: alloc_free_interleaved_stress                            */
/* ================================================================ */

#define T8_K_THREADS 12
#define T8_K_ITERS   1500
#define T8_K_SLOTS   128

typedef struct {
    woort_MemChunk_t*   m_chunk;
    int                m_tid;
    woort_AtomicPtr_t*   m_slots;
    woort_AtomicInt32_t* m_ops;
} T8Ctx;

static void _t8_worker(void* user_data)
{
    T8Ctx* ctx = (T8Ctx*)user_data;
    Prng rng;
    _prng_seed(&rng, (uint64_t)(ctx->m_tid + 9999));

    for (int i = 0; i < T8_K_ITERS; i++)
    {
        int slot = _prng_range(&rng, 0, T8_K_SLOTS - 1);
        void* old = _woort_atomic_exchange_explicit(
            &ctx->m_slots[slot], NULL, WOORT_ATOMIC_MEMORY_ORDER_ACQ_REL);
        woort_MemPageHead_t* oldp = (woort_MemPageHead_t*)old;

        if (oldp)
        {
            CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, oldp), oldp);
            _woort_mem_chunk_free_page(ctx->m_chunk, oldp);
        }
        else
        {
            woort_MemPageHead_t* p = _woort_mem_chunk_allocate_page(ctx->m_chunk);
            if (p)
            {
                CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, p), p);
                void* expected = NULL;
                if (_woort_atomic_compare_exchange_strong_explicit(
                    &ctx->m_slots[slot], &expected, p,
                    WOORT_ATOMIC_MEMORY_ORDER_RELEASE,
                    WOORT_ATOMIC_MEMORY_ORDER_RELAXED))
                {
                    _woort_atomic_fetch_add_explicit(
                        ctx->m_ops, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
                }
                else
                {
                    _woort_mem_chunk_free_page(ctx->m_chunk, p);
                }
            }
        }
    }

    for (int s = 0; s < T8_K_SLOTS; s++)
    {
        void* p = _woort_atomic_exchange_explicit(
            &ctx->m_slots[s], NULL, WOORT_ATOMIC_MEMORY_ORDER_ACQ_REL);
        if (p)
            _woort_mem_chunk_free_page(ctx->m_chunk, (woort_MemPageHead_t*)p);
    }
}

TEST(alloc_free_interleaved_stress)
{
    woort_MemChunk_t chunk;
    CHECK(_woort_mem_chunk_init(&chunk, 8 * 1024 * 1024));

    woort_AtomicPtr_t slots[T8_K_SLOTS];
    for (int i = 0; i < T8_K_SLOTS; i++)
        _woort_atomic_init(&slots[i], NULL);

    woort_AtomicInt32_t ops;
    _woort_atomic_init(&ops, 0);

    T8Ctx ctxs[T8_K_THREADS];
    woort_Thread_t* threads[T8_K_THREADS];

    for (int i = 0; i < T8_K_THREADS; i++)
    {
        ctxs[i] = (T8Ctx){
            .m_chunk = &chunk, .m_tid = i,
            .m_slots = slots, .m_ops = &ops,
        };
        CHECK(_woort_thread_start(_t8_worker, &ctxs[i], &threads[i]));
    }
    for (int i = 0; i < T8_K_THREADS; i++)
        _woort_thread_join(threads[i]);

    CHECK_GE((int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED), 100);
    printf("    ops=%d\n",
        (int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED));

    _woort_mem_chunk_deinit(&chunk);
}

/* ================================================================ */
/* Test 9: no_double_alloc                                          */
/* ================================================================ */

#define T9_K_THREADS 8
#define T9_K_ITERS   300

typedef struct {
    woort_MemChunk_t*   m_chunk;
    woort_AtomicInt32_t* m_ops;
} T9Ctx;

static void _t9_worker(void* user_data)
{
    T9Ctx* ctx = (T9Ctx*)user_data;
    for (int i = 0; i < T9_K_ITERS; i++)
    {
        woort_MemPageHead_t* pages[3] = { NULL, NULL, NULL };
        int count = 0;

        for (int j = 0; j < 3; j++)
        {
            pages[j] = _woort_mem_chunk_allocate_page(ctx->m_chunk);
            if (pages[j])
                count++;
            else
                break;
        }

        for (int a = 0; a < count; a++)
            for (int b = a + 1; b < count; b++)
                CHECK_NE(pages[a], pages[b]);

        for (int j = 0; j < count; j++)
            _woort_mem_chunk_free_page(ctx->m_chunk, pages[j]);

        _woort_atomic_fetch_add_explicit(
            ctx->m_ops, count, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
    }
}

TEST(no_double_alloc)
{
    woort_MemChunk_t chunk;
    CHECK(_woort_mem_chunk_init(&chunk, 2 * 1024 * 1024));

    woort_AtomicInt32_t ops;
    _woort_atomic_init(&ops, 0);

    T9Ctx ctxs[T9_K_THREADS];
    woort_Thread_t* threads[T9_K_THREADS];

    for (int i = 0; i < T9_K_THREADS; i++)
    {
        ctxs[i] = (T9Ctx){ .m_chunk = &chunk, .m_ops = &ops };
        CHECK(_woort_thread_start(_t9_worker, &ctxs[i], &threads[i]));
    }
    for (int i = 0; i < T9_K_THREADS; i++)
        _woort_thread_join(threads[i]);

    CHECK_GE((int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED), 100);
    printf("    ops=%d\n",
        (int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED));

    _woort_mem_chunk_deinit(&chunk);
}

/* ================================================================ */
/* Test 10: huge_page_non_overlapping                              */
/* ================================================================ */

#define T10_K_THREADS 6
#define T10_K_ITERS   200

typedef struct {
    woort_MemChunk_t*   m_chunk;
    int                m_tid;
    woort_AtomicInt32_t* m_ops;
    woort_Spinlock_t*    m_addr_mx;
    woort_HashMap_t*     m_allocated;
} T10Ctx;

static void _t10_worker(void* user_data)
{
    T10Ctx* ctx = (T10Ctx*)user_data;
    Prng rng;
    _prng_seed(&rng, (uint64_t)(ctx->m_tid * 31337));

    for (int i = 0; i < T10_K_ITERS; i++)
    {
        int order = _prng_range(&rng, 0, 4);
        size_t sz = K_PAGE_SIZE * ((size_t)1 << order);
        woort_MemPageHead_t* p = _woort_mem_chunk_allocate_huge_page(ctx->m_chunk, sz);

        if (p)
        {
            CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, p), p);

            _woort_spinlock_lock(ctx->m_addr_mx);
            {
                bool contains = _woort_hashmap_contains(ctx->m_allocated, &p);
                CHECK(!contains);
                (void)_woort_hashmap_insert(ctx->m_allocated, &p, NULL);
                (void)_woort_hashmap_remove(ctx->m_allocated, &p);
            }
            _woort_spinlock_unlock(ctx->m_addr_mx);

            _woort_mem_chunk_free_page(ctx->m_chunk, p);
            _woort_atomic_fetch_add_explicit(
                ctx->m_ops, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
        }
    }
}

TEST(huge_page_non_overlapping)
{
    woort_MemChunk_t chunk;
    CHECK(_woort_mem_chunk_init(&chunk, 16 * 1024 * 1024));

    woort_AtomicInt32_t ops;
    _woort_atomic_init(&ops, 0);

    woort_Spinlock_t addr_mx;
    _woort_spinlock_init(&addr_mx);

    woort_HashMap_t allocated;
    _woort_hashmap_init(&allocated, sizeof(woort_MemPageHead_t*), 0,
        _woort_util_ptr_hash, _woort_util_ptr_equal);

    T10Ctx ctxs[T10_K_THREADS];
    woort_Thread_t* threads[T10_K_THREADS];

    for (int i = 0; i < T10_K_THREADS; i++)
    {
        ctxs[i] = (T10Ctx){
            .m_chunk = &chunk, .m_tid = i, .m_ops = &ops,
            .m_addr_mx = &addr_mx, .m_allocated = &allocated,
        };
        CHECK(_woort_thread_start(_t10_worker, &ctxs[i], &threads[i]));
    }
    for (int i = 0; i < T10_K_THREADS; i++)
        _woort_thread_join(threads[i]);

    CHECK_GE((int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED), 100);
    printf("    ops=%d\n",
        (int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED));

    _woort_hashmap_deinit(&allocated);
    _woort_spinlock_deinit(&addr_mx);
    _woort_mem_chunk_deinit(&chunk);
}

/* ================================================================ */
/* Test 11: long_running_stress (timed)                             */
/* ================================================================ */

#define T11_K_THREADS  10
#define T11_DURATION   3000

typedef struct {
    woort_MemChunk_t*   m_chunk;
    int                m_tid;
    woort_AtomicUInt8_t* m_stop;
    woort_AtomicInt64_t* m_total_alloc;
    woort_AtomicInt64_t* m_total_free;
    woort_AtomicInt64_t* m_alloc_fail;
} T11Ctx;

static void _t11_worker(void* user_data)
{
    T11Ctx* ctx = (T11Ctx*)user_data;
    Prng rng;
    _prng_seed(&rng, (uint64_t)(ctx->m_tid + 0xDEAD));

    while (!_woort_atomic_load_explicit(ctx->m_stop, WOORT_ATOMIC_MEMORY_ORDER_RELAXED))
    {
        woort_MemPageHead_t* p = NULL;
        int c = _prng_range(&rng, 0, 3);

        if (c == 0)
        {
            p = _woort_mem_chunk_allocate_page(ctx->m_chunk);
        }
        else if (c <= 2)
        {
            p = _woort_mem_chunk_allocate_huge_page(ctx->m_chunk, K_PAGE_SIZE * 2);
        }
        else
        {
            int order = _prng_range(&rng, 0, 3);
            p = _woort_mem_chunk_allocate_huge_page(
                ctx->m_chunk, K_PAGE_SIZE * ((size_t)1 << order));
        }

        if (p)
        {
            CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, p), p);
            _woort_atomic_fetch_add_explicit(
                ctx->m_total_alloc, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

            int64_t cur = (int64_t)_woort_atomic_load_explicit(
                ctx->m_total_alloc, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
            if (cur % 3 != 0)
                _spin_yield();

            _woort_mem_chunk_free_page(ctx->m_chunk, p);
            _woort_atomic_fetch_add_explicit(
                ctx->m_total_free, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
        }
        else
        {
            _woort_atomic_fetch_add_explicit(
                ctx->m_alloc_fail, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
            _spin_yield();
        }
    }
}

TEST(long_running_stress)
{
    woort_MemChunk_t chunk;
    CHECK(_woort_mem_chunk_init(&chunk, 32 * 1024 * 1024));

    woort_AtomicUInt8_t stop;
    woort_AtomicInt64_t total_alloc, total_free, alloc_fail;
    _woort_atomic_init(&stop, 0);
    _woort_atomic_init(&total_alloc, 0);
    _woort_atomic_init(&total_free, 0);
    _woort_atomic_init(&alloc_fail, 0);

    T11Ctx ctxs[T11_K_THREADS];
    woort_Thread_t* threads[T11_K_THREADS];

    for (int i = 0; i < T11_K_THREADS; i++)
    {
        ctxs[i] = (T11Ctx){
            .m_chunk = &chunk, .m_tid = i, .m_stop = &stop,
            .m_total_alloc = &total_alloc, .m_total_free = &total_free,
            .m_alloc_fail = &alloc_fail,
        };
        CHECK(_woort_thread_start(_t11_worker, &ctxs[i], &threads[i]));
    }

    _woort_thread_sleep_ms(T11_DURATION);
    _woort_atomic_store_explicit(&stop, 1, WOORT_ATOMIC_MEMORY_ORDER_RELEASE);

    for (int i = 0; i < T11_K_THREADS; i++)
        _woort_thread_join(threads[i]);

    int64_t alloc_cnt = (int64_t)_woort_atomic_load_explicit(
        &total_alloc, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
    int64_t free_cnt = (int64_t)_woort_atomic_load_explicit(
        &total_free, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
    int64_t fail_cnt = (int64_t)_woort_atomic_load_explicit(
        &alloc_fail, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

    CHECK_GE(alloc_cnt, 100);
    CHECK_EQ(alloc_cnt, free_cnt);
    printf("    alloc=%lld free=%lld fail=%lld\n",
        (long long)alloc_cnt, (long long)free_cnt, (long long)fail_cnt);

    _woort_mem_chunk_deinit(&chunk);
}

/* ================================================================ */
/* Test 12: max_concurrency_stress                                  */
/* ================================================================ */

typedef struct {
    woort_MemChunk_t*   m_chunk;
    woort_AtomicInt32_t* m_ops;
} T12Ctx;

static void _t12_worker(void* user_data)
{
    T12Ctx* ctx = (T12Ctx*)user_data;
    for (int i = 0; i < 1000; i++)
    {
        woort_MemPageHead_t* a = _woort_mem_chunk_allocate_page(ctx->m_chunk);
        woort_MemPageHead_t* b = _woort_mem_chunk_allocate_page(ctx->m_chunk);
        if (a && b)
        {
            CHECK_NE(a, b);
            _woort_mem_chunk_free_page(ctx->m_chunk, b);
            _woort_mem_chunk_free_page(ctx->m_chunk, a);
            _woort_atomic_fetch_add_explicit(
                ctx->m_ops, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
        }
        else
        {
            if (a) _woort_mem_chunk_free_page(ctx->m_chunk, a);
            if (b) _woort_mem_chunk_free_page(ctx->m_chunk, b);
        }
    }
}

TEST(max_concurrency_stress)
{
    woort_MemChunk_t chunk;
    CHECK(_woort_mem_chunk_init(&chunk, 16 * 1024 * 1024));

    unsigned hw = _test_hardware_concurrency();
    int k_threads = (int)(hw * 4 > 8 ? hw * 4 : 8);

    woort_AtomicInt32_t ops;
    _woort_atomic_init(&ops, 0);

    /* Cap at 64 threads to avoid excessive stack usage */
    if (k_threads > 64) k_threads = 64;

    T12Ctx ctxs[64];
    woort_Thread_t* threads[64];

    for (int i = 0; i < k_threads; i++)
    {
        ctxs[i] = (T12Ctx){ .m_chunk = &chunk, .m_ops = &ops };
        CHECK(_woort_thread_start(_t12_worker, &ctxs[i], &threads[i]));
    }
    for (int i = 0; i < k_threads; i++)
        _woort_thread_join(threads[i]);

    CHECK_GE((int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED), 100);
    printf("    threads=%d ops=%d\n", k_threads,
        (int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED));

    _woort_mem_chunk_deinit(&chunk);
}

/* ================================================================ */
/* Test 13: rapid_alloc_free_burst                                  */
/* ================================================================ */

#define T13_K_THREADS 8
#define T13_K_BURSTS  50

typedef struct {
    woort_MemChunk_t*   m_chunk;
    woort_AtomicInt32_t* m_ops;
} T13Ctx;

static void _t13_worker(void* user_data)
{
    T13Ctx* ctx = (T13Ctx*)user_data;
    woort_MemPageHead_t* batch[50];

    for (int burst = 0; burst < T13_K_BURSTS; burst++)
    {
        int count = 0;
        for (int j = 0; j < 50; j++)
        {
            batch[j] = _woort_mem_chunk_allocate_page(ctx->m_chunk);
            if (batch[j])
                count++;
        }

        for (int j = 0; j < count; j++)
        {
            CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, batch[j]), batch[j]);
            if (batch[j])
                _woort_mem_chunk_free_page(ctx->m_chunk, batch[j]);
        }

        _woort_atomic_fetch_add_explicit(
            ctx->m_ops, count, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
    }
}

TEST(rapid_alloc_free_burst)
{
    woort_MemChunk_t chunk;
    CHECK(_woort_mem_chunk_init(&chunk, 32 * 1024 * 1024));

    woort_AtomicInt32_t ops;
    _woort_atomic_init(&ops, 0);

    T13Ctx ctxs[T13_K_THREADS];
    woort_Thread_t* threads[T13_K_THREADS];

    for (int i = 0; i < T13_K_THREADS; i++)
    {
        ctxs[i] = (T13Ctx){ .m_chunk = &chunk, .m_ops = &ops };
        CHECK(_woort_thread_start(_t13_worker, &ctxs[i], &threads[i]));
    }
    for (int i = 0; i < T13_K_THREADS; i++)
        _woort_thread_join(threads[i]);

    CHECK_GE((int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED), 2000);
    printf("    ops=%d\n",
        (int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED));

    _woort_mem_chunk_deinit(&chunk);
}

/* ================================================================ */
/* Test 14: sequential_after_parallel                               */
/* ================================================================ */

TEST(sequential_after_parallel)
{
    woort_MemChunk_t chunk;
    CHECK(_woort_mem_chunk_init(&chunk, 4 * 1024 * 1024));

    woort_MemPageHead_t* pages[128];
    for (int i = 0; i < 128; i++)
    {
        pages[i] = _woort_mem_chunk_allocate_page(&chunk);
        CHECK(pages[i] != NULL);
    }
    CHECK(_woort_mem_chunk_allocate_page(&chunk) == NULL);

    for (int i = 0; i < 128; i++)
        _woort_mem_chunk_free_page(&chunk, pages[i]);

    woort_MemPageHead_t* huge =
        _woort_mem_chunk_allocate_huge_page(&chunk, 128 * K_PAGE_SIZE);
    CHECK(huge != NULL);
    _woort_mem_chunk_free_page(&chunk, huge);

    for (int i = 0; i < 64; i++)
    {
        woort_MemPageHead_t* p = _woort_mem_chunk_allocate_page(&chunk);
        CHECK(p != NULL);
        _woort_mem_chunk_free_page(&chunk, p);
    }

    _woort_mem_chunk_deinit(&chunk);
}

/* ================================================================ */
/* Test 15: zigzag_order_allocation                                 */
/* ================================================================ */

#define T15_K_THREADS 6
#define T15_K_ROUNDS  150

typedef struct {
    woort_MemChunk_t*   m_chunk;
    woort_AtomicInt32_t* m_ops;
} T15Ctx;

static void _t15_worker(void* user_data)
{
    T15Ctx* ctx = (T15Ctx*)user_data;
    for (int r = 0; r < T15_K_ROUNDS; r++)
    {
        woort_MemPageHead_t* huge =
            _woort_mem_chunk_allocate_huge_page(ctx->m_chunk, K_PAGE_SIZE * 8);
        if (!huge) continue;

        CHECK_EQ(_woort_mem_chunk_validate(ctx->m_chunk, huge), huge);

        woort_MemPageHead_t* small[4] = { NULL };
        for (int s = 0; s < 4; s++)
            small[s] = _woort_mem_chunk_allocate_page(ctx->m_chunk);

        _woort_mem_chunk_free_page(ctx->m_chunk, huge);

        for (int s = 0; s < 4; s++)
        {
            if (small[s])
                _woort_mem_chunk_free_page(ctx->m_chunk, small[s]);
        }

        _woort_atomic_fetch_add_explicit(
            ctx->m_ops, 1, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
    }
}

TEST(zigzag_order_allocation)
{
    woort_MemChunk_t chunk;
    CHECK(_woort_mem_chunk_init(&chunk, 16 * 1024 * 1024));

    woort_AtomicInt32_t ops;
    _woort_atomic_init(&ops, 0);

    T15Ctx ctxs[T15_K_THREADS];
    woort_Thread_t* threads[T15_K_THREADS];

    for (int i = 0; i < T15_K_THREADS; i++)
    {
        ctxs[i] = (T15Ctx){ .m_chunk = &chunk, .m_ops = &ops };
        CHECK(_woort_thread_start(_t15_worker, &ctxs[i], &threads[i]));
    }
    for (int i = 0; i < T15_K_THREADS; i++)
        _woort_thread_join(threads[i]);

    CHECK_GE((int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED), 50);
    printf("    ops=%d\n",
        (int)_woort_atomic_load_explicit(&ops, WOORT_ATOMIC_MEMORY_ORDER_RELAXED));

    _woort_mem_chunk_deinit(&chunk);
}

/* ================================================================ */
/* main                                                            */
/* ================================================================ */

int main(void)
{
    printf("=== Chunk Parallel Stress Tests ===\n\n");

    RUN_TEST(massive_parallel_alloc_free);
    RUN_TEST(multi_chunk_parallel_isolated);
    for (int i = 0; i < 50; ++i)
        RUN_TEST(producer_consumer_pattern);
    RUN_TEST(mixed_order_concurrent);
    RUN_TEST(validate_under_pressure);
    RUN_TEST(near_exhaustion_thrash);
    RUN_TEST(random_power2_allocations);
    RUN_TEST(alloc_free_interleaved_stress);
    RUN_TEST(no_double_alloc);
    RUN_TEST(huge_page_non_overlapping);
    RUN_TEST(long_running_stress);
    RUN_TEST(max_concurrency_stress);
    RUN_TEST(rapid_alloc_free_burst);
    RUN_TEST(sequential_after_parallel);
    RUN_TEST(zigzag_order_allocation);

    printf("\n=== %d failures ===\n", s_failures);
    return s_failures > 0 ? 1 : 0;
}

#else

int main(void)
{}

#endif
