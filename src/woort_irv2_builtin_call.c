/*
 * woort_irv2_builtin_call.c
 *
 * IRv2 的一个插槽：内置调用替换（模块层·函数层，在尾递归消除与循环旋转之前）。
 * 开关是 --woort-optimize-builtin-call。
 *
 * 有些内置原生函数只是一条指令换了说法：woostd_return_it_self 原样交回第一个实参，调用它的结果只换了
 * 静态类型；woostd_array_len、woostd_map_len、woostd_str_char_len、woostd_array_empty、woostd_map_empty 只看
 * 第一个实参那个容器的长度；woostd_bit_* 是整数的位运算；woostd_map_set_* 按键与值的类型把一对写进映射。
 * 对这种原生函数恰有规定个数、全都不展开的直接调用，实参的静态类型对得上时原地改写成那条指令：身份调用是
 * WOORT_IRV2_OP_COPY，结果保留调用声明的类型；长度与判空是 WOORT_IRV2_OP_LEN / EMPTY；位运算是
 * WOORT_IRV2_OP_BIT_*，lowering 按种类选 SUPER 指令；map_set_* 是 WOORT_IRV2_OP_SET_OR_INSERT，调用没有
 * 结果。哪个内置函数换成哪条指令见 _builtin_call_op。实参个数不对、带展开、类型对不上，或者目标不是这几个
 * 内置函数时保持原调用。
 */

#include "woort.h"

#include "woort_builtin.h"
#include "woort_irv2_core.h"
#include "woort_irv2_edit.h"
#include "woort_irv2_pipeline.h"

#include <assert.h>

/* 这个内置调用改写成的指令与实参个数；各实参的静态类型与内置函数看的对得上时才给出 */
WOORT_NODISCARD static bool _builtin_call_op(
    woort_BuiltinCall_t call,
    /* OPTIONAL: argc == 0 */ const woort_IRv2Value* const* args,
    uint32_t argc,
    woort_IRv2OpKind_t* out_kind)
{
    switch (call)
    {
    case WOORT_BUILTIN_CALL_RETURN_IT_SELF:
        /* 原样交回实参，什么类型都行 */
        if (argc != 1)
            return false;
        *out_kind = WOORT_IRV2_OP_COPY;
        return true;

    case WOORT_BUILTIN_CALL_VEC_LEN:
    case WOORT_BUILTIN_CALL_VEC_EMPTY:
        if (argc != 1 || args[0]->m_type != WOORT_IRv2_TYPE_VEC)
            return false;
        *out_kind = call == WOORT_BUILTIN_CALL_VEC_LEN ? WOORT_IRV2_OP_LEN : WOORT_IRV2_OP_EMPTY;
        return true;

    case WOORT_BUILTIN_CALL_MAP_LEN:
    case WOORT_BUILTIN_CALL_MAP_EMPTY:
        if (argc != 1 || args[0]->m_type != WOORT_IRv2_TYPE_MAP)
            return false;
        *out_kind = call == WOORT_BUILTIN_CALL_MAP_LEN ? WOORT_IRV2_OP_LEN : WOORT_IRV2_OP_EMPTY;
        return true;

    case WOORT_BUILTIN_CALL_STR_LEN:
        if (argc != 1 || args[0]->m_type != WOORT_IRv2_TYPE_STRING)
            return false;
        *out_kind = WOORT_IRV2_OP_LEN;
        return true;

    case WOORT_BUILTIN_CALL_BIT_NOT:
        if (argc != 1 || args[0]->m_type != WOORT_IRv2_TYPE_INT)
            return false;
        *out_kind = WOORT_IRV2_OP_BIT_NOT;
        return true;

    case WOORT_BUILTIN_CALL_BIT_OR:
    case WOORT_BUILTIN_CALL_BIT_AND:
    case WOORT_BUILTIN_CALL_BIT_XOR:
    case WOORT_BUILTIN_CALL_BIT_SHL:
    case WOORT_BUILTIN_CALL_BIT_SHR:
    case WOORT_BUILTIN_CALL_BIT_ASHR:
        if (argc != 2 ||
            args[0]->m_type != WOORT_IRv2_TYPE_INT ||
            args[1]->m_type != WOORT_IRv2_TYPE_INT)
        {
            return false;
        }

        switch (call)
        {
        case WOORT_BUILTIN_CALL_BIT_OR:  *out_kind = WOORT_IRV2_OP_BIT_OR; break;
        case WOORT_BUILTIN_CALL_BIT_AND: *out_kind = WOORT_IRV2_OP_BIT_AND; break;
        case WOORT_BUILTIN_CALL_BIT_XOR: *out_kind = WOORT_IRV2_OP_BIT_XOR; break;
        case WOORT_BUILTIN_CALL_BIT_SHL: *out_kind = WOORT_IRV2_OP_BIT_SHL; break;
        case WOORT_BUILTIN_CALL_BIT_SHR: *out_kind = WOORT_IRV2_OP_BIT_SHR; break;
        default:                         *out_kind = WOORT_IRV2_OP_BIT_ASHR; break;
        }
        return true;

    default:
        break;
    }

    /* map_set_*：ii、ir、ib、ix、ri……键的类型是下标 / 4，值的类型是下标 % 4 */
    assert((uint32_t)call >= (uint32_t)WOORT_BUILTIN_CALL_MAP_SET_II &&
        (uint32_t)call <= (uint32_t)WOORT_BUILTIN_CALL_MAP_SET_XX);
    const uint32_t variant = (uint32_t)call - (uint32_t)WOORT_BUILTIN_CALL_MAP_SET_II;

    static const woort_IRv2Type WOORT_MAP_SET_TYPES[4] =
    {
        WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_REAL, WOORT_IRv2_TYPE_BOOL, WOORT_IRv2_TYPE_DYN,
    };

    if (argc != 3 ||
        args[0]->m_type != WOORT_IRv2_TYPE_MAP ||
        args[1]->m_type != WOORT_MAP_SET_TYPES[variant / 4] ||
        args[2]->m_type != WOORT_MAP_SET_TYPES[variant % 4])
    {
        return false;
    }

    *out_kind = WOORT_IRV2_OP_SET_OR_INSERT;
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
                op->m_result == NULL)
            {
                continue;
            }

            /* 实参列表里有展开时个数到运行时才定 */
            bool spread = false;
            for (uint32_t a = 0; a < op->m_argc; ++a)
                spread = spread || _woort_IRv2_is_spread(op->m_args[a]);
            if (spread)
                continue;

            const woort_IRv2Native* const native = (const woort_IRv2Native*)op->m_aux;
            assert(native != NULL && native->m_compiler == f->m_compiler);

            const woort_IRv2Constant_t* const constant =
                _woort_IRv2_constant_at(f->m_compiler, native->m_pool_index);
            assert(constant->m_kind == WOORT_IRV2_CONST_NATIVE);

            woort_BuiltinCall_t call;
            woort_IRv2OpKind_t kind;
            if (!_woort_builtin_call_kind(constant->m_native.m_function, &call) ||
                !_builtin_call_op(call, op->m_args, op->m_argc, &kind))
            {
                continue;
            }

            /* 换成有结果的指令时调用要声明了返回值，换 set_or_insert 时调用要不返回值 */
            const bool result = kind != WOORT_IRV2_OP_SET_OR_INSERT;
            if (result != (op->m_result->m_kind == WOORT_IRv2_VALUE_RESULT))
                continue;

            const void* const args = op->m_args;

            op->m_kind = kind;
            op->m_a = op->m_argc > 0 ? op->m_args[0] : NULL;
            op->m_b = op->m_argc > 1 ? op->m_args[1] : NULL;
            op->m_c = op->m_argc > 2 ? op->m_args[2] : NULL;
            if (result)
                op->m_type = op->m_result->m_type;   /* 复制指令的类型参数；其余指令不读它 */
            else
                op->m_result = NULL;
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
