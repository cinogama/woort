/*
 * woort_irv2_load_box_fusion.c
 *
 * IRv2 的一个插槽：字段读取装箱融合（下降层·发射一个块之前）。开关是 --woort-optimize-load-box-fusion。
 * cast 到 DYN 的操作数是一个只在这里使用的结构体字段读取时，两者合成一条 LDIDSTBOX{I,R,B}：
 * 读取不再单独发射（标成 DEAD），由那条 cast 一起发——发射核心看读取上的 _WOORT_IRV2_OP_BOXED_GET。
 */

#include "woort.h"

#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"
#include "woort_irv2_pipeline.h"

#include <assert.h>

/*
 * cast 到 DYN 的操作数是一个只在这里使用的结构体字段读取时，两者合成一条
 * LDIDSTBOX{I,R,B}。读取会移到 cast 的位置，不能跨过写入、调用或其它屏障。
 * 返回那条 get；没有这样的 get 时返回 NULL。
 */
WOORT_NODISCARD static /* OPTIONAL */ const woort_IRv2Op_t* _fused_field_box(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Op_t* cast)
{
    if (cast->m_type != WOORT_IRv2_TYPE_DYN)
        return NULL;

    const woort_IRv2Value* const field = cast->m_a;
    if (field->m_kind != WOORT_IRv2_VALUE_RESULT ||
        field->m_use_count != 1 ||
        field->m_def_block != L->m_block ||
        !_woort_IRv2_type_needs_boxing(field->m_type))
    {
        return NULL;
    }

    const woort_IRv2Op_t* const get =
        (const woort_IRv2Op_t*)L->m_block->m_ops.m_data + field->m_def_op;

    if (get->m_kind != WOORT_IRV2_OP_GET ||
        get->m_a->m_type != WOORT_IRv2_TYPE_STRUCT ||
        get->m_immediate > UINT8_MAX)
    {
        return NULL;
    }

    /* GET 本身是屏障；若它不是 cast 前的最后一个屏障，就不能把读取推迟。 */
    if (cast->m_prev_effect != field->m_def_op)
        return NULL;

    /* 调试变量的寄存器可被 STORE_VAR 改写，而 STORE_VAR 不记作屏障。 */
    if (get->m_a->m_kind == WOORT_IRv2_VALUE_VAR_REF)
        return NULL;

    return get;
}

/*
 * 给融进 cast 的字段读取写注记：不再单独发射，由后面那条 cast 一起发。
 */
WOORT_NODISCARD bool _woort_IRv2_load_box_fusion(woort_IRv2LowerFunc_t* L)
{
    const woort_IRv2Block* const b = L->m_block;
    const woort_IRv2Op_t* const ops = (const woort_IRv2Op_t*)b->m_ops.m_data;

    for (size_t i = 0; i < _woort_vector_size(&b->m_ops); ++i)
    {
        if (ops[i].m_kind != WOORT_IRV2_OP_CAST || L->m_op_state[i] != WOORT_IRV2_OP_STATE_NORMAL)
            continue;

        const woort_IRv2Op_t* const get = _fused_field_box(L, &ops[i]);
        if (get == NULL)
            continue;

        L->m_op_state[get - ops] = WOORT_IRV2_OP_STATE_DEAD;
        L->m_op_flags[get - ops] |= _WOORT_IRV2_OP_BOXED_GET;
    }

    return true;
}
