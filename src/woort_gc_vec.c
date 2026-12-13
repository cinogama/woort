#include "woort.h"

#include "woort_gc.h"
#include "woort_gc_vec.h"
#include "woort_diagnosis.h"

#include "woort_mem.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>

const woort_GCUnitProxy_t WOORT_GCVEC_UNIT_PROXY = {
    .m_destructor = NULL,
    .m_marker = NULL,
};

WOORT_NODISCARD woort_GCVec_t* _woort_GCVec_new(void)
{
    woort_GCVec_t* const gcvec = _woort_GCUnit_alloc_delay_init(sizeof(woort_GCVec_t));
    gcvec->m_gc_unit.m_proxy = &WOORT_GCVEC_UNIT_PROXY;
    gcvec->m_space = 0;
    gcvec->m_length = 0;
    gcvec->m_datas = NULL;

    _woort_GCUnit_init_delay_alloc(A, gcvec);

    return gcvec;
}

WOORT_NODISCARD woort_GCVec_t* _woort_GCVec_new_sized_for_vm(size_t size)
{
    woort_GCVec_t* const gcvec = _woort_GCUnit_alloc_delay_init(sizeof(woort_GCVec_t));
    gcvec->m_gc_unit.m_proxy = &WOORT_GCVEC_UNIT_PROXY;

    woort_DynBox_t* datas = NULL;
    if (0 != (gcvec->m_space = gcvec->m_length = size))
    {
        /* NOTE: 此处分配可能发生失败而让出 GC 作用域，此情况是安全的， */
        /* 因为我们尚未给 VEC 实例分配属性，GC 不会将其回收。 */
        datas = _woort_GCUnit_alloc_delay_init(
            size * sizeof(woort_DynBox_t));
        _woort_GCUnit_init_delay_alloc(A, datas);
    }

    gcvec->m_datas = datas;

    /* 完成分配，标注容器实例就绪 */
    _woort_GCUnit_init_delay_alloc(A, gcvec);

    return gcvec;
}

/* 把 src 的元素逐个写进 dst；dst 至少有 src->m_length 个元素的空间，内容尚未初始化。不分配 */
static void _gc_vec_copy_elements(woort_GCVec_t* dst, const woort_GCVec_t* src)
{
    for (size_t i = 0; i < src->m_length; ++i)
    {
        _woort_GC_init_write_barrier_dynbox(
            &dst->m_datas[i], src->m_datas[i]);
    }
}

WOORT_NODISCARD woort_GCVec_t* _woort_GCVec_new_with_copy_for_vm(const woort_GCVec_t* src)
{
    woort_GCVec_t* const dst = _woort_GCVec_new_sized_for_vm(src->m_length);

    _gc_vec_copy_elements(dst, src);

    return dst;
}

static void _gc_vec_assure_vec_space(woort_GCVec_t* vec, size_t size)
{
    if (vec->m_space >= size)
        return;

    size_t new_space = vec->m_space * 2;
    if (new_space < size)
        new_space = size;

    woort_DynBox_t* new_datas;
    if (vec->m_datas == NULL)
    {
        /* 此处假定分配必然成功，我们会在之后再处理其他情况 */
        new_datas = _woort_GCUnit_alloc_delay_init(
            new_space * sizeof(woort_DynBox_t));
        _woort_GCUnit_init_delay_alloc(A, new_datas);
    }
    else
        new_datas = _woort_GCUnit_realloc(
            vec->m_datas, new_space * sizeof(woort_DynBox_t));

    _woort_GC_mixed_write_barrier_gcunit((void**)&vec->m_datas, new_datas);
    vec->m_space = new_space;
}

static void _gc_vec_extern(woort_GCVec_t* vec, size_t size)
{
    assert(vec->m_length <= size);

    _gc_vec_assure_vec_space(vec, size);
    vec->m_length = size;
}
void _woort_GCVec_resize_without_init(woort_GCVec_t* vec, size_t size)
{
    const size_t origin_size = vec->m_length;
    if(size < origin_size)
    {
        for (size_t i = size; i < origin_size; i++)
        {
            _woort_GC_delete_barrier_dynbox(vec->m_datas[i]);
        }
        vec->m_datas[size].m_boxed = 0;
    }

    _gc_vec_assure_vec_space(vec, size);
    vec->m_length = size;
}

void _woort_GCVec_resize_with(woort_GCVec_t* vec, size_t size, woort_DynBox_t init_val)
{
    const size_t origin_size = vec->m_length;

    if (size < origin_size)
    {
        for (size_t i = size; i < origin_size; i++)
        {
            _woort_GC_delete_barrier_dynbox(vec->m_datas[i]);
        }
        vec->m_datas[size].m_boxed = 0;
    }

    _gc_vec_assure_vec_space(vec, size);

    if (size > origin_size)
    {
        for (size_t i = origin_size; i < size; i++)
        {
            _woort_GC_init_write_barrier_dynbox(
                &vec->m_datas[i], init_val);
        }
    }

    vec->m_length = size;
}

WOORT_NODISCARD bool _woort_GCVec_shrink(woort_GCVec_t* vec, size_t new_size)
{
    if (new_size > vec->m_length)
        return false;

    for (size_t i = new_size; i < vec->m_length; i++)
    {
        _woort_GC_delete_barrier_dynbox(vec->m_datas[i]);
    }

    vec->m_length = new_size;

    if (new_size == 0 && vec->m_datas != NULL)
    {
        _woort_GC_delete_barrier_gcunit(vec->m_datas);
        vec->m_datas = NULL;
        vec->m_space = 0;
    }
    else if (new_size > 0 && new_size < vec->m_space / 4)
    {
        woort_DynBox_t* new_datas = _woort_GCUnit_realloc(
            vec->m_datas, new_size * sizeof(woort_DynBox_t));
        _woort_GC_mixed_write_barrier_gcunit(
            (void**)&vec->m_datas, new_datas);
        vec->m_space = new_size;
    }

    return true;
}

void _woort_GCVec_push_back(woort_GCVec_t* vec, woort_DynBox_t boxed_value)
{
    _gc_vec_assure_vec_space(vec, vec->m_length + 1);

    _woort_GC_init_write_barrier_dynbox(
        &vec->m_datas[vec->m_length++], boxed_value);
}

WOORT_NODISCARD woort_DynBox_t* _woort_GCVec_emplace_back(woort_GCVec_t* vec, size_t count)
{
    _gc_vec_assure_vec_space(vec, vec->m_length + count);

    woort_DynBox_t* const result = &vec->m_datas[vec->m_length];
    vec->m_length += count;

    return result;
}

WOORT_NODISCARD bool _woort_GCVec_get(const woort_GCVec_t* vec, size_t index, woort_DynBox_t* out_boxval)
{
    if (index >= vec->m_length)
        return false;

    *out_boxval = vec->m_datas[index];
    return true;
}

WOORT_NODISCARD bool _woort_GCVec_set(woort_GCVec_t* vec, size_t index, woort_DynBox_t boxed_value)
{
    if (index >= vec->m_length)
        return false;

    _woort_GC_mixed_write_barrier_dynbox(
        &vec->m_datas[index], boxed_value);
    return true;
}

WOORT_NODISCARD bool _woort_GCVec_pop_back(woort_GCVec_t* vec)
{
    if (vec->m_length == 0)
        return false;

    _woort_GC_delete_barrier_dynbox(
        vec->m_datas[vec->m_length - 1]);
    vec->m_length--;
    return true;
}

WOORT_NODISCARD bool _woort_GCVec_insert(woort_GCVec_t* vec, size_t index, woort_DynBox_t boxed_value)
{
    if (index > vec->m_length)
        return false;

    _gc_vec_assure_vec_space(vec, vec->m_length + 1);

    for (size_t i = vec->m_length; i > index; i--)
    {
        _woort_GC_mixed_write_barrier_dynbox(
            &vec->m_datas[i], vec->m_datas[i - 1]);
    }

    _woort_GC_mixed_write_barrier_dynbox(
        &vec->m_datas[index], boxed_value);
    vec->m_length++;
    return true;
}

WOORT_NODISCARD bool _woort_GCVec_erase(woort_GCVec_t* vec, size_t index)
{
    if (index >= vec->m_length)
        return false;

    _woort_GC_delete_barrier_dynbox(
        vec->m_datas[index]);

    for (size_t i = index; i < vec->m_length - 1; i++)
    {
        _woort_GC_mixed_write_barrier_dynbox(
            &vec->m_datas[i], vec->m_datas[i + 1]);
    }

    vec->m_length--;
    vec->m_datas[vec->m_length].m_boxed = 0;
    return true;
}

void _woort_GCVec_clear(woort_GCVec_t* vec)
{
    for (size_t i = 0; i < vec->m_length; i++)
    {
        _woort_GC_delete_barrier_dynbox(vec->m_datas[i]);
        vec->m_datas[i].m_boxed = 0;
    }

    vec->m_length = 0;
}

void _woort_GCVec_copy(woort_GCVec_t* dst, const woort_GCVec_t* src)
{
    if (dst == src)
        return;

    _woort_GCVec_clear(dst);
    _gc_vec_extern(dst, src->m_length);

    _gc_vec_copy_elements(dst, src);
}

void _woort_GCVec_swap(woort_GCVec_t* a, woort_GCVec_t* b)
{
    size_t tmp_space = a->m_space;
    size_t tmp_length = a->m_length;
    woort_DynBox_t* tmp_datas = a->m_datas;
    _woort_GC_delete_barrier_gcunit(a->m_datas);

    a->m_space = b->m_space;
    a->m_length = b->m_length;
    _woort_GC_mixed_write_barrier_gcunit((void**)&a->m_datas, b->m_datas);

    b->m_space = tmp_space;
    b->m_length = tmp_length;
    _woort_GC_mixed_write_barrier_gcunit((void**)&b->m_datas, tmp_datas);
}


