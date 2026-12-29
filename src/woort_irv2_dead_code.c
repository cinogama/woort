/*
 * woort_irv2_dead_code.c
 *
 * IRv2 的一个插槽：删除没人用的结果（下降层·发射一个块之前）。开关是 --woort-optimize-dead-code。
 * 删掉的结果不再发射，它们用过的操作数随之少一次使用——上游的定义因此也可能没人用，所以从后往前删。
 * 写变量的指令不在这里：SSA 模式下它们由发射核心直接标成不发射。
 */

#include "woort.h"

#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"
#include "woort_irv2_pipeline.h"

#include <assert.h>

/* 结果没有人用时可以整条去掉的指令：不写内存、不会陷入 */
WOORT_NODISCARD static bool _is_removable(const woort_IRv2Op_t* op)
{
    switch (op->m_kind)
    {
    case WOORT_IRV2_OP_LOAD:
    case WOORT_IRV2_OP_MKPVALUE:
    case WOORT_IRV2_OP_ADD:
    case WOORT_IRV2_OP_SUB:
    case WOORT_IRV2_OP_MUL:
    case WOORT_IRV2_OP_NEG:
    case WOORT_IRV2_OP_CMP:
    case WOORT_IRV2_OP_AND:
    case WOORT_IRV2_OP_OR:
    case WOORT_IRV2_OP_NOT:
    case WOORT_IRV2_OP_COPY:
    case WOORT_IRV2_OP_CHECK:
    case WOORT_IRV2_OP_MKVEC:
    case WOORT_IRV2_OP_MKMAP:
    case WOORT_IRV2_OP_MKSTRUCT:
    case WOORT_IRV2_OP_MKUNION:
    case WOORT_IRV2_OP_MKCLOSURE:
    case WOORT_IRV2_OP_LEN:
    case WOORT_IRV2_OP_EMPTY:
    case WOORT_IRV2_OP_BIT_OR:
    case WOORT_IRV2_OP_BIT_AND:
    case WOORT_IRV2_OP_BIT_XOR:
    case WOORT_IRV2_OP_BIT_NOT:
    case WOORT_IRV2_OP_BIT_SHL:
    case WOORT_IRV2_OP_BIT_SHR:
    case WOORT_IRV2_OP_BIT_ASHR:
        return true;

    case WOORT_IRV2_OP_CAST:
        return _woort_IRv2_cast_is_free(op->m_a->m_type, op->m_type);

    default:
        return false;
    }
}

/*
 * 从后往前删掉结果没人用的指令；它们用过的操作数随之少一次使用。
 */
WOORT_NODISCARD static bool _remove_dead(
    woort_IRv2LowerFunc_t* L,
    woort_Vector_t* operands)
{
    const woort_IRv2Block* const b = L->m_block;
    for (size_t i = _woort_vector_size(&b->m_ops); i-- > 0;)
    {
        const woort_IRv2Op_t* const op = (const woort_IRv2Op_t*)_woort_vector_at(&b->m_ops, i);

        if (L->m_op_state[i] != WOORT_IRV2_OP_STATE_NORMAL ||
            op->m_result == NULL || op->m_result->m_use_count != 0 || !_is_removable(op))
        {
            continue;
        }

        L->m_op_state[i] = WOORT_IRV2_OP_STATE_DEAD;

        _woort_vector_clear(operands);
        if (!_woort_IRv2_operands(op, WOORT_IRv2_TERM_NONE, operands))
            return false;

        for (size_t k = 0; k < _woort_vector_size(operands); ++k)
        {
            const woort_IRv2Value* const val = *(const woort_IRv2Value* const*)_woort_vector_at(operands, k);
            assert(val->m_use_count != 0);
            --((woort_IRv2Value*)val)->m_use_count;
        }
    }

    return true;
}

WOORT_NODISCARD bool _woort_IRv2_dead_code(woort_IRv2LowerFunc_t* L)
{
    woort_Vector_t operands;
    _woort_vector_init(&operands, sizeof(const woort_IRv2Value*));

    const bool ok = _remove_dead(L, &operands);

    _woort_vector_deinit(&operands);
    return ok;
}
