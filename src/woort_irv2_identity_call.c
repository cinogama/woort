/*
 * woort_irv2_identity_call.c
 *
 * IRv2 的一个插槽：身份调用消除（模块层·函数层，在尾递归消除与循环旋转之前）。
 * 开关是 --woort-optimize-identity-call。
 *
 * 内置的 woostd_return_it_self 返回第一个实参的原始位，调用它的结果只换了静态类型。
 * 对这种原生函数恰有一个非展开实参的直接调用，原地改写成一条 WOORT_IRV2_OP_COPY：
 * 结果保留原调用的类型，操作数是那个实参，不再发出 CALLNFP。实参多于一个、带展开、
 * 或者目标不是这个内置函数时保持原调用。
 */

#include "woort.h"

#include "woort_builtin.h"
#include "woort_irv2_core.h"
#include "woort_irv2_edit.h"
#include "woort_irv2_pipeline.h"

#include <assert.h>

WOORT_NODISCARD static bool _is_spread(const woort_IRv2Value* value)
{
    return value->m_kind == WOORT_IRv2_VALUE_SPREAD ||
        value->m_kind == WOORT_IRv2_VALUE_SPREAD_REST ||
        value->m_kind == WOORT_IRv2_VALUE_SPREAD_STRUCT;
}

WOORT_NODISCARD bool _woort_IRv2_identity_call(
    woort_IRv2Function* f,
    woort_IRv2Cfg_t* cfg,
    bool* out_changed)
{
    *out_changed = false;

    bool changed = false;
    const uint32_t blocks = (uint32_t)_woort_vector_size(&f->m_blocks);
    for (uint32_t i = 0; i < blocks; ++i)
    {
        if (!cfg->m_reach[i])
            continue;

        woort_IRv2Block* const b = _woort_IRv2_block_at(f, i);
        const size_t ops = _woort_vector_size(&b->m_ops);
        for (size_t k = 0; k < ops; ++k)
        {
            woort_IRv2Op_t* const op = _woort_IRv2_op_at_mutable(b, k);
            if (op->m_kind != WOORT_IRV2_OP_CALL_NATIVE ||
                op->m_result == NULL ||
                op->m_argc != 1)
            {
                continue;
            }

            const woort_IRv2Value* const arg = op->m_args[0];
            if (arg == NULL || _is_spread(arg))
                continue;

            const woort_IRv2Native* const native = (const woort_IRv2Native*)op->m_aux;
            assert(native != NULL && native->m_compiler == f->m_compiler);
            if (!native->m_returns_value)
                continue;

            const woort_IRv2Constant_t* const constant =
                _woort_IRv2_constant_at(f->m_compiler, native->m_pool_index);
            assert(constant->m_kind == WOORT_IRV2_CONST_NATIVE);
            if (!_woort_builtin_is_return_it_self(constant->m_native.m_function))
                continue;

            const void* const args = op->m_args;

            op->m_kind = WOORT_IRV2_OP_COPY;
            op->m_type = op->m_result->m_type;
            op->m_a = arg;
            op->m_args = NULL;
            op->m_argc = 0;
            op->m_static_count = 0;
            op->m_aux = NULL;

            _woort_IRv2_free_array(args);
            changed = true;
        }
    }

    if (changed)
    {
        *out_changed = true;
        if (!_woort_IRv2_recompute(f, cfg->m_reach))
            return false;
    }

    return true;
}
