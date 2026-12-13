#pragma once

/*
woort_gc_vec_types.h
*/

#include "woort_value_types.h"

#include <stddef.h>

typedef struct woort_GCVec_t
{
    woort_GCUnit_t    m_gc_unit;
    /* =========================== */
    size_t          m_space;
    size_t          m_length;
    /* OPTIONAL */ woort_DynBox_t*
                    m_datas;

}woort_GCVec_t;
