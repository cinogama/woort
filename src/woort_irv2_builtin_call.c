/*
 * woort_irv2_builtin_call.c
 *
 * IRv2 的一个插槽：内置调用替换（模块层·函数层，在尾递归消除与循环旋转之前）。
 * 开关是 --woort-optimize-builtin-call。
 *
 * 有些内置原生函数只是一条指令换了说法：woostd_return_it_self 原样交回第一个实参，调用它的结果只换了
 * 静态类型；woostd_array_len、woostd_map_len、woostd_str_char_len、woostd_array_empty、woostd_map_empty 只看
 * 第一个实参那个容器的长度。对这种原生函数恰有一个非展开实参、静态类型对得上的直接调用，原地改写成那条
 * 指令：操作数是那个实参，不再发出 CALLNFP。身份调用是 WOORT_IRV2_OP_COPY，结果保留调用声明的类型；
 * 长度与判空是内部指令 WOORT_IRV2_OP_LEN 或 WOORT_IRV2_OP_EMPTY，lowering 按实参的类型选出 VECLEN 一族。
 * 哪个内置函数换成哪条指令见 _builtin_call_op。实参多于一个、带展开、类型对不上，或者目标不是这几个
 * 内置函数时保持原调用。
 */

#include "woort.h"

#include "woort_builtin.h"
#include "woort_irv2_core.h"
#include "woort_irv2_edit.h"
#include "woort_irv2_pipeline.h"

#include <assert.h>

/* 这个内置调用改写成的指令；它看的容器类型与实参的静态类型对得上时才给出 */
WOORT_NODISCARD static bool _builtin_call_op(
    woort_BuiltinCall_t call,
    woort_IRv2Type arg_type,
    woort_IRv2OpKind_t* out_kind)
{
    switch (call)
    {
    case WOORT_BUILTIN_CALL_RETURN_IT_SELF:
        /* 原样交回实参，什么类型都行 */
        *out_kind = WOORT_IRV2_OP_COPY;
        return true;

    case WOORT_BUILTIN_CALL_VEC_LEN:
    case WOORT_BUILTIN_CALL_VEC_EMPTY:
        if (arg_type != WOORT_IRv2_TYPE_VEC)
            return false;
        break;

    case WOORT_BUILTIN_CALL_MAP_LEN:
    case WOORT_BUILTIN_CALL_MAP_EMPTY:
        if (arg_type != WOORT_IRv2_TYPE_MAP)
            return false;
        break;

    default:
        assert(call == WOORT_BUILTIN_CALL_STR_LEN);
        if (arg_type != WOORT_IRv2_TYPE_STRING)
            return false;
        break;
    }

    *out_kind = call == WOORT_BUILTIN_CALL_VEC_EMPTY || call == WOORT_BUILTIN_CALL_MAP_EMPTY
        ? WOORT_IRV2_OP_EMPTY
        : WOORT_IRV2_OP_LEN;
    return true;
}

WOORT_NODISCARD bool _woort_IRv2_builtin_call(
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
            if (_woort_IRv2_is_spread(arg))
                continue;

            const woort_IRv2Native* const native = (const woort_IRv2Native*)op->m_aux;
            assert(native != NULL && native->m_compiler == f->m_compiler);

            const woort_IRv2Constant_t* const constant =
                _woort_IRv2_constant_at(f->m_compiler, native->m_pool_index);
            assert(constant->m_kind == WOORT_IRV2_CONST_NATIVE);

            woort_BuiltinCall_t call;
            woort_IRv2OpKind_t kind;
            if (!_woort_builtin_call_kind(constant->m_native.m_function, &call) ||
                !_builtin_call_op(call, arg->m_type, &kind))
            {
                continue;
            }

            const void* const args = op->m_args;

            op->m_kind = kind;
            op->m_type = op->m_result->m_type;   /* 复制指令的类型参数；LEN / EMPTY 不读它 */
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
