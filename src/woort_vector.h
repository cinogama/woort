#pragma once

/*
woort_vector.h
*/

#include "woort_diagnosis.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef struct woort_Vector_t
{
    /* OPTIONAL, Null if empty. */ 
    char*       m_data;

    size_t      m_size;
    size_t      m_capacity;

    size_t      m_element_size;

} woort_Vector_t;

void _woort_vector_init(woort_Vector_t* vector, size_t element_size);
void _woort_vector_deinit(woort_Vector_t* vector);

WOORT_NODISCARD size_t _woort_vector_size(const woort_Vector_t* vector);

WOORT_NODISCARD bool _woort_vector_reserve(woort_Vector_t* vector, size_t new_capacity);
WOORT_NODISCARD bool _woort_vector_resize(woort_Vector_t* vector, size_t new_size);
WOORT_NODISCARD bool _woort_vector_emplace_back(woort_Vector_t* vector, size_t count, void** out_element);
WOORT_NODISCARD bool _woort_vector_push_back(woort_Vector_t* vector, size_t count, const void* element);
WOORT_NODISCARD bool _woort_vector_insert(woort_Vector_t* vector, size_t place, const void* element);
void _woort_vector_clear(woort_Vector_t* vector);
/* Removes the last element; returns false if the vector is empty. */
WOORT_NODISCARD bool _woort_vector_pop_back(woort_Vector_t* vector);

WOORT_NODISCARD bool _woort_vector_index(const woort_Vector_t* vector, size_t index, void** out_element);
WOORT_NODISCARD void* _woort_vector_at(const woort_Vector_t* vector, size_t index);

WOORT_NODISCARD bool _woort_vector_erase_at(woort_Vector_t* vector, size_t index);

WOORT_NODISCARD /* OPTIONAL, Null if empty. */ void* _woort_vector_move_out(
    woort_Vector_t* vector, size_t* out_count);
