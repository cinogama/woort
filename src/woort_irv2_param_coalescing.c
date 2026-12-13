/*
 * woort_irv2_param_coalescing.c
 *
 * IRv2 的一个插槽：块参数共用寄存器（下降层·出 SSA，在块参数登记寄存器之后、直接写入之前）。
 * 开关是 --woort-optimize-param-coalescing；调试变量模式不运行。
 */

#include "woort.h"

#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"
#include "woort_irv2_pipeline.h"

#include <assert.h>
#include <stdlib.h>

/* 并查集：共用寄存器的块参数。查找时顺手把路径压缩（所以 parent 不是 const） */
WOORT_NODISCARD static uint32_t _class_of(uint32_t* parent, uint32_t x)
{
    while (parent[x] != x)
    {
        parent[x] = parent[parent[x]];
        x = parent[x];
    }

    return x;
}

/*
 * 同一个变量的两个块参数不在任何一个块里同时活着时，共用一个寄存器。
 * 一个参数是另一个参数在入边上的实参（变量在这条路上没有被改写）时，共用之后这条边上的搬运
 * 「后 = 前」就没有了；循环体的参数与循环出口的参数带着同一个新值时，新值直接写进这个寄存器，
 * 两条边上都不用搬。同一个变量的两个版本是可以同时活着的——合流点之前读出来的值留到合流点
 * 之后再用——那时它们各要各的寄存器。共用按类进行：两类合并之前，任何一对成员都不干扰。
 *
 * 做完之后重新编号：共用寄存器的参数有同一个 m_live，活性按寄存器算，规划直接写入时
 * 「这个寄存器之后还会不会被读」就把同类的参数都算进去。
 * 在第一次活性分析之后、规划之前做。返回 false 表示 OOM。
 */
WOORT_NODISCARD static bool _classes_clash(const uint64_t* where, uint32_t words, uint32_t a, uint32_t b)
{
    for (uint32_t w = 0; w < words; ++w)
    {
        if ((where[(size_t)a * words + w] & where[(size_t)b * words + w]) != 0)
            return true;
    }

    return false;
}

WOORT_NODISCARD static bool _coalesce_params(woort_IRv2LowerFunc_t* L)
{
    const uint32_t count = L->m_param_count;
    if (count == 0)
        return true;

    uint32_t* const parent = (uint32_t*)malloc(count * sizeof(uint32_t));
    const woort_IRv2Value** const params =
        (const woort_IRv2Value**)malloc(count * sizeof(woort_IRv2Value*));
    const uint32_t words = (L->m_block_count + 63) / 64;
    uint64_t* const where = (uint64_t*)calloc((size_t)count * words, sizeof(uint64_t));
    if (parent == NULL || params == NULL || where == NULL)
    {
        free(parent);
        free(params);
        free(where);
        return false;
    }

    for (uint32_t i = 0; i < count; ++i)
        parent[i] = i;

    /* 参数按下标；每一类在哪些块里活着（位图，按块） */
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        const woort_IRv2BlockInfo_t* const info = &L->m_infos[i];
        if (!info->m_reachable)
            continue;

        const woort_IRv2Block* const b = _woort_IRv2_block_at(L->m_f, i);
        for (size_t k = 0; k < _woort_vector_size(&b->m_params); ++k)
        {
            const woort_IRv2Value* const param =
                *(const woort_IRv2Value* const*)_woort_vector_at(&b->m_params, k);
            params[param->m_live] = param;
        }

        for (uint32_t x = 0; x < count; ++x)
        {
            if (_woort_IRv2_live_in_block(info, x))
                where[(size_t)x * words + i / 64] |= UINT64_C(1) << (i % 64);
        }
    }

    /* 排在前面的块里的参数并入后面的块里的参数：结果里的指令在后面的块里直接写进这个寄存器 */
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        if (!L->m_infos[i].m_reachable || L->m_infos[i].m_pred_count == 0)
            continue;

        const woort_IRv2Block* const b = _woort_IRv2_block_at(L->m_f, i);
        const uint32_t declared = _woort_IRv2_declared_count(L, b);

        for (size_t k = declared; k < _woort_vector_size(&b->m_params); ++k)
        {
            const woort_IRv2Value* const later =
                *(const woort_IRv2Value* const*)_woort_vector_at(&b->m_params, k);
            const uint32_t later_class = _class_of(parent, later->m_live);

            for (uint32_t j = 0; j < i; ++j)
            {
                if (!L->m_infos[j].m_reachable || L->m_infos[j].m_pred_count == 0)
                    continue;

                const woort_IRv2Block* const e = _woort_IRv2_block_at(L->m_f, j);
                const uint32_t e_declared = _woort_IRv2_declared_count(L, e);

                for (size_t m = e_declared; m < _woort_vector_size(&e->m_params); ++m)
                {
                    const woort_IRv2Value* const earlier =
                        *(const woort_IRv2Value* const*)_woort_vector_at(&e->m_params, m);
                    const uint32_t earlier_class = _class_of(parent, earlier->m_live);

                    if (earlier->m_extra != later->m_extra || earlier_class == later_class ||
                        _classes_clash(where, words, earlier_class, later_class))
                    {
                        continue;
                    }

                    for (uint32_t w = 0; w < words; ++w)
                        where[(size_t)later_class * words + w] |= where[(size_t)earlier_class * words + w];

                    parent[earlier_class] = later_class;
                }
            }
        }
    }

    /* 重新编号：每一类一个下标；共用寄存器的参数拿到代表的寄存器 */
    uint32_t* const index = (uint32_t*)malloc(count * sizeof(uint32_t));
    free(where);
    if (index == NULL)
    {
        free(parent);
        free(params);
        return false;
    }

    uint32_t classes = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t root = _class_of(parent, i);
        if (root == i)
            index[i] = classes++;
    }

    bool ok = true;
    for (uint32_t i = 0; i < count && ok; ++i)
    {
        const uint32_t root = _class_of(parent, i);
        woort_IRv2Value* const param = (woort_IRv2Value*)params[i];
        param->m_live = index[root];

        if (root == i)
            continue;

        woort_IRv2Value* const representative = (woort_IRv2Value*)params[root];
        if ((representative->m_flags & WOORT_IRV2_VALUE_HAS_LIR) == 0)
        {
            representative->m_lir = woort_IRFunction_new_vreg(L->m_lir);
            representative->m_flags |= WOORT_IRV2_VALUE_HAS_LIR;
        }

        ok = representative->m_lir != NULL;
        param->m_lir = representative->m_lir;
        param->m_flags |= WOORT_IRV2_VALUE_HAS_LIR;
    }

    L->m_param_count = classes;

    free(index);
    free(parent);
    free(params);
    return ok;
}

WOORT_NODISCARD bool _woort_IRv2_coalesce_params(woort_IRv2LowerFunc_t* L)
{
    /* 共用要看每个寄存器在哪些块里活着 */
    if (!_woort_IRv2_ensure_live(L))
        return false;

    const uint32_t count = L->m_param_count;
    if (!_coalesce_params(L))
        return false;

    /* 编号变了：活性是按改动之前的编号算的 */
    L->m_changed = L->m_param_count != count;
    return true;
}
