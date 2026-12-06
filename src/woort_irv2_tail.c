/*
 * woort_irv2_tail.c
 *
 * 直接自尾调用改成回边。原入口块成为循环头，原来的函数参数成为它的块参数；
 * 新入口块只把 ABI 参数传进循环头。回边上的参数交给出 SSA 做并行搬运。
 */

#include "woort.h"

#include "woort_irv2_core.h"
#include "woort_setting.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

static woort_IRv2Block* _block_at(const woort_IRv2Function* f, size_t index)
{
    return *(woort_IRv2Block* const*)woort_vector_at(&f->m_blocks, index);
}

static /* OPTIONAL */ woort_IRv2Op* _tail_call(const woort_IRv2Block* b)
{
    const size_t count = woort_vector_size(&b->m_ops);
    if (b->m_terminator != WOORT_IRv2_TERM_RET || count == 0)
        return NULL;

    const woort_IRv2Function* const f = b->m_function;
    woort_IRv2Op* const call = (woort_IRv2Op*)woort_vector_at(&b->m_ops, count - 1);
    if (call->m_kind != WOORT_IRV2_OP_CALL || call->m_aux != f || call->m_argc != f->m_param_count)
        return NULL;

    /* 不返回值的函数：返回指令不带值，调用的结果也没有人读 */
    if (f->m_return_type == WOORT_IRv2_TYPE_NONE)
    {
        if (b->m_term.m_a != NULL || call->m_result->m_use_count != 0)
            return NULL;
    }
    else if (b->m_term.m_a == NULL || _woort_IRv2_root(b->m_term.m_a) != call->m_result ||
        call->m_result->m_use_count != 1)
    {
        return NULL;
    }

    /* 静态展开也可能需要读取容器或做运行时检查，不能直接拿来当边实参。 */
    for (uint32_t i = 0; i < call->m_argc; ++i)
    {
        const woort_IRv2Value* const arg = call->m_args[i];
        if (arg->m_kind == WOORT_IRv2_VALUE_SPREAD || arg->m_kind == WOORT_IRv2_VALUE_SPREAD_REST ||
            arg->m_kind == WOORT_IRv2_VALUE_SPREAD_STRUCT)
        {
            return NULL;
        }
    }

    return call;
}

static void _visit(woort_IRv2Block* b, bool* seen, woort_IRv2Block** blocks, size_t* count)
{
    if (!seen[b->m_index])
    {
        seen[b->m_index] = true;
        blocks[(*count)++] = b;
    }
}

/* 按指针收集可达块，之后插入新入口时块的下标会变。 */
static size_t _reachable(woort_IRv2Block* entry, bool* seen, woort_IRv2Block** blocks)
{
    size_t count = 0;
    _visit(entry, seen, blocks, &count);
    for (size_t next = 0; next < count; ++next)
    {
        const woort_IRv2Block* const b = blocks[next];
        for (size_t i = 0; i < woort_vector_size(&b->m_ops); ++i)
        {
            const woort_IRv2Op* const op = (const woort_IRv2Op*)woort_vector_at(&b->m_ops, i);
            if (op->m_kind == WOORT_IRV2_OP_ONCE)
                _visit(op->m_target, seen, blocks, &count);
        }

        if (b->m_terminator == WOORT_IRv2_TERM_BR)
            _visit(b->m_term.m_target, seen, blocks, &count);
        else if (b->m_terminator == WOORT_IRv2_TERM_COND_BR)
        {
            _visit(b->m_term.m_if_true, seen, blocks, &count);
            _visit(b->m_term.m_if_false, seen, blocks, &count);
        }
    }

    return count;
}

static bool _add_entry(woort_IRv2Function* f, woort_IRv2Block* head)
{
    const uint32_t count = f->m_param_count;
    assert(woort_vector_size(&head->m_params) == 0);
    woort_IRv2Block* const entry = _woort_IRv2_new_block(f, NULL, 0);
    if (entry == NULL)
        return false;
    if (!woort_vector_insert(&f->m_blocks, 0, &entry))
    {
        woort_vector_deinit(&entry->m_params);
        woort_vector_deinit(&entry->m_ops);
        return false;
    }

    for (size_t i = 0; i < woort_vector_size(&f->m_blocks); ++i)
        _block_at(f, i)->m_index = (uint32_t)i;

    /* 原值的身份不变：包括别名和展开容器在内的旧操作数自然读到本轮的参数，
       使用次数也不变。真正的 ABI 参数另建，只用在新入口的出边。 */
    if (count != 0 && !woort_vector_push_back(&head->m_params, count, f->m_param_values))
        return false;

    for (uint32_t i = 0; i < count; ++i)
    {
        woort_IRv2Value* const param = f->m_param_values[i];
        woort_IRv2Value* const input = _woort_IRv2_new_value(f, WOORT_IRv2_VALUE_PARAM, param->m_type);
        if (input == NULL)
            return false;

        param->m_kind = WOORT_IRv2_VALUE_BLOCK_PARAM;
        param->m_def_block = head;
        input->m_index = i;
        f->m_param_values[i] = input;
    }

    if (!woort_IRv2_br(entry, head, (const woort_IRv2Value* const*)f->m_param_values, count))
        return false;
    entry->m_term.m_srcloc = WOORT_SRCLOC_INVALID_INDEX;
    return true;
}

static void _make_backedge(woort_IRv2Block* b, woort_IRv2Op* call, woort_IRv2Block* head)
{
    /* RET 不拥有实参数组；把 CALL 的数组转给 BR，操作数的使用次数不变。 */
    memset(&b->m_term, 0, sizeof(b->m_term));
    b->m_terminator = WOORT_IRv2_TERM_BR;
    b->m_term.m_target = head;
    b->m_term.m_srcloc = call->m_srcloc;
    b->m_term.m_args = call->m_args;
    b->m_term.m_argc = call->m_argc;

    /* 只删最后一条指令：前面所有定义点、变量读取的时刻和指令位置都不变。 */
    b->m_last_consumer = call->m_prev_consumer;
    b->m_last_effect = call->m_prev_effect;
    call->m_result->m_use_count = 0;
    call->m_result->m_def_block = NULL;
    call->m_result->m_def_op = 0;
    (void)woort_vector_pop_back(&b->m_ops);
}

static bool _tailrec(woort_IRv2Function* f)
{
    if (f->m_variadic || f->m_captured_count != 0)
        return true;

    /* 常见的无候选函数不分配遍历缓冲区。 */
    const size_t count = woort_vector_size(&f->m_blocks);
    size_t first = 0;
    while (first < count && _tail_call(_block_at(f, first)) == NULL)
        ++first;
    if (first == count)
        return true;

    bool* const seen = (bool*)calloc(count, sizeof(bool));
    woort_IRv2Block** const blocks = (woort_IRv2Block**)malloc(count * sizeof(*blocks));
    bool ok = seen != NULL && blocks != NULL;
    if (ok)
    {
        woort_IRv2Block* const head = _block_at(f, 0);
        const size_t reachable = _reachable(head, seen, blocks);
        bool changed = false;
        for (size_t i = 0; ok && i < reachable; ++i)
        {
            woort_IRv2Block* const b = blocks[i];
            woort_IRv2Op* const call = _tail_call(b);
            if (call == NULL)
                continue;

            if (!changed)
                ok = _add_entry(f, head);
            if (ok)
            {
                _make_backedge(b, call, head);
                changed = true;
            }
        }
    }

    free(blocks);
    free(seen);
    return ok;
}

WOORT_NODISCARD bool _woort_IRv2_tailrec_all(woort_IRv2Compiler* c)
{
    if (!g_woort_settings.m_optimize_tail_recursion || c->m_debug_variables)
        return true;

    for (size_t i = 0; i < woort_vector_size(&c->m_functions); ++i)
    {
        if (!_tailrec(*(woort_IRv2Function* const*)woort_vector_at(&c->m_functions, i)))
            return false;
    }

    return true;
}
