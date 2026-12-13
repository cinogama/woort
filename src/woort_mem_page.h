#pragma once

/*
woort_mem_page.h
Page header layout for the GC memory allocator.
*/

#include "woort_atomic.h"

#include <stdint.h>
#include <stddef.h>

#define WOORT_MEM_NORMAL_PAGE_SIZE ((size_t)32768)

typedef struct woort_MemPageHead_t
{
    _Alignas(8) size_t                     m_page_count_if_huge;
    _Alignas(8) struct woort_MemPageHead_t* m_next_page;
    _Alignas(8) woort_AtomicUInt8_t          m_page_just_allocated;

} woort_MemPageHead_t;

_Static_assert(sizeof(woort_MemPageHead_t) == 24, "PageHead must be 24 bytes");
