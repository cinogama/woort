#include "woort.h"

#include "woort_gc.h"
#include "woort_gc_map.h"
#include "woort_gc_string.h"
#include "woort_util.h"

#include "woort_mem.h"

#include <string.h>
#include <assert.h>

const woort_GCUnitProxy_t WOORT_GCMAP_UNIT_PROXY = {
    .m_destructor = NULL,
    .m_marker = NULL,
};

WOORT_NODISCARD woort_GCMap_t* _woort_GCMap_new(void)
{
    woort_GCMap_t* const gcmap = _woort_GCUnit_alloc_delay_init(
        sizeof(woort_GCMap_t));

    gcmap->m_gc_unit.m_proxy = &WOORT_GCMAP_UNIT_PROXY;
    gcmap->m_entries = NULL;
    gcmap->m_buckets = NULL;
    gcmap->m_mask = 0;
    gcmap->m_size = 0;

    _woort_GCUnit_init_delay_alloc(A, gcmap);

    return gcmap;
}

#define NULL_BUCKET_INDEX UINT32_MAX

/* 计算大于等于 n 的最小 2 的幂（下限为 8） */
WOORT_NODISCARD static size_t _next_power_of_two(size_t n)
{
    if (n <= 8)
        return 8;

    /* 位运算：将最高位以下的位全部置 1，再加 1 得到下一个 2 的幂 */
    --n;
    n |= n >> 1;
    n |= n >> 2;
    n |= n >> 4;
    n |= n >> 8;
    n |= n >> 16;
#if SIZE_MAX >> 32 != 0
    n |= n >> 32;
#endif
    return n + 1;
}

/* 查找 key 对应的 bucket 索引，未找到返回 NULL_BUCKET_INDEX。
   若 out_entry_idx 非 NULL，写入 key 对应的 entry 槽位索引。 */
WOORT_NODISCARD static uint32_t _gc_map_find_bucket(
    const woort_GCMap_t* gcmap,
    woort_DynBox_t key,
    /* OPTIONAL */ size_t* out_entry_idx)
{
    if (gcmap->m_size == 0)
        return NULL_BUCKET_INDEX;

    const size_t hash = _woort_DynBox_hash(key);
    const size_t entry_idx = hash & gcmap->m_mask;

    if (out_entry_idx != NULL)
        *out_entry_idx = entry_idx;

    uint32_t idx = gcmap->m_entries[entry_idx];
    while (idx != NULL_BUCKET_INDEX)
    {
        woort_GCMapBucket_t* const bucket = &gcmap->m_buckets[idx];
        if (_woort_DynBox_equal(bucket->m_key, key))
            return idx;
        idx = bucket->m_next;
    }

    return NULL_BUCKET_INDEX;
}

/* 将 bucket_idx 处的桶头插到 entry_idx 对应冲突链的头部。
   调用前无需初始化 bucket 的 m_next/m_prev，本函数会完整设置。 */
static void _gc_map_link_bucket_to_head(
    woort_GCMap_t* gcmap, uint32_t bucket_idx, size_t entry_idx)
{
    woort_GCMapBucket_t* const bucket = &gcmap->m_buckets[bucket_idx];
    const uint32_t head_idx = gcmap->m_entries[entry_idx];

    bucket->m_next = head_idx;
    bucket->m_prev = NULL_BUCKET_INDEX;

    if (head_idx != NULL_BUCKET_INDEX)
        gcmap->m_buckets[head_idx].m_prev = bucket_idx;

    gcmap->m_entries[entry_idx] = bucket_idx;
}

static void _gc_map_rehash(woort_GCMap_t* gcmap)
{
    /* NULL_BUCKET_INDEX == 0xFFFFFFFF，可用 memset 按字节填充 0xFF */
    memset(gcmap->m_entries, 0xFF, (gcmap->m_mask + 1) * sizeof(uint32_t));

    /* GCMap 总是使用 buckets 的前 N 项来储存 */
    for (size_t i = 0; i < gcmap->m_size; ++i)
    {
        const size_t entry_idx =
            _woort_DynBox_hash(gcmap->m_buckets[i].m_key) & gcmap->m_mask;
        _gc_map_link_bucket_to_head(gcmap, (uint32_t)i, entry_idx);
    }
}

void _woort_GCMap_reserve(woort_GCMap_t* gcmap, size_t kv_count)
{
    /* 计算合适的容量，确保是 2 的幂 */
    const size_t capacity = _next_power_of_two(kv_count);

    /* 如果已有足够的容量，无需重新分配 */
    if (gcmap->m_mask + 1 >= capacity)
        return;

    /* 重新分配 buckets */
    const size_t realloc_size =
        capacity * (sizeof(woort_GCMapBucket_t) + sizeof(uint32_t));

    void* new_buckets;
    if (gcmap->m_buckets == NULL)
    {
        new_buckets = _woort_GCUnit_alloc_delay_init(realloc_size);
        _woort_GCUnit_init_delay_alloc(A, new_buckets);
    }
    else
        new_buckets = _woort_GCUnit_realloc(gcmap->m_buckets, realloc_size);

    _woort_GC_mixed_write_barrier_gcunit(
        (void**)&gcmap->m_buckets, new_buckets);

    gcmap->m_entries = (uint32_t*)(gcmap->m_buckets + capacity);
    gcmap->m_mask = capacity - 1;

    _gc_map_rehash(gcmap);
}

WOORT_NODISCARD woort_GCMap_t* _woort_GCMap_new_reserved_for_vm(size_t kv_count)
{
    woort_GCMap_t* const gcmap = _woort_GCUnit_alloc_delay_init(
        sizeof(woort_GCMap_t));

    gcmap->m_gc_unit.m_proxy = &WOORT_GCMAP_UNIT_PROXY;
    gcmap->m_size = 0;

    /* kv_count 为 0 时不分配数据区，与 _woort_GCMap_new() 创建的映射相同 */
    if (kv_count == 0)
    {
        gcmap->m_entries = NULL;
        gcmap->m_buckets = NULL;
        gcmap->m_mask = 0;
    }
    else
    {
        /* 计算合适的容量，确保是 2 的幂 */
        const size_t capacity = _next_power_of_two(kv_count);

        /* NOTE: 此处分配可能发生失败而让出 GC 作用域，此情况是安全的， */
        /* 因为我们尚未给 MAP 实例分配属性，GC 不会将其回收。 */
        gcmap->m_buckets = _woort_GCUnit_alloc_delay_init(
            capacity * (sizeof(woort_GCMapBucket_t) + sizeof(uint32_t)));
        _woort_GCUnit_init_delay_alloc(A, gcmap->m_buckets);

        gcmap->m_entries = (uint32_t*)(gcmap->m_buckets + capacity);
        gcmap->m_mask = capacity - 1;

        /* 新映射还没有键值，这一步只用 NULL_BUCKET_INDEX 填满 entries */
        _gc_map_rehash(gcmap);
    }

    /* 完成分配，标注容器实例就绪 */
    _woort_GCUnit_init_delay_alloc(A, gcmap);

    return gcmap;
}

WOORT_NODISCARD woort_GCMap_t* _woort_GCMap_new_with_copy_for_vm(const woort_GCMap_t* src)
{
    woort_GCMap_t* const dst = _woort_GCMap_new_reserved_for_vm(src->m_size);

    /* 空映射没有可拷贝的键值，_woort_GCMap_copy 里的 reserve(0) 反而会分配桶 */
    if (src->m_size == 0)
        return dst;

    /* dst 是空的、src 的键互不相同：正好 m_size 次插入都落在预留的容量里，不会再分配 */
    void* const buckets = dst->m_buckets;
    _woort_GCMap_copy(dst, src);
    assert(dst->m_buckets == buckets);

    return dst;
}

/* 假定 key 不存在于 map 中，创建新 bucket（dynbox key + init 写屏障）
   并链接到冲突链头部。调用者负责后续写入 m_val。 */
WOORT_NODISCARD static woort_GCMapBucket_t* _gc_map_create_bucket(
    woort_GCMap_t* gcmap, woort_DynBox_t key)
{
    if (gcmap->m_size >= gcmap->m_mask)
        _woort_GCMap_reserve(gcmap, gcmap->m_size + 1);

    const size_t hash = _woort_DynBox_hash(key);
    const size_t entry_idx = hash & gcmap->m_mask;

    const uint32_t new_idx = (uint32_t)gcmap->m_size;
    woort_GCMapBucket_t* const new_bucket = &gcmap->m_buckets[new_idx];

    /* 初始化 m_val 为 nil，避免后续 mixed 写屏障标记脏的旧值 */
    new_bucket->m_val.m_boxed = 0;
    _woort_GC_init_write_barrier_dynbox(&new_bucket->m_key, key);

    _gc_map_link_bucket_to_head(gcmap, new_idx, entry_idx);

    ++gcmap->m_size;
    return new_bucket;
}

WOORT_NODISCARD static woort_GCMapBucket_t* _gc_map_get_writable_bucket_for_key(
    woort_GCMap_t* gcmap, woort_DynBox_t key)
{
    /* 查找已存在的 key */
    const uint32_t idx = _gc_map_find_bucket(gcmap, key, NULL);
    if (idx != NULL_BUCKET_INDEX)
        return &gcmap->m_buckets[idx];

    /* 未找到，创建新的 bucket */
    return _gc_map_create_bucket(gcmap, key);
}

void _woort_GCMap_set_or_insert(woort_GCMap_t* gcmap, woort_DynBox_t key, woort_DynBox_t val)
{
    woort_GCMapBucket_t* const bucket =
        _gc_map_get_writable_bucket_for_key(gcmap, key);

    _woort_GC_mixed_write_barrier_dynbox(&bucket->m_val, val);
}

void _woort_GCMap_clear(woort_GCMap_t* gcmap)
{
    if (gcmap->m_size == 0)
        return;

    /* 删除屏障：标记所有被清除的 key 和 val */
    for (size_t i = 0; i < gcmap->m_size; ++i)
    {
        woort_GCMapBucket_t* const bucket = &gcmap->m_buckets[i];
        _woort_GC_delete_barrier_dynbox(bucket->m_key);
        _woort_GC_delete_barrier_dynbox(bucket->m_val);

        bucket->m_key.m_boxed = 0;
        bucket->m_val.m_boxed = 0;
    }

    /* 重置所有 entry 槽位 */
    memset(gcmap->m_entries, 0xFF, (gcmap->m_mask + 1) * sizeof(uint32_t));

    gcmap->m_size = 0;
}

WOORT_NODISCARD bool _woort_GCMap_erase(woort_GCMap_t* gcmap, woort_DynBox_t key)
{
    /* find_bucket 同时返回 entry_idx，避免二次哈希 */
    size_t entry_idx;
    const uint32_t idx = _gc_map_find_bucket(gcmap, key, &entry_idx);
    if (idx == NULL_BUCKET_INDEX)
        return false;

    woort_GCMapBucket_t* const bucket = &gcmap->m_buckets[idx];

    /* 删除屏障：标记被删除的 key 和 val */
    _woort_GC_delete_barrier_dynbox(bucket->m_key);
    _woort_GC_delete_barrier_dynbox(bucket->m_val);

    /* 从链表中移除该 bucket */
    const uint32_t prev_idx = bucket->m_prev;
    const uint32_t next_idx = bucket->m_next;

    if (prev_idx != NULL_BUCKET_INDEX)
        gcmap->m_buckets[prev_idx].m_next = next_idx;
    else
        gcmap->m_entries[entry_idx] = next_idx;

    if (next_idx != NULL_BUCKET_INDEX)
        gcmap->m_buckets[next_idx].m_prev = prev_idx;

    /* 如果不是最后一个 bucket，将最后一个 bucket 移动到被删除的位置 */
    const uint32_t last_idx = (uint32_t)(gcmap->m_size - 1);
    if (idx != last_idx)
    {
        woort_GCMapBucket_t* const last_bucket = &gcmap->m_buckets[last_idx];
        const uint32_t last_prev = last_bucket->m_prev;
        const uint32_t last_next = last_bucket->m_next;

        /* 在 key 被清零前计算其所属的 entry 槽位 */
        const size_t last_entry_idx =
            _woort_DynBox_hash(last_bucket->m_key) & gcmap->m_mask;

        /* 通过写屏障复制 key 和 val */
        _woort_GC_mixed_write_barrier_dynbox(&bucket->m_key, last_bucket->m_key);
        _woort_GC_mixed_write_barrier_dynbox(&bucket->m_val, last_bucket->m_val);

        last_bucket->m_key.m_boxed = 0;
        last_bucket->m_val.m_boxed = 0;

        /* 继承 last_bucket 在链表中的位置：否则 bucket[idx] 会保留被删除
           节点的旧 m_next/m_prev，导致碰撞链断裂（丢元素）甚至成环
           （_gc_map_find_bucket 死循环）。 */
        bucket->m_prev = last_prev;
        bucket->m_next = last_next;

        /* 更新最后一个 bucket 的邻居指针 */
        if (last_prev != NULL_BUCKET_INDEX)
            gcmap->m_buckets[last_prev].m_next = idx;
        else
            gcmap->m_entries[last_entry_idx] = idx;

        if (last_next != NULL_BUCKET_INDEX)
            gcmap->m_buckets[last_next].m_prev = idx;
    }

    --gcmap->m_size;
    return true;
}

WOORT_NODISCARD bool _woort_GCMap_get(const woort_GCMap_t* gcmap, woort_DynBox_t key, woort_DynBox_t* out_val)
{
    const uint32_t idx = _gc_map_find_bucket(gcmap, key, NULL);
    if (idx == NULL_BUCKET_INDEX)
        return false;

    assert(out_val != NULL);
    *out_val = gcmap->m_buckets[idx].m_val;

    return true;
}

WOORT_NODISCARD bool _woort_GCMap_contains(const woort_GCMap_t* gcmap, woort_DynBox_t key)
{
    const uint32_t idx = _gc_map_find_bucket(gcmap, key, NULL);
    return idx != NULL_BUCKET_INDEX;
}

WOORT_NODISCARD bool _woort_GCMap_insert(woort_GCMap_t* gcmap, woort_DynBox_t key, woort_DynBox_t val)
{
    /* 检查 key 是否已存在 */
    if (_gc_map_find_bucket(gcmap, key, NULL) != NULL_BUCKET_INDEX)
        return false;

    /* key 不存在，直接创建（避免 _gc_map_get_writable_bucket_for_key
       内部的二次查找） */
    woort_GCMapBucket_t* const bucket = _gc_map_create_bucket(gcmap, key);
    _woort_GC_init_write_barrier_dynbox(&bucket->m_val, val);
    return true;
}

WOORT_NODISCARD bool _woort_GCMap_set(woort_GCMap_t* gcmap, woort_DynBox_t key, woort_DynBox_t val)
{
    const uint32_t idx = _gc_map_find_bucket(gcmap, key, NULL);
    if (idx == NULL_BUCKET_INDEX)
        return false;

    _woort_GC_mixed_write_barrier_dynbox(&gcmap->m_buckets[idx].m_val, val);
    return true;
}

/* ======================================================================
 * 类型特化的查找函数（返回指针）：用于原地修改
 * ====================================================================== */

WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_GCMap_get_bucket_val_by_int(
    const woort_GCMap_t* gcmap, woort_Int key)
{
    if (gcmap->m_size == 0)
        return NULL;

    const size_t hash = _woort_hash_int(key);
    const size_t entry_idx = hash & gcmap->m_mask;

    uint32_t idx = gcmap->m_entries[entry_idx];
    while (idx != NULL_BUCKET_INDEX)
    {
        woort_GCMapBucket_t* const bucket = &gcmap->m_buckets[idx];
        if (_woort_DynBox_equal_int(bucket->m_key, key))
            return &bucket->m_val;
        idx = bucket->m_next;
    }

    return NULL;
}

WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_GCMap_get_bucket_val_by_real(
    const woort_GCMap_t* gcmap, woort_Real key)
{
    if (gcmap->m_size == 0)
        return NULL;

    const size_t hash = _woort_hash_real(key);
    const size_t entry_idx = hash & gcmap->m_mask;

    uint32_t idx = gcmap->m_entries[entry_idx];
    while (idx != NULL_BUCKET_INDEX)
    {
        woort_GCMapBucket_t* const bucket = &gcmap->m_buckets[idx];
        if (_woort_DynBox_equal_real(bucket->m_key, key))
            return &bucket->m_val;
        idx = bucket->m_next;
    }

    return NULL;
}

WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_GCMap_get_bucket_val_by_bool(
    const woort_GCMap_t* gcmap, bool key)
{
    if (gcmap->m_size == 0)
        return NULL;

    const size_t hash = key ? 1 : 0;
    const size_t entry_idx = hash & gcmap->m_mask;

    uint32_t idx = gcmap->m_entries[entry_idx];
    while (idx != NULL_BUCKET_INDEX)
    {
        woort_GCMapBucket_t* const bucket = &gcmap->m_buckets[idx];
        if (_woort_DynBox_equal_bool(bucket->m_key, key))
            return &bucket->m_val;
        idx = bucket->m_next;
    }

    return NULL;
}

WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_GCMap_get_bucket_val_by_dynbox(
    const woort_GCMap_t* gcmap, woort_DynBox_t key)
{
    if (gcmap->m_size == 0)
        return NULL;

    const size_t hash = _woort_DynBox_hash(key);
    const size_t entry_idx = hash & gcmap->m_mask;

    uint32_t idx = gcmap->m_entries[entry_idx];
    while (idx != NULL_BUCKET_INDEX)
    {
        woort_GCMapBucket_t* const bucket = &gcmap->m_buckets[idx];
        if (_woort_DynBox_equal(bucket->m_key, key))
            return &bucket->m_val;
        idx = bucket->m_next;
    }

    return NULL;
}

/* ======================================================================
 * 类型特化的查找或创建函数（返回指针）：用于原地修改，不存在则创建
 * ====================================================================== */

WOORT_NODISCARD woort_DynBox_t* _woort_GCMap_get_or_create_bucket_val_by_int(
    woort_GCMap_t* gcmap, woort_Int key)
{
    /* 先尝试查找已存在的 key */
    woort_DynBox_t* const existing = _woort_GCMap_get_bucket_val_by_int(gcmap, key);
    if (existing != NULL)
        return existing;

    /* 未找到，创建新的 bucket */
    if (gcmap->m_size >= gcmap->m_mask)
        _woort_GCMap_reserve(gcmap, gcmap->m_size + 1);

    const size_t hash = _woort_hash_int(key);
    const size_t entry_idx = hash & gcmap->m_mask;

    const uint32_t new_idx = (uint32_t)gcmap->m_size;
    woort_GCMapBucket_t* const new_bucket = &gcmap->m_buckets[new_idx];

    /* 初始化 m_key/m_val 为 nil，避免 mixed 写屏障标记脏的旧值 */
    new_bucket->m_key.m_boxed = 0;
    new_bucket->m_val.m_boxed = 0;
    _woort_DynBox_box_int_with_barrier(&new_bucket->m_key, key);

    _gc_map_link_bucket_to_head(gcmap, new_idx, entry_idx);

    ++gcmap->m_size;
    return &new_bucket->m_val;
}

WOORT_NODISCARD woort_DynBox_t* _woort_GCMap_get_or_create_bucket_val_by_real(
    woort_GCMap_t* gcmap, woort_Real key)
{
    /* 先尝试查找已存在的 key */
    woort_DynBox_t* const existing = _woort_GCMap_get_bucket_val_by_real(gcmap, key);
    if (existing != NULL)
        return existing;

    /* 未找到，创建新的 bucket */
    if (gcmap->m_size >= gcmap->m_mask)
        _woort_GCMap_reserve(gcmap, gcmap->m_size + 1);

    const size_t hash = _woort_hash_real(key);
    const size_t entry_idx = hash & gcmap->m_mask;

    const uint32_t new_idx = (uint32_t)gcmap->m_size;
    woort_GCMapBucket_t* const new_bucket = &gcmap->m_buckets[new_idx];

    /* 初始化 m_key/m_val 为 nil，避免 mixed 写屏障标记脏的旧值 */
    new_bucket->m_key.m_boxed = 0;
    new_bucket->m_val.m_boxed = 0;
    _woort_DynBox_box_real_with_barrier(&new_bucket->m_key, key);

    _gc_map_link_bucket_to_head(gcmap, new_idx, entry_idx);

    ++gcmap->m_size;
    return &new_bucket->m_val;
}

WOORT_NODISCARD woort_DynBox_t* _woort_GCMap_get_or_create_bucket_val_by_bool(
    woort_GCMap_t* gcmap, bool key)
{
    /* 先尝试查找已存在的 key */
    woort_DynBox_t* const existing = _woort_GCMap_get_bucket_val_by_bool(gcmap, key);
    if (existing != NULL)
        return existing;

    /* 未找到，创建新的 bucket */
    if (gcmap->m_size >= gcmap->m_mask)
        _woort_GCMap_reserve(gcmap, gcmap->m_size + 1);

    const size_t hash = key ? 1 : 0;
    const size_t entry_idx = hash & gcmap->m_mask;

    const uint32_t new_idx = (uint32_t)gcmap->m_size;
    woort_GCMapBucket_t* const new_bucket = &gcmap->m_buckets[new_idx];

    /* 初始化 m_key/m_val 为 nil，避免 mixed 写屏障标记脏的旧值 */
    new_bucket->m_key.m_boxed = 0;
    new_bucket->m_val.m_boxed = 0;
    _woort_DynBox_box_bool_with_barrier(&new_bucket->m_key, key);

    _gc_map_link_bucket_to_head(gcmap, new_idx, entry_idx);

    ++gcmap->m_size;
    return &new_bucket->m_val;
}

WOORT_NODISCARD woort_DynBox_t* _woort_GCMap_get_or_create_bucket_val_by_dynbox(
    woort_GCMap_t* gcmap, woort_DynBox_t key)
{
    /* 先尝试查找已存在的 key */
    woort_DynBox_t* const existing = _woort_GCMap_get_bucket_val_by_dynbox(gcmap, key);
    if (existing != NULL)
        return existing;

    /* 未找到，直接创建（复用 dynbox 创建路径） */
    woort_GCMapBucket_t* const new_bucket = _gc_map_create_bucket(gcmap, key);
    return &new_bucket->m_val;
}

/* ======================================================================
 * 类型特化的查找函数：string
 * ====================================================================== */

WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_GCMap_get_bucket_val_by_string(
    const woort_GCMap_t* gcmap, const char* key, size_t len)
{
    if (gcmap->m_size == 0)
        return NULL;

    const size_t hash = _woort_hash_string(key, len);
    const size_t entry_idx = hash & gcmap->m_mask;

    uint32_t idx = gcmap->m_entries[entry_idx];
    while (idx != NULL_BUCKET_INDEX)
    {
        woort_GCMapBucket_t* const bucket = &gcmap->m_buckets[idx];
        if (_woort_DynBox_equal_string(bucket->m_key, key, len))
            return &bucket->m_val;
        idx = bucket->m_next;
    }

    return NULL;
}

WOORT_NODISCARD woort_DynBox_t* _woort_GCMap_get_or_create_bucket_val_by_string(
    woort_GCMap_t* gcmap, const char* key, size_t len)
{
    woort_DynBox_t* const existing = _woort_GCMap_get_bucket_val_by_string(gcmap, key, len);
    if (existing != NULL)
        return existing;

    if (gcmap->m_size >= gcmap->m_mask)
        _woort_GCMap_reserve(gcmap, gcmap->m_size + 1);

    const size_t hash = _woort_hash_string(key, len);
    const size_t entry_idx = hash & gcmap->m_mask;

    const woort_GCString_t* const str = _woort_GCString_make_string(key, len);

    const uint32_t new_idx = (uint32_t)gcmap->m_size;
    woort_GCMapBucket_t* const new_bucket = &gcmap->m_buckets[new_idx];

    /* 初始化 m_val 为 nil，避免后续 mixed 写屏障标记脏的旧值 */
    new_bucket->m_val.m_boxed = 0;
    {
        woort_DynBox_t boxed;
        boxed.m_boxed = _woort_gcunit_to_boxed((woort_GCUnit_t*)str);
        _woort_GC_init_write_barrier_dynbox(&new_bucket->m_key, boxed);
    }

    _gc_map_link_bucket_to_head(gcmap, new_idx, entry_idx);

    ++gcmap->m_size;
    return &new_bucket->m_val;
}

/* ======================================================================
 * 类型特化的插入函数：键已存在则不插入、不修改，返回 false
 * ====================================================================== */

WOORT_NODISCARD bool _woort_GCMap_insert_by_int(
    woort_GCMap_t* gcmap, woort_Int key, woort_DynBox_t val)
{
    /* 检查 key 是否已存在 */
    if (_woort_GCMap_get_bucket_val_by_int(gcmap, key) != NULL)
        return false;

    /* key 不存在，创建新的 bucket */
    if (gcmap->m_size >= gcmap->m_mask)
        _woort_GCMap_reserve(gcmap, gcmap->m_size + 1);

    const size_t hash = _woort_hash_int(key);
    const size_t entry_idx = hash & gcmap->m_mask;

    const uint32_t new_idx = (uint32_t)gcmap->m_size;
    woort_GCMapBucket_t* const new_bucket = &gcmap->m_buckets[new_idx];

    /* 初始化 m_key/m_val 为 nil，避免 mixed 写屏障标记脏的旧值 */
    new_bucket->m_key.m_boxed = 0;
    new_bucket->m_val.m_boxed = 0;
    _woort_DynBox_box_int_with_barrier(&new_bucket->m_key, key);

    _gc_map_link_bucket_to_head(gcmap, new_idx, entry_idx);

    ++gcmap->m_size;
    _woort_GC_init_write_barrier_dynbox(&new_bucket->m_val, val);
    return true;
}

WOORT_NODISCARD bool _woort_GCMap_insert_by_real(
    woort_GCMap_t* gcmap, woort_Real key, woort_DynBox_t val)
{
    /* 检查 key 是否已存在 */
    if (_woort_GCMap_get_bucket_val_by_real(gcmap, key) != NULL)
        return false;

    /* key 不存在，创建新的 bucket */
    if (gcmap->m_size >= gcmap->m_mask)
        _woort_GCMap_reserve(gcmap, gcmap->m_size + 1);

    const size_t hash = _woort_hash_real(key);
    const size_t entry_idx = hash & gcmap->m_mask;

    const uint32_t new_idx = (uint32_t)gcmap->m_size;
    woort_GCMapBucket_t* const new_bucket = &gcmap->m_buckets[new_idx];

    /* 初始化 m_key/m_val 为 nil，避免 mixed 写屏障标记脏的旧值 */
    new_bucket->m_key.m_boxed = 0;
    new_bucket->m_val.m_boxed = 0;
    _woort_DynBox_box_real_with_barrier(&new_bucket->m_key, key);

    _gc_map_link_bucket_to_head(gcmap, new_idx, entry_idx);

    ++gcmap->m_size;
    _woort_GC_init_write_barrier_dynbox(&new_bucket->m_val, val);
    return true;
}

WOORT_NODISCARD bool _woort_GCMap_insert_by_bool(
    woort_GCMap_t* gcmap, bool key, woort_DynBox_t val)
{
    /* 检查 key 是否已存在 */
    if (_woort_GCMap_get_bucket_val_by_bool(gcmap, key) != NULL)
        return false;

    /* key 不存在，创建新的 bucket */
    if (gcmap->m_size >= gcmap->m_mask)
        _woort_GCMap_reserve(gcmap, gcmap->m_size + 1);

    const size_t hash = key ? 1 : 0;
    const size_t entry_idx = hash & gcmap->m_mask;

    const uint32_t new_idx = (uint32_t)gcmap->m_size;
    woort_GCMapBucket_t* const new_bucket = &gcmap->m_buckets[new_idx];

    /* 初始化 m_key/m_val 为 nil，避免 mixed 写屏障标记脏的旧值 */
    new_bucket->m_key.m_boxed = 0;
    new_bucket->m_val.m_boxed = 0;
    _woort_DynBox_box_bool_with_barrier(&new_bucket->m_key, key);

    _gc_map_link_bucket_to_head(gcmap, new_idx, entry_idx);

    ++gcmap->m_size;
    _woort_GC_init_write_barrier_dynbox(&new_bucket->m_val, val);
    return true;
}

WOORT_NODISCARD bool _woort_GCMap_insert_by_string(
    woort_GCMap_t* gcmap, const char* key, size_t len, woort_DynBox_t val)
{
    /* 检查 key 是否已存在 */
    if (_woort_GCMap_get_bucket_val_by_string(gcmap, key, len) != NULL)
        return false;

    /* key 不存在，创建新的 bucket */
    if (gcmap->m_size >= gcmap->m_mask)
        _woort_GCMap_reserve(gcmap, gcmap->m_size + 1);

    const size_t hash = _woort_hash_string(key, len);
    const size_t entry_idx = hash & gcmap->m_mask;

    const woort_GCString_t* const str = _woort_GCString_make_string(key, len);

    const uint32_t new_idx = (uint32_t)gcmap->m_size;
    woort_GCMapBucket_t* const new_bucket = &gcmap->m_buckets[new_idx];

    /* 初始化 m_val 为 nil，避免 mixed 写屏障标记脏的旧值 */
    new_bucket->m_val.m_boxed = 0;
    {
        woort_DynBox_t boxed;
        boxed.m_boxed = _woort_gcunit_to_boxed((woort_GCUnit_t*)str);
        _woort_GC_init_write_barrier_dynbox(&new_bucket->m_key, boxed);
    }

    _gc_map_link_bucket_to_head(gcmap, new_idx, entry_idx);

    ++gcmap->m_size;
    _woort_GC_init_write_barrier_dynbox(&new_bucket->m_val, val);
    return true;
}

WOORT_NODISCARD bool _woort_GCMap_get_key_value_by_index(
    const woort_GCMap_t* gcmap,
    size_t index,
    /* OPTIONAL */ woort_DynBox_t* out_key,
    /* OPTIONAL */ woort_DynBox_t* out_val)
{
    if (index >= gcmap->m_size)
        return false;

    const woort_GCMapBucket_t* const bucket = &gcmap->m_buckets[index];
    if (out_key != NULL)
        *out_key = bucket->m_key;
    if (out_val != NULL)
        *out_val = bucket->m_val;
    return true;
}

WOORT_NODISCARD woort_GCMapBucket_t* _woort_GCMap_emplace_prepare(woort_GCMap_t* gcmap)
{
    if (gcmap->m_size >= gcmap->m_mask)
        _woort_GCMap_reserve(gcmap, gcmap->m_size + 1);

    return &gcmap->m_buckets[gcmap->m_size];
}

void _woort_GCMap_emplace_commit(woort_GCMap_t* gcmap)
{
    const uint32_t idx = (uint32_t)gcmap->m_size;
    const size_t entry_idx =
        _woort_DynBox_hash(gcmap->m_buckets[idx].m_key) & gcmap->m_mask;

    _gc_map_link_bucket_to_head(gcmap, idx, entry_idx);

    ++gcmap->m_size;
}

void _woort_GCMap_copy(woort_GCMap_t* dst, const woort_GCMap_t* src)
{
    if (dst == src)
        return;

    _woort_GCMap_clear(dst);
    _woort_GCMap_reserve(dst, src->m_size);

    /* dst 已清空，所有 key 必定不存在，直接创建以跳过查找 */
    for (size_t i = 0; i < src->m_size; ++i)
    {
        woort_GCMapBucket_t* const bucket =
            _gc_map_create_bucket(dst, src->m_buckets[i].m_key);
        _woort_GC_mixed_write_barrier_dynbox(
            &bucket->m_val, src->m_buckets[i].m_val);
    }
}

void _woort_GCMap_swap(woort_GCMap_t* a, woort_GCMap_t* b)
{
    size_t tmp_mask = a->m_mask;
    size_t tmp_size = a->m_size;
    uint32_t* tmp_entries = a->m_entries;
    woort_GCMapBucket_t* tmp_buckets = a->m_buckets;

    a->m_mask = b->m_mask;
    a->m_size = b->m_size;
    a->m_entries = b->m_entries;
    /* mixed 写屏障会同时标记 src（hard）和旧值（fuzzy），
       无需额外的 delete_barrier_gcunit(a->m_buckets) */
    _woort_GC_mixed_write_barrier_gcunit((void**)&a->m_buckets, b->m_buckets);

    b->m_mask = tmp_mask;
    b->m_size = tmp_size;
    b->m_entries = tmp_entries;
    _woort_GC_mixed_write_barrier_gcunit((void**)&b->m_buckets, tmp_buckets);
}
