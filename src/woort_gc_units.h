#pragma once

/*
woort_gc_units.h
*/

#include "woort_gc_units_types.h"

#include "woort_mem.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WOORT_GCUNIT_ALLOC_ATTRIB_O 0
#define WOORT_GCUNIT_ALLOC_ATTRIB_A WOORT_MEM_ATTRIB_AUTO_MARK
#define WOORT_GCUNIT_ALLOC_ATTRIB_M WOORT_MEM_ATTRIB_MARK_CALLBACK
#define WOORT_GCUNIT_ALLOC_ATTRIB_F WOORT_MEM_ATTRIB_FREE_CALLBACK

#define WOORT_GCUNIT_ALLOC_ATTRIB_AM \
    (WOORT_GCUNIT_ALLOC_ATTRIB_A | WOORT_GCUNIT_ALLOC_ATTRIB_M)
#define WOORT_GCUNIT_ALLOC_ATTRIB_AF \
    (WOORT_GCUNIT_ALLOC_ATTRIB_A | WOORT_GCUNIT_ALLOC_ATTRIB_F)
#define WOORT_GCUNIT_ALLOC_ATTRIB_MF \
    (WOORT_GCUNIT_ALLOC_ATTRIB_M | WOORT_GCUNIT_ALLOC_ATTRIB_F)
#define WOORT_GCUNIT_ALLOC_ATTRIB_AMF \
    (WOORT_GCUNIT_ALLOC_ATTRIB_AM | WOORT_GCUNIT_ALLOC_ATTRIB_F)

void _woort_GCUnit_alloc_failed(void);

WOORT_NODISCARD bool _woort_GCUnit_bootup(void);
void _woort_GCUnit_shutdown(void);

WOORT_NODISCARD inline static void* _woort_GCUnit_realloc(void* ptr, size_t sz)
{
    do
    {
        void* p = _woort_mem_reallocate(ptr, sz);
        if (p != NULL)
            return p;

        /* Out of memory. */
        _woort_GCUnit_alloc_failed();

    } while (1);
}
WOORT_NODISCARD inline static void* _woort_GCUnit_alloc_delay_init(size_t sz)
{
    do
    {
        void* p = _woort_mem_allocate_begin(sz);
        if (p != NULL)
            return p;

        /* Out of memory. */
        _woort_GCUnit_alloc_failed();

    } while (1);
}

#define woort_GCUnit_init_delay_alloc(ATTRIB, PTR)  \
    _woort_mem_allocate_end(                            \
        PTR,                                        \
        WOORT_MEM_ATTRIB_NEED_SWEEP                    \
        | (WOORT_GCUNIT_ALLOC_ATTRIB_##ATTRIB))
