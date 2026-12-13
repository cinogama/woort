/*
 * woort_irv2_edit.c
 *
 * IRv2 的 IR 基础层：编辑。接口与各函数的约定见 woort_irv2_edit.h。
 * 这里的函数只做机械的搬动与记账；块下标、指令位置、使用次数这些不变量由调用方在改动之后恢复。
 */

#include "woort.h"

#include "woort_irv2_core.h"
#include "woort_irv2_cfg.h"
#include "woort_irv2_edit.h"
#include "woort_util.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================================
 * 小工具
 * ======================================================================== */

/* 把各块在块列表里的下标重新写一遍（新插入的块下标还是 0） */
void _woort_IRv2_reindex_blocks(const woort_IRv2Function* f)
{
    for (size_t i = 0; i < _woort_vector_size(&f->m_blocks); ++i)
        (*(woort_IRv2Block* const*)_woort_vector_at(&f->m_blocks, i))->m_index = (uint32_t)i;
}

/* 放掉一个数组（它的元素带 const）；可以为 NULL */
void _woort_IRv2_free_array(/* OPTIONAL */ const void* array)
{
    free((void*)array);
}

/*
 * 把函数里「定义在 from 块、下标不小于 first」的值的定义点改到 to 块、下标加上 delta
 * （delta 可以为负）。指令的结果、运行期展开的定义点、变量读取的读取时刻都这样挪。
 */
void _woort_IRv2_shift_definitions(
    const woort_IRv2Function* f,
    const woort_IRv2Block* from,
    uint32_t first,
    woort_IRv2Block* to,
    int32_t delta)
{
    for (woort_IRv2Value* v = (woort_IRv2Value*)_woort_linklist_iter((woort_LinkList_t*)&f->m_values);
         v != NULL; v = (woort_IRv2Value*)_woort_linklist_next(v))
    {
        if (v->m_def_block != from || v->m_def_op < first)
            continue;

        if (v->m_kind == WOORT_IRv2_VALUE_RESULT ||
            v->m_kind == WOORT_IRv2_VALUE_NO_RESULT ||
            v->m_kind == WOORT_IRv2_VALUE_VAR_REF ||
            v->m_kind == WOORT_IRv2_VALUE_SPREAD_REST)
        {
            v->m_def_block = to;
            v->m_def_op = (uint32_t)((int32_t)v->m_def_op + delta);
        }
    }
}

/*
 * 放掉一个块：释放它持有的指令实参数组与向量。块本身的存储随函数的块池释放。
 * keep_args 非零时实参数组不释放（所有权已经转给别的块）。
 */
void _woort_IRv2_dispose_block_contents(woort_IRv2Block* b, bool keep_args)
{
    if (!keep_args)
    {
        for (size_t i = 0; i < _woort_vector_size(&b->m_ops); ++i)
        {
            woort_IRv2Op_t* const op = _woort_IRv2_op_at_mutable(b, i);
            _woort_IRv2_free_array(op->m_args);
            _woort_IRv2_free_array(op->m_args2);
        }

        _woort_IRv2_free_array(b->m_term.m_args);
        _woort_IRv2_free_array(b->m_term.m_args2);
    }

    _woort_vector_deinit(&b->m_params);
    _woort_vector_deinit(&b->m_ops);
}

/* ========================================================================
 * 使用次数与位置的重算
 * ======================================================================== */

/*
 * 一个操作数对常量的使用次数加一（count 非零）或减一（count 为零）。常量在函数之间共用，
 * 它的次数跟着指令走：指令被克隆、被删除、实参被移走时在这里加减。本函数的值由 _woort_IRv2_recompute
 * 按可达块重算，这里不管。
 *
 * 减到 0 就不再减，这个保护是必要的：化简把一个值替换成常量时不记账（被替换掉的值
 * 不是常量，没有来源可退），之后读它的指令再被删除，就会在这里退一次从未记过的使用，账面偏低。
 * _woort_IRv2_recount_constants 最后按实际引用重算，偏低由此修正；若没有这里的保护，账面会下溢。
 */
void _woort_IRv2_touch_operand(const woort_IRv2Value* value, bool count)
{
    woort_IRv2Value* const root = (woort_IRv2Value*)value;
    if (root->m_function != NULL)
        return;

    if (count)
        ++root->m_use_count;
    else if (root->m_use_count != 0)
        --root->m_use_count;
}

/*
 * 一条指令（或终结指令）对它的操作数里常量的使用次数加一（count 非零）或减一（count 为零）。
 * 常量在函数之间共用，它的次数跟着指令走：指令被克隆、被删除时在这里加减。
 * 本函数的值在 _woort_IRv2_recompute 里按可达块重算，这里不管。
 */
WOORT_NODISCARD bool _woort_IRv2_touch_operands(const woort_IRv2Op_t* op, woort_IRv2Terminator_t terminator, bool count, woort_Vector_t* operands)
{
    _woort_vector_clear(operands);
    if (!_woort_IRv2_operands(op, terminator, operands))
        return false;

    for (size_t n = 0; n < _woort_vector_size(operands); ++n)
    {
        woort_IRv2Value* const root =
            (woort_IRv2Value*)*(const woort_IRv2Value* const*)_woort_vector_at(operands, n);

        _woort_IRv2_touch_operand(root, count);

        /* 条件跳转的条件：第一个操作数 */
        const bool condition = terminator == WOORT_IRv2_TERM_COND_BR && n == 0;
        if (condition && root->m_function == NULL)
        {
            if (count)
                ++root->m_cond_use_count;
            else if (root->m_cond_use_count != 0)
                --root->m_cond_use_count;
        }
    }

    return true;
}

/*
 * 改动之后统一重算：
 *   - 各块在块列表里的下标；
 *   - 每条指令之前最近的调用 / 内存写（m_prev_consumer、m_prev_effect）与块的 m_last_*；
 *   - 本函数的值的使用次数：清零后按可达块里的指令重新累计。
 * 常量在函数之间共用，它的次数不走这里：指令的克隆与删除在 _woort_IRv2_touch_operands 里加减，
 * 操作数改成指向常量（折叠、传播、削减参数、调用的结果）时由改指向的地方把使用次数转过去。
 * 不可达块不在这里删（见 _woort_IRv2_remove_unreachable），但它们的使用不计。
 */
WOORT_NODISCARD bool _woort_IRv2_recompute(const woort_IRv2Function* f, const bool* reach)
{
    /* 块的下标 */
    for (size_t i = 0; i < _woort_vector_size(&f->m_blocks); ++i)
        (*(woort_IRv2Block* const*)_woort_vector_at(&f->m_blocks, i))->m_index = (uint32_t)i;

    for (woort_IRv2Value* v = (woort_IRv2Value*)_woort_linklist_iter((woort_LinkList_t*)&f->m_values);
         v != NULL; v = (woort_IRv2Value*)_woort_linklist_next(v))
    {
        v->m_use_count = 0;
        v->m_cond_use_count = 0;
    }

    woort_Vector_t operands;
    _woort_vector_init(&operands, sizeof(const woort_IRv2Value*));

    bool ok = true;
    const uint32_t count = (uint32_t)_woort_vector_size(&f->m_blocks);
    for (uint32_t i = 0; ok && i < count; ++i)
    {
        woort_IRv2Block* const b = _woort_IRv2_block_at(f, i);
        const uint32_t ops = (uint32_t)_woort_vector_size(&b->m_ops);

        b->m_last_consumer = UINT32_MAX;
        b->m_last_effect = UINT32_MAX;

        for (uint32_t k = 0; ok && k <= ops; ++k)
        {
            const bool terminator = k == ops;
            woort_IRv2Op_t* const op = terminator ? &b->m_term : _woort_IRv2_op_at_mutable(b, k);

            if (!terminator)
            {
                op->m_prev_consumer = b->m_last_consumer;
                op->m_prev_effect = b->m_last_effect;

                if (_woort_IRv2_is_consumer(op->m_kind))
                    b->m_last_consumer = k;
                if (_woort_IRv2_is_barrier(op))
                    b->m_last_effect = k;
            }

            if (!reach[i])
                continue;

            _woort_vector_clear(&operands);
            ok = _woort_IRv2_operands(op, terminator ? b->m_terminator : WOORT_IRv2_TERM_NONE, &operands);

            for (size_t n = 0; ok && n < _woort_vector_size(&operands); ++n)
            {
                woort_IRv2Value* const root =
                    (woort_IRv2Value*)*(const woort_IRv2Value* const*)_woort_vector_at(&operands, n);

                if (root->m_function == NULL)
                    continue;

                ++root->m_use_count;

                /* 条件跳转的条件：第一个操作数 */
                if (terminator && b->m_terminator == WOORT_IRv2_TERM_COND_BR && n == 0)
                    ++root->m_cond_use_count;
            }
        }
    }

    _woort_vector_deinit(&operands);
    return ok;
}

/*
 * 一个块里的指令（含终结指令）引用常量的次数：count 为真时加到常量身上，为假时退掉。
 * 终结指令两条边上的实参都算。
 */
WOORT_NODISCARD static bool _recount_block(const woort_IRv2Block* b, bool count, woort_Vector_t* operands)
{
    const uint32_t ops = (uint32_t)_woort_vector_size(&b->m_ops);
    bool ok = true;

    for (uint32_t k = 0; ok && k <= ops; ++k)
    {
        const bool terminator = k == ops;

        /* 没有终结指令的块（不可达的块可以没有） */
        if (terminator && b->m_terminator == WOORT_IRv2_TERM_NONE)
            break;

        const woort_IRv2Op_t* const op = terminator ? &b->m_term : _woort_IRv2_op_at(b, k);

        _woort_vector_clear(operands);
        ok = _woort_IRv2_operands(op, terminator ? b->m_terminator : WOORT_IRv2_TERM_NONE, operands);

        for (size_t n = 0; ok && n < _woort_vector_size(operands); ++n)
        {
            woort_IRv2Value* const root =
                (woort_IRv2Value*)*(const woort_IRv2Value* const*)_woort_vector_at(operands, n);

            if (root->m_function != NULL)
                continue;

            if (count)
                ++root->m_use_count;
            else if (root->m_use_count != 0)
                --root->m_use_count;

            /* 条件跳转的条件：第一个操作数 */
            if (terminator && b->m_terminator == WOORT_IRv2_TERM_COND_BR && n == 0)
            {
                if (count)
                    ++root->m_cond_use_count;
                else if (root->m_cond_use_count != 0)
                    --root->m_cond_use_count;
            }
        }
    }

    return ok;
}

/*
 * 常量的使用次数统一重算。常量在函数之间共用一份计数，克隆与删除指令时在 _woort_IRv2_touch_operands 里加减，
 * 但化简把操作数改成指向常量（折叠、传播、削减参数）时，那些使用没有来源可加——被替换掉的值不是常量。
 * 所以模块层的插槽跑完之后按实际引用重算一遍：先把块列表里（含不可达块）的指令记在常量身上的使用退掉
 * ——每条还在的指令克隆或构建时都记过一次——再按可达块里的指令加回来。不可达块里的使用由此去掉，
 * 它们不会再被发射。本函数的值不在其列：每个函数的 _woort_IRv2_recompute 只管自己的。
 *
 * 这里能修正的只有偏低的账面：中途少记的使用让计数低于块列表里的实际引用数，退到 0 就停
 * （_woort_IRv2_touch_operand 的保护），再加回实际引用数。账面若偏高，退完还剩多出来的那部分，这里修正不了。
 */
WOORT_NODISCARD bool _woort_IRv2_recount_constants(const woort_IRv2Compiler* c)
{
    const size_t count = _woort_vector_size(&c->m_functions);
    woort_Vector_t operands;
    _woort_vector_init(&operands, sizeof(const woort_IRv2Value*));

    /* 可达位图与遍历栈按最大的函数分配 */
    size_t max_blocks = 1;
    for (size_t fi = 0; fi < count; ++fi)
    {
        const size_t blocks = _woort_vector_size(
            &(*(woort_IRv2Function* const*)_woort_vector_at(&c->m_functions, fi))->m_blocks);
        if (blocks > max_blocks)
            max_blocks = blocks;
    }

    bool* const reach = (bool*)malloc(max_blocks * sizeof(bool));
    const woort_IRv2Block** const scratch =
        (const woort_IRv2Block**)malloc(max_blocks * sizeof(woort_IRv2Block*));

    bool ok = reach != NULL && scratch != NULL;

    /* 退掉块列表里的指令记在常量身上的使用 */
    for (size_t fi = 0; ok && fi < count; ++fi)
    {
        woort_IRv2Function* const f = *(woort_IRv2Function* const*)_woort_vector_at(&c->m_functions, fi);
        for (size_t i = 0; ok && i < _woort_vector_size(&f->m_blocks); ++i)
            ok = _recount_block(_woort_IRv2_block_at(f, (uint32_t)i), false, &operands);
    }

    /* 按可达块加回来 */
    for (size_t fi = 0; ok && fi < count; ++fi)
    {
        woort_IRv2Function* const f = *(woort_IRv2Function* const*)_woort_vector_at(&c->m_functions, fi);
        _woort_IRv2_reindex_blocks(f);
        (void)_woort_IRv2_reach(f, reach, scratch);
        for (size_t i = 0; ok && i < _woort_vector_size(&f->m_blocks); ++i)
        {
            if (reach[i])
                ok = _recount_block(_woort_IRv2_block_at(f, (uint32_t)i), true, &operands);
        }
    }

    free(reach);
    free((woort_IRv2Block**)scratch);
    _woort_vector_deinit(&operands);
    return ok;
}

/* ========================================================================
 * 结构改动：删块、删指令、挪块
 * ======================================================================== */

/*
 * 块里定义的值（指令的结果、变量读取、运行期展开）作废：它们所在的块要从块列表里拿掉了，
 * 定义点不能再指向它。变量读取改成不会被读到的值——lowering 按变量读取的定义点找所在的块，
 * 不再有人读这些值，换成不依赖定义点的种类只是让它有个合法的样子。
 */
static void _irv2_detach_values(woort_IRv2Function* f, const woort_IRv2Block* block)
{
    for (woort_IRv2Value* v = (woort_IRv2Value*)_woort_linklist_iter((woort_LinkList_t*)&f->m_values);
         v != NULL; v = (woort_IRv2Value*)_woort_linklist_next(v))
    {
        if (v->m_def_block != block)
            continue;

        v->m_def_block = NULL;
        v->m_def_op = 0;
        v->m_extra = NULL;

        if (v->m_kind == WOORT_IRv2_VALUE_VAR_REF)
            v->m_kind = WOORT_IRv2_VALUE_NEVER_READ;
    }
}

/*
 * 从块列表里拿掉不可达的块。调用方先把 reach 算好（按块的下标）。块里的指令对常量的使用随之退掉；
 * 指令引用的本函数的值留在值池里，没有人再读它们。
 * 先按指针收集要删的块再删：删掉一个块，后面的块下标就变了，reach 不能再按下标用。
 */
WOORT_NODISCARD bool _woort_IRv2_remove_unreachable(woort_IRv2Function* f, const bool* reach, woort_Vector_t* operands)
{
    const uint32_t blocks = (uint32_t)_woort_vector_size(&f->m_blocks);
    woort_IRv2Block** const dead = (woort_IRv2Block**)malloc((blocks + 1) * sizeof(woort_IRv2Block*));
    if (dead == NULL)
        return false;

    uint32_t dead_count = 0;
    for (uint32_t i = 0; i < blocks; ++i)
    {
        woort_IRv2Block* const b = _woort_IRv2_block_at(f, i);
        if (!reach[b->m_index])
            dead[dead_count++] = b;
    }

    bool ok = true;
    for (uint32_t d = 0; ok && d < dead_count; ++d)
    {
        woort_IRv2Block* const b = dead[d];

        /* 在块列表里的位置 */
        size_t i = 0;
        while (i < _woort_vector_size(&f->m_blocks) && _woort_IRv2_block_at(f, (uint32_t)i) != b)
            ++i;

        const uint32_t ops = (uint32_t)_woort_vector_size(&b->m_ops);
        for (uint32_t k = 0; ok && k <= ops; ++k)
        {
            const bool terminator = k == ops;
            if (terminator && b->m_terminator == WOORT_IRv2_TERM_NONE)
                continue;

            ok = _woort_IRv2_touch_operands(terminator ? &b->m_term : _woort_IRv2_op_at(b, k),
                terminator ? b->m_terminator : WOORT_IRv2_TERM_NONE, false, operands);
        }

        _irv2_detach_values(f, b);
        _woort_IRv2_dispose_block_contents(b, false);
        ok = _woort_vector_erase_at(&f->m_blocks, i);

        /* 后面的块下标都变了 */
        for (size_t j = i; ok && j < _woort_vector_size(&f->m_blocks); ++j)
            _woort_IRv2_block_at(f, (uint32_t)j)->m_index = (uint32_t)j;
    }

    free(dead);
    return ok;
}

/*
 * 压缩块里要删掉的指令（delete_flags 按指令下标）。留下的指令挪到前面，
 * 本块里的定义点与读取时刻按前面的删除数往前挪，被删指令对操作数的使用退掉。
 */
WOORT_NODISCARD bool _woort_IRv2_erase_ops(const woort_IRv2Function* f, woort_IRv2Block* b, const uint8_t* delete_flags, woort_Vector_t* operands)
{
    const uint32_t count = (uint32_t)_woort_vector_size(&b->m_ops);
    if (count == 0)
        return true;

    /* 原下标之前删了几条 */
    uint32_t* const before = (uint32_t*)malloc(((size_t)count + 1) * sizeof(uint32_t));
    if (before == NULL)
        return false;

    uint32_t deleted = 0;
    bool ok = true;
    for (uint32_t i = 0; i < count && ok; ++i)
    {
        before[i] = deleted;

        woort_IRv2Op_t* const op = _woort_IRv2_op_at_mutable(b, i);
        if (delete_flags[i] == 0)
            continue;

        ok = _woort_IRv2_touch_operands(op, WOORT_IRv2_TERM_NONE, false, operands);
        _woort_IRv2_free_array(op->m_args);
        _woort_IRv2_free_array(op->m_args2);

        ++deleted;
    }
    before[count] = deleted;

    if (ok && deleted != 0)
    {
        /* 压缩：保留下来的指令挪到前面（按下标升序，目的地总在源的前面或原位） */
        for (uint32_t i = 0; i < count; ++i)
        {
            if (delete_flags[i] != 0 || before[i] == 0)
                continue;

            *_woort_IRv2_op_at_mutable(b, i - before[i]) = *_woort_IRv2_op_at(b, i);
        }

        ok = _woort_vector_resize(&b->m_ops, count - deleted);

        /* 定义点与读取时刻 */
        for (woort_IRv2Value* v = (woort_IRv2Value*)_woort_linklist_iter((woort_LinkList_t*)&f->m_values);
             v != NULL; v = (woort_IRv2Value*)_woort_linklist_next(v))
        {
            if (v->m_def_block != b ||
                (v->m_kind != WOORT_IRv2_VALUE_RESULT &&
                 v->m_kind != WOORT_IRv2_VALUE_NO_RESULT &&
                 v->m_kind != WOORT_IRv2_VALUE_VAR_REF &&
                 v->m_kind != WOORT_IRv2_VALUE_SPREAD_REST))
            {
                continue;
            }

            const uint32_t index = v->m_def_op > count ? count : v->m_def_op;
            v->m_def_op = index - before[index];
        }
    }

    free(before);
    return ok;
}

/*
 * 块 b 并入块 a：a 以无条件跳转到 b 结尾，b 只有 a 这一个前驱、没有参数。
 * b 的指令接在 a 的后面，a 的终结指令换成 b 的。b 从块列表里拿掉。
 */
WOORT_NODISCARD bool _woort_IRv2_merge_block(woort_IRv2Function* f, uint32_t a_index, uint32_t b_index, woort_Vector_t* operands)
{
    woort_IRv2Block* const a = _woort_IRv2_block_at(f, a_index);
    woort_IRv2Block* const b = _woort_IRv2_block_at(f, b_index);

    const uint32_t base = (uint32_t)_woort_vector_size(&a->m_ops);
    const uint32_t count = (uint32_t)_woort_vector_size(&b->m_ops);

    /* a 的跳转没有实参（b 没有参数），但终结指令的条件这类字段一起清掉 */
    bool ok = _woort_IRv2_touch_operands(&a->m_term, a->m_terminator, false, operands);
    _woort_IRv2_free_array(a->m_term.m_args);
    _woort_IRv2_free_array(a->m_term.m_args2);

    if (ok && !_woort_vector_resize(&a->m_ops, base + count))
        ok = false;

    if (ok)
    {
        /* b 是空块时没有指令要搬（也不能取 a 末尾那个还不存在的元素） */
        if (count != 0)
            memcpy(_woort_IRv2_op_at_mutable(a, base), b->m_ops.m_data, count * sizeof(woort_IRv2Op_t));

        a->m_terminator = b->m_terminator;
        a->m_term = b->m_term;

        /* 指令与终结指令的所有权转给了 a：b 的向量直接放掉，不再释放实参数组 */
        _woort_IRv2_dispose_block_contents(b, true);

        ok = _woort_vector_erase_at(&f->m_blocks, b_index);
    }

    /* b 里的定义点与读取时刻挪到 a */
    if (ok)
        _woort_IRv2_shift_definitions(f, b, 0, a, (int32_t)base);

    for (size_t j = b_index; ok && j < _woort_vector_size(&f->m_blocks); ++j)
        _woort_IRv2_block_at(f, (uint32_t)j)->m_index = (uint32_t)j;

    return ok;
}

void _woort_IRv2_replace_init(
    woort_HashMap_t* map)
{
    _woort_hashmap_init(
        map,
        sizeof(const void*),
        sizeof(const void*),
        &_woort_util_ptr_hash,
        &_woort_util_ptr_equal);
}

WOORT_NODISCARD bool _woort_IRv2_replace_put(
    woort_HashMap_t* map,
    const woort_IRv2Value* from,
    const woort_IRv2Value* to)
{
    void* slot;
    if (_woort_hashmap_get_or_emplace(map, &from, &slot) == WOORT_HASHMAP_RESULT_OUT_OF_MEMORY)
        return false;

    *(const void**)slot = to;
    return true;
}

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* _woort_IRv2_replace_resolve(
    const woort_HashMap_t* map,
    /* OPTIONAL */ const woort_IRv2Value* v)
{
    if (v == NULL || _woort_hashmap_is_empty(map))
        return v;

    for (;;)
    {
        void* slot;
        if (!_woort_hashmap_find(map, &v, &slot))
            break;

        const woort_IRv2Value* const next = *(const woort_IRv2Value* const*)slot;

        /* 表里不存 NULL：映射到的值总是在的 */
        assert(next != NULL);
        if (next == v)
            break;

        v = next;
    }

    return v;
}

static void _rewrite_op_uses(
    woort_IRv2Op_t* op,
    const woort_HashMap_t* map)
{
    if (op->m_a != NULL)
        op->m_a = _woort_IRv2_replace_resolve(map, op->m_a);
    if (op->m_b != NULL)
        op->m_b = _woort_IRv2_replace_resolve(map, op->m_b);
    if (op->m_c != NULL)
        op->m_c = _woort_IRv2_replace_resolve(map, op->m_c);

    if (op->m_argc != 0)
    {
        const woort_IRv2Value** const args = (const woort_IRv2Value**)op->m_args;
        for (uint32_t a = 0; a < op->m_argc; ++a)
            args[a] = _woort_IRv2_replace_resolve(map, args[a]);
    }

    if (op->m_argc2 != 0)
    {
        const woort_IRv2Value** const args2 = (const woort_IRv2Value**)op->m_args2;
        for (uint32_t a = 0; a < op->m_argc2; ++a)
            args2[a] = _woort_IRv2_replace_resolve(map, args2[a]);
    }
}

void _woort_IRv2_rewrite_uses(
    woort_IRv2Function* f,
    const woort_HashMap_t* map)
{
    if (_woort_hashmap_is_empty(map))
        return;

    const uint32_t blocks = (uint32_t)_woort_vector_size(&f->m_blocks);
    for (uint32_t i = 0; i < blocks; ++i)
    {
        woort_IRv2Block* const b = _woort_IRv2_block_at(f, i);
        const uint32_t ops = (uint32_t)_woort_vector_size(&b->m_ops);
        for (uint32_t k = 0; k < ops; ++k)
            _rewrite_op_uses(_woort_IRv2_op_at_mutable(b, k), map);

        _rewrite_op_uses(&b->m_term, map);
    }

    for (woort_IRv2Value* v = (woort_IRv2Value*)_woort_linklist_iter((woort_LinkList_t*)&f->m_values);
         v != NULL; v = (woort_IRv2Value*)_woort_linklist_next(v))
    {
        if ((v->m_kind == WOORT_IRv2_VALUE_SPREAD ||
             v->m_kind == WOORT_IRv2_VALUE_SPREAD_REST ||
             v->m_kind == WOORT_IRv2_VALUE_SPREAD_STRUCT) &&
            v->m_a != NULL)
        {
            v->m_a = _woort_IRv2_replace_resolve(map, v->m_a);
        }
    }
}
