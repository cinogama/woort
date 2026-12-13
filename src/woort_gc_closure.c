#include "woort.h"

#include "woort_gc_closure.h"
#include "woort_diagnosis.h"

#include "woort_mem.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

const woort_GCUnitProxy_t WOORT_GCCLOSURE_UNIT_PROXY = {
    .m_destructor = NULL,
    .m_marker = NULL,
};

WOORT_NODISCARD static woort_GCClosure_t* _gc_closure_new(size_t captured_count)
{
    woort_GCClosure_t* const gcclosure = _woort_GCUnit_alloc_delay_init(
        sizeof(woort_GCClosure_t)
        + captured_count * sizeof(woort_Value));

    gcclosure->m_gc_unit.m_proxy = &WOORT_GCCLOSURE_UNIT_PROXY;

    gcclosure->m_size = captured_count;

    _woort_GCUnit_init_delay_alloc(A, gcclosure);

    return gcclosure;
}

WOORT_NODISCARD woort_GCClosure_t* _woort_GCClosure_new_script_func(
    const woort_Bytecode* func)
{
    woort_GCClosure_t* const gcclosure = _gc_closure_new(0);

    gcclosure->m_script_function = func;
    gcclosure->m_jit_function = NULL;

    return gcclosure;
}
WOORT_NODISCARD woort_GCClosure_t* _woort_GCClosure_new_native_func(
    woort_NativeFunction func)
{
    woort_GCClosure_t* const gcclosure = _gc_closure_new(0);

    gcclosure->m_script_function = NULL;
    gcclosure->m_native_function = func;

    return gcclosure;
}

WOORT_NODISCARD woort_GCClosure_t* _woort_GCClosure_new(
    const woort_GCClosure_t* func, size_t captured_count)
{
    woort_GCClosure_t* const gcclosure = _gc_closure_new(captured_count);

    gcclosure->m_script_function = func->m_script_function;
    gcclosure->m_jit_function = func->m_jit_function;

    return gcclosure;
}
