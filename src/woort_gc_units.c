#include "woort.h"

#include "woort_gc_units.h"
#include "woort_codeenv.h"
#include "woort_gc.h"
#include "woort_vm.h"
#include "woort_diagnosis.h"
#include "woort_log.h"
#include "woort_vector.h"
#include "woort_threads.h"

#include <assert.h>

woort_Mutex* g_gcunit_alloc_failed_log_mx;

WOORT_NODISCARD bool woort_GCUnit_bootup(void)
{
    return woort_mutex_create(&g_gcunit_alloc_failed_log_mx);
}

void woort_GCUnit_shutdown(void)
{
    woort_mutex_destroy(g_gcunit_alloc_failed_log_mx);
}

/*
 * 常量都在调用方处于 GC 作用域时分配（见 woort_CodeEnv_set_const_* 的说明）。
 * cenv 在这里已经用不上：以前分配失败时要靠它放开 CodeEnv 的锁，现在由 _woort_GCUnit_alloc_failed()
 * 放掉当前线程可能持有的标记同步锁。
 */
WOORT_NODISCARD void* _woort_GCUnit_alloc_for_env_constant(
    woort_CodeEnv* cenv, size_t size)
{
    (void)cenv;

    void* ptr;
    do
    {
        ptr = woort_mem_allocate_begin(size);

        if (ptr != NULL)
            break;

        _woort_GCUnit_alloc_failed();

    } while (true);

    return ptr;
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
    const bool marking_scope = woort_GC_sync_marking_held();
    if (marking_scope)
        woort_GC_sync_marking_unlock();

    if (WOORT_t_this_thread_vm != NULL)
    {
        current_vm = WOORT_t_this_thread_vm;

        woort_mutex_lock(g_gcunit_alloc_failed_log_mx);
        {
            woort_log(WOORT_ANSI_HIY "GC Allocate failed " WOORT_ANSI_RST ", ");
            woort_VMRuntime_print_backtrace(current_vm, 8);
        }
        woort_mutex_unlock(g_gcunit_alloc_failed_log_mx);

        osp = current_vm->m_sp;
        current_vm->m_sp = current_vm->m_stack;

        (void)woort_vm_swap(NULL);
    }

    woort_mem_trigger_gc(false);

    if (marking_scope)
    {
        const bool locked = woort_GC_sync_marking_lock();
        assert(locked);
    }

    if (current_vm != NULL)
    {
        assert(osp != NULL);

        (void)woort_vm_swap(current_vm);
        current_vm->m_sp = osp;
    }
}