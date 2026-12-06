/*
 * woort_irv2_div_check.c
 *
 * IRv2 的一个插槽：除法检查省略（下降层·发射一个块之前）。开关是 --woort-optimize-div-check。
 * 整数除法与取余之前要检查除数不是 0、不是 -1（或者左操作数不会溢出）。除数是 0 和 -1 以外的常量时
 * 这条指令注定安全，给它写 _WOORT_IRV2_OP_NO_DIV_CHECK；发射核心始终发出正确的检查形式，
 * 只在看得到这个注记时才省。
 */

#include "woort.h"

#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"
#include "woort_irv2_pipeline.h"

#include <stddef.h>

WOORT_NODISCARD bool _woort_IRv2_div_check(_woort_IRv2LowerFunc* L)
{
    const woort_IRv2Block* const b = L->m_block;
    const woort_IRv2Op* const ops = (const woort_IRv2Op*)b->m_ops.m_data;

    for (size_t i = 0; i < woort_vector_size(&b->m_ops); ++i)
    {
        if (ops[i].m_kind != WOORT_IRV2_OP_DIV && ops[i].m_kind != WOORT_IRV2_OP_MOD)
            continue;

        /* 只有整数除法要检查（REAL 不检查，STRING 的 DIV 是拼接） */
        if (ops[i].m_a->m_type != WOORT_IRv2_TYPE_INT)
            continue;

        const woort_IRv2Value* const constant =
            _woort_IRv2_as_constant(L, _woort_IRv2_root(ops[i].m_b));
        if (constant == NULL)
            continue;

        const woort_Int value = _woort_IRv2_constant_at(L->m_compiler, constant->m_index)->m_int;
        if (value != 0 && value != -1)
            L->m_op_flags[i] |= _WOORT_IRV2_OP_NO_DIV_CHECK;
    }

    return true;
}
