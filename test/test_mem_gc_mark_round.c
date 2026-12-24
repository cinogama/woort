/*
test_mem_gc_mark_round.c

A unit keeps the mark of the round that marked it: the sweep writes nothing to
a survivor. The next round tells its own mark from the older one by the round
stored in the unit head. Two rounds pin both directions:

  * a unit marked in the first round and still reachable in the second one
    is marked again and survives the second sweep;
  * a unit marked in the first round and unreachable in the second one is
    freed by the second sweep.

A gray that a write barrier from outside the GC scope parked in an earlier
round is popped and scanned in a later one, with nothing else referring to
it: the round it is scanned in is then what keeps it through the sweep.

Reachability comes from the root set, which the collector marks itself at the
start of every round, so no VM takes part.
*/

#ifdef WOORT_STATIC_LIB

/* 混含内部头（woort_mem_unit.h）需要完整版 woort_Value，
   与库内编译单元一致地声明 WOORT_IMPL；静态库下 WOORT_API 为空，链接不受影响 */
#define WOORT_IMPL 1

#include "woort.h"

#include "woort_atomic.h"
#include "woort_mem.h"
#include "woort_mem_gc.h"
#include "woort_mem_unit.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

enum
{
    /* 等回收推进到指定位置的上限，超时即失败，免得拖住整个测试集 */
    WAIT_LIMIT_MS = 10000,
};

WOORT_NODISCARD static bool _unit_keeps_mark_of_current_round(void* unit)
{
    woort_MemUnitHead_t* const head = (woort_MemUnitHead_t*)unit - 1;
    const uint16_t state = _woort_atomic_load_explicit(
        &head->m_mark_state, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

    return WOORT_MEM_UNIT_LIFE_FULL_MARKED
            == WOORT_MEM_UNIT_STATE_LIFE(state)
        && WOORT_MEM_UNIT_STATE_ROUND(state)
            == g_woort_mem_gc_marking_round_counter;
}

/* 迟到的灰色带着它被置灰那一轮的轮次跨轮留在 worker 的工作表里，下一轮没有任何引用
   指向它，它只被弹出并扫描：扫描结束时写回的是本轮的轮次，清扫因此认它作本轮标记 */
WOORT_NODISCARD static bool _parked_gray_counts_for_the_round_that_scans_it(void)
{
    void* const parked = _woort_mem_allocate_begin(sizeof(void*));
    void* const holder = _woort_mem_allocate_begin(sizeof(void*));
    if (parked == NULL || holder == NULL)
    {
        printf("  [FAIL] allocation of the parked gray and its holder.\n");
        return false;
    }
    *(void**)holder = parked;
    _woort_mem_allocate_end(parked, WOORT_MEM_ATTRIB_NEED_SWEEP);
    _woort_mem_allocate_end_as_root(
        holder, WOORT_MEM_ATTRIB_NEED_SWEEP | WOORT_MEM_ATTRIB_AUTO_MARK);

    /* 先经 holder 活过一轮：此后清扫不再对它用新单元的那条豁免，它能否留下只看标记 */
    _woort_mem_trigger_gc(false);

    bool ok = _unit_keeps_mark_of_current_round(parked);
    if (!ok)
    {
        printf("  [FAIL] the unit to park was not marked while a root "
               "referred to it.\n");
    }

    /* holder 不再是根：parked 从此没有任何引用指向它 */
    _woort_mem_remove_from_root_set(holder);

    if (ok)
    {
        /* 没有回收在进行。把它写成刚结束那一轮留下的灰色，放进一个 worker 的本地
           工作表，如同作用域之外的写屏障迟到的置灰 */
        woort_MemUnitHead_t* const head = (woort_MemUnitHead_t*)parked - 1;
        _woort_atomic_store_explicit(
            &head->m_mark_state,
            WOORT_MEM_UNIT_STATE(
                WOORT_MEM_UNIT_LIFE_SELF_MARKED,
                g_woort_mem_gc_marking_round_counter),
            WOORT_ATOMIC_MEMORY_ORDER_RELAXED);

        woort_MemGCWorker_t* const worker = &g_woort_mem_gc->m_gc_worker_threads[0];
        _woort_spinlock_lock(&worker->m_local_work_spin_for_root);
        const bool queued =
            _woort_vector_push_back(&worker->m_local_work, 1, &head);
        _woort_spinlock_unlock(&worker->m_local_work_spin_for_root);

        ok = queued;
        if (!ok)
            printf("  [FAIL] the parked gray could not be queued.\n");
    }

    if (ok)
    {
        /* 这一轮里它只被弹出并扫描 */
        _woort_mem_trigger_gc(false);

        if (_woort_mem_validate_addr(parked) == NULL)
        {
            printf("  [FAIL] a gray parked from an earlier round was swept "
                   "although it was scanned in this one.\n");
            ok = false;
        }
        else if (!_unit_keeps_mark_of_current_round(parked))
        {
            printf("  [FAIL] a gray scanned in this round did not end with "
                   "this round's mark.\n");
            ok = false;
        }
    }
    return ok;
}

/* 清扫对新单元网开一面的条件之一，是分配时记下的回收周期号与当前相同；单元头里只存
   得下周期号的低位，周期号绕回之后两者又会相同。这里让周期号前进 256：只比较低 8 位的
   话，本轮里分配的单元会被当成新单元而逃过本轮的清扫 */
WOORT_NODISCARD static bool _unit_of_256_cycles_ago_is_swept(void)
{
    woort_MemGC_t* const gc = g_woort_mem_gc;
    const uint64_t cycle_before = _woort_atomic_load_explicit(
        &gc->m_gc_cycle_count, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
    const uint8_t round_before =
        *(volatile uint8_t*)&g_woort_mem_gc_marking_round_counter;

    /* 拿住 worker 汇报完成要用的锁，回收便停在这一轮的并行标记之前：
       轮次已经更新，清扫还没开始 */
    _woort_mutex_lock(gc->m_gc_worker_threshold_mx);
    _woort_mem_trigger_gc(true);

    bool ok = false;
    for (int waited = 0; waited < WAIT_LIMIT_MS; ++waited)
    {
        if (*(volatile uint8_t*)&g_woort_mem_gc_marking_round_counter
            != round_before)
        {
            ok = true;
            break;
        }
        _woort_thread_sleep_ms(1);
    }

    /* 本轮的新单元：从现在到本轮清扫之间没有任何引用指向它 */
    void* fresh = NULL;
    if (ok)
    {
        fresh = _woort_mem_allocate_begin(sizeof(void*));
        if (fresh == NULL)
        {
            printf("  [FAIL] allocation of the unit of the current round.\n");
            ok = false;
        }
        else
        {
            _woort_mem_allocate_end(fresh, WOORT_MEM_ATTRIB_NEED_SWEEP);

            (void)_woort_atomic_fetch_add_explicit(
                &gc->m_gc_cycle_count, 256, WOORT_ATOMIC_MEMORY_ORDER_RELAXED);
        }
    }
    else
        printf("  [FAIL] the round did not start.\n");

    /* 放行这一轮 */
    _woort_mutex_unlock(gc->m_gc_worker_threshold_mx);

    if (ok)
    {
        bool swept = false;
        for (int waited = 0; waited < WAIT_LIMIT_MS; ++waited)
        {
            if (_woort_atomic_load_explicit(
                    &gc->m_gc_cycle_count, WOORT_ATOMIC_MEMORY_ORDER_RELAXED)
                > cycle_before + 256)
            {
                swept = true;
                break;
            }
            _woort_thread_sleep_ms(1);
        }

        if (!swept)
        {
            printf("  [FAIL] the round did not finish.\n");
            ok = false;
        }
        else if (_woort_mem_validate_addr(fresh) != NULL)
        {
            /* 它没有被标记，也不是自上次清扫以来分配的：本轮就该回收 */
            printf("  [FAIL] a unit allocated 256 cycles of the counter ago "
                   "was taken for new and survived its sweep.\n");
            ok = false;
        }
    }
    return ok;
}

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    woort_init(0, NULL);

    int failed = 0;
    void* const kept = _woort_mem_allocate_begin(sizeof(void*));
    void* const dropped = _woort_mem_allocate_begin(sizeof(void*));
    if (kept == NULL || dropped == NULL)
    {
        printf("test_mem_gc_mark_round: FAILED (allocation)\n");
        return 1;
    }
    _woort_mem_allocate_end_as_root(kept, WOORT_MEM_ATTRIB_NEED_SWEEP);
    _woort_mem_allocate_end_as_root(dropped, WOORT_MEM_ATTRIB_NEED_SWEEP);

    /* 第一轮：两个单元都是根，都被标记 */
    _woort_mem_trigger_gc(false);

    if (!_unit_keeps_mark_of_current_round(kept)
        || !_unit_keeps_mark_of_current_round(dropped))
    {
        printf("  [FAIL] the sweep did not leave the first round's mark "
               "on a survivor.\n");
        failed = 1;
    }

    /* 第二轮：dropped 不再是根，也没有别的引用指向它 */
    _woort_mem_remove_from_root_set(dropped);
    _woort_mem_trigger_gc(false);

    if (!_unit_keeps_mark_of_current_round(kept))
    {
        printf("  [FAIL] a unit marked in the first round was not marked "
               "again in the second.\n");
        failed = 1;
    }

    if (_woort_mem_validate_addr(dropped) != NULL)
    {
        printf("  [FAIL] a unit unreachable in the second round survived "
               "its sweep.\n");
        failed = 1;
    }

    /* 第三、四轮：迟到的灰色跨轮留在工作表里 */
    if (!_parked_gray_counts_for_the_round_that_scans_it())
        failed = 1;

    /* 第五轮：周期号绕回之后，本轮的新单元不再被当成新单元 */
    if (!_unit_of_256_cycles_ago_is_swept())
        failed = 1;

    printf("checks done (failed=%d).\n", failed);
    fflush(stdout);

    /* 关机要靠回收清空堆：kept 不能再是根 */
    _woort_mem_remove_from_root_set(kept);
    woort_shutdown();

    if (failed == 0)
        printf("test_mem_gc_mark_round: PASS\n");
    else
        printf("test_mem_gc_mark_round: FAILED\n");
    return failed;
}

#else

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;
}

#endif
