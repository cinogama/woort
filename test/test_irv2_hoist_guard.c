/*
 * 搬运继承的前驱身份检查。所有测试用的边下标都有效，只观察查询了哪张边表：
 * 不属于指定前驱的边引用不应触及那个前驱的边表。
 */

#define WOORT_IMPL
#include "woort.h"
#include "woort_irv2_pipeline.h"

#include <stdio.h>

static const woort_Vector_t* WOORT_WATCHED_EDGES;
static size_t s_edge_reads;

WOORT_NODISCARD static void* _observed_at(const woort_Vector_t* vector, size_t index)
{
    if (vector == WOORT_WATCHED_EDGES)
        ++s_edge_reads;
    return _woort_vector_at(vector, index);
}

/* 直接测试插槽里的私有谓词，不给生产代码加测试钩子。 */
#define _woort_vector_at _observed_at
#define _woort_IRv2_hoist_begin _test_hoist_begin
#define _woort_IRv2_hoist_plan _test_hoist_plan
#include "../src/woort_irv2_copy_hoisting.c"
#undef _woort_IRv2_hoist_plan
#undef _woort_IRv2_hoist_begin
#undef _woort_vector_at

WOORT_NODISCARD static bool _check(
    const char* name,
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2BlockInfo_t* info,
    const woort_IRv2Block* from,
    bool expected,
    size_t expected_reads)
{
    WOORT_WATCHED_EDGES = &L->m_infos[from->m_index].m_edges;
    s_edge_reads = 0;
    const bool result = _straight_after(L, info, from);

    if (result != expected || s_edge_reads != expected_reads)
    {
        (void)printf("FAIL %s: result=%d, edge reads=%zu; expected %d, %zu\n",
            name, (int)result, s_edge_reads, (int)expected, expected_reads);
        return false;
    }

    (void)printf("ok %s\n", name);
    return true;
}

int main(void)
{
    woort_IRv2Function function = { 0 };
    woort_IRv2Block blocks[3] = { 0 };
    woort_IRv2BlockInfo_t infos[3] = { 0 };
    woort_IRv2LowerFunc_t L = { 0 };
    woort_IRv2Edge_t edges[2] = { 0 };
    woort_IRv2PredRef_t preds[2] = { { 0, 0 }, { 1, 0 } };

    /* 一个小的直线 CFG 元数据夹具：两个前驱各有一张有效的边表。 */
    L.m_f = &function;
    L.m_block_count = 3;
    L.m_infos = infos;
    for (uint32_t i = 0; i < 3; ++i)
    {
        blocks[i].m_function = &function;
        blocks[i].m_index = i;
        infos[i].m_reachable = true;
    }

    for (uint32_t i = 0; i < 2; ++i)
    {
        edges[i].m_target = &blocks[i + 1];
        edges[i].m_position = UINT32_MAX;
        edges[i].m_terminator = true;
        infos[i].m_edges = (woort_Vector_t){ (char*)&edges[i], 1, 1, sizeof(edges[i]) };
        infos[i + 1].m_preds = (woort_Vector_t){ (char*)&preds[i], 1, 1, sizeof(preds[i]) };
        infos[i + 1].m_pred_count = 1;
    }

    bool ok = _check("different predecessor", &L, &infos[2], &blocks[0], false, 0);
    ok = _check("matching terminator predecessor", &L, &infos[2], &blocks[1], true, 1) && ok;

    edges[1].m_position = 0;
    edges[1].m_terminator = false;
    ok = _check("matching non-terminator predecessor", &L, &infos[2], &blocks[1], false, 1) && ok;

    return ok ? 0 : 1;
}
