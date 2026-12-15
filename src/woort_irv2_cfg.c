/*
 * woort_irv2_cfg.c
 *
 * IRv2 的 IR 基础层：分析。
 *   - 一个函数的 CFG：出边的目标、可达块、逆后序、支配树，以及把这些结果按需保存的 woort_IRv2Cfg_t；
 *   - 模块的调用图：每个函数被调用多少次、有没有直接调用，强连通分量的逆拓扑序。
 * 都是只读的分析。块的下标必须有效：改动了结构之后由 _woort_IRv2_reindex_blocks（woort_irv2_edit.h）恢复。
 */

#include "woort.h"

#include "woort_irv2_core.h"
#include "woort_irv2_cfg.h"
#include "woort_irv2_edit.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================================
 * 出边
 * ======================================================================== */

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Block* _woort_IRv2_successor(
    const woort_IRv2Block* b,
    uint32_t n)
{
    const uint32_t once_count = (uint32_t)_woort_vector_size(&b->m_ops);

    for (uint32_t i = 0; i < once_count; ++i)
    {
        const woort_IRv2Op_t* const op = _woort_IRv2_op_at(b, i);
        if (op->m_kind != WOORT_IRV2_OP_ONCE)
            continue;

        if (n == 0)
            return op->m_target;

        --n;
    }

    switch (b->m_terminator)
    {
    case WOORT_IRv2_TERM_BR:
        return n == 0 ? b->m_term.m_target : NULL;

    case WOORT_IRv2_TERM_COND_BR:
        return n == 0 ? b->m_term.m_if_true : n == 1 ? b->m_term.m_if_false : NULL;

    default:
        return NULL;
    }
}

/* ========================================================================
 * 可达块、逆后序、支配树
 * ======================================================================== */

WOORT_NODISCARD uint32_t _woort_IRv2_reach(
    const woort_IRv2Function* f,
    bool* reach,
    const woort_IRv2Block** scratch)
{
    uint32_t reachable = 0;
    size_t depth = 0;

    memset(reach, 0, _woort_vector_size(&f->m_blocks) * sizeof(bool));

    scratch[depth++] = _woort_IRv2_block_at(f, 0);
    reach[0] = true;

    while (depth != 0)
    {
        const woort_IRv2Block* const b = scratch[--depth];
        ++reachable;

        /* 后继压栈；已标记过的不再压 */
        for (uint32_t n = 0;; ++n)
        {
            const woort_IRv2Block* const target = _woort_IRv2_successor(b, n);
            if (target == NULL)
                break;

            if (!reach[target->m_index])
            {
                reach[target->m_index] = true;
                scratch[depth++] = target;
            }
        }
    }

    return reachable;
}

/*
 * 可达块的逆后序：order[名次] 是块的下标，名次 0 是入口块；rpo[块下标] 是名次。
 * 从入口出发按出边的顺序深度优先，迭代实现；不可达的块没有名次。
 * 返回可达块数；OOM 返回 UINT32_MAX（调用方不能把 0 当成成功，否则后续会用没算过的数据）。块的下标必须有效。
 */
WOORT_NODISCARD static uint32_t _irv2_reverse_postorder(
    const woort_IRv2Function* f,
    uint32_t* order,
    uint32_t* rpo)
{
    typedef struct _woort_Frame
    {
        uint32_t m_block;
        uint32_t m_next;       /* 下一条要看的出边 */

    } _woort_Frame;

    const uint32_t count = (uint32_t)_woort_vector_size(&f->m_blocks);
    if (count == 0)
        return 0;

    _woort_Frame* const stack = (_woort_Frame*)malloc(count * sizeof(_woort_Frame));
    uint8_t* const seen = (uint8_t*)calloc(count, 1);

    uint32_t reachable = 0;
    const bool ok = stack != NULL && seen != NULL;

    if (ok)
    {
        size_t depth = 0;
        uint32_t position = count;    /* 后序倒着填：先离开的块名次靠后 */

        seen[0] = 1;
        stack[depth].m_block = 0;
        stack[depth].m_next = 0;
        ++depth;

        while (depth != 0)
        {
            _woort_Frame* const frame = &stack[depth - 1];
            const woort_IRv2Block* const b = _woort_IRv2_block_at(f, frame->m_block);

            const woort_IRv2Block* target = NULL;
            while (frame->m_next < (uint32_t)_woort_vector_size(&b->m_ops) + 2)
            {
                const woort_IRv2Block* const candidate = _woort_IRv2_successor(b, frame->m_next++);
                if (candidate != NULL)
                {
                    target = candidate;
                    break;
                }
            }

            if (target != NULL && !seen[target->m_index])
            {
                seen[target->m_index] = 1;
                stack[depth].m_block = target->m_index;
                stack[depth].m_next = 0;
                ++depth;
                continue;
            }

            if (target == NULL)
            {
                --depth;
                --position;
                order[position] = frame->m_block;
                rpo[frame->m_block] = position;
            }
        }

        /* 不可达的块没有被访问：把可达块的逆后序挪到前面，名次从 0 起 */
        reachable = count - position;
        if (position != 0)
        {
            memmove(order, order + position, reachable * sizeof(uint32_t));
            for (uint32_t rank = 0; rank < reachable; ++rank)
                rpo[order[rank]] = rank;
        }
    }

    free(stack);
    free(seen);
    return ok ? reachable : UINT32_MAX;
}

/*
 * 支配者：idom[块] 是直接支配它的块，入口块指向自己，不可达的块为 -1。
 * order / rpo / reachable 来自 _irv2_reverse_postorder。返回 false 表示 OOM。
 */
WOORT_NODISCARD static bool _irv2_dominators(
    const woort_IRv2Function* f,
    const uint32_t* order,
    const uint32_t* rpo,
    uint32_t reachable,
    int32_t* idom)
{
    const uint32_t count = (uint32_t)_woort_vector_size(&f->m_blocks);

    /* 每块的入边数：同一个前驱的两条边各算一条 */
    uint32_t* const degree = (uint32_t*)calloc((size_t)count + 1, sizeof(uint32_t));
    bool ok = degree != NULL;

    if (ok)
    {
        for (uint32_t rank = 0; rank < reachable; ++rank)
        {
            const woort_IRv2Block* const b = _woort_IRv2_block_at(f, order[rank]);
            for (uint32_t n = 0;; ++n)
            {
                const woort_IRv2Block* const target = _woort_IRv2_successor(b, n);
                if (target == NULL)
                    break;

                ++degree[target->m_index + 1];
            }
        }

        for (uint32_t i = 0; i < count; ++i)
            degree[i + 1] += degree[i];
    }

    /* 入边：压缩存储，preds[start[b] .. start[b + 1]) 是块 b 的前驱 */
    const uint32_t total = ok ? degree[count] : 0;
    uint32_t* const start = degree;
    uint32_t* const preds = (uint32_t*)malloc(((size_t)total + 1) * sizeof(uint32_t));
    uint32_t* const cursor = (uint32_t*)calloc(count, sizeof(uint32_t));

    ok = ok && preds != NULL && cursor != NULL;

    if (ok)
    {
        for (uint32_t rank = 0; rank < reachable; ++rank)
        {
            const uint32_t u = order[rank];
            const woort_IRv2Block* const b = _woort_IRv2_block_at(f, u);
            for (uint32_t n = 0;; ++n)
            {
                const woort_IRv2Block* const target = _woort_IRv2_successor(b, n);
                if (target == NULL)
                    break;

                const uint32_t t = target->m_index;
                preds[start[t] + cursor[t]++] = u;
            }
        }

        for (uint32_t i = 0; i < count; ++i)
            idom[i] = -1;
        idom[0] = 0;

        bool changed = true;
        while (changed)
        {
            changed = false;

            for (uint32_t rank = 1; rank < reachable; ++rank)
            {
                const uint32_t b = order[rank];
                int32_t parent = -1;

                for (uint32_t k = start[b]; k < start[b + 1]; ++k)
                {
                    const uint32_t p = preds[k];
                    if (idom[p] == -1)
                        continue;

                    /* 第一个已处理的前驱；之后的取它与最近公共支配者 */
                    if (parent == -1)
                    {
                        parent = (int32_t)p;
                        continue;
                    }

                    uint32_t a = p;
                    uint32_t c = (uint32_t)parent;
                    while (a != c)
                    {
                        while (rpo[a] > rpo[c])
                        {
                            a = (uint32_t)idom[a];
                        }
                        while (rpo[c] > rpo[a])
                        {
                            c = (uint32_t)idom[c];
                        }
                    }

                    parent = (int32_t)a;
                }

                if (parent != -1 && idom[b] != parent)
                {
                    idom[b] = parent;
                    changed = true;
                }
            }
        }
    }

    free(cursor);
    free(start);
    free(preds);
    return ok;
}

/* 按 _irv2_dominators 的结果，块 a 是否支配块 b（两者都可达） */
WOORT_NODISCARD static bool _irv2_dominates_idom(
    const int32_t* idom,
    uint32_t a,
    uint32_t b)
{
    for (;;)
    {
        if (a == b)
            return true;

        /* 入口块的直接支配者是它自己：到顶了 */
        if (idom[b] == (int32_t)b)
            return false;

        b = (uint32_t)idom[b];
    }
}

/* ========================================================================
 * 一个函数的分析
 * ======================================================================== */

void _woort_IRv2_cfg_init(woort_IRv2Cfg_t* cfg)
{
    memset(cfg, 0, sizeof(*cfg));
}

void _woort_IRv2_cfg_deinit(woort_IRv2Cfg_t* cfg)
{
    free(cfg->m_reach);
    free(cfg->m_order);
    free(cfg->m_rpo);
    free(cfg->m_idom);
    free((woort_IRv2Block**)cfg->m_scratch);
    _woort_IRv2_cfg_init(cfg);
}

WOORT_NODISCARD bool _woort_IRv2_cfg_reset(
    woort_IRv2Cfg_t* cfg,
    const woort_IRv2Function* f)
{
    const uint32_t count = (uint32_t)_woort_vector_size(&f->m_blocks);

    cfg->m_f = f;
    cfg->m_valid = 0;

    if (count <= cfg->m_capacity)
        return true;

    bool* const reach = (bool*)realloc(cfg->m_reach, count * sizeof(bool));
    uint32_t* const order = (uint32_t*)realloc(cfg->m_order, count * sizeof(uint32_t));
    uint32_t* const rpo = (uint32_t*)realloc(cfg->m_rpo, count * sizeof(uint32_t));
    int32_t* const idom = (int32_t*)realloc(cfg->m_idom, count * sizeof(int32_t));
    const woort_IRv2Block** const scratch =
        (const woort_IRv2Block**)realloc(cfg->m_scratch, count * sizeof(woort_IRv2Block*));

    cfg->m_reach = reach;
    cfg->m_order = order;
    cfg->m_rpo = rpo;
    cfg->m_idom = idom;
    cfg->m_scratch = scratch;

    if (reach == NULL || order == NULL || rpo == NULL || idom == NULL || scratch == NULL)
        return false;

    cfg->m_capacity = count;
    return true;
}

void _woort_IRv2_cfg_invalidate(
    woort_IRv2Cfg_t* cfg,
    uint32_t analyses)
{
    /* 后面的分析依赖前面的：前面的失效了，后面的也留不住 */
    if ((analyses & _WOORT_IRV2_ANALYSIS_REACH) != 0)
        analyses |= _WOORT_IRV2_ANALYSIS_ORDER;
    if ((analyses & _WOORT_IRV2_ANALYSIS_ORDER) != 0)
        analyses |= _WOORT_IRV2_ANALYSIS_DOM;

    cfg->m_valid &= ~analyses;
}

WOORT_NODISCARD bool _woort_IRv2_cfg_ensure(
    woort_IRv2Cfg_t* cfg,
    uint32_t analyses)
{
    /*
     * 没有先 _woort_IRv2_cfg_reset 指向函数就来要分析：调用方的错；
     * 函数的块数超过了缓冲区的容量也是：加了块的改动之后只作废分析不够，要重新 reset 重配缓冲区
     */
    assert(cfg->m_f != NULL);
    assert(_woort_vector_size(&cfg->m_f->m_blocks) <= cfg->m_capacity);

    if ((analyses & _WOORT_IRV2_ANALYSIS_REACH) != 0 && (cfg->m_valid & _WOORT_IRV2_ANALYSIS_REACH) == 0)
    {
        cfg->m_reachable_count = _woort_IRv2_reach(cfg->m_f, cfg->m_reach, cfg->m_scratch);
        cfg->m_valid |= _WOORT_IRV2_ANALYSIS_REACH;
    }

    if ((analyses & _WOORT_IRV2_ANALYSIS_ORDER) != 0 && (cfg->m_valid & _WOORT_IRV2_ANALYSIS_ORDER) == 0)
    {
        const uint32_t reachable =
            _irv2_reverse_postorder(cfg->m_f, cfg->m_order, cfg->m_rpo);
        if (reachable == UINT32_MAX)
            return false;

        cfg->m_reachable_count = reachable;
        cfg->m_valid |= _WOORT_IRV2_ANALYSIS_ORDER;
    }

    if ((analyses & _WOORT_IRV2_ANALYSIS_DOM) != 0 && (cfg->m_valid & _WOORT_IRV2_ANALYSIS_DOM) == 0)
    {
        if (!_irv2_dominators(cfg->m_f, cfg->m_order, cfg->m_rpo, cfg->m_reachable_count, cfg->m_idom))
            return false;

        cfg->m_valid |= _WOORT_IRV2_ANALYSIS_DOM;
    }

    return true;
}

WOORT_NODISCARD bool _woort_IRv2_cfg_dominates(
    const woort_IRv2Cfg_t* cfg,
    uint32_t a,
    uint32_t b)
{
    assert((cfg->m_valid & _WOORT_IRV2_ANALYSIS_DOM) != 0);
    return _irv2_dominates_idom(cfg->m_idom, a, b);
}

/* ========================================================================
 * 调用图
 * ======================================================================== */

/*
 * 函数 f 的可达块里，从（块下标 *block、指令下标 *op）起第一条直接调用：返回被调函数，
 * 游标移到它的下一条指令。没有了返回 NULL。调用之间 *block 只会前进。
 */
WOORT_NODISCARD static /* OPTIONAL */ const woort_IRv2Function* _next_callee(
    const woort_IRv2Function* f,
    const bool* reach,
    uint32_t* block,
    uint32_t* op)
{
    const uint32_t count = (uint32_t)_woort_vector_size(&f->m_blocks);
    for (uint32_t i = *block; i < count; ++i, *op = 0)
    {
        if (!reach[i])
            continue;

        const woort_IRv2Block* const b = _woort_IRv2_block_at(f, i);
        const uint32_t ops = (uint32_t)_woort_vector_size(&b->m_ops);
        for (uint32_t k = *op; k < ops; ++k)
        {
            const woort_IRv2Op_t* const instruction = _woort_IRv2_op_at(b, k);
            if (instruction->m_kind == WOORT_IRV2_OP_CALL)
            {
                *block = i;
                *op = k + 1;
                return (const woort_IRv2Function*)instruction->m_aux;
            }
        }
    }

    *block = count;
    *op = 0;
    return NULL;
}

WOORT_NODISCARD bool _woort_IRv2_callgraph(
    woort_IRv2CallGraph_t* g,
    const woort_IRv2Compiler* c)
{
    typedef struct _woort_Frame
    {
        uint32_t m_function;
        uint32_t m_block;      /* 游标：下一个要看的位置 */
        uint32_t m_op;

    } _woort_Frame;

    const uint32_t count = (uint32_t)_woort_vector_size(&c->m_functions);

    memset(g, 0, sizeof(*g));
    g->m_count = count;

    g->m_scc = (uint32_t*)malloc(count * sizeof(uint32_t));
    g->m_call_sites = (uint32_t*)calloc(count, sizeof(uint32_t));
    g->m_has_calls = (bool*)calloc(count, 1);
    g->m_order = (uint32_t*)malloc(count * sizeof(uint32_t));

    uint32_t* const index = (uint32_t*)calloc(count, sizeof(uint32_t));   /* 0 表示未访问 */
    uint32_t* const low = (uint32_t*)malloc(count * sizeof(uint32_t));
    uint8_t* const on_stack = (uint8_t*)calloc(count, 1);
    uint32_t* const stack = (uint32_t*)malloc(count * sizeof(uint32_t));
    _woort_Frame* const frames = (_woort_Frame*)malloc(count * sizeof(_woort_Frame));
    bool** const reach = (bool**)calloc(count, sizeof(bool*));

    /* 可达位图：各函数的依次排在一块存储里；scratch 是遍历栈（总块数大小，对所有函数都够用） */
    size_t total_blocks = 1;
    for (uint32_t i = 0; i < count; ++i)
        total_blocks += _woort_vector_size(&(*(woort_IRv2Function* const*)_woort_vector_at(&c->m_functions, i))->m_blocks);

    bool* const storage = (bool*)calloc(total_blocks, 1);
    bool* cursor_storage = storage;
    const woort_IRv2Block** const scratch =
        (const woort_IRv2Block**)malloc(total_blocks * sizeof(woort_IRv2Block*));

    bool ok = g->m_scc != NULL && g->m_call_sites != NULL && g->m_has_calls != NULL && g->m_order != NULL &&
        index != NULL && low != NULL && on_stack != NULL && stack != NULL && frames != NULL &&
        reach != NULL && storage != NULL && scratch != NULL;

    /* 各函数的可达块：算一次，建图期间函数体不变 */
    for (uint32_t i = 0; ok && i < count; ++i)
    {
        woort_IRv2Function* const f = *(woort_IRv2Function* const*)_woort_vector_at(&c->m_functions, i);

        reach[i] = cursor_storage;
        cursor_storage += _woort_vector_size(&f->m_blocks);

        _woort_IRv2_reindex_blocks(f);
        (void)_woort_IRv2_reach(f, reach[i], scratch);
    }

    if (ok)
    {
        uint32_t visit = 0;          /* 访问序号 */
        uint32_t components = 0;
        size_t depth = 0;
        size_t stacked = 0;

        for (uint32_t root = 0; root < count; ++root)
        {
            if (index[root] != 0)
                continue;

            index[root] = low[root] = ++visit;
            stack[stacked++] = root;
            on_stack[root] = 1;
            frames[depth].m_function = root;
            frames[depth].m_block = 0;
            frames[depth].m_op = 0;
            ++depth;

            while (depth != 0)
            {
                _woort_Frame* const frame = &frames[depth - 1];
                const uint32_t a = frame->m_function;
                const woort_IRv2Function* const f =
                    *(const woort_IRv2Function* const*)_woort_vector_at(&c->m_functions, a);

                const woort_IRv2Function* const callee =
                    _next_callee(f, reach[a], &frame->m_block, &frame->m_op);

                if (callee != NULL)
                {
                    const uint32_t b = callee->m_index;

                    g->m_has_calls[a] = true;
                    ++g->m_call_sites[b];

                    if (index[b] == 0)
                    {
                        index[b] = low[b] = ++visit;
                        stack[stacked++] = b;
                        on_stack[b] = 1;
                        frames[depth].m_function = b;
                        frames[depth].m_block = 0;
                        frames[depth].m_op = 0;
                        ++depth;
                        continue;
                    }

                    if (on_stack[b] != 0 && index[b] < low[a])
                        low[a] = index[b];
                }
                else
                {
                    --depth;
                    if (depth != 0 && low[a] < low[frames[depth - 1].m_function])
                        low[frames[depth - 1].m_function] = low[a];

                    /* a 是一个分量的根：栈里它上面的（含它自己）就是整个分量 */
                    if (low[a] == index[a])
                    {
                        const uint32_t component = components++;
                        for (;;)
                        {
                            const uint32_t member = stack[--stacked];
                            on_stack[member] = 0;
                            g->m_scc[member] = component;
                            if (member == a)
                                break;
                        }
                    }
                }
            }
        }

        /* 处理顺序：按分量的逆拓扑序，同一分量里按函数下标 */
        for (uint32_t i = 0; i < count; ++i)
            g->m_order[i] = i;

        for (uint32_t i = 1; i < count; ++i)
        {
            for (uint32_t j = i; j > 0; --j)
            {
                const uint32_t a = g->m_order[j - 1];
                const uint32_t b = g->m_order[j];
                if (g->m_scc[a] < g->m_scc[b] || (g->m_scc[a] == g->m_scc[b] && a < b))
                    break;

                g->m_order[j - 1] = b;
                g->m_order[j] = a;
            }
        }
    }

    free(scratch);
    free(storage);
    free(reach);
    free(frames);
    free(stack);
    free(on_stack);
    free(low);
    free(index);

    if (!ok)
        _woort_IRv2_callgraph_deinit(g);

    return ok;
}

void _woort_IRv2_callgraph_deinit(
    woort_IRv2CallGraph_t* g)
{
    free(g->m_scc);
    free(g->m_call_sites);
    free(g->m_has_calls);
    free(g->m_order);
    memset(g, 0, sizeof(*g));
}
