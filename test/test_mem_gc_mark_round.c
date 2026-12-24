/*
test_mem_gc_mark_round.c

A unit keeps the mark of the round that marked it: the sweep writes nothing to
a survivor. The next round tells its own mark from the older one by the round
stored in the unit head. Two rounds pin both directions:

  * a unit marked in the first round and still reachable in the second one
    is marked again and survives the second sweep;
  * a unit marked in the first round and unreachable in the second one is
    freed by the second sweep.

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
#include "woort_mem_unit.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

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
