/*
 * woort_irv2_branch_fusion.c
 *
 * IRv2 的一个插槽：分支融合（下降层·发射一个块之前）。开关是 --woort-optimize-branch-fusion。
 * 条件跳转的条件是一个没有其它用途的整数比较（或 INT 转 BOOL 的 cast）时，比较融进条件跳转，
 * 不再生成布尔值：比较标成 DEAD，指针记在 L->m_fused 里，发射核心发终结指令时只读它。
 */

#include "woort.h"

#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"
#include "woort_irv2_pipeline.h"

#include <assert.h>

/*
 * cond_br 的条件是一个没有其它用途的整数比较时，比较融进条件跳转，不再生成布尔值。
 * INT 转 BOOL 的 cast 只在这里用一次时同样融进去：跳转直接看操作数，非零就是真。
 * 比较的两个操作数不能是目标块的参数：它们可能是边上搬运的目的地，而搬运在跳转之前执行。
 * 调试变量模式下，操作数直接读变量寄存器时，块里读取点之后不能再写这个变量：操作数是在块尾读的。
 */
WOORT_NODISCARD bool _woort_IRv2_branch_fusion(_woort_IRv2LowerFunc* L)
{
    const woort_IRv2Block* const b = L->m_block;

    L->m_fused = NULL;

    if (b->m_terminator != WOORT_IRv2_TERM_COND_BR || b->m_term.m_if_true == b->m_term.m_if_false)
        return true;

    const woort_IRv2Value* const cond = _woort_IRv2_root(b->m_term.m_a);
    if (cond->m_kind != WOORT_IRv2_VALUE_RESULT ||
        cond->m_use_count != 1 ||
        cond->m_cond_use_count != 1 ||
        cond->m_def_block != b ||
        L->m_op_state[cond->m_def_op] != WOORT_IRV2_OP_STATE_NORMAL)
    {
        return true;
    }

    /* 条件不一定来自比较：一次调用、一个 and / not 的结果也只在这里用一次 */
    const woort_IRv2Op* const cmp =
        (const woort_IRv2Op*)b->m_ops.m_data + cond->m_def_op;

    /* 能融的是整数比较，以及整数转成 BOOL 的 cast（它只有一个操作数） */
    const bool cast = cmp->m_kind == WOORT_IRV2_OP_CAST && cmp->m_type == WOORT_IRv2_TYPE_BOOL;
    if ((cmp->m_kind != WOORT_IRV2_OP_CMP && !cast) || cmp->m_a->m_type != WOORT_IRv2_TYPE_INT)
        return true;

    for (uint32_t j = 0; j < (cast ? 1u : 2u); ++j)
    {
        const woort_IRv2Value* const operand =
            _woort_IRv2_root(j == 0 ? cmp->m_a : cmp->m_b);

        if (operand->m_kind == WOORT_IRv2_VALUE_BLOCK_PARAM &&
            (operand->m_def_block == b->m_term.m_if_true ||
             operand->m_def_block == b->m_term.m_if_false))
        {
            return true;
        }

        /* 调试变量模式：比较是在块尾算的，块里读取点之后不能再写这个变量（_read_limit） */
        if (operand->m_kind == WOORT_IRv2_VALUE_VAR_REF &&
            (operand->m_flags & WOORT_IRV2_VALUE_SNAPSHOT) == 0 &&
            _woort_IRv2_read_limit(L, operand) != UINT32_MAX)
        {
            return true;
        }
    }

    L->m_op_state[cond->m_def_op] = WOORT_IRV2_OP_STATE_DEAD;
    L->m_fused = cmp;
    return true;
}
