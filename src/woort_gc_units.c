#include "woort.h"

#include "woort_gc_units.h"
#include "woort_gc.h"
#include "woort_vm.h"
#include "woort_diagnosis.h"
#include "woort_log.h"
#include "woort_vector.h"
#include "woort_threads.h"

#include <assert.h>

woort_Mutex_t* g_woort_gcunit_alloc_failed_log_mx;

WOORT_NODISCARD bool _woort_GCUnit_bootup(void)
{
    return _woort_mutex_create(&g_woort_gcunit_alloc_failed_log_mx);
}

void _woort_GCUnit_shutdown(void)
{
    _woort_mutex_destroy(g_woort_gcunit_alloc_failed_log_mx);
}

void _woort_GCUnit_alloc_failed(void)
{
    woort_Value* osp = NULL;
    woort_VMRuntime* current_vm = NULL;

    /*
     * 同步触发的回收要等这一轮结束，而 GC 在一轮开始之前、关掉标记之后，都要先等标记同步锁的
     * 持有者放锁：当前线程持着这把锁时（往常量池、静态区里写值的调用方按约定持着它）先放掉，
     * 回收之后再取回来。
     */
    const bool marking_scope = _woort_GC_sync_marking_held();
    if (marking_scope)
        woort_GC_sync_marking_unlock();

    if (t_woort_this_thread_vm != NULL)
    {
        current_vm = t_woort_this_thread_vm;

        _woort_mutex_lock(g_woort_gcunit_alloc_failed_log_mx);
        {
            _woort_log(WOORT_ANSI_HIY "GC Allocate failed " WOORT_ANSI_RST ", ");
            woort_VMRuntime_print_backtrace(current_vm, 8);
        }
        _woort_mutex_unlock(g_woort_gcunit_alloc_failed_log_mx);

        osp = current_vm->m_sp;
        current_vm->m_sp = current_vm->m_stack;

        (void)woort_vm_swap(NULL);
    }

    _woort_mem_trigger_gc(false);

    if (marking_scope)
    {
        const bool locked = woort_GC_sync_marking_lock();
        assert(locked);
        (void)locked;
    }

    if (current_vm != NULL)
    {
        assert(osp != NULL);

        (void)woort_vm_swap(current_vm);
        current_vm->m_sp = osp;
    }
}