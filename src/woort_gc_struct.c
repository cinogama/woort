#include "woort.h"

#include "woort_gc_struct.h"

#include "woort_mem.h"

const woort_GCUnitProxy_t WOORT_GCSTRUCT_UNIT_PROXY = {
    .m_destructor = NULL,
    .m_marker = NULL,
};

WOORT_NODISCARD woort_GCStruct_t* _woort_GCStruct_new(size_t struct_size)
{
    woort_GCStruct_t* const gcstruct = _woort_GCUnit_alloc_delay_init(
        sizeof(woort_GCStruct_t) 
        + struct_size * sizeof(woort_Value));

    gcstruct->m_gc_unit.m_proxy = &WOORT_GCSTRUCT_UNIT_PROXY;
    gcstruct->m_size = struct_size;

    _woort_GCUnit_init_delay_alloc(A, gcstruct);

    return gcstruct;
}
