/*
 * woort_irv2_verify.c
 *
 * Debug 构建下的 IR 校验：可达块都有终结指令，入口块没有前驱，每个操作数都被它的定义支配。
 * Release 构建不校验（误用的结果未定义）。
 *
 *   - _woort_IRv2_verify：IR 基础层的校验，只看 IR 本身与 CFG 分析——模块层的插槽改动了 IR 之后由运行器调用
 *     （woort_irv2_pipeline.c）；
 *   - _woort_IRv2_verify_lowered：下降层的校验，连同变量提升追加的边实参一起查——下降核心与运行器调用。
 */

#include "woort.h"

#include "woort_irv2_cfg.h"
#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"

#include <assert.h>

#ifdef NDEBUG

WOORT_NODISCARD bool _woort_IRv2_verify(const woort_IRv2Cfg_t* cfg)
{
    (void)cfg;
    return true;
}

WOORT_NODISCARD bool _woort_IRv2_verify_lowered(const woort_IRv2LowerFunc_t* L)
{
    (void)L;
    return true;
}

#else

/*
 * 检查一个操作数在块 b 里能不能用。
 * 当前块的值必须在 b 之前的那条指令里定义，所以 position 给出使用点的指令下标。
 */
WOORT_NODISCARD static bool _check_use(
    const woort_IRv2Cfg_t* cfg,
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

        return _woort_IRv2_cfg_dominates(cfg, def->m_index, b->m_index);
    }

    /* 常量、参数、捕获在函数入口都有 */
    return true;
}

WOORT_NODISCARD static bool _check_op(
    const woort_IRv2Cfg_t* cfg,
    const woort_IRv2Block* b,
    uint32_t position,
    const woort_IRv2Op_t* op,
    woort_IRv2Terminator_t terminator,
    woort_Vector_t* operands)
{
    if (!_woort_IRv2_operands(op, terminator, operands))
        return false;

    for (size_t i = 0; i < _woort_vector_size(operands); ++i)
    {
        if (!_check_use(cfg, b, position,
                *(const woort_IRv2Value* const*)_woort_vector_at(operands, i)))
        {
            return false;
        }
    }

    _woort_vector_clear(operands);
    return true;
}

WOORT_NODISCARD bool _woort_IRv2_verify(const woort_IRv2Cfg_t* cfg)
{
    const woort_IRv2Function* const f = cfg->m_f;
    assert(f != NULL);
    assert((cfg->m_valid & _WOORT_IRV2_ANALYSIS_ALL) == _WOORT_IRV2_ANALYSIS_ALL);

    woort_Vector_t operands;
    _woort_vector_init(&operands, sizeof(const woort_IRv2Value*));

    bool ok = true;

    for (uint32_t i = 0; ok && i < _woort_vector_size(&f->m_blocks); ++i)
    {
        if (!cfg->m_reach[i])
            continue;

        const woort_IRv2Block* const b = _woort_IRv2_block_at(f, i);

        /* 入口块不能是跳转目标 */
        for (uint32_t n = 0; ok; ++n)
        {
            const woort_IRv2Block* const target = _woort_IRv2_successor(b, n);
            if (target == NULL)
                break;

            ok = target->m_index != 0;
        }

        ok = ok && b->m_terminator != WOORT_IRv2_TERM_NONE;

        for (uint32_t k = 0; ok && k < _woort_vector_size(&b->m_ops); ++k)
        {
            ok = _check_op(cfg, b, k, (const woort_IRv2Op_t*)_woort_vector_at(&b->m_ops, k),
                WOORT_IRv2_TERM_NONE, &operands);
        }

        /* 终结指令的操作数在块尾使用：块里的定义都在它之前 */
        ok = ok && _check_op(cfg, b, UINT32_MAX, &b->m_term, b->m_terminator, &operands);
    }

    assert(ok && "invalid IRv2 function: an unterminated reachable block, "
                 "the entry block is a branch target, or a value is used where its definition does not dominate");

    _woort_vector_deinit(&operands);
    return ok;
}

WOORT_NODISCARD bool _woort_IRv2_verify_lowered(const woort_IRv2LowerFunc_t* L)
{
    bool ok = _woort_IRv2_verify(&L->m_cfg);

    /* 变量提升追加的实参同样在块尾可用：变量提升之后才查得到 */
    for (uint32_t i = 0; ok && i < L->m_block_count; ++i)
    {
        if (!L->m_infos[i].m_reachable)
            continue;

        const woort_IRv2Block* const b = _woort_IRv2_block_at(L->m_f, i);
        const woort_IRv2BlockInfo_t* const info = &L->m_infos[i];
        for (size_t k = 0; ok && k < _woort_vector_size(&info->m_edges); ++k)
        {
            const woort_IRv2Edge_t* const edge =
                (const woort_IRv2Edge_t*)_woort_vector_at(&info->m_edges, k);

            for (size_t j = 0; ok && j < _woort_vector_size(&edge->m_promoted); ++j)
            {
                ok = _check_use(&L->m_cfg, b, UINT32_MAX,
                    *(const woort_IRv2Value* const*)_woort_vector_at(&edge->m_promoted, j));
            }
        }
    }

    assert(ok && "invalid IRv2 function: an unterminated reachable block, the entry block is a branch target, "
                 "or a value is used where its definition does not dominate");

    return ok;
}

#endif /* NDEBUG */
