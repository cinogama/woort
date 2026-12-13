#pragma once

/*
woort_gc_map_types.h
*/

#include "woort_value_types.h"

#include <stddef.h>
#include <stdint.h>

typedef struct woort_GCMapBucket_t
{
    uint32_t m_next;
    uint32_t m_prev;

    woort_DynBox_t m_key;
    woort_DynBox_t m_val;

} woort_GCMapBucket_t;

struct woort_GCMap_t
{
    woort_GCUnit_t        m_gc_unit;
    /* =========================== */
    size_t              m_mask;
    size_t              m_size;
    /* OPTIONAL */ uint32_t* m_entries;
    /* OPTIONAL */ woort_GCMapBucket_t* m_buckets;
};
