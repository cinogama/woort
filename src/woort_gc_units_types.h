#pragma once

/*
woort_gc_units_types.h
*/

#include "woort.h"

typedef struct woort_GCUnit_t woort_GCUnit_t;

typedef void(*woort_GCUnitProxy_MarkCallback)(const woort_GCUnit_t*);
typedef void(*woort_GCUnitProxy_DestructCallback)(woort_GCUnit_t*);

typedef struct woort_GCUnitProxy_t
{
    /* OPTIONAL */ woort_GCUnitProxy_MarkCallback m_marker;
    /* OPTIONAL */ woort_GCUnitProxy_DestructCallback m_destructor;

}woort_GCUnitProxy_t;

struct woort_GCUnit_t
{
    const woort_GCUnitProxy_t* m_proxy;
};
