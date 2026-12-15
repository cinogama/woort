/*
 * woort_irv2_simplify.c
 *
 * IRv2 的一个插槽：化简（模块层·调用图层，紧跟在内联之后处理同一个函数）。对一个函数迭代到不再有变化：
 *   1. 清掉走不到的块；
 *   2. 削减平凡的块参数，合并直线块（内联出来的接续块、被剪枝的分支留下的空块都这样融掉）；
 *   3. 常量变量传播与常量折叠；
 *   4. 常量条件分支剪枝。
 * 开关是 --woort-optimize-simplify。结构编辑与记账在 IR 基础层（woort_irv2_edit.c），
 * 可达块、逆后序与支配树来自调用方的 woort_IRv2Cfg_t：每一步改了结构就让它重新指向这个函数。
 *
 * 值的使用次数：本函数的值由 _woort_IRv2_recompute 按可达块重算；常量在函数之间共用一份计数，
 * 指令被删除、实参被移走时在 _woort_IRv2_touch_operand 里退掉。化简把操作数改成指向常量的别名时
 * 不记账（被替换掉的值不是常量，没有来源可退），各函数的份额最后由管线统一重算
 * （_woort_IRv2_recount_constants）。
 */

#include "woort.h"

#include "woort_irv2.h"
#include "woort_irv2_cfg.h"
#include "woort_irv2_core.h"
#include "woort_irv2_edit.h"
#include "woort_irv2_pipeline.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================================
 * 化简
 * ======================================================================== */

/* 块里 position 之前（不含）对变量 v 的最后一次写 */
WOORT_NODISCARD static /* OPTIONAL */ const woort_IRv2Op_t* _last_store(
    const woort_IRv2Block* b, const woort_IRv2Variable* v, uint32_t position)
{
    const uint32_t end = position < _woort_vector_size(&b->m_ops) ? position : (uint32_t)_woort_vector_size(&b->m_ops);

    for (uint32_t i = end; i-- > 0;)
    {
        const woort_IRv2Op_t* const op = _woort_IRv2_op_at(b, i);
        if (op->m_kind == WOORT_IRV2_OP_STORE_VAR && op->m_aux == v)
            return op;
    }

    return NULL;
}

/*
 * 常量变量传播：读到的值是常量时，把这次变量读取替换成那个常量。
 *   - 同一块里读取之前有写，写进去的是常量；
 *   - 否则，这个变量在整个函数里所有的写写进去的都是同一个常量（那就一定是它）。
 */
WOORT_NODISCARD static bool _propagate_constants(woort_IRv2Function* f, const bool* reach, woort_HashMap_t* replace, bool* changed)
{
    const uint32_t variables = f->m_variable_count;
    const woort_IRv2Value** const constant = (const woort_IRv2Value**)calloc(variables + 1, sizeof(const woort_IRv2Value*));
    uint8_t* const conflicting = (uint8_t*)calloc(variables + 1, 1);
    if (constant == NULL || conflicting == NULL)
    {
        free(constant);
        free(conflicting);
        return false;
    }

    bool ok = true;
    bool any = false;

    /* 各变量的写：全部是同一个常量吗 */
    const uint32_t count = (uint32_t)_woort_vector_size(&f->m_blocks);
    for (uint32_t i = 0; i < count; ++i)
    {
        if (!reach[i])
            continue;

        const woort_IRv2Block* const b = _woort_IRv2_block_at(f, i);
        for (size_t k = 0; k < _woort_vector_size(&b->m_ops); ++k)
        {
            const woort_IRv2Op_t* const op = _woort_IRv2_op_at(b, k);
            if (op->m_kind != WOORT_IRV2_OP_STORE_VAR)
                continue;

            const uint32_t v = ((const woort_IRv2Variable*)op->m_aux)->m_index;
            const woort_IRv2Value* const val = op->m_a;

            if (val->m_kind != WOORT_IRv2_VALUE_CONST || conflicting[v] != 0)
                conflicting[v] = 1;
            else if (constant[v] == NULL)
                constant[v] = val;
            else if (constant[v] != val)
                conflicting[v] = 1;
        }
    }

    for (woort_IRv2Value* w = (woort_IRv2Value*)_woort_linklist_iter((woort_LinkList_t*)&f->m_values);
         ok && w != NULL; w = (woort_IRv2Value*)_woort_linklist_next(w))
    {
        if (w->m_kind != WOORT_IRv2_VALUE_VAR_REF || w->m_def_block == NULL ||
            !reach[w->m_def_block->m_index])
        {
            continue;
        }

        const woort_IRv2Variable* const variable = (const woort_IRv2Variable*)w->m_extra;
        const woort_IRv2Op_t* const store = _last_store(w->m_def_block, variable, w->m_def_op);

        const woort_IRv2Value* known = NULL;
        if (store != NULL)
        {
            if (store->m_a->m_kind == WOORT_IRv2_VALUE_CONST)
                known = store->m_a;
        }
        else
        {
            /* 各处的写不全是同一个常量（或者根本没有写）时不知道 */
            known = conflicting[variable->m_index] ? NULL : constant[variable->m_index];
        }

        if (known == NULL)
            continue;

        if (!_woort_IRv2_replace_put(replace, w, known))
        {
            ok = false;
            break;
        }

        w->m_kind = WOORT_IRv2_VALUE_DEAD;
        w->m_extra = NULL;
        w->m_def_block = NULL;
        w->m_def_op = 0;
        any = true;
    }

    if (ok && any)
    {
        _woort_IRv2_rewrite_uses(f, replace);
        _woort_hashmap_clear(replace);
    }

    free(constant);
    free(conflicting);
    *changed = *changed || any;
    return ok;
}

/* 值的常量：是常量时返回常量表里的条目；NULL 或者不是常量时返回 NULL */
WOORT_NODISCARD static /* OPTIONAL */ const woort_IRv2Constant_t* _constant_of(
    const woort_IRv2Compiler* c, /* OPTIONAL */ const woort_IRv2Value* v)
{
    if (v == NULL || v->m_kind != WOORT_IRv2_VALUE_CONST)
        return NULL;

    return _woort_IRv2_constant_at(c, v->m_index);
}

/*
 * 整数常量：INT，以及经 cast(x, INT) 以整数身份出现的 BOOL——BOOL 的 0 / 1 就是整数的 0 / 1。
 * NIL 是独立的类型，不是整数，它的常量不在这里。
 */
WOORT_NODISCARD static bool _is_int_constant(/* OPTIONAL */ const woort_IRv2Constant_t* e)
{
    return e != NULL && (e->m_kind == WOORT_IRV2_CONST_INT ||
        e->m_kind == WOORT_IRV2_CONST_BOOL);
}

WOORT_NODISCARD static bool _is_bool_constant(/* OPTIONAL */ const woort_IRv2Constant_t* e)
{
    return e != NULL && e->m_kind == WOORT_IRV2_CONST_BOOL;
}

WOORT_NODISCARD static bool _is_real_constant(/* OPTIONAL */ const woort_IRv2Constant_t* e)
{
    return e != NULL && e->m_kind == WOORT_IRV2_CONST_REAL;
}

/* 有符号比较 */
WOORT_NODISCARD static bool _compare_int(woort_Int a, woort_IRv2Predicate predicate, woort_Int b)
{
    switch (predicate)
    {
    case WOORT_IRv2_PRED_LT: return a < b;
    case WOORT_IRv2_PRED_LE: return a <= b;
    case WOORT_IRv2_PRED_GT: return a > b;
    case WOORT_IRv2_PRED_GE: return a >= b;
    case WOORT_IRv2_PRED_EQ: return a == b;
    default: return a != b;
    }
}

WOORT_NODISCARD static bool _compare_real(woort_Real a, woort_IRv2Predicate predicate, woort_Real b)
{
    switch (predicate)
    {
    case WOORT_IRv2_PRED_LT: return a < b;
    case WOORT_IRv2_PRED_LE: return a <= b;
    case WOORT_IRv2_PRED_GT: return a > b;
    case WOORT_IRv2_PRED_GE: return a >= b;
    case WOORT_IRv2_PRED_EQ: return a == b;
    default: return a != b;
    }
}

/*
 * 一条指令的操作数都是常量时算出它的结果：返回结果的常量，NULL 表示这条指令不折叠
 * （不是常量、不在折叠的范围里、或者运行时可能陷入）。整数运算按 64 位环绕计算，与 VM 一致；
 * 整数除法与取余只在除数非 0、且不是 INT64_MIN 除以 -1 时折叠，其余保留运行时的检查。
 * 每种实数运算单独算一次，不与别的运算合并成融合乘加。
 */
WOORT_NODISCARD static /* OPTIONAL */ const woort_IRv2Value* _fold_op(
    woort_IRv2Compiler* c, const woort_IRv2Op_t* op, const woort_HashMap_t* replace)
{
    const woort_IRv2OpKind_t kind = op->m_kind;

    const woort_IRv2Value* const op_a = _woort_IRv2_replace_resolve(replace, op->m_a);
    const woort_IRv2Value* const op_b = _woort_IRv2_replace_resolve(replace, op->m_b);

    if (kind == WOORT_IRV2_OP_COPY)
        return op_a->m_type == op->m_type ? op_a : NULL;

    const woort_IRv2Constant_t* const a = _constant_of(c, op_a);
    const woort_IRv2Constant_t* const b = op_b != NULL ? _constant_of(c, op_b) : NULL;

    switch (kind)
    {
    case WOORT_IRV2_OP_ADD:
    case WOORT_IRV2_OP_SUB:
    case WOORT_IRV2_OP_MUL:
    case WOORT_IRV2_OP_DIV:
    case WOORT_IRV2_OP_MOD:
    {
        if (_is_real_constant(a) && _is_real_constant(b))
        {
            /* REAL 的取余不在折叠范围里（VM 的定义未在此处核对） */
            if (kind == WOORT_IRV2_OP_MOD)
                return NULL;

            const woort_Real x = a->m_real;
            const woort_Real y = b->m_real;

            woort_Real r;
            switch (kind)
            {
            case WOORT_IRV2_OP_ADD: r = x + y; break;
            case WOORT_IRV2_OP_SUB: r = x - y; break;
            case WOORT_IRV2_OP_MUL: r = x * y; break;
            default:                  r = x / y; break;
            }

            return woort_IRv2_const_real(c, r);
        }

        if (!_is_int_constant(a) || !_is_int_constant(b))
            return NULL;

        if (kind == WOORT_IRV2_OP_DIV || kind == WOORT_IRV2_OP_MOD)
        {
            /* 保留运行时的检查：除数为 0、INT64_MIN 除以 -1 */
            if (b->m_int == 0 || (a->m_int == INT64_MIN && b->m_int == -1))
                return NULL;

            return woort_IRv2_const_int(c,
                kind == WOORT_IRV2_OP_DIV ? a->m_int / b->m_int : a->m_int % b->m_int);
        }

        const uint64_t x = (uint64_t)a->m_int;
        const uint64_t y = (uint64_t)b->m_int;
        uint64_t r;

        switch (kind)
        {
        case WOORT_IRV2_OP_ADD: r = x + y; break;
        case WOORT_IRV2_OP_SUB: r = x - y; break;
        default:                  r = x * y; break;
        }

        return woort_IRv2_const_int(c, (woort_Int)r);
    }

    case WOORT_IRV2_OP_NEG:
    {
        if (_is_real_constant(a))
            return woort_IRv2_const_real(c, -a->m_real);

        if (!_is_int_constant(a))
            return NULL;

        return woort_IRv2_const_int(c, (woort_Int)(0 - (uint64_t)a->m_int));
    }

    case WOORT_IRV2_OP_CMP:
    {
        if (_is_real_constant(a) && _is_real_constant(b))
            return woort_IRv2_const_bool(c, _compare_real(a->m_real, op->m_predicate, b->m_real));

        if (!_is_int_constant(a) || !_is_int_constant(b))
            return NULL;

        return woort_IRv2_const_bool(c, _compare_int(a->m_int, op->m_predicate, b->m_int));
    }

    case WOORT_IRV2_OP_AND:
    case WOORT_IRV2_OP_OR:
    {
        const bool left_known = _is_bool_constant(a);
        const bool right_known = _is_bool_constant(b);
        if (!left_known && !right_known)
            return NULL;

        const bool left = a != NULL && a->m_int != 0;
        const bool right = b != NULL && b->m_int != 0;

        if (kind == WOORT_IRV2_OP_AND)
        {
            /* false && x 就是 false；true && x 就是 x */
            if (left_known)
                return left ? op_b : woort_IRv2_const_bool(c, false);

            return right ? op_a : woort_IRv2_const_bool(c, false);
        }

        /* true || x 就是 true；false || x 就是 x */
        if (left_known)
            return left ? woort_IRv2_const_bool(c, true) : op_b;

        return right ? woort_IRv2_const_bool(c, true) : op_a;
    }

    case WOORT_IRV2_OP_NOT:
    {
        if (!_is_bool_constant(a))
            return NULL;

        return woort_IRv2_const_bool(c, a->m_int == 0);
    }

    case WOORT_IRV2_OP_CAST:
    {
        const woort_IRv2Type to = op->m_type;

        /* 同类型转换直接消除 */
        if (op_a->m_type == to)
            return op_a;

        /* 常量装箱：按操作数自己的类型装箱 */
        if (to == WOORT_IRv2_TYPE_DYN)
        {
            if (a == NULL)
                return NULL;

            return woort_IRv2_const_box(c, op_a);
        }

        if (a != NULL && a->m_kind == WOORT_IRV2_CONST_REAL)
        {
            const woort_Real x = a->m_real;

            /* 只在转换不越界时折叠：越界时 VM 的结果与 C 的转换不一定相同 */
            if (to == WOORT_IRv2_TYPE_INT)
            {
                const double limit = 9223372036854775808.0;    /* 2^63 */

                if (!(x > -limit && x < limit))
                    return NULL;

                return woort_IRv2_const_int(c, (woort_Int)x);
            }

            if (to == WOORT_IRv2_TYPE_BOOL)
                return woort_IRv2_const_bool(c, x != 0.0);

            return NULL;
        }

        /* INT 常量与 BOOL 常量按整数值转换 */
        if (_is_int_constant(a))
        {
            if (to == WOORT_IRv2_TYPE_INT)
                return woort_IRv2_const_int(c, a->m_int);

            if (to == WOORT_IRv2_TYPE_BOOL)
                return woort_IRv2_const_bool(c, a->m_int != 0);

            if (to == WOORT_IRv2_TYPE_REAL)
                return woort_IRv2_const_real(c, (woort_Real)a->m_int);
        }

        return NULL;
    }

    default:
        return NULL;
    }
}

/*
 * 常量折叠与复制传播：操作数都是常量的运算、比较、逻辑与转换在编译时算出，
 * 同类型的 COPY 与 CAST 直接折叠为源值，指令本身删掉，随后重写函数内的操作数指针。
 */
WOORT_NODISCARD static bool _fold_constants(woort_IRv2Function* f, const bool* reach, woort_Vector_t* operands, woort_HashMap_t* replace, bool* changed)
{
    woort_IRv2Compiler* const c = f->m_compiler;
    const uint32_t blocks = (uint32_t)_woort_vector_size(&f->m_blocks);
    bool ok = true;

    for (uint32_t i = 0; ok && i < blocks; ++i)
    {
        if (!reach[i])
            continue;

        woort_IRv2Block* const b = _woort_IRv2_block_at(f, i);
        const uint32_t ops = (uint32_t)_woort_vector_size(&b->m_ops);

        uint8_t* const dead = (uint8_t*)calloc(ops + 1, 1);
        ok = dead != NULL;

        for (uint32_t k = 0; ok && k < ops; ++k)
        {
            woort_IRv2Op_t* const op = _woort_IRv2_op_at_mutable(b, k);
            if (op->m_result == NULL)
                continue;

            const woort_IRv2Value* const value = _fold_op(c, op, replace);
            if (value == NULL)
                continue;

            if (!_woort_IRv2_replace_put(replace, op->m_result, value))
            {
                ok = false;
                break;
            }

            op->m_result->m_kind = WOORT_IRv2_VALUE_DEAD;
            op->m_result->m_def_block = NULL;
            op->m_result->m_def_op = 0;

            dead[k] = 1;
            *changed = true;
        }

        if (ok)
            ok = _woort_IRv2_erase_ops(f, b, dead, operands);

        free(dead);
    }

    if (ok && !_woort_hashmap_is_empty(replace))
    {
        _woort_IRv2_rewrite_uses(f, replace);
        _woort_hashmap_clear(replace);
    }

    return ok;
}

/*
 * 常量条件分支：COND_BR 的条件是常量时换成那条一定走的 BR，另一条边上的实参放掉。
 * 走不到的块由随后的 _woort_IRv2_remove_unreachable 清理。
 */
WOORT_NODISCARD static bool _prune_branches(const woort_IRv2Function* f, const bool* reach, woort_Vector_t* operands, bool* changed)
{
    const uint32_t blocks = (uint32_t)_woort_vector_size(&f->m_blocks);
    bool ok = true;

    for (uint32_t i = 0; ok && i < blocks; ++i)
    {
        if (!reach[i])
            continue;

        woort_IRv2Block* const b = _woort_IRv2_block_at(f, i);
        if (b->m_terminator != WOORT_IRv2_TERM_COND_BR)
            continue;

        const woort_IRv2Constant_t* const condition = _constant_of(f->m_compiler, b->m_term.m_a);
        if (!_is_bool_constant(condition))
            continue;

        const bool taken = condition->m_int != 0;

        /* 条件的使用与不走的那条边的实参退掉 */
        ok = _woort_IRv2_touch_operands(&b->m_term, WOORT_IRv2_TERM_COND_BR, false, operands);

        woort_IRv2Block* const target = taken ? b->m_term.m_if_true : b->m_term.m_if_false;
        const woort_IRv2Value* const* const args = taken ? b->m_term.m_args : b->m_term.m_args2;
        const uint32_t argc = taken ? b->m_term.m_argc : b->m_term.m_argc2;

        _woort_IRv2_free_array(taken ? b->m_term.m_args2 : b->m_term.m_args);

        b->m_terminator = WOORT_IRv2_TERM_BR;
        b->m_term.m_a = NULL;
        b->m_term.m_target = target;
        b->m_term.m_args = args;
        b->m_term.m_argc = argc;
        b->m_term.m_args2 = NULL;
        b->m_term.m_argc2 = 0;
        b->m_term.m_if_true = NULL;
        b->m_term.m_if_false = NULL;

        /* 留下的那条边的实参仍然在用 */
        ok = ok && _woort_IRv2_touch_operands(&b->m_term, WOORT_IRv2_TERM_BR, true, operands);

        *changed = true;
    }

    return ok;
}

/*
 * pred 的第 e 条终结边（e 为 0 或 1：BR 只有一条，COND_BR 先真后假）通向 b 时，
 * 给出那条边上的实参数组与个数。不通向 b、或者没有第 e 条边时返回 false。
 */
WOORT_NODISCARD static bool _edge_to(
    const woort_IRv2Block* pred,
    uint32_t e,
    const woort_IRv2Block* b,
    const woort_IRv2Value* const** out_args,
    uint32_t* out_argc)
{
    const woort_IRv2Block* target = NULL;

    if (pred->m_terminator == WOORT_IRv2_TERM_BR)
    {
        if (e != 0)
            return false;

        target = pred->m_term.m_target;
        *out_args = pred->m_term.m_args;
        *out_argc = pred->m_term.m_argc;
    }
    else if (pred->m_terminator == WOORT_IRv2_TERM_COND_BR)
    {
        target = e == 0 ? pred->m_term.m_if_true : pred->m_term.m_if_false;
        *out_args = e == 0 ? pred->m_term.m_args : pred->m_term.m_args2;
        *out_argc = e == 0 ? pred->m_term.m_argc : pred->m_term.m_argc2;
    }
    else
    {
        return false;
    }

    return target == b;
}

/*
 * 值 v 在块 block 的入口是否一定有定义：常量、函数参数、捕获值、不会被读到的值处处有；
 * 其余的要看定义点是否支配 block（支配树来自 cfg）。
 */
WOORT_NODISCARD static bool _defined_at_entry(const woort_IRv2Cfg_t* cfg, const woort_IRv2Value* v, uint32_t block)
{
    if (v->m_kind == WOORT_IRv2_VALUE_CONST || v->m_kind == WOORT_IRv2_VALUE_PARAM ||
        v->m_kind == WOORT_IRv2_VALUE_CAPTURE || v->m_kind == WOORT_IRv2_VALUE_NEVER_READ)
    {
        return true;
    }

    if (v->m_def_block == NULL)
        return false;

    return _woort_IRv2_cfg_dominates(cfg, v->m_def_block->m_index, block);
}

/*
 * 削减平凡的块参数：各条可达入边上，不是这个参数自己的实参都是同一个值，并且那个值在块入口
 * 一定有定义（常量、函数参数，或者定义点支配本块）时，参数处处等于那个值：参数从参数表与各条
 * 入边的实参里去掉，并把所有用途改写为那个值。没人读的参数也去掉。
 * 内联出来的接续块只有一个前驱时，它的返回值参数就是这样削掉的，接续块随之可以并进前驱。
 * 「各边实参相同」不够：两个前驱各自算出同一个值对象的情况不存在，但实参可以是定义在其中一个
 * 前驱里的值——另一条路上它没有定义，所以还要看支配。
 */
WOORT_NODISCARD static bool _prune_params(
    woort_IRv2Function* f,
    woort_IRv2Cfg_t* cfg,
    woort_HashMap_t* replace,
    bool* changed)
{
    const bool* const reach = cfg->m_reach;
    const uint32_t blocks = (uint32_t)_woort_vector_size(&f->m_blocks);
    bool ok = _woort_IRv2_cfg_ensure(cfg, _WOORT_IRV2_ANALYSIS_ALL);

    for (uint32_t i = 1; ok && i < blocks; ++i)
    {
        if (!reach[i])
            continue;

        woort_IRv2Block* const b = _woort_IRv2_block_at(f, i);

        for (size_t k = _woort_vector_size(&b->m_params); k-- > 0 && ok;)
        {
            woort_IRv2Value* const param = *(woort_IRv2Value* const*)_woort_vector_at(&b->m_params, k);
            const bool used = param->m_use_count != 0;

            /* 入边上的实参里，不是这个参数自己的那些是不是同一个值 */
            const woort_IRv2Value* other = NULL;
            bool several = false;
            bool has_edge = false;

            for (uint32_t p = 0; p < blocks; ++p)
            {
                if (!reach[p])
                    continue;

                const woort_IRv2Block* const pred = _woort_IRv2_block_at(f, p);
                for (uint32_t e = 0; e < 2; ++e)
                {
                    const woort_IRv2Value* const* args = NULL;
                    uint32_t argc = 0;

                    if (!_edge_to(pred, e, b, &args, &argc))
                        continue;

                    has_edge = true;

                    const woort_IRv2Value* const arg = _woort_IRv2_replace_resolve(replace, args[k]);
                    if (arg == param)
                        continue;

                    if (other == NULL)
                        other = arg;
                    else
                        several = several || arg != other;
                }
            }

            /* 没有入边的块（接续块接不到返回时）与各边实参不一致的参数不动 */
            if (!has_edge || (used && (other == NULL || several)))
                continue;

            /* 有人读：各边共同的那个值得在本块入口就有定义 */
            if (used && !_defined_at_entry(cfg, other, i))
                continue;

            /* 削掉：各条边上的这个实参去掉，参数表去掉一项 */
            for (uint32_t p = 0; ok && p < blocks; ++p)
            {
                if (!reach[p])
                    continue;

                woort_IRv2Block* const pred = _woort_IRv2_block_at(f, p);
                for (uint32_t e = 0; ok && e < 2; ++e)
                {
                    const woort_IRv2Value** args = NULL;
                    uint32_t argc = 0;
                    if (!_edge_to(pred, e, b, (const woort_IRv2Value* const**)&args, &argc))
                        continue;

                    uint32_t* const count = e == 0 ? &pred->m_term.m_argc : &pred->m_term.m_argc2;

                    /* 只退被移除的这个实参（实参就是参数自己时不算使用）：常量的次数要跟着走；
                       本函数的值由 _woort_IRv2_recompute 重算，这里不动 */
                    const woort_IRv2Value* const arg = _woort_IRv2_replace_resolve(replace, args[k]);
                    if (arg != param)
                        _woort_IRv2_touch_operand(arg, false);

                    memmove(args + k, args + k + 1, (argc - k - 1) * sizeof(const woort_IRv2Value*));
                    --*count;
                }
            }

            if (!ok)
                break;

            /*
             * 参数不再是块参数，定义点不再属于这个块：有人读时改写成各边共同的那个值，
             * 没人读时改成不会被读到的值。
             */
            param->m_def_block = NULL;
            param->m_extra = NULL;

            if (used)
            {
                if (!_woort_IRv2_replace_put(replace, param, other))
                {
                    ok = false;
                    break;
                }
                param->m_kind = WOORT_IRv2_VALUE_DEAD;
            }
            else
            {
                param->m_kind = WOORT_IRv2_VALUE_NEVER_READ;
            }

            (void)_woort_vector_erase_at(&b->m_params, k);
            for (size_t j = k; j < _woort_vector_size(&b->m_params); ++j)
                (*(woort_IRv2Value* const*)_woort_vector_at(&b->m_params, j))->m_index = (uint32_t)j;

            *changed = true;
        }
    }

    if (ok && !_woort_hashmap_is_empty(replace))
    {
        _woort_IRv2_rewrite_uses(f, replace);
        _woort_hashmap_clear(replace);
    }

    return ok;
}

/*
 * 合并直线块：a 以无条件跳转到 b 结尾，b 只有 a 这一个前驱、没有参数、不是 once 的目标时，
 * b 并入 a。反复扫到没有可合并的。调用之前不可达的块已经删掉，这里所有的块都可达。
 */
WOORT_NODISCARD static bool _merge_blocks(woort_IRv2Function* f, woort_Vector_t* operands, bool* changed)
{
    bool ok = true;
    bool again = true;

    while (ok && again)
    {
        again = false;
        const uint32_t blocks = (uint32_t)_woort_vector_size(&f->m_blocks);

        /* 每块的前驱数与 once 目标标记 */
        uint32_t* const preds = (uint32_t*)calloc(blocks + 1, sizeof(uint32_t));
        uint8_t* const once_target = (uint8_t*)calloc(blocks + 1, 1);
        ok = preds != NULL && once_target != NULL;

        for (uint32_t i = 0; ok && i < blocks; ++i)
        {
            const woort_IRv2Block* const b = _woort_IRv2_block_at(f, i);
            for (size_t k = 0; k < _woort_vector_size(&b->m_ops); ++k)
            {
                const woort_IRv2Op_t* const op = _woort_IRv2_op_at(b, k);
                if (op->m_kind == WOORT_IRV2_OP_ONCE)
                    once_target[op->m_target->m_index] = 1;
            }

            for (uint32_t n = 0;; ++n)
            {
                const woort_IRv2Block* const target = _woort_IRv2_successor(b, n);
                if (target == NULL)
                    break;

                ++preds[target->m_index];
            }
        }

        for (uint32_t i = 0; ok && !again && i < blocks; ++i)
        {
            woort_IRv2Block* const a = _woort_IRv2_block_at(f, i);
            if (a->m_terminator != WOORT_IRv2_TERM_BR)
                continue;

            const uint32_t b_index = a->m_term.m_target->m_index;
            if (b_index == 0 || preds[b_index] != 1 || once_target[b_index] != 0)
                continue;

            woort_IRv2Block* const b = _woort_IRv2_block_at(f, b_index);
            if (_woort_vector_size(&b->m_params) != 0)
                continue;

            if (b_index == i)
                continue;

            ok = _woort_IRv2_merge_block(f, i, b_index, operands);
            again = true;
            *changed = true;
        }

        free(preds);
        free(once_target);
    }

    return ok;
}

/* 指向这个函数：重编下标，已有的分析全部作废，把可达块补上 */
WOORT_NODISCARD static bool _reach(
    woort_IRv2Function* f,
    woort_IRv2Cfg_t* cfg)
{
    _woort_IRv2_reindex_blocks(f);
    return _woort_IRv2_cfg_reset(cfg, f) && _woort_IRv2_cfg_ensure(cfg, _WOORT_IRV2_ANALYSIS_REACH);
}

/*
 * 化简一个函数，迭代到不再有变化（见文件头）。改动了 IR 时 *out_changed 为真；返回 false 表示 OOM。
 */
WOORT_NODISCARD bool _woort_IRv2_simplify(
    woort_IRv2Function* f,
    woort_IRv2Cfg_t* cfg,
    bool* out_changed)
{
    *out_changed = false;

    woort_Vector_t operands;
    _woort_vector_init(&operands, sizeof(const woort_IRv2Value*));

    woort_HashMap_t replace;
    _woort_IRv2_replace_init(&replace);

    bool ok = true;
    bool again = true;

    while (ok && again)
    {
        again = false;

        ok = _reach(f, cfg) && _woort_IRv2_remove_unreachable(f, cfg->m_reach, &operands);

        /* 删块之后下标变了：重新标一遍，后面的各步与 _woort_IRv2_recompute 都按新的下标用可达块；
           使用次数也先重算，削减参数时要靠它判断参数有没有人读 */
        if (ok)
            ok = _reach(f, cfg);
        if (ok)
            ok = _woort_IRv2_recompute(f, cfg->m_reach);

        /* 顺序：先削减参数、合并直线块（内联出来的接续块这样融进前驱），再折叠、剪枝 */
        bool stage = false;
        ok = ok && _prune_params(f, cfg, &replace, &stage);
        again = again || stage;

        /* 合并会删块：后面的步骤要用可达块，先按新的块列表重标 */
        stage = false;
        ok = ok && _merge_blocks(f, &operands, &stage);
        again = again || stage;
        if (ok)
            ok = _reach(f, cfg);

        stage = false;
        ok = ok && _fold_constants(f, cfg->m_reach, &operands, &replace, &stage);
        again = again || stage;

        stage = false;
        ok = ok && _propagate_constants(f, cfg->m_reach, &replace, &stage);
        again = again || stage;

        stage = false;
        ok = ok && _prune_branches(f, cfg->m_reach, &operands, &stage);
        again = again || stage;

        /* 剪枝之后可达性变了：按新的可达性重算使用次数 */
        if (ok)
            ok = _reach(f, cfg);
        if (ok)
            ok = _woort_IRv2_recompute(f, cfg->m_reach);

        *out_changed = *out_changed || again;
    }

    _woort_hashmap_deinit(&replace);
    _woort_vector_deinit(&operands);
    return ok;
}
