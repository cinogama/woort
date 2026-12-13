/*
 * woort_irv2_tail.c
 *
 * IRv2 的一个插槽：尾递归消除（模块层·函数层）。直接自尾调用改成回边。原入口块成为循环头，
 * 原来的函数参数成为它的块参数；新入口块只把 ABI 参数传进循环头。回边上的参数交给出 SSA 做并行搬运。
 * 开关是 --woort-optimize-tail-recursion；调试变量模式保留调用栈帧的结构，不运行（管线不调用它）。
 */

#include "woort.h"

#include "woort_irv2_cfg.h"
#include "woort_irv2_core.h"
#include "woort_irv2_pipeline.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

WOORT_NODISCARD static /* OPTIONAL */ woort_IRv2Op_t* _tail_call(const woort_IRv2Block* b)
{
    const size_t count = _woort_vector_size(&b->m_ops);
    if (b->m_terminator != WOORT_IRv2_TERM_RET || count == 0)
        return NULL;

    const woort_IRv2Function* const f = b->m_function;
    woort_IRv2Op_t* const call = (woort_IRv2Op_t*)_woort_vector_at(&b->m_ops, count - 1);
    if (call->m_kind != WOORT_IRV2_OP_CALL || call->m_aux != f || call->m_argc != f->m_param_count)
        return NULL;

    /* 不返回值的函数：返回指令不带值，调用的结果也没有人读 */
    if (!f->m_returns_value)
    {
        if (b->m_term.m_a != NULL || call->m_result->m_use_count != 0)
            return NULL;
    }
    else if (b->m_term.m_a == NULL || b->m_term.m_a != call->m_result ||
        call->m_result->m_use_count != 1)
    {
        return NULL;
    }

    /* 静态展开也可能需要读取容器或做运行期检查，不能直接拿来当边实参。 */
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

WOORT_NODISCARD static bool _add_entry(woort_IRv2Function* f, woort_IRv2Block* head)
{
    const uint32_t count = f->m_param_count;
    assert(_woort_vector_size(&head->m_params) == 0);
    woort_IRv2Block* const entry = _woort_IRv2_new_block(f, NULL, 0);
    if (entry == NULL)
        return false;
    if (!_woort_vector_insert(&f->m_blocks, 0, &entry))
    {
        _woort_vector_deinit(&entry->m_params);
        _woort_vector_deinit(&entry->m_ops);
        return false;
    }

    /* 原值的身份不变：旧操作数自然读到本轮的参数，
       使用次数也不变。真正的 ABI 参数另建，只用在新入口的出边。 */
    if (count != 0 && !_woort_vector_push_back(&head->m_params, count, f->m_param_values))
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

static void _make_backedge(woort_IRv2Block* b, woort_IRv2Op_t* call, woort_IRv2Block* head)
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
    (void)_woort_vector_pop_back(&b->m_ops);
}

WOORT_NODISCARD bool _woort_IRv2_tailrec(
    woort_IRv2Function* f,
    woort_IRv2Cfg_t* cfg,
    bool* out_changed)
{
    *out_changed = false;

    if (f->m_variadic || f->m_captured_count != 0)
        return true;

    /* 常见的无候选函数不分配遍历缓冲区。 */
    const size_t count = _woort_vector_size(&f->m_blocks);
    size_t first = 0;
    while (first < count && _tail_call(_woort_IRv2_block_at(f, (uint32_t)first)) == NULL)
        ++first;
    if (first == count)
        return true;

    if (!_woort_IRv2_cfg_ensure(cfg, _WOORT_IRV2_ANALYSIS_REACH))
        return false;

    /* 可达块按指针收集：插入新入口时块的下标会变。缓冲区复用分析的遍历栈。 */
    woort_IRv2Block** const blocks = (woort_IRv2Block**)cfg->m_scratch;
    size_t reachable = 0;
    for (uint32_t i = 0; i < _woort_vector_size(&f->m_blocks); ++i)
    {
        if (cfg->m_reach[i])
            blocks[reachable++] = _woort_IRv2_block_at(f, i);
    }

    woort_IRv2Block* const head = _woort_IRv2_block_at(f, 0);
    for (size_t i = 0; i < reachable; ++i)
    {
        woort_IRv2Block* const b = blocks[i];
        woort_IRv2Op_t* const call = _tail_call(b);
        if (call == NULL)
            continue;

        if (!*out_changed && !_add_entry(f, head))
            return false;

        _make_backedge(b, call, head);
        *out_changed = true;
    }

    /* 下标与分析由运行器在改动之后恢复 */
    return true;
}
