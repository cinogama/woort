#include "woort.h"

#include "woort_vector.h"
#include "woort_log.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <memory.h>
#include <assert.h>

void _woort_vector_init(woort_Vector_t* vector, size_t element_size)
{
    vector->m_element_size = element_size;
    vector->m_size = 0;
    vector->m_capacity = 0; /* Initial capacity. */

    vector->m_data = NULL;
}
void _woort_vector_deinit(woort_Vector_t* vector)
{
    if (vector->m_data != NULL)
    {
        free(vector->m_data);
        vector->m_data = NULL;
    }
    vector->m_capacity = 0;
}
WOORT_NODISCARD size_t _woort_vector_size(const woort_Vector_t* vector)
{
    return vector->m_size;
}

WOORT_NODISCARD bool _woort_vector_reserve(woort_Vector_t* vector, size_t new_capacity)
{
    if (new_capacity <= vector->m_capacity)
        return true; /* No need to reserve. */

    /* Make capacity to the next power of two. 分配成功之前不改 vector 自己的容量：
       失败时 vector 保持原样，下一次 reserve 仍会重新尝试。 */
    size_t capacity = vector->m_capacity;
    while (new_capacity > capacity)
    {
        if (capacity == 0)
            capacity = 8; /* Initial capacity. */
        else
            capacity *= 2;
    }
    void* const new_data = realloc(
        vector->m_data,
        capacity * vector->m_element_size);
    if (new_data == NULL)
    {
        WOORT_DEBUG("Reallocation failed.");
        return false;
    }

    vector->m_data = new_data;
    vector->m_capacity = capacity;
    return true;
}
WOORT_NODISCARD bool _woort_vector_resize(woort_Vector_t* vector, size_t new_size)
{
    if (!_woort_vector_reserve(vector, new_size))
        return false;
    vector->m_size = new_size;
    return true;
}
WOORT_NODISCARD bool _woort_vector_emplace_back(woort_Vector_t* vector, size_t count, void** out_element)
{
    if (!_woort_vector_reserve(vector, vector->m_size + count))
        return false;

    *out_element = vector->m_data + vector->m_size * vector->m_element_size;
    vector->m_size += count;

    return true;
}
WOORT_NODISCARD bool _woort_vector_push_back(woort_Vector_t* vector, size_t count, const void* element)
{
    void* new_element;
    if (!_woort_vector_emplace_back(vector, count, &new_element))
        return false;
    memcpy(new_element, element, count * vector->m_element_size);
    return true;
}
void _woort_vector_clear(woort_Vector_t* vector)
{
    vector->m_size = 0;
}
WOORT_NODISCARD bool _woort_vector_pop_back(woort_Vector_t* vector)
{
    if (vector->m_size == 0)
        return false;

    vector->m_size--;
    return true;
}
WOORT_NODISCARD bool _woort_vector_index(const woort_Vector_t* vector, size_t index, void** out_element)
{
    if (index >= vector->m_size)
        return false;

    *out_element = vector->m_data + index * vector->m_element_size;
    return true;
}
WOORT_NODISCARD void* _woort_vector_at(const woort_Vector_t* vector, size_t index)
{
    void* result;
    const bool found = _woort_vector_index(vector, index, &result);
    assert(found && "the index is out of range");
    (void)found;

    return result;
}
WOORT_NODISCARD bool _woort_vector_erase_at(woort_Vector_t* vector, size_t index)
{
    if (index >= vector->m_size)
        return false;

    /* 如果不是最后一个元素，需要移动后续元素 */
    if (index < vector->m_size - 1)
    {
        const size_t elements_to_move = vector->m_size - index - 1;
        void* const dest = vector->m_data + index * vector->m_element_size;
        const void* const src = vector->m_data + (index + 1) * vector->m_element_size;
        memmove(dest, src, elements_to_move * vector->m_element_size);
    }

    /* 减少大小 */
    vector->m_size--;
    return true;
}
WOORT_NODISCARD bool _woort_vector_insert(woort_Vector_t* vector, size_t place, const void* element)
{
    if (place > vector->m_size)
        return false;

    if (!_woort_vector_reserve(vector, vector->m_size + 1))
        return false;

    if (place < vector->m_size)
    {
        void* const dest = vector->m_data + (place + 1) * vector->m_element_size;
        const void* const src = vector->m_data + place * vector->m_element_size;
        const size_t elements_to_move = vector->m_size - place;
        memmove(dest, src, elements_to_move * vector->m_element_size);
    }

    memcpy(vector->m_data + place * vector->m_element_size, element, vector->m_element_size);
    vector->m_size++;

    return true;
}
WOORT_NODISCARD /* OPTIONAL, Null if empty. */ void* _woort_vector_move_out(woort_Vector_t* vector, size_t* out_count)
{
    *out_count = vector->m_size;
    void* const result = vector->m_data;

    vector->m_size = 0;
    vector->m_capacity = 0;
    vector->m_data = NULL;

    return result;
}
