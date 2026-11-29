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

/*
 * Allocate a GC unit for use as a CodeEnv constant. The caller is inside the
 * GC scope (see the woort_CodeEnv_set_const_* notes in woort.h). Retries on
 * OOM through _woort_GCUnit_alloc_failed(), which drops the marking sync
 * lock for the duration of the synchronous round. cenv is not used any more
 * and is only kept for the *_for_env_constant() wrappers. Returns a non-NULL
 * pointer.
 */
WOORT_NODISCARD void* _woort_GCUnit_alloc_for_env_constant(
    woort_CodeEnv* cenv, size_t size);

WOORT_NODISCARD bool woort_GCUnit_bootup(void);
void woort_GCUnit_shutdown(void);

inline static void* woort_GCUnit_realloc(void* ptr, size_t sz)
{
    do
    {
        void* p = woort_mem_reallocate(ptr, sz);
        if (p != NULL)
            return p;

        /* Out of memory. */
        _woort_GCUnit_alloc_failed();

    } while (1);
}
inline static void* woort_GCUnit_alloc_delay_init(size_t sz)
{
    do
    {
        void* p = woort_mem_allocate_begin(sz);
        if (p != NULL)
            return p;

        /* Out of memory. */
        _woort_GCUnit_alloc_failed();

    } while (1);
}

#define woort_GCUnit_init_delay_alloc(ATTRIB, PTR)  \
    woort_mem_allocate_end(                            \
        PTR,                                        \
        WOORT_MEM_ATTRIB_NEED_SWEEP                    \
        | (WOORT_GCUNIT_ALLOC_ATTRIB_##ATTRIB))
