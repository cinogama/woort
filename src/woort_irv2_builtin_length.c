/*
 * woort_irv2_builtin_length.c
 *
 * IRv2 的一个插槽：长度调用替换（模块层·函数层，在身份调用消除之后）。
 * 开关是 --woort-optimize-builtin-length。
 *
 * 内置的 woostd_array_len、woostd_map_len、woostd_str_char_len、woostd_array_empty、woostd_map_empty
 * 只看第一个实参的容器。对这种原生函数恰有一个非展开实参、静态类型对得上的直接调用，原地改写成一条
 * 内部指令 WOORT_IRv2_OP_LEN 或 WOORT_IRv2_OP_EMPTY：操作数是那个实参，lowering 按它的类型选出
 * VECLEN 一类的指令，不再发出 CALLNFP。实参多于一个、带展开、类型对不上，或者目标不是这几个
 * 内置函数时保持原调用。
 */

#include "woort.h"

#include "woort_builtin.h"
#include "woort_irv2_core.h"
#include "woort_irv2_edit.h"
#include "woort_irv2_pipeline.h"

#include <assert.h>

/* 这个内置函数看的容器类型与实参的静态类型对得上；对得上时给出改写成的指令 */
WOORT_NODISCARD static bool _builtin_length_op(
    woort_NativeFunction function,
    woort_IRv2Type type,
    woort_IRv2OpKind_t* out_kind)
{
    woort_BuiltinLength_t length;
    if (!_woort_builtin_length_kind(function, &length))
        return false;

    switch (length)
    {
    case WOORT_BUILTIN_LENGTH_VEC:
    case WOORT_BUILTIN_LENGTH_VEC_EMPTY:
        if (type != WOORT_IRv2_TYPE_VEC)
            return false;
        break;

    case WOORT_BUILTIN_LENGTH_MAP:
    case WOORT_BUILTIN_LENGTH_MAP_EMPTY:
        if (type != WOORT_IRv2_TYPE_MAP)
            return false;
        break;

    default:
        assert(length == WOORT_BUILTIN_LENGTH_STRING);
        if (type != WOORT_IRv2_TYPE_STRING)
            return false;
        break;
    }

    *out_kind = length == WOORT_BUILTIN_LENGTH_VEC_EMPTY || length == WOORT_BUILTIN_LENGTH_MAP_EMPTY
        ? WOORT_IRV2_OP_EMPTY
        : WOORT_IRV2_OP_LEN;
    return true;
}

WOORT_NODISCARD bool _woort_IRv2_builtin_length(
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

            woort_IRv2OpKind_t kind;
            if (!_builtin_length_op(constant->m_native.m_function, arg->m_type, &kind))
                continue;

            const void* const args = op->m_args;

            op->m_kind = kind;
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
