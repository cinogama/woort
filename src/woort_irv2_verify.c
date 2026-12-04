/*
 * woort_irv2_verify.c
 *
 * Debug 构建下的 IR 校验：可达块都有终结指令，入口块没有前驱，
 * 每个操作数都被它的定义支配。Release 构建不校验（误用的结果未定义）。
 * 支配树由 lowering 常规计算（出 SSA 也要用），这里只拿来查。
 */

#include "woort.h"

#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"

#include <assert.h>

#ifdef NDEBUG

WOORT_NODISCARD bool _woort_IRv2_verify(const _woort_IRv2LowerFunc* L)
{
    (void)L;
    return true;
}

#else

/*
 * 检查一个操作数在块 b 里能不能用。
 * 当前块的值必须在 b 之前的那条指令里定义，所以 position 给出使用点的指令下标。
 */
static bool _check_use(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b,
    uint32_t position,
    const woort_IRv2Value* root)
{
    /* 变量读取由变量提升解析，那里会检查每条路径上都有写 */
    if (root->m_kind == WOORT_IRv2_VALUE_VAR_REF)
        return true;

    if (root->m_kind == WOORT_IRv2_VALUE_RESULT ||
        root->m_kind == WOORT_IRv2_VALUE_BLOCK_PARAM)
    {
        const woort_IRv2Block* const def = root->m_def_block;

        /* 还没人消费的运行期展开：它的计数值没有定义点 */
        if (def == NULL)
            return false;

        if (def == b)
        {
            if (root->m_kind == WOORT_IRv2_VALUE_BLOCK_PARAM)
                return true;

            return root->m_def_op < position;
        }

        return _woort_IRv2_dominates(L, def, b);
    }

    /* 常量、参数、捕获在函数入口都有 */
    return true;
}

static bool _check_op(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b,
    uint32_t position,
    const woort_IRv2Op* op,
    woort_IRv2Terminator terminator,
    woort_Vector* operands)
{
    if (!_woort_IRv2_operands(op, terminator, operands))
        return false;

    for (size_t i = 0; i < woort_vector_size(operands); ++i)
    {
        if (!_check_use(L, b, position,
                *(const woort_IRv2Value* const*)woort_vector_at(operands, i)))
        {
            return false;
        }
    }

    woort_vector_clear(operands);
    return true;
}

WOORT_NODISCARD bool _woort_IRv2_verify(const _woort_IRv2LowerFunc* L)
{
    woort_Vector operands;
    woort_vector_init(&operands, sizeof(const woort_IRv2Value*));

    /* 入口块不能是跳转目标 */
    bool ok = L->m_infos[0].m_pred_count == 0;

    for (uint32_t i = 0; ok && i < L->m_block_count; ++i)
    {
        if (!L->m_infos[i].m_reachable)
            continue;

        const woort_IRv2Block* const b =
            *(const woort_IRv2Block* const*)woort_vector_at(&L->m_f->m_blocks, i);

        ok = b->m_terminator != WOORT_IRv2_TERM_NONE;

        for (uint32_t k = 0; ok && k < woort_vector_size(&b->m_ops); ++k)
        {
            ok = _check_op(L, b, k, (const woort_IRv2Op*)woort_vector_at(&b->m_ops, k),
                WOORT_IRv2_TERM_NONE, &operands);
        }

        /* 终结指令的操作数在块尾使用：块里的定义都在它之前 */
        ok = ok && _check_op(L, b, UINT32_MAX, &b->m_term, b->m_terminator, &operands);

        /* 变量提升追加的实参同样在块尾可用：变量提升之后才查得到 */
        const _woort_IRv2BlockInfo* const info = _woort_IRv2_info(L, b);
        for (size_t k = 0; ok && k < woort_vector_size(&info->m_edges); ++k)
        {
            const _woort_IRv2Edge* const edge =
                (const _woort_IRv2Edge*)woort_vector_at(&info->m_edges, k);

            for (size_t j = 0; ok && j < woort_vector_size(&edge->m_promoted); ++j)
            {
                ok = _check_use(L, b, UINT32_MAX,
                    _woort_IRv2_root(*(const woort_IRv2Value* const*)woort_vector_at(&edge->m_promoted, j)));
            }
        }
    }

    assert(ok && "invalid IRv2 function: an unterminated reachable block, "
                 "the entry block is a branch target, or a value is used where its definition does not dominate");

    woort_vector_deinit(&operands);
    return ok;
}

#endif /* NDEBUG */
