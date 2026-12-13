#pragma once

/*
woort_gc_map.h
*/

#include "woort_gc_map_types.h"

#include "woort_gc_units.h"
#include "woort_value.h"

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

extern const woort_GCUnitProxy_t WOORT_GCMAP_UNIT_PROXY;

WOORT_NODISCARD woort_GCMap_t* _woort_GCMap_new(void);

/*
 * 创建映射并为 kv_count 对键值预留好容量（容量的计算同 _woort_GCMap_reserve；
 * kv_count 为 0 时不分配数据区，与 _woort_GCMap_new() 创建的映射相同）。
 * 用于构造期间没有地方安放实例的调用方（VM 的 MKMAP*、装箱值的副本），
 * 约定同 _woort_GCVec_new_sized_for_vm：分配在实例标注为就绪之前完成，
 * 分配失败让出 GC 作用域时实例不会被回收，调用方不必先把实例写进栈里。
 * 容量一次到位，之后插入不超过 kv_count 个不同的键时不再分配。
 */
WOORT_NODISCARD woort_GCMap_t* _woort_GCMap_new_reserved_for_vm(size_t kv_count);

/*
 * 创建 src 的浅副本，等价于 _woort_GCMap_new() 之后 _woort_GCMap_copy(dst, src)。
 * 约定同上：容量在实例标注为就绪之前一次预留到位，之后拷贝里的插入不再分配。
 */
WOORT_NODISCARD woort_GCMap_t* _woort_GCMap_new_with_copy_for_vm(const woort_GCMap_t* src);

void _woort_GCMap_reserve(woort_GCMap_t* gcmap, size_t kv_count);
void _woort_GCMap_set_or_insert(woort_GCMap_t* gcmap, woort_DynBox_t key, woort_DynBox_t val);
WOORT_NODISCARD bool _woort_GCMap_insert(woort_GCMap_t* gcmap, woort_DynBox_t key, woort_DynBox_t val);
void _woort_GCMap_clear(woort_GCMap_t* gcmap);
WOORT_NODISCARD bool _woort_GCMap_erase(woort_GCMap_t* gcmap, woort_DynBox_t key);
WOORT_NODISCARD bool _woort_GCMap_get(const woort_GCMap_t* gcmap, woort_DynBox_t key, woort_DynBox_t* out_val);
WOORT_NODISCARD bool _woort_GCMap_set(woort_GCMap_t* gcmap, woort_DynBox_t key, woort_DynBox_t val);
WOORT_NODISCARD bool _woort_GCMap_contains(const woort_GCMap_t* gcmap, woort_DynBox_t key);

WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_GCMap_get_bucket_val_by_int(
    const woort_GCMap_t* gcmap, woort_Int key);
WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_GCMap_get_bucket_val_by_real(
    const woort_GCMap_t* gcmap, woort_Real key);
WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_GCMap_get_bucket_val_by_bool(
    const woort_GCMap_t* gcmap, bool key);
WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_GCMap_get_bucket_val_by_dynbox(
    const woort_GCMap_t* gcmap, woort_DynBox_t key);
WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_GCMap_get_bucket_val_by_string(
    const woort_GCMap_t* gcmap, const char* key, size_t len);

WOORT_NODISCARD woort_DynBox_t* _woort_GCMap_get_or_create_bucket_val_by_int(
    woort_GCMap_t* gcmap, woort_Int key);
WOORT_NODISCARD woort_DynBox_t* _woort_GCMap_get_or_create_bucket_val_by_real(
    woort_GCMap_t* gcmap, woort_Real key);
WOORT_NODISCARD woort_DynBox_t* _woort_GCMap_get_or_create_bucket_val_by_bool(
    woort_GCMap_t* gcmap, bool key);
WOORT_NODISCARD woort_DynBox_t* _woort_GCMap_get_or_create_bucket_val_by_dynbox(
    woort_GCMap_t* gcmap, woort_DynBox_t key);
WOORT_NODISCARD woort_DynBox_t* _woort_GCMap_get_or_create_bucket_val_by_string(
    woort_GCMap_t* gcmap, const char* key, size_t len);

/* 类型特化的插入：键已存在则不插入、不修改，返回 false */
WOORT_NODISCARD bool _woort_GCMap_insert_by_int(
    woort_GCMap_t* gcmap, woort_Int key, woort_DynBox_t val);
WOORT_NODISCARD bool _woort_GCMap_insert_by_real(
    woort_GCMap_t* gcmap, woort_Real key, woort_DynBox_t val);
WOORT_NODISCARD bool _woort_GCMap_insert_by_bool(
    woort_GCMap_t* gcmap, bool key, woort_DynBox_t val);
WOORT_NODISCARD bool _woort_GCMap_insert_by_string(
    woort_GCMap_t* gcmap, const char* key, size_t len, woort_DynBox_t val);

WOORT_NODISCARD bool _woort_GCMap_get_key_value_by_index(
    const woort_GCMap_t* gcmap,
    size_t index,
    /* OPTIONAL */ woort_DynBox_t* out_key,
    /* OPTIONAL */ woort_DynBox_t* out_val);

/*
Emplace API: 将新键值对直接写入 bucket（先入桶再入链）。

  woort_GCMapBucket_t* bucket = _woort_GCMap_emplace_prepare(gcmap);
  bucket->m_key = ...;   // 直接写入
  bucket->m_val = ...;   // 直接写入
  _woort_GCMap_emplace_commit(gcmap);  // 入桶
*/
WOORT_NODISCARD woort_GCMapBucket_t* _woort_GCMap_emplace_prepare(woort_GCMap_t* gcmap);
void _woort_GCMap_emplace_commit(woort_GCMap_t* gcmap);

void _woort_GCMap_copy(woort_GCMap_t* dst, const woort_GCMap_t* src);
void _woort_GCMap_swap(woort_GCMap_t* a, woort_GCMap_t* b);
