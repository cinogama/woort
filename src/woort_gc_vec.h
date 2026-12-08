#pragma once

/*
woort_gc_vec.h
*/

#include "woort_gc_vec_types.h"

#include "woort_gc_units.h"
#include "woort_value.h"

#include <stddef.h>

extern const woort_GCUnitProxy WOORT_GCVEC_UNIT_PROXY;

WOORT_NODISCARD woort_GCVec* _woort_GCVec_new(void);

/*
 * 创建长度为 size 的向量，等价于 _woort_GCVec_new() 之后 _woort_GCVec_extern(vec, size)。
 * 用于构造期间没有地方安放实例的调用方（VM 的 MKVEC* / PACKARG，装箱值的副本）：
 * 数据区的分配在实例标注为就绪之前完成，分配失败让出 GC 作用域时实例尚未向 GC 注册，
 * 不会被回收，调用方不必先把实例写进栈里——指令因此可以先读完栈上的元素，最后才写目的槽。
 * 返回之后、实例被写到可被扫描到的地方之前，调用方不得再触发分配。
 */
WOORT_NODISCARD woort_GCVec* _woort_GCVec_new_sized_for_vm(size_t size);

/*
 * 创建 src 的浅副本，等价于 _woort_GCVec_new() 之后 _woort_GCVec_copy(dst, src)。
 * 约定同上：数据区在实例标注为就绪之前分配，之后只拷贝元素、不再分配。
 */
WOORT_NODISCARD woort_GCVec* _woort_GCVec_new_with_copy_for_vm(const woort_GCVec* src);

void _woort_GCVec_extern(woort_GCVec* vec, size_t size);
void _woort_GCVec_resize_without_init(woort_GCVec* vec, size_t size);
void _woort_GCVec_resize_with(woort_GCVec* vec, size_t size, woort_DynBox init_val);
WOORT_NODISCARD bool _woort_GCVec_shrink(woort_GCVec* vec, size_t new_size);
void _woort_GCVec_push_back(woort_GCVec* vec, woort_DynBox boxed_value);
WOORT_NODISCARD woort_DynBox* _woort_GCVec_emplace_back(woort_GCVec* vec, size_t count);

WOORT_NODISCARD bool _woort_GCVec_get(const woort_GCVec* vec, size_t index, woort_DynBox* out_boxval);
WOORT_NODISCARD bool _woort_GCVec_set(woort_GCVec* vec, size_t index, woort_DynBox boxed_value);
WOORT_NODISCARD bool _woort_GCVec_pop_back(woort_GCVec* vec);
WOORT_NODISCARD bool _woort_GCVec_insert(woort_GCVec* vec, size_t index, woort_DynBox boxed_value);
WOORT_NODISCARD bool _woort_GCVec_erase(woort_GCVec* vec, size_t index);
void _woort_GCVec_clear(woort_GCVec* vec);

void _woort_GCVec_copy(woort_GCVec* dst, const woort_GCVec* src);
void _woort_GCVec_swap(woort_GCVec* a, woort_GCVec* b);
