#pragma once

/*
woort_bitset.h
*/

#include "woort_diagnosis.h"

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct woort_Bitset_t
{
    uint64_t*   m_data;
    size_t      m_bit_count;
    size_t      m_word_count;

} woort_Bitset_t;

WOORT_NODISCARD bool _woort_bitset_init(woort_Bitset_t* bitset, size_t bit_count);
void _woort_bitset_deinit(woort_Bitset_t* bitset);

WOORT_NODISCARD bool _woort_bitset_set(woort_Bitset_t* bitset, size_t index);
WOORT_NODISCARD bool _woort_bitset_reset(woort_Bitset_t* bitset, size_t index);
WOORT_NODISCARD bool _woort_bitset_test(const woort_Bitset_t* bitset, size_t index);

void _woort_bitset_clear(woort_Bitset_t* bitset);
WOORT_NODISCARD size_t _woort_bitset_size(const woort_Bitset_t* bitset);

WOORT_NODISCARD bool _woort_bitset_find_first_unset(const woort_Bitset_t* bitset, size_t* out_index);
