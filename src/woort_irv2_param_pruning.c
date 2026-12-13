/*
 * woort_irv2_param_pruning.c
 *
 * IRv2 的一个插槽：削减平凡的块参数（下降层，在变量提升之后、块参数登记寄存器之前）。
 * 开关是 --woort-optimize-param-pruning；调试变量模式没有变量提升，不运行。
 * 去掉一个参数要改的地方都在下降上下文里：边上的实参、读取的别名、块入口的值。
 */

#include "woort.h"

#include "woort_irv2_core.h"
#include "woort_irv2_edit.h"
#include "woort_irv2_lower.h"
#include "woort_irv2_pipeline.h"

#include <assert.h>

/*
 * 去掉块 b 的第 k 个提升参数。replacement 非空时，读它的地方改读 replacement。
 * 各条边上以它为实参的用途随参数一起去掉。
 */
static void _remove_promoted_param(
    const woort_IRv2LowerFunc_t* L,
    woort_IRv2Block* b,
    uint32_t k,
    /* OPTIONAL: 参数没有人读时 */ const woort_IRv2Value* replacement)
{
    woort_IRv2Function* const f = L->m_f;
    const uint32_t declared = _woort_IRv2_declared_count(L, b);
    woort_IRv2Value* const param =
        *(woort_IRv2Value* const*)_woort_vector_at(&b->m_params, k);

    /*
     * 各条出边上以它为实参的：进本块的边上只有它自己那一格的用途去掉（那一格随后删掉），
     * 别的边上的改读 replacement。
     */
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        const woort_IRv2BlockInfo_t* const info = &L->m_infos[i];
        if (!info->m_reachable)
            continue;

        for (size_t e = 0; e < _woort_vector_size(&info->m_edges); ++e)
        {
            woort_IRv2Edge_t* const edge = (woort_IRv2Edge_t*)_woort_vector_at(&info->m_edges, e);
            for (size_t j = 0; j < _woort_vector_size(&edge->m_promoted); ++j)
            {
                const woort_IRv2Value** const slot =
                    (const woort_IRv2Value**)_woort_vector_at(&edge->m_promoted, j);
                if (*slot != param)
                    continue;

                --param->m_use_count;
                if (edge->m_target == b && j == k - declared)
                    continue;

                assert(replacement != NULL);
                *slot = replacement;
                ++((woort_IRv2Value*)replacement)->m_use_count;
            }
        }
    }

    /* 进本块的边：实参一行去掉 */
    const woort_IRv2BlockInfo_t* const info = _woort_IRv2_info(L, b);
    for (size_t p = 0; p < info->m_pred_count; ++p)
    {
        const woort_IRv2PredRef_t* const ref =
            (const woort_IRv2PredRef_t*)_woort_vector_at(&info->m_preds, p);
        woort_IRv2Edge_t* const edge = (woort_IRv2Edge_t*)_woort_vector_at(
            &_woort_IRv2_info(L, _woort_IRv2_block_at(L->m_f, ref->m_block))->m_edges, ref->m_edge);
        const size_t j = k - declared;
        const woort_IRv2Value* const arg =
            *(const woort_IRv2Value* const*)_woort_vector_at(&edge->m_promoted, j);

        /* 进本块的边上的用途在上面已经去掉了 */
        if (arg != param)
            --((woort_IRv2Value*)arg)->m_use_count;

        (void)_woort_vector_erase_at(&edge->m_promoted, j);
    }

    /* 剩下的用途都是读：转给 replacement */
    if (replacement != NULL)
    {
        ((woort_IRv2Value*)replacement)->m_use_count += param->m_use_count;
        ((woort_IRv2Value*)replacement)->m_cond_use_count += param->m_cond_use_count;
        param->m_kind = WOORT_IRv2_VALUE_DEAD;
    }
    else
    {
        assert(param->m_use_count == 0 && param->m_cond_use_count == 0);
        param->m_kind = WOORT_IRv2_VALUE_NEVER_READ;
    }

    param->m_use_count = 0;
    param->m_cond_use_count = 0;
    param->m_def_block = NULL;
    param->m_extra = NULL;

    /* 块入口的值 */
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        const woort_IRv2Value** const row = L->m_infos[i].m_var_in;
        if (row == NULL)
            continue;

        for (uint32_t v = 0; v < f->m_variable_count; ++v)
        {
            if (row[v] == param)
                row[v] = replacement;
        }
    }

    /* 变量位置表：写变量指令的操作数没有跟着改写，会一直指着这个参数；记下谁替代了它 */
    if (L->m_debug != NULL)
        _woort_IRv2_debug_replaced(L, param, replacement);

    (void)_woort_vector_erase_at(&b->m_params, k);
    for (size_t j = k; j < _woort_vector_size(&b->m_params); ++j)
        (*(woort_IRv2Value* const*)_woort_vector_at(&b->m_params, j))->m_index = (uint32_t)j;

}

/*
 * 去掉平凡的块参数，反复扫到不再有变化：
 *   - 没人读的参数；
 *   - 其余实参只有一个的参数：各条入边上，不是它自己的实参都是同一个值。
 * 后者处处等于那个值：读它的地方改读那个值，各条边上也就不用再搬。
 * 变量提升只在合流点按需生成参数，一个变量经过合流点时若在哪条路上都没被改写，
 * 生成的参数就是这种。参数可能链在一起（外层循环头的参数以内层循环头的参数为实参），
 * 所以前一层去掉之后，后一层才变得平凡。
 */
WOORT_NODISCARD bool _woort_IRv2_prune_params(woort_IRv2LowerFunc_t* L)
{
    woort_HashMap_t replace;
    _woort_IRv2_replace_init(&replace);

    bool ok = true;
    bool again = true;

    while (ok && again)
    {
        again = false;

        for (uint32_t i = 0; ok && i < L->m_block_count && !again; ++i)
        {
            const woort_IRv2BlockInfo_t* const info = &L->m_infos[i];
            if (!info->m_reachable || info->m_pred_count == 0)
                continue;

            woort_IRv2Block* const b = _woort_IRv2_block_at(L->m_f, i);
            const size_t declared = _woort_IRv2_declared_count(L, b);

            for (size_t k = _woort_vector_size(&b->m_params); k-- > declared;)
            {
                woort_IRv2Value* const param =
                    *(woort_IRv2Value* const*)_woort_vector_at(&b->m_params, k);
                const bool used = param->m_use_count != 0;

                /* 入边上的实参里，不是这个参数自己的那些是不是同一个值 */
                const woort_IRv2Value* other = NULL;
                bool several = false;

                for (size_t p = 0; p < info->m_pred_count; ++p)
                {
                    const woort_IRv2PredRef_t* const ref =
                        (const woort_IRv2PredRef_t*)_woort_vector_at(&info->m_preds, p);
                    const woort_IRv2Edge_t* const edge = (const woort_IRv2Edge_t*)_woort_vector_at(
                        &_woort_IRv2_info(L, _woort_IRv2_block_at(L->m_f, ref->m_block))->m_edges, ref->m_edge);
                    const woort_IRv2Value* const arg =
                        *(const woort_IRv2Value* const*)_woort_vector_at(&edge->m_promoted, k - declared);

                    if (arg == param)
                        continue;

                    if (other == NULL)
                        other = arg;
                    else
                        several = several || arg != other;
                }

                if (used && (other == NULL || several))
                    continue;

                if (used && !_woort_IRv2_replace_put(&replace, param, other))
                {
                    ok = false;
                    break;
                }

                _remove_promoted_param(L, b, (uint32_t)k, used ? other : NULL);
                again = true;
                L->m_changed = true;
                break;
            }
        }
    }

    if (ok && !_woort_hashmap_is_empty(&replace))
        _woort_IRv2_rewrite_uses(L->m_f, &replace);

    _woort_hashmap_deinit(&replace);
    return ok;
}
