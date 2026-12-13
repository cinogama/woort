#pragma once

/*
woort_gc_struct.h
*/

#include "woort_gc_struct_types.h"

#include "woort_gc_units.h"
#include "woort_value.h"

#include <stddef.h>

extern const woort_GCUnitProxy_t WOORT_GCSTRUCT_UNIT_PROXY;

WOORT_NODISCARD woort_GCStruct_t* _woort_GCStruct_new(size_t struct_size);
