#pragma once

/*
woort_gc.h
*/

#include "woort_diagnosis.h"
#include "woort_vm.h"
#include "woort_threads.h"
#include "woort_value.h"

#include "woort_mem.h"

#include <stdbool.h>

WOORT_NODISCARD bool _woort_GC_bootup(size_t reserving_memory_size);
void _woort_GC_shutdown(void);

/* 当前线程是否持着标记同步锁（woort_GC_sync_marking_lock 取到、还没有放） */
WOORT_NODISCARD bool _woort_GC_sync_marking_held(void);

WOORT_NODISCARD bool _woort_GC_register_root_vm(
    const struct woort_VMRuntime* vmruntime);
void _woort_GC_unregister_root_vm(
    const struct woort_VMRuntime* vmruntime);

typedef bool (*woort_GC_ForeachRootVMCallback)(woort_VMRuntime* vm, void* user_data);
typedef void (*woort_GC_SuspendVMJobCallback)(void* user_data);

#ifndef NDEBUG
WOORT_NODISCARD bool _woort_GC_Debug_current_thread_in_scope(void);
#endif

void _woort_GC_foreach_root_vm(
    woort_GC_ForeachRootVMCallback callback,
    void* user_data);
void _woort_GC_suspend_all_vm_to_do_sth(
    woort_GC_SuspendVMJobCallback callback,
    void* user_data);
void _woort_GC_raise_debug_request_in_next_round(void);

static inline void _woort_GC_mixed_write_barrier_gcaddr(
    void** modified_unit_addr, /* OPTIONAL */ void* src_unit)
{
    if (g_woort_mem_gc_marking_state_flag)
    {
        _woort_mem_mark_fuzzy_unit(src_unit);
        _woort_mem_mark_fuzzy_unit(*modified_unit_addr);
    }
    *modified_unit_addr = src_unit;
}

static inline void _woort_GC_mixed_write_barrier_gcunit(
    void** modified_unit_addr, /* OPTIONAL */ void* src_unit)
{
    if (g_woort_mem_gc_marking_state_flag)
    {
        _woort_mem_mark_unit_head(src_unit);
        _woort_mem_mark_fuzzy_unit_head(*modified_unit_addr);
    }
    *modified_unit_addr = src_unit;
}

static inline void _woort_GC_mixed_write_barrier_value(
    woort_Value* modified_value, woort_Value src_value)
{
    if (g_woort_mem_gc_marking_state_flag)
    {
        _woort_mem_mark_fuzzy_unit(src_value.m_gcinstance);
        _woort_mem_mark_fuzzy_unit(modified_value->m_gcinstance);
    }
    *modified_value = src_value;
}

static inline void _woort_GC_mixed_write_barrier_dynbox(
    woort_DynBox_t* modified_box, woort_DynBox_t src_box)
{
    if (g_woort_mem_gc_marking_state_flag)
    {
        if (src_box.m_boxed != 0
            && 0 == (src_box.m_boxed & 0b0111))
        {
            _woort_mem_mark_unit_head(_woort_boxed_to_gcunit(src_box.m_boxed));
        }
        if (modified_box->m_boxed != 0
            && 0 == (modified_box->m_boxed & 0b0111))
        {
            _woort_mem_mark_fuzzy_unit_head(_woort_boxed_to_gcunit(modified_box->m_boxed));
        }
    }
    *modified_box = src_box;
}

static inline void _woort_GC_delete_barrier_gcaddr(
    /* OPTIONAL */ void* addr)
{
    if (g_woort_mem_gc_marking_state_flag)
        _woort_mem_mark_fuzzy_unit(addr);
}

static inline void _woort_GC_delete_barrier_gcunit(
    /* OPTIONAL */ void* unit)
{
    if (g_woort_mem_gc_marking_state_flag)
        _woort_mem_mark_fuzzy_unit_head(unit);
}

static inline void _woort_GC_delete_barrier_value(
    woort_Value value)
{
    if (g_woort_mem_gc_marking_state_flag)
        _woort_mem_mark_fuzzy_unit(value.m_gcinstance);
}

static inline void _woort_GC_delete_barrier_dynbox(
    woort_DynBox_t box)
{
    if (g_woort_mem_gc_marking_state_flag
        && box.m_boxed != 0 
        && 0 == (box.m_boxed & 0b0111))
    {
        _woort_mem_mark_fuzzy_unit_head(_woort_boxed_to_gcunit(box.m_boxed));
    }
}

static inline void _woort_GC_init_write_barrier_gcaddr(
    void** modified_unit_addr, /* OPTIONAL */ void* src_unit)
{
    if (g_woort_mem_gc_marking_state_flag)
    {
        _woort_mem_mark_fuzzy_unit(src_unit);
    }
    *modified_unit_addr = src_unit;
}

static inline void _woort_GC_init_write_barrier_gcunit(
    void** modified_unit_addr, /* OPTIONAL */ void* src_unit)
{
    if (g_woort_mem_gc_marking_state_flag)
    {
        _woort_mem_mark_unit_head(src_unit);
    }
    *modified_unit_addr = src_unit;
}

static inline void _woort_GC_init_write_barrier_value(
    woort_Value* modified_value, woort_Value src_value)
{
    if (g_woort_mem_gc_marking_state_flag)
    {
        _woort_mem_mark_fuzzy_unit(src_value.m_gcinstance);
    }
    *modified_value = src_value;
}

static inline void _woort_GC_init_write_barrier_dynbox(
    woort_DynBox_t* modified_box, woort_DynBox_t src_box)
{
    if (g_woort_mem_gc_marking_state_flag)
    {
        if (src_box.m_boxed != 0
            && 0 == (src_box.m_boxed & 0b0111))
        {
            _woort_mem_mark_unit_head(_woort_boxed_to_gcunit(src_box.m_boxed));
        }
    }
    *modified_box = src_box;
}
