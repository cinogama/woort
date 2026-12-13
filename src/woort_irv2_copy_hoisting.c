/*
 * woort_irv2_copy_hoisting.c
 *
 * IRv2 的一个插槽：搬运提前（下降层）。开关是 --woort-optimize-copy-hoisting。
 *
 *   - 发射一个块之前（_woort_IRv2_hoist_begin）：上一个块以条件跳转结尾、把一些搬运提前到了分支之前，
 *     两条路都做过它们；本块只从它进来、没有参数、出边也都在块末（中间没有搬运）时，这些搬运在本块里
 *     仍然有效，除非本块有定义直接写进同一个参数寄存器。挑出仍然有效的记在 L->m_hoisted 里，
 *     发射核心收集边上的搬运时
 *     不再收它们；
 *   - 发射条件跳转之前（_woort_IRv2_hoist_plan）：两条边各要的搬运放在跳转之前还是单开的块里，
 *     结果写在 L->m_cond 里，发射核心照它发。两组里多余的搬运在这里就去掉。
 */

#include "woort.h"

#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"
#include "woort_irv2_pipeline.h"

#include <assert.h>

/*
 * 一组搬运里与另一组完全相同的（同一个寄存器、同一个来源）是多余的，去掉，
 * 剩下的条数写进 *out_kept。
 * 条件跳转的两条边指向同一个块时，同一个参数在两条边上的实参常常相同：提前到分支之前的那条
 * 两条路都会执行，落在分支之后的那条就不用再发了。两个目标块里共用寄存器的参数（出 SSA 让
 * 互不干扰的参数共用寄存器）也是同一个寄存器。
 * 返回 false 表示 OOM。
 */
WOORT_NODISCARD static bool _drop_redundant(
    woort_IRv2LowerFunc_t* L,
    size_t begin,
    size_t count,
    size_t other_begin,
    size_t other_count,
    size_t* out_kept)
{
    woort_IRv2Copy_t* const copies = (woort_IRv2Copy_t*)L->m_copies.m_data;
    size_t kept = 0;

    for (size_t i = 0; i < count; ++i)
    {
        const woort_IRValue* const dst = _woort_IRv2_lir(L, copies[begin + i].m_param);
        bool same = false;
        for (size_t j = 0; j < other_count && !same; ++j)
        {
            const woort_IRv2Copy_t* const other = &copies[other_begin + j];
            if (_woort_IRv2_lir(L, other->m_param) != dst)
                continue;

            if (other->m_src->m_kind == WOORT_IRv2_VALUE_CONST)
            {
                same = copies[begin + i].m_src == other->m_src;
                continue;
            }

            /* 实参的寄存器可能到这里才第一次分配：分配失败时不能拿两个 NULL 去比 */
            const woort_IRValue* const from = _woort_IRv2_lir(L, copies[begin + i].m_src);
            const woort_IRValue* const other_from = _woort_IRv2_lir(L, other->m_src);
            if (from == NULL || other_from == NULL)
                return false;

            same = from == other_from;
        }

        if (!same)
            copies[begin + kept++] = copies[begin + i];
    }

    *out_kept = kept;
    return true;
}

/*
 * 把一条边上的一组搬运（L->m_copies 里从 begin 起 count 条）提前到分支之前，对另一条边 other 是否安全。
 * 提前的搬运两条路都会执行：
 * - other 的目标块有同一个寄存器的参数（它自己接管这个寄存器）时，它在这条边上的实参要么就是
 *   现在写进去的值，要么它的搬运到分支之后真的会发；实参已经在寄存器里、或前驱提前搬过而省掉
 *   的搬运都不会再发；
 * - other 上别的参数的实参若是这个寄存器里的另一个值，分支之后的那条搬运读到的就是新写进去的值；
 * - 目标块不接管这个寄存器时，它的后面不能再读它：共用寄存器的别的块参数（比如循环头的）不被
 *   任何一个目标支配，支配关系看不出来。
 */
WOORT_NODISCARD static bool _hoist_group(
    woort_IRv2LowerFunc_t* L,
    const woort_IRv2Edge_t* other,
    size_t begin,
    size_t count)
{
    const woort_IRv2Copy_t* const copies = (woort_IRv2Copy_t*)L->m_copies.m_data + begin;
    const woort_IRv2Block* const target = other->m_target;

    for (size_t i = 0; i < count; ++i)
    {
        const uint32_t kind = copies[i].m_param->m_live;
        const woort_IRValue* const reg = _woort_IRv2_lir(L, copies[i].m_param);
        const woort_IRv2Value* const value = copies[i].m_src;
        bool owned = false;

        for (size_t k = 0; k < _woort_vector_size(&target->m_params); ++k)
        {
            const woort_IRv2Value* const param =
                *(const woort_IRv2Value* const*)_woort_vector_at(&target->m_params, k);
            if (param->m_use_count == 0)
                continue;

            const woort_IRv2Value* const arg = _woort_IRv2_edge_arg(other, (uint32_t)k);
            owned = owned || param->m_live == kind;

            if (arg != value &&
                ((arg->m_kind != WOORT_IRv2_VALUE_CONST && _woort_IRv2_lir(L, arg) == reg) ||
                    (param->m_live == kind && _woort_IRv2_hoisted(L, param, arg))))
            {
                return false;
            }
        }

        if (!owned && _woort_IRv2_live_in(L, target, copies[i].m_param))
            return false;
    }

    return true;
}

/*
 * 两组搬运都提前时它们先后执行，两条路都会执行后面那组：后面这组里的一条若写了前面那组的目标
 * 自己接管的寄存器，那个块在前面那条边上期待的值必须就是现在写进去的值。
 */
WOORT_NODISCARD static bool _same_expectation(
    woort_IRv2LowerFunc_t* L,
    const woort_IRv2Edge_t* first,
    const woort_IRv2Copy_t* copy)
{
    const woort_IRv2Block* const target = first->m_target;

    for (size_t k = 0; k < _woort_vector_size(&target->m_params); ++k)
    {
        const woort_IRv2Value* const param =
            *(const woort_IRv2Value* const*)_woort_vector_at(&target->m_params, k);

        if (param->m_use_count != 0 && param->m_live == copy->m_param->m_live &&
            _woort_IRv2_edge_arg(first, (uint32_t)k) != copy->m_src)
        {
            return false;
        }
    }

    return true;
}

/*
 * 本块只从前驱 from 的终结指令进来，自己所有的出边也都在块末：
 * 进来之后、出去之前，路上没有别的边上的搬运。
 */
WOORT_NODISCARD static bool _straight_after(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2BlockInfo_t* info,
    const woort_IRv2Block* from)
{
    if (info->m_pred_count != 1)
        return false;

    const woort_IRv2PredRef_t* const pred =
        (const woort_IRv2PredRef_t*)_woort_vector_at(&info->m_preds, 0);
    /* m_edge 是实际前驱的出边下标，先确认它就是 from。 */
    if (pred->m_block != from->m_index)
        return false;

    const woort_IRv2BlockInfo_t* const pred_info = _woort_IRv2_info(L, from);
    const woort_IRv2Edge_t* const in =
        (const woort_IRv2Edge_t*)_woort_vector_at(&pred_info->m_edges, pred->m_edge);

    if (in->m_position != UINT32_MAX)
        return false;

    for (size_t k = 0; k < _woort_vector_size(&info->m_edges); ++k)
    {
        if (((const woort_IRv2Edge_t*)_woort_vector_at(&info->m_edges, k))->m_position != UINT32_MAX)
            return false;
    }

    return true;
}

/*
 * 当前条件跳转各条边上的搬运放在哪儿。L->m_copies 里先是真边上的搬运，再是假边上的；
 * 进来时 L->m_cond 里都不提前（有搬运的边各开一个块）。
 *
 * 一条边上的搬运放在跳转之前（两条路都会执行）要满足 _hoist_group 的条件，并且另一条边不是回边。
 * 不能提前的边，搬运放进一个只为它单开的块，跳转直接跳进那个块：
 *
 *   - 两边都能提前：搬完再发一条（必要时取反的）条件跳转；
 *   - 只有一边能提前：另一边的搬运落在分支之后；
 *   - 都不能提前：两边各开一个块。
 */
WOORT_NODISCARD bool _woort_IRv2_hoist_plan(woort_IRv2LowerFunc_t* L)
{
    woort_IRv2CondPlan_t* const plan = &L->m_cond;
    const woort_IRv2Block* const b = L->m_block;

    const woort_IRv2Edge_t* const true_edge = _woort_IRv2_terminator_edge(L, 0);
    const woort_IRv2Edge_t* const false_edge = _woort_IRv2_terminator_edge(L, 1);

    woort_IRv2Block* const if_true = true_edge->m_target;
    woort_IRv2Block* const if_false = false_edge->m_target;

    const size_t true_count = plan->m_true_count;
    const size_t false_count = plan->m_false_count;

    const woort_IRv2Copy_t* const copies = (woort_IRv2Copy_t*)L->m_copies.m_data;

    /* 提前的搬运不能改写另一条边还要读的寄存器：要看块参数的活性 */
    if (!_woort_IRv2_ensure_live(L))
        return false;

    /*
     * 提前的搬运两条路都会执行：对另一条边要安全（_hoist_group）。另一条边是回边（它的目标支配本块）
     * 时不提前：那组搬运每轮迭代都要执行一遍，而它只有出循环的那条路要。回边的那组反而要提前，
     * 出循环那条路上与它相同的搬运就不用再发。
     */
    bool hoist_true = true_count != 0 && !_woort_IRv2_dominates(L, if_false, b) &&
        _hoist_group(L, false_edge, 0, true_count);
    bool hoist_false = false_count != 0 && !_woort_IRv2_dominates(L, if_true, b) &&
        _hoist_group(L, true_edge, true_count, false_count);

    /*
     * 两组都提前时它们先后执行：后面一组写的寄存器若是前面那组的目标自己接管的，那个块期待的值
     * 必须就是写进去的值（_same_expectation）；后面一组的来源也不能是前面一组的目的地——回边带着
     * 循环变量的新值、另一条边带着它的旧值出循环时就是这样。不满足的那一组（假边）不提前，落在分支之后。
     */
    if (hoist_true && hoist_false)
    {
        for (size_t i = true_count; i < true_count + false_count; ++i)
        {
            if (!_same_expectation(L, true_edge, &copies[i]))
            {
                hoist_false = false;
                break;
            }

            if (_woort_IRv2_as_constant(L, copies[i].m_src) != NULL)
                continue;

            const woort_IRValue* const from = _woort_IRv2_lir(L, copies[i].m_src);
            if (from == NULL)
                return false;

            if (_woort_IRv2_copies_write(L, 0, true_count, from))
            {
                hoist_false = false;
                break;
            }
        }
    }

    const bool split_true = true_count != 0 && !hoist_true;
    const bool split_false = false_count != 0 && !hoist_false;

    /* 只有一组提前时，另一组（整个落在分支之后）里与它相同的搬运是多余的 */
    size_t split_count_true = true_count;
    size_t split_count_false = false_count;
    if (hoist_true && split_false)
    {
        if (!_drop_redundant(L, true_count, false_count, 0, true_count, &split_count_false))
            return false;
    }
    else if (hoist_false && split_true)
    {
        if (!_drop_redundant(L, 0, true_count, true_count, false_count, &split_count_true))
            return false;
    }

    /* 放在跳转之前的搬运：真边的在前半段，假边的在后半段 */
    const size_t hoisted_true = hoist_true ? true_count : 0;

    /* 两组都提前时先后执行：后面那组里与前面那组写同一个寄存器、取同一个来源的是多余的 */
    size_t hoisted_false = hoist_false ? false_count : 0;
    if (hoist_true && hoist_false &&
        !_drop_redundant(L, true_count, false_count, 0, true_count, &hoisted_false))
        return false;

    plan->m_hoist_true = hoist_true;
    plan->m_hoist_false = hoist_false;
    plan->m_split_true = split_true;
    plan->m_split_false = split_false;
    plan->m_hoisted_true = hoisted_true;
    plan->m_hoisted_false = hoisted_false;
    plan->m_split_count_true = split_count_true;
    plan->m_split_count_false = split_count_false;
    return true;
}

WOORT_NODISCARD bool _woort_IRv2_hoist_begin(woort_IRv2LowerFunc_t* L)
{
    const woort_IRv2Block* const b = L->m_block;

    L->m_hoisted = NULL;
    L->m_hoisted_count = 0;

    if (L->m_hoisted_block != NULL && L->m_hoisted_block == L->m_emitted &&
        _woort_vector_size(&b->m_params) == 0 &&
        _straight_after(L, _woort_IRv2_info(L, b), L->m_hoisted_block))
    {
        const woort_IRv2Value** const pairs = (const woort_IRv2Value**)L->m_hoisted_pairs.m_data;
        const size_t count = _woort_vector_size(&L->m_hoisted_pairs);
        const woort_IRv2Op_t* const ops = (const woort_IRv2Op_t*)b->m_ops.m_data;
        const size_t op_count = _woort_vector_size(&b->m_ops);
        size_t kept = 0;

        for (size_t i = 0; i < count; i += 2)
        {
            bool overwritten = false;
            for (size_t k = 0; k < op_count && !overwritten; ++k)
            {
                const woort_IRv2Value* const result = ops[k].m_result;
                if (result != NULL && (result->m_flags & WOORT_IRV2_VALUE_DIRECT) != 0)
                {
                    const woort_IRv2Value* const dst = (const woort_IRv2Value*)result->m_extra;
                    overwritten = dst->m_live == pairs[i]->m_live;
                }
            }

            if (!overwritten)
            {
                pairs[kept++] = pairs[i];
                pairs[kept++] = pairs[i + 1];
            }
        }

        L->m_hoisted = pairs;
        L->m_hoisted_count = kept;
    }

    return true;
}
