#pragma once

/*
woort_gc_closure.h
*/

#include "woort_gc_closure_types.h"

#include "woort_gc_units.h"
#include "woort_value.h"

#include <stddef.h>

extern const woort_GCUnitProxy_t WOORT_GCCLOSURE_UNIT_PROXY;

WOORT_NODISCARD woort_GCClosure_t* _woort_GCClosure_new_script_func(
    const woort_Bytecode* func);
WOORT_NODISCARD woort_GCClosure_t* _woort_GCClosure_new_native_func(
    woort_NativeFunction func);

WOORT_NODISCARD woort_GCClosure_t* _woort_GCClosure_new(
    const woort_GCClosure_t* func, size_t captured_count);
