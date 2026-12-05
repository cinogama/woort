/*
 * woort_irv2_inline.c
 *
 * IRv2 的函数调用内联，以及内联之后的化简。在 lowering 之前、finish 的开头运行
 * （_woort_IRv2_inline_all），只处理直接调用（WOORT_IRV2_OP_CALL）。
 *
 *   1. 建调用图，用 Tarjan 算法求强连通分量的逆拓扑序：先内联被调用的函数，再内联调用它们的函数，
 *      多层内联自然成立。递归的函数各展开一层：内联链上出现正在内联自身的调用就停（_inlining_self）；
 *   2. 对每个调用方，逐个调用点判断、克隆、拼接（见 _inline_calls / _inline_call）；
 *   3. 对内联过的函数迭代到不动点：削减平凡的块参数、合并直线块、常量折叠与传播、剪掉常量条件分支
 *      （见 _simplify）；
 *   4. 最后统一重算常量的使用次数（_recount_constants）。
 *
 * 克隆的规则（_clone_ops / _clone_terminator）：
 *   - 被调方的函数参数换成调用点的实参；捕获值不会出现（带捕获的函数不内联）；
 *   - 被调方的变量在调用方里克隆一份，变量读取的读取时刻照原样换算（_map_read）；
 *   - 被调方只有一个可达块时直接拼进调用块：调用点之后的指令往后挪，调用的结果改成指向返回值的别名；
 *   - 多块时调用块在调用点切开，后半段成为接续块（返回值是它的一个块参数），
 *     被调方的每个 RET 改成跳到接续块，其余可达块按原相对顺序排在调用块与接续块之间；
 *   - 每次改动之后统一重算本函数的值的使用次数、块的排布下标与调用 / 内存写位置（_recompute）。
 *
 * 值的使用次数：本函数的值由 _recompute 按可达块重算；常量在函数之间共用一份计数，指令被克隆、
 * 被删除时在 _touch_operands 里加减，化简把操作数改成指向常量的那部分在最后统一重算。
 *
 * 被调方本身不动：它的函数体、闭包常量、导出符号与字节码地址都保持不变。
 */

#include "woort.h"

#include "woort_hashmap.h"
#include "woort_irv2.h"
#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"
#include "woort_setting.h"
#include "woort_util.h"

#include <stdlib.h>
#include <string.h>
#include <assert.h>

/* ========================================================================
 * 限额
 * ======================================================================== */

/* 膨胀保护（任何挡位都生效）：内联后调用方的可达指令数与可达块数的上限 */
#define _INLINED_OP_LIMIT 4096u
#define _INLINED_BLOCK_LIMIT 512u

/*
 * 挡位 2 的栈槽预算。捕获值、寄存器和操作数窗口合计不超过逻辑槽 -125 时，每个寄存器都能用
 * S8 偏移直接寻址，再深就要经临时槽中转；这里给估计不到的地方（提升出来的块参数、临时寄存器）
 * 留 15 个槽。
 */
#define _SLOT_BUDGET 110u

/* 挡位 2 的成本模型 */
#define _TINY_LEAF_OPS 6u          /* 极小叶子：指令数上限 */
#define _TINY_LEAF_BLOCKS 2u
#define _PRIVATE_OPS 48u           /* 只有一个调用点的私有函数：指令数上限 */
#define _PRIVATE_BLOCKS 8u
#define _LEAF_OPS 16u              /* 常规函数的基础上限：叶子 */
#define _LEAF_BLOCKS 4u
#define _NONLEAF_OPS 8u            /* 非叶子 */
#define _NONLEAF_BLOCKS 2u
#define _LOOP_BONUS_OPS 8u         /* 调用点在循环里 */
#define _CONST_BONUS_OPS 8u        /* 实参带常量，被调方有条件分支或整数除法 */
#define _CONST_BONUS_BLOCKS 2u

/* 挡位 2 的调用方增长预算：内联后不超过 max(原指令数 * 2, 256) 条指令、128 个块 */
#define _GROWTH_NUMERATOR 2u
#define _GROWTH_FLOOR_OPS 256u
#define _GROWTH_MAX_BLOCKS 128u

/* ========================================================================
 * 小工具
 * ======================================================================== */

static const woort_IRv2Op* _op_at(const woort_IRv2Block* b, size_t i)
{
    return (const woort_IRv2Op*)woort_vector_at(&b->m_ops, i);
}

static woort_IRv2Op* _op_at_mutable(const woort_IRv2Block* b, size_t i)
{
    return (woort_IRv2Op*)woort_vector_at(&b->m_ops, i);
}

static woort_IRv2Block* _block_at(const woort_IRv2Function* f, uint32_t i)
{
    return *(woort_IRv2Block* const*)woort_vector_at(&f->m_blocks, i);
}

static bool _is_spread(const woort_IRv2Value* v)
{
    return v->m_kind == WOORT_IRv2_VALUE_SPREAD ||
        v->m_kind == WOORT_IRv2_VALUE_SPREAD_REST ||
        v->m_kind == WOORT_IRv2_VALUE_SPREAD_STRUCT;
}

/* 块在块列表里的下标；调用方保证块在列表里 */
static uint32_t _block_index(const woort_IRv2Function* f, const woort_IRv2Block* b)
{
    const uint32_t index = b->m_index;
    assert(index < woort_vector_size(&f->m_blocks) && _block_at(f, index) == b);
    return index;
}

/* 指针哈希表：键是值、块或变量的指针，值是一个指针 */
static void _map_init(woort_HashMap* map)
{
    woort_hashmap_init(
        map,
        sizeof(const void*),
        sizeof(const void*),
        &woort_util_ptr_hash,
        &woort_util_ptr_equal);
}

/* 记下 key → value；key 已经在表里时覆盖。OOM 返回 false */
static bool _map_put(woort_HashMap* map, const void* key, const void* value)
{
    void* slot;
    if (woort_hashmap_get_or_emplace(map, &key, &slot) == WOORT_HASHMAP_RESULT_OUT_OF_MEMORY)
        return false;

    *(const void**)slot = value;
    return true;
}

/* key 对应的值；没有则 NULL（值不会是 NULL） */
static const void* _map_get(const woort_HashMap* map, const void* key)
{
    void* slot;
    return woort_hashmap_find(map, &key, &slot) ? *(const void* const*)slot : NULL;
}

/* ========================================================================
 * 可达块、逆后序、支配者
 * ======================================================================== */

/*
 * 块的第 n 条出边的目标（n 从 0 起）：先是各条 ONCE 的边（按指令顺序），然后终结指令的边
 * （COND_BR 先真后假）。没有第 n 条时返回 NULL。
 */
static const woort_IRv2Block* _successor(const woort_IRv2Block* b, uint32_t n)
{
    const uint32_t once_count = (uint32_t)woort_vector_size(&b->m_ops);

    for (uint32_t i = 0; i < once_count; ++i)
    {
        const woort_IRv2Op* const op = _op_at(b, i);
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

/* 放掉一个数组（它的元素带 const） */
static void _free_array(const void* array)
{
    free((void*)array);
}

/*
 * 从入口块出发标记可达的块（reach 按块的 m_index，这里先清零），返回可达块数。
 * scratch 是块数大小的缓冲区，当遍历栈用。新插入的块下标还是 0，先重编。
 */
static uint32_t _mark_reachable(
    const woort_IRv2Function* f,
    bool* reach,
    const woort_IRv2Block** scratch)
{
    uint32_t reachable = 0;
    size_t depth = 0;

    for (size_t i = 0; i < woort_vector_size(&f->m_blocks); ++i)
        _block_at(f, (uint32_t)i)->m_index = (uint32_t)i;

    memset(reach, 0, woort_vector_size(&f->m_blocks) * sizeof(bool));

    scratch[depth++] = _block_at(f, 0);
    reach[0] = true;

    while (depth != 0)
    {
        const woort_IRv2Block* const b = scratch[--depth];
        ++reachable;

        /* 后继压栈；已标记过的不再压 */
        for (uint32_t n = 0;; ++n)
        {
            const woort_IRv2Block* const target = _successor(b, n);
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
 * 返回可达块数；OOM 返回 UINT32_MAX（调用方不能把 0 当成成功，否则后续会用没算过的数据）。
 * 深度优先按出边的顺序，迭代实现。
 */
static uint32_t _reverse_postorder(
    const woort_IRv2Function* f,
    const bool* reach,
    uint32_t* order,
    uint32_t* rpo)
{
    typedef struct _Frame
    {
        uint32_t m_block;
        uint32_t m_next;       /* 下一条要看的出边 */

    } _Frame;

    const uint32_t count = (uint32_t)woort_vector_size(&f->m_blocks);
    if (count == 0)
        return 0;

    _Frame* const stack = (_Frame*)malloc(count * sizeof(_Frame));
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
            _Frame* const frame = &stack[depth - 1];
            const woort_IRv2Block* const b = _block_at(f, frame->m_block);

            const woort_IRv2Block* target = NULL;
            while (frame->m_next < (uint32_t)woort_vector_size(&b->m_ops) + 2)
            {
                const woort_IRv2Block* const candidate = _successor(b, frame->m_next++);
                if (candidate != NULL && reach[candidate->m_index])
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
 * 逆后序迭代（Cooper、Harvey、Kennedy）。入边有终结指令的边与 ONCE 的边，只算可达块。
 */
static bool _dominators(
    const woort_IRv2Function* f,
    const uint32_t* order,
    const uint32_t* rpo,
    uint32_t reachable,
    int32_t* idom)
{
    const uint32_t count = (uint32_t)woort_vector_size(&f->m_blocks);

    /* 每块的入边数：同一个前驱的两条边各算一条 */
    uint32_t* const degree = (uint32_t*)calloc((size_t)count + 1, sizeof(uint32_t));
    bool ok = degree != NULL;

    if (ok)
    {
        for (uint32_t rank = 0; rank < reachable; ++rank)
        {
            const woort_IRv2Block* const b = _block_at(f, order[rank]);
            for (uint32_t n = 0;; ++n)
            {
                const woort_IRv2Block* const target = _successor(b, n);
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
            const woort_IRv2Block* const b = _block_at(f, u);
            for (uint32_t n = 0;; ++n)
            {
                const woort_IRv2Block* const target = _successor(b, n);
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

/* 块 a 是否支配块 b（两者都可达） */
static bool _dominates(const int32_t* idom, uint32_t a, uint32_t b)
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
 * 函数的规模
 * ======================================================================== */

typedef struct _Size
{
    uint32_t m_blocks;          /* 可达块数 */
    uint32_t m_ops;             /* 可达指令数 */
    bool m_single_block;        /* 只有一个可达块，并且以 RET 结尾 */
    bool m_has_call;
    bool m_has_cond_br;
    bool m_has_div;             /* 整数的除法或取余 */
    bool m_has_once;
    bool m_has_debugtrap;

} _Size;

/* 消费指令展开后的值的个数（变参函数的调用含计数槽）；带运行期展开时为 UINT32_MAX */
static uint32_t _consumer_count(const woort_IRv2Op* op)
{
    if (op->m_static_count == UINT32_MAX)
        return UINT32_MAX;

    return op->m_static_count +
        (op->m_kind == WOORT_IRV2_OP_CALL && ((const woort_IRv2Function*)op->m_aux)->m_variadic ? 1u : 0u);
}

/* 统计可达块的规模与指令种类 */
static void _measure(const woort_IRv2Function* f, const bool* reach, _Size* out)
{
    memset(out, 0, sizeof(*out));

    const uint32_t count = (uint32_t)woort_vector_size(&f->m_blocks);
    for (uint32_t i = 0; i < count; ++i)
    {
        if (!reach[i])
            continue;

        const woort_IRv2Block* const b = _block_at(f, i);

        ++out->m_blocks;
        out->m_ops += (uint32_t)woort_vector_size(&b->m_ops);

        if (b->m_terminator == WOORT_IRv2_TERM_COND_BR)
            out->m_has_cond_br = true;

        for (size_t k = 0; k < woort_vector_size(&b->m_ops); ++k)
        {
            const woort_IRv2Op* const op = _op_at(b, k);

            switch (op->m_kind)
            {
            case WOORT_IRV2_OP_CALL:
            case WOORT_IRV2_OP_CALL_VALUE:
            case WOORT_IRV2_OP_CALL_NATIVE:
                out->m_has_call = true;
                break;

            case WOORT_IRV2_OP_DIV:
            case WOORT_IRV2_OP_MOD:
                out->m_has_div = out->m_has_div || op->m_a->m_type != WOORT_IRv2_TYPE_REAL;
                break;

            case WOORT_IRV2_OP_ONCE:
                out->m_has_once = true;
                break;

            case WOORT_IRV2_OP_DEBUGTRAP:
                out->m_has_debugtrap = true;
                break;

            default:
                break;
            }
        }
    }

    out->m_single_block = out->m_blocks == 1 &&
        _block_at(f, 0)->m_terminator == WOORT_IRv2_TERM_RET;
}

/*
 * _estimate 的峰值统计：把每个值的活跃区间记到差分数组上。
 * key 是键的存储地址，value 是值的存储地址（位置 + 1）。
 */
typedef struct _EstimatePeak
{
    woort_HashMap* m_last;
    int32_t* m_diff;

} _EstimatePeak;

static bool _estimate_peak(const void* key, void* value, void* user_data)
{
    _EstimatePeak* const peak = (_EstimatePeak*)user_data;

    const void* const v = *(const void* const*)key;
    const uint32_t d = (uint32_t)(uintptr_t)*(const void* const*)value - 1;
    const void* const used = _map_get(peak->m_last, v);

    /* 没人用的值只在定义处占一个位置 */
    const uint32_t u = used != NULL ? (uint32_t)(uintptr_t)used - 1 : d;

    ++peak->m_diff[d];
    --peak->m_diff[u + 1];
    return true;
}

/*
 * 估计函数的寄存器槽用量：峰值活跃值 peak、用到的不同常量 consts、操作数窗口 window。
 *
 * 可达块按逆后序排成一条线，每条指令、每个终结指令各占一个位置（出边上的实参在终结指令处使用）。
 * 一个值从定义的位置到最后一次使用的位置活着；参数、捕获值不占寄存器槽，常量另外数。
 * 变量读取读到的是同块里之前的写；块里没有写时读的可能是任何一次写，保守地把这个变量
 * 全部的写都算成活到读取处。
 */
static bool _estimate(
    const woort_IRv2Function* f,
    const bool* reach,
    uint32_t reachable,
    uint32_t* order,
    uint32_t* out_peak,
    uint32_t* out_consts,
    uint32_t* out_window)
{
    const uint32_t count = (uint32_t)woort_vector_size(&f->m_blocks);
    uint32_t* const rpo = (uint32_t*)malloc(count * sizeof(uint32_t));
    uint32_t* const begin = (uint32_t*)malloc((size_t)count * sizeof(uint32_t));
    woort_HashMap first;    /* 值 → 它的定义位置 + 1（0 表示没有） */
    woort_HashMap last;     /* 值 → 它的最后一次使用位置 + 1 */
    woort_HashMap consts;   /* 常量 → 它自己（集合） */

    _map_init(&first);
    _map_init(&last);
    _map_init(&consts);

    bool ok = rpo != NULL && begin != NULL;

    uint32_t positions = 0;
    uint32_t window = 0;

    /* 变量的写：哪个变量、在哪条指令、写进去的值的根 */
    typedef struct _Write { uint32_t m_variable; uint32_t m_block; uint32_t m_position; const woort_IRv2Value* m_value; } _Write;

    woort_Vector operands;
    woort_Vector writes;
    int32_t* diff = NULL;

    memset(&operands, 0, sizeof(operands));
    memset(&writes, 0, sizeof(writes));

    if (ok)
        ok = _reverse_postorder(f, reach, order, rpo) == reachable;

    if (ok)
    {
        woort_vector_init(&operands, sizeof(const woort_IRv2Value*));
        woort_vector_init(&writes, sizeof(_Write));

        /* 各块的起始位置 */
        for (uint32_t rank = 0; rank < reachable; ++rank)
        {
            const woort_IRv2Block* const b = _block_at(f, order[rank]);
            begin[b->m_index] = positions;
            positions += (uint32_t)woort_vector_size(&b->m_ops) + 1;
        }

        diff = (int32_t*)calloc((size_t)positions + 2, sizeof(int32_t));
        ok = diff != NULL;
    }

    for (uint32_t rank = 0; ok && rank < reachable; ++rank)
    {
        const woort_IRv2Block* const b = _block_at(f, order[rank]);
        const uint32_t base = begin[b->m_index];
        const uint32_t ops = (uint32_t)woort_vector_size(&b->m_ops);

        /* 块参数在块首定义 */
        for (size_t k = 0; ok && k < woort_vector_size(&b->m_params); ++k)
        {
            ok = _map_put(&first, *(const woort_IRv2Value* const*)woort_vector_at(&b->m_params, k),
                (const void*)(uintptr_t)(base + 1));
        }

        /* 指令，然后终结指令 */
        for (uint32_t k = 0; ok && k <= ops; ++k)
        {
            const bool terminator = k == ops;
            const woort_IRv2Op* const op = terminator ? &b->m_term : _op_at(b, k);
            const uint32_t position = base + k;

            if (!terminator && op->m_result != NULL)
                ok = _map_put(&first, op->m_result, (const void*)(uintptr_t)(position + 1));

            if (!terminator && _woort_IRv2_is_consumer(op->m_kind))
            {
                const uint32_t need = _consumer_count(op);
                if (need != UINT32_MAX && need > window)
                    window = need;
            }

            if (!terminator && op->m_kind == WOORT_IRV2_OP_STORE_VAR)
            {
                _Write write;
                write.m_variable = ((const woort_IRv2Variable*)op->m_aux)->m_index;
                write.m_block = b->m_index;
                write.m_position = k;
                write.m_value = _woort_IRv2_root(op->m_a);
                ok = woort_vector_push_back(&writes, 1, &write);
            }

            woort_vector_clear(&operands);
            if (ok)
                ok = _woort_IRv2_operands(op, terminator ? b->m_terminator : WOORT_IRv2_TERM_NONE, &operands);

            for (size_t n = 0; ok && n < woort_vector_size(&operands); ++n)
            {
                const woort_IRv2Value* const value =
                    *(const woort_IRv2Value* const*)woort_vector_at(&operands, n);

                if (value->m_kind == WOORT_IRv2_VALUE_CONST)
                    ok = _map_put(&consts, value, value);
                else if (value->m_kind != WOORT_IRv2_VALUE_VAR_REF &&
                    value->m_kind != WOORT_IRv2_VALUE_PARAM &&
                    value->m_kind != WOORT_IRv2_VALUE_CAPTURE)
                {
                    ok = _map_put(&last, value, (const void*)(uintptr_t)(position + 1));
                }
            }
        }
    }

    /*
     * 变量读取：块里读取之前有写，读的就是那个写；否则可能是任何一次写，保守地让它们都活到这里。
     * 写进去的值本身若是常量、参数或捕获值，不占寄存器槽。
     */
    for (woort_IRv2Value* w = (woort_IRv2Value*)woort_linklist_iter((woort_LinkList*)&f->m_values);
         ok && w != NULL; w = (woort_IRv2Value*)woort_linklist_next(w))
    {
        if (w->m_kind != WOORT_IRv2_VALUE_VAR_REF || w->m_def_block == NULL ||
            !reach[w->m_def_block->m_index])
        {
            continue;
        }

        const uint32_t position = begin[w->m_def_block->m_index] + w->m_def_op;
        const uint32_t variable = ((const woort_IRv2Variable*)w->m_extra)->m_index;

        /* 同块里读取之前最近的写 */
        const _Write* nearest = NULL;
        bool any = false;
        for (size_t n = 0; n < woort_vector_size(&writes); ++n)
        {
            const _Write* const write = (const _Write*)woort_vector_at(&writes, n);
            if (write->m_variable != variable)
                continue;

            any = true;
            if (write->m_block == w->m_def_block->m_index && write->m_position < w->m_def_op &&
                (nearest == NULL || write->m_position > nearest->m_position))
            {
                nearest = write;
            }
        }

        if (!any)
            continue;

        for (size_t n = 0; ok && n < woort_vector_size(&writes); ++n)
        {
            const _Write* const write = (const _Write*)woort_vector_at(&writes, n);
            if (write->m_variable != variable || (nearest != NULL && write != nearest))
                continue;

            if (write->m_value->m_kind != WOORT_IRv2_VALUE_CONST &&
                write->m_value->m_kind != WOORT_IRv2_VALUE_PARAM &&
                write->m_value->m_kind != WOORT_IRv2_VALUE_CAPTURE)
            {
                ok = _map_put(&last, write->m_value, (const void*)(uintptr_t)(position + 1));
            }
        }
    }

    /* 峰值：差分数组的前缀和的最大值 */
    if (ok)
    {
        _EstimatePeak peak_state;
        peak_state.m_last = &last;
        peak_state.m_diff = diff;
        (void)woort_hashmap_foreach(&first, &_estimate_peak, &peak_state);

        int32_t live = 0;
        int32_t peak = 0;
        for (uint32_t p = 0; p < positions; ++p)
        {
            live += diff[p];
            if (live > peak)
                peak = live;
        }

        *out_peak = (uint32_t)peak;
        *out_consts = (uint32_t)woort_hashmap_size(&consts);
        *out_window = window > WOORT_IRV2_WINDOW_MAX ? WOORT_IRV2_WINDOW_MAX : window;
    }

    free(diff);
    woort_vector_deinit(&writes);
    woort_vector_deinit(&operands);

    woort_hashmap_deinit(&first);
    woort_hashmap_deinit(&last);
    woort_hashmap_deinit(&consts);
    free(begin);
    free(rpo);
    return ok;
}

/* ========================================================================
 * 调用图与强连通分量
 * ======================================================================== */

/* 内联链的一节：这段函数体是被 function 内联带进来的，再往外是 parent */
typedef struct _Chain
{
    const woort_IRv2Function* m_function;
    struct _Chain* m_parent;
    struct _Chain* m_next;            /* 所有节点串在 _Graph::m_chains 上，统一释放 */

} _Chain;

typedef struct _Graph
{
    woort_IRv2Compiler* m_compiler;
    uint32_t m_count;                 /* 函数个数 */

    /* 按函数下标 */
    uint32_t* m_scc;                  /* 强连通分量的下标：逆拓扑序，被调方的在前 */
    uint32_t* m_call_sites;           /* 模块里指向它的调用点总数 */
    bool* m_has_calls;                /* 可达块里有直接调用 */

    /*
     * 内联链：每条由内联带进来的调用指令各记一条——它所在的那段函数体是沿着哪些函数展开出来的。
     * 链节点按需要分配、挂在 m_chains 上统一释放；m_call_chains 以调用指令的结果值为键给出它的链
     * （前端写的调用不在表里，链是空的）。内联 F 时，F 的函数体里克隆出来的每条调用，链 = {F} + 原来的链。
     * 要内联的函数已经在调用点的链里（或者就是调用方自己），就是「正在内联自身」，到此为止。
     */
    woort_HashMap m_call_chains;
    _Chain* m_chains;

} _Graph;

/*
 * 函数 f 的可达块里，从（块下标 *block、指令下标 *op）起第一条直接调用：返回被调函数，
 * 游标移到它的下一条指令。没有了返回 NULL。调用之间 *block 只会前进。
 */
static const woort_IRv2Function* _next_callee(
    const woort_IRv2Function* f,
    const bool* reach,
    uint32_t* block,
    uint32_t* op)
{
    const uint32_t count = (uint32_t)woort_vector_size(&f->m_blocks);
    for (uint32_t i = *block; i < count; ++i, *op = 0)
    {
        if (!reach[i])
            continue;

        const woort_IRv2Block* const b = _block_at(f, i);
        const uint32_t ops = (uint32_t)woort_vector_size(&b->m_ops);
        for (uint32_t k = *op; k < ops; ++k)
        {
            const woort_IRv2Op* const instruction = _op_at(b, k);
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

/*
 * 建调用图：每个函数可达块里的直接调用。统计每个函数被调用的次数，用 Tarjan 算法求强连通分量
 * （迭代实现）。分量按完成顺序编号，被调用的分量先完成，所以编号就是逆拓扑序。
 */
static bool _build_graph(_Graph* g, woort_IRv2Compiler* c)
{
    const uint32_t count = (uint32_t)woort_vector_size(&c->m_functions);

    typedef struct _Frame
    {
        uint32_t m_function;
        uint32_t m_block;      /* 游标：下一个要看的位置 */
        uint32_t m_op;

    } _Frame;

    memset(g, 0, sizeof(*g));
    g->m_compiler = c;
    g->m_count = count;

    g->m_scc = (uint32_t*)malloc(count * sizeof(uint32_t));
    g->m_call_sites = (uint32_t*)calloc(count, sizeof(uint32_t));
    g->m_has_calls = (bool*)calloc(count, 1);
    _map_init(&g->m_call_chains);
    g->m_chains = NULL;

    uint32_t* const index = (uint32_t*)calloc(count, sizeof(uint32_t));   /* 0 表示未访问 */
    uint32_t* const low = (uint32_t*)malloc(count * sizeof(uint32_t));
    uint8_t* const on_stack = (uint8_t*)calloc(count, 1);
    uint32_t* const stack = (uint32_t*)malloc(count * sizeof(uint32_t));
    _Frame* const frames = (_Frame*)malloc(count * sizeof(_Frame));
    bool** const reach = (bool**)calloc(count, sizeof(bool*));

    /* 可达位图：各函数的依次排在一块存储里；scratch 是遍历栈（总块数大小，对所有函数都够用） */
    size_t total_blocks = 1;
    for (uint32_t i = 0; i < count; ++i)
        total_blocks += woort_vector_size(&(*(woort_IRv2Function* const*)woort_vector_at(&c->m_functions, i))->m_blocks);

    bool* storage = (bool*)calloc(total_blocks, 1);
    bool* const storage_base = storage;
    const woort_IRv2Block** const scratch =
        (const woort_IRv2Block**)malloc(total_blocks * sizeof(woort_IRv2Block*));

    bool ok = g->m_scc != NULL && g->m_call_sites != NULL &&
        g->m_has_calls != NULL && index != NULL && low != NULL && on_stack != NULL &&
        stack != NULL && frames != NULL && reach != NULL &&
        storage != NULL && scratch != NULL;

    /* 各函数的可达块：算一次，建图期间函数体不变 */
    for (uint32_t i = 0; ok && i < count; ++i)
    {
        const woort_IRv2Function* const f =
            *(const woort_IRv2Function* const*)woort_vector_at(&c->m_functions, i);

        reach[i] = storage;
        storage += woort_vector_size(&f->m_blocks);
        (void)_mark_reachable((woort_IRv2Function*)f, reach[i], scratch);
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
                _Frame* const frame = &frames[depth - 1];
                const uint32_t a = frame->m_function;
                const woort_IRv2Function* const f =
                    *(const woort_IRv2Function* const*)woort_vector_at(&c->m_functions, a);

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

    }

    free(scratch);
    free(reach);
    free(storage_base);
    free(frames);
    free(stack);
    free(on_stack);
    free(low);
    free(index);
    return ok;
}

static void _destroy_graph(_Graph* g)
{
    free(g->m_scc);
    free(g->m_call_sites);
    free(g->m_has_calls);
    woort_hashmap_deinit(&g->m_call_chains);
    while (g->m_chains != NULL)
    {
        _Chain* const next = g->m_chains->m_next;
        free(g->m_chains);
        g->m_chains = next;
    }
}

/*
 * 这个调用点是不是正在内联自身：要内联的函数就是调用方自己，或者已经在调用点的链上
 * （这条调用是随那个函数的函数体一起被内联进来的）。
 */
static bool _inlining_self(const _Graph* g, const woort_IRv2Function* caller, const woort_IRv2Op* call,
    const woort_IRv2Function* callee)
{
    if (callee == caller)
        return true;

    for (const _Chain* chain = (const _Chain*)_map_get(&g->m_call_chains, call->m_result); chain != NULL;
         chain = chain->m_parent)
    {
        if (chain->m_function == callee)
            return true;
    }

    return false;
}

/*
 * 调用点所在的那段函数体正被 inlined 内联进调用方：克隆出来的调用（结果是 result）的链 = {inlined} + 原来的链。
 * 原来的链是这条调用在被调方里的链，为空时（前端写的调用）新链只有 inlined 一节。OOM 返回 false。
 */
static bool _extend_chain(_Graph* g, const woort_IRv2Op* call, const woort_IRv2Function* inlined,
    const woort_IRv2Value* result)
{
    _Chain* const chain = (_Chain*)malloc(sizeof(_Chain));
    if (chain == NULL)
        return false;

    chain->m_function = inlined;
    chain->m_parent = (_Chain*)_map_get(&g->m_call_chains, call->m_result);
    chain->m_next = g->m_chains;
    g->m_chains = chain;

    return _map_put(&g->m_call_chains, result, chain);
}

static void _clear_graph(_Graph* g)
{
    g->m_count = 0;
    g->m_scc = NULL;
    g->m_call_sites = NULL;
    g->m_has_calls = NULL;
}

/*
 * 调用点是否在自然循环里：有回边 u → h（h 支配 u），并且调用点所在的块在 h 到 u 的环上
 * （h 支配它、它支配 u）。order / rpo / idom 是块数大小的缓冲区。
 */
static bool _in_loop(
    const woort_IRv2Function* f,
    const bool* reach,
    uint32_t block,
    uint32_t* order,
    uint32_t* rpo,
    int32_t* idom)
{

    const uint32_t reachable = _reverse_postorder(f, reach, order, rpo);

    /* OOM：这里只用来算挡位 2 的循环加成，当作不在循环里 */
    if (reachable == UINT32_MAX || !_dominators(f, order, rpo, reachable, idom))
        return false;

    for (uint32_t rank = 0; rank < reachable; ++rank)
    {
        const woort_IRv2Block* const b = _block_at(f, order[rank]);
        for (uint32_t n = 0;; ++n)
        {
            const woort_IRv2Block* const target = _successor(b, n);
            if (target == NULL)
                break;

            /* 回边 u → h；调用点所在的块在 h 到 u 的环上 */
            const uint32_t h = target->m_index;
            const uint32_t u = b->m_index;
            if (_dominates(idom, h, u) && _dominates(idom, h, block) && _dominates(idom, block, u))
                return true;
        }
    }

    return false;
}

/* ========================================================================
 * 内联决策
 * ======================================================================== */

/* 一个调用点的实参里有没有展开值 */
static bool _has_spread_arg(const woort_IRv2Op* call)
{
    for (uint32_t i = 0; i < call->m_argc; ++i)
    {
        if (_is_spread(call->m_args[i]))
            return true;
    }

    return false;
}

/* 一个调用点的实参里有没有常量 */
static bool _has_const_arg(const woort_IRv2Op* call)
{
    for (uint32_t i = 0; i < call->m_argc; ++i)
    {
        if (_woort_IRv2_root(call->m_args[i])->m_kind == WOORT_IRv2_VALUE_CONST)
            return true;
    }

    return false;
}

/*
 * 这个调用点要不要内联。硬门禁对任何挡位都成立：正在内联自身、变参被调方、带捕获的被调方、
 * 实参里有展开值、内联后调用方过大。然后看标注与挡位：
 *   - ALWAYS：内联；NEVER：不内联；
 *   - MARKED：挡位 1、2 下内联；
 *   - 没有标注：只有挡位 2 下按成本模型决定。
 */
static bool _decide(
    const _Graph* g,
    const woort_IRv2Function* caller,
    const woort_IRv2Op* call,
    const woort_IRv2Function* callee,
    const _Size* caller_size,
    const _Size* callee_size,
    uint32_t callee_peak,
    uint32_t callee_consts,
    uint32_t callee_window,
    uint32_t caller_peak,
    uint32_t caller_consts,
    uint32_t caller_window,
    bool in_loop,
    uint32_t original_ops)
{
    const uint32_t c = callee->m_index;
    const int level = g_woort_settings.m_optimize_inline_call;

    /*
     * 硬门禁，对任何挡位、任何标注都成立。
     * 正在内联自身时停止：被调方就是调用方，或者这条调用是随被调方自己的函数体一起被内联进来的
     * （_inlining_self）——再内联就又是同一个函数体，只会一直展开到膨胀上限。
     * 自递归与互递归的函数因此各展开一层：main → down 展开，展开出来的 down 里的 down 不再展开；
     * even → odd 展开，odd 里的 even 不再展开。调用方自己写的调用不在任何链上，同一个被调方调两次两次都展开。
     */
    if (_inlining_self(g, caller, call, callee))
        return false;

    if (callee->m_variadic || callee->m_captured_count != 0 || _has_spread_arg(call))
        return false;

    const bool single = callee_size->m_single_block;
    const uint32_t new_ops = caller_size->m_ops - 1u + callee_size->m_ops + (single ? 0u : 1u);
    const uint32_t new_blocks = caller_size->m_blocks - 1u + (callee_size->m_blocks - 1u) + (single ? 0u : 1u);

    if (new_ops > _INLINED_OP_LIMIT || new_blocks > _INLINED_BLOCK_LIMIT)
        return false;

    switch (callee->m_inline)
    {
    case WOORT_IRv2_INLINE_NEVER:
        return false;

    case WOORT_IRv2_INLINE_ALWAYS:
        return true;

    case WOORT_IRv2_INLINE_MARKED:
        return level >= WOORT_SETTING_INLINE_CALL_MARKED;

    default:
        break;
    }

    if (level < WOORT_SETTING_INLINE_CALL_HEURISTIC)
        return false;

    if (callee_size->m_has_once || callee_size->m_has_debugtrap)
        return false;

    /* 调用方增长预算 */
    const uint32_t budget = original_ops * _GROWTH_NUMERATOR > _GROWTH_FLOOR_OPS
        ? original_ops * _GROWTH_NUMERATOR
        : _GROWTH_FLOOR_OPS;

    if (new_ops > budget || new_blocks > _GROWTH_MAX_BLOCKS)
        return false;

    /* 栈槽预算：不让内联把调用方的帧推过 S8 的边界 */
    const uint64_t slots = (uint64_t)caller->m_captured_count + caller_peak + caller_consts +
        callee_peak + callee_consts + (caller_window > callee_window ? caller_window : callee_window);

    if (slots > _SLOT_BUDGET)
        return false;

    /* 成本 / 收益 */
    const bool leaf = !callee_size->m_has_call;

    if (leaf && callee_size->m_ops <= _TINY_LEAF_OPS && callee_size->m_blocks <= _TINY_LEAF_BLOCKS)
        return true;

    if (g->m_call_sites[c] == 1 &&
        !callee->m_exported && callee != g->m_compiler->m_entry &&
        callee->m_closure_const == UINT32_MAX && !callee->m_used_as_template &&
        callee_size->m_ops <= _PRIVATE_OPS && callee_size->m_blocks <= _PRIVATE_BLOCKS)
    {
        return true;
    }

    uint32_t limit_ops = leaf ? _LEAF_OPS : _NONLEAF_OPS;
    uint32_t limit_blocks = leaf ? _LEAF_BLOCKS : _NONLEAF_BLOCKS;

    if (in_loop)
        limit_ops += _LOOP_BONUS_OPS;

    if (_has_const_arg(call) && (callee_size->m_has_cond_br || callee_size->m_has_div))
    {
        limit_ops += _CONST_BONUS_OPS;
        limit_blocks += _CONST_BONUS_BLOCKS;
    }

    return callee_size->m_ops <= limit_ops && callee_size->m_blocks <= limit_blocks;
}

/* ========================================================================
 * 克隆：把被调方的可达块复制进调用方
 * ======================================================================== */

typedef struct _Clone
{
    woort_IRv2Compiler* m_compiler;
    woort_IRv2Function* m_caller;
    const woort_IRv2Function* m_callee;

    /* 内联链（_Graph::m_call_chains）：克隆出来的调用要延链 */
    _Graph* m_graph;

    /* 调用点的实参：被调方的函数参数换成它们 */
    const woort_IRv2Value* const* m_args;

    /* 被调方的块 → 调用方里的克隆块（入口块是调用块自己） */
    woort_IRv2Block** m_blocks;
    /* 被调方的变量 → 调用方里的克隆变量 */
    woort_IRv2Variable** m_variables;
    /* 被调方的源码位置下标 → 调用方里的下标 */
    uint32_t* m_srclocs;

    /* 被调方的值 → 调用方里的值（指令的结果、块参数、展开值、别名） */
    woort_HashMap m_values;

    /* 多块时的接续块：被调方的返回值经它的第一个参数流到调用点之后 */
    woort_IRv2Block* m_continue;
    const woort_IRv2Value* m_return;     /* OPTIONAL：接续块的返回值参数 */

    /* 被调方入口块的指令拼进调用块时整体后移的量（调用点的位置） */
    uint32_t m_entry_offset;

} _Clone;

/* 块参数的类型：types 是块参数个数大小的缓冲区 */
static void _param_types(const woort_IRv2Block* b, woort_IRv2Type* types)
{
    for (size_t i = 0; i < woort_vector_size(&b->m_params); ++i)
        types[i] = (*(const woort_IRv2Value* const*)woort_vector_at(&b->m_params, i))->m_type;
}

/* 被调方的源码位置在调用方里的下标（去重；没有源码信息时原样） */
static uint32_t _map_srcloc(_Clone* k, uint32_t index)
{
    if (index == WOORT_SRCLOC_INVALID_INDEX)
        return index;

    assert(index < woort_vector_size(&k->m_callee->m_source_locations));

    if (k->m_srclocs[index] != WOORT_SRCLOC_INVALID_INDEX)
        return k->m_srclocs[index];

    const woort_SourceLocation* const location =
        (const woort_SourceLocation*)woort_vector_at(&k->m_callee->m_source_locations, index);

    uint32_t mapped = WOORT_SRCLOC_INVALID_INDEX;
    for (size_t i = 0; i < woort_vector_size(&k->m_caller->m_source_locations); ++i)
    {
        if (woort_SourceLocation_equal(location,
                (const woort_SourceLocation*)woort_vector_at(&k->m_caller->m_source_locations, i)))
        {
            mapped = (uint32_t)i;
            break;
        }
    }

    if (mapped == WOORT_SRCLOC_INVALID_INDEX &&
        woort_vector_push_back(&k->m_caller->m_source_locations, 1, location))
    {
        mapped = (uint32_t)(woort_vector_size(&k->m_caller->m_source_locations) - 1);
    }

    k->m_srclocs[index] = mapped;
    return mapped;
}

/*
 * 被调方的一次变量读取在调用方里对应的读取：读克隆变量，读取的时刻照原样换算——
 * 被调方的块与克隆块指令一一对应，只有入口块是拼进调用块的，它的指令整体后移了调用点的位置。
 * 读取时刻不能改成「使用它的那条指令」：前端常常先把几个变量都读出来再交叉写回，
 * 读取时刻一变，后面的写就成了读到的新值。
 */
static const woort_IRv2Value* _map_read(_Clone* k, const woort_IRv2Value* read)
{
    const woort_IRv2Value* mapped = (const woort_IRv2Value*)_map_get(&k->m_values, read);
    if (mapped != NULL)
        return mapped;

    const woort_IRv2Block* const where = read->m_def_block;
    assert(where != NULL && where->m_index < woort_vector_size(&k->m_callee->m_blocks));

    woort_IRv2Value* const copy = _woort_IRv2_new_value(k->m_caller, WOORT_IRv2_VALUE_VAR_REF, read->m_type);
    if (copy == NULL)
        return NULL;

    copy->m_extra = k->m_variables[((const woort_IRv2Variable*)read->m_extra)->m_index];
    copy->m_def_block = k->m_blocks[where->m_index];
    copy->m_def_op = where->m_index == 0 ? read->m_def_op + k->m_entry_offset : read->m_def_op;

    if (!_map_put(&k->m_values, read, copy))
        return NULL;

    return copy;
}

/*
 * 被调方的值 value 在调用方里对应的值。常量原样使用；函数参数换成实参；
 * 指令的结果、块参数、展开值、别名查表；变量读取换成对克隆变量的另一次读取，读取的时刻
 * 照原样换算（见 _map_read）。返回 NULL 表示 OOM。
 */
static const woort_IRv2Value* _mapped(_Clone* k, const woort_IRv2Value* value, const woort_IRv2Block* into)
{
    (void)into;

    switch (value->m_kind)
    {
    case WOORT_IRv2_VALUE_CONST:
        return value;

    case WOORT_IRv2_VALUE_PARAM:
        return k->m_args[value->m_index];

    case WOORT_IRv2_VALUE_VAR_REF:
        return _map_read(k, value);

    default:
        break;
    }

    const woort_IRv2Value* mapped = (const woort_IRv2Value*)_map_get(&k->m_values, value);
    if (mapped == NULL)
    {
        /* 别名：同一个根值换一个类型 */
        assert(value->m_kind == WOORT_IRv2_VALUE_ALIAS);

        const woort_IRv2Value* const root = _mapped(k, _woort_IRv2_root(value), into);
        if (root == NULL)
            return NULL;

        mapped = _woort_IRv2_new_alias(k->m_caller, root, value->m_type);
        if (mapped == NULL)
            return NULL;

        if (!_map_put(&k->m_values, value, mapped))
            return NULL;
    }

    return mapped;
}

/*
 * 第一遍：建克隆块，预建指令的结果与展开值。做完之后每个将被引用的值都已经在表里，
 * 第二遍填操作数时不必依赖块的排布顺序。
 * order / sources 按被调方的排布顺序记下克隆块与它们的源块下标（入口块除外），
 * *out_count 是它们的个数。
 */
static bool _clone_prepare(
    _Clone* k,
    const bool* reach,
    uint32_t* out_count,
    woort_IRv2Block*** out_order,
    uint32_t** out_sources)
{
    woort_IRv2Function* const caller = k->m_caller;
    const woort_IRv2Function* const callee = k->m_callee;

    _map_init(&k->m_values);

    const uint32_t block_count = (uint32_t)woort_vector_size(&callee->m_blocks);
    woort_IRv2Type* types = NULL;
    uint32_t max_params = 0;

    for (uint32_t i = 0; i < block_count; ++i)
    {
        const size_t params = woort_vector_size(&_block_at(callee, i)->m_params);
        if (params > max_params)
            max_params = (uint32_t)params;
    }

    if (max_params != 0)
    {
        types = (woort_IRv2Type*)malloc(max_params * sizeof(woort_IRv2Type));
        if (types == NULL)
            return false;
    }

    k->m_blocks = (woort_IRv2Block**)calloc(block_count, sizeof(woort_IRv2Block*));
    woort_IRv2Block** const order = (woort_IRv2Block**)calloc(block_count, sizeof(woort_IRv2Block*));
    uint32_t* const sources = (uint32_t*)calloc(block_count, sizeof(uint32_t));

    *out_count = 0;
    *out_order = NULL;
    *out_sources = NULL;

    bool ok = k->m_blocks != NULL && order != NULL && sources != NULL;

    /* 入口块之外的可达块各建一个克隆块，块参数的位置一一对应 */
    for (uint32_t i = 1; ok && i < block_count; ++i)
    {
        if (!reach[i])
            continue;

        const woort_IRv2Block* const source = _block_at(callee, i);
        _param_types(source, types);

        woort_IRv2Block* const copy =
            _woort_IRv2_new_block(caller, types, (uint32_t)woort_vector_size(&source->m_params));
        if (copy == NULL)
        {
            ok = false;
            break;
        }

        k->m_blocks[i] = copy;
        order[*out_count] = copy;
        sources[*out_count] = i;
        ++*out_count;

        for (size_t p = 0; ok && p < woort_vector_size(&source->m_params); ++p)
        {
            ok = _map_put(&k->m_values, *(const woort_IRv2Value* const*)woort_vector_at(&source->m_params, p),
                *(const woort_IRv2Value* const*)woort_vector_at(&copy->m_params, p));
        }
    }

    free(types);

    if (!ok)
    {
        free(order);
        free(sources);
        return false;
    }

    *out_order = order;
    *out_sources = sources;

    /* 变量：每个克隆一份（不带名字；调试变量模式下不内联） */
    if (callee->m_variable_count != 0)
    {
        k->m_variables = (woort_IRv2Variable**)calloc(callee->m_variable_count, sizeof(woort_IRv2Variable*));
        ok = k->m_variables != NULL;
    }

    for (woort_IRv2Variable* v = (woort_IRv2Variable*)woort_linklist_iter((woort_LinkList*)&callee->m_variable_pool);
         ok && v != NULL; v = (woort_IRv2Variable*)woort_linklist_next(v))
    {
        woort_IRv2Variable* const copy = _woort_IRv2_new_variable(caller, v->m_type);
        if (copy == NULL)
            ok = false;
        else
            k->m_variables[v->m_index] = copy;
    }

    /* 源码位置：先都记成「还没有」，用到时再去重登记 */
    if (ok)
    {
        const size_t srcloc_count = woort_vector_size(&callee->m_source_locations);
        k->m_srclocs = (uint32_t*)malloc((srcloc_count + 1) * sizeof(uint32_t));
        ok = k->m_srclocs != NULL;

        if (ok)
            for (size_t i = 0; i < srcloc_count; ++i)
                k->m_srclocs[i] = WOORT_SRCLOC_INVALID_INDEX;
    }

    /* 指令的结果与展开值 */
    for (uint32_t i = 0; ok && i < block_count; ++i)
    {
        if (!reach[i])
            continue;

        const woort_IRv2Block* const b = _block_at(callee, i);
        for (size_t p = 0; ok && p < woort_vector_size(&b->m_ops); ++p)
        {
            const woort_IRv2Op* const op = _op_at(b, p);

            if (op->m_result != NULL)
            {
                woort_IRv2Value* const copy = _woort_IRv2_new_value(caller, WOORT_IRv2_VALUE_RESULT, op->m_result->m_type);
                if (copy == NULL)
                    ok = false;
                else
                    ok = _map_put(&k->m_values, op->m_result, copy);
            }

            for (uint32_t a = 0; ok && a < op->m_argc; ++a)
            {
                const woort_IRv2Value* const spread = op->m_args[a];
                if (!_is_spread(spread) || _map_get(&k->m_values, spread) != NULL)
                    continue;

                woort_IRv2Value* const copy = _woort_IRv2_new_value(caller, spread->m_kind, spread->m_type);
                if (copy == NULL)
                {
                    ok = false;
                    break;
                }

                copy->m_index = spread->m_index;
                copy->m_flags = spread->m_flags & WOORT_IRV2_VALUE_SPREAD_BOXED;

                if (spread->m_kind == WOORT_IRv2_VALUE_SPREAD_STRUCT)
                {
                    /* 字段展开方式数组归展开值自己所有（随函数的值池释放） */
                    woort_IRv2SpreadFieldMode* field_modes = NULL;
                    if (spread->m_index != 0)
                    {
                        field_modes = (woort_IRv2SpreadFieldMode*)malloc(
                            (size_t)spread->m_index * sizeof(woort_IRv2SpreadFieldMode));
                        if (field_modes != NULL)
                            memcpy(field_modes, spread->m_extra,
                                (size_t)spread->m_index * sizeof(woort_IRv2SpreadFieldMode));
                    }

                    if (spread->m_index != 0 && field_modes == NULL)
                    {
                        ok = false;
                        break;
                    }

                    copy->m_extra = field_modes;
                }
                else if (spread->m_kind == WOORT_IRv2_VALUE_SPREAD_REST && spread->m_extra != NULL)
                {
                    /* 元素个数的值：定义点是消费这条展开的指令 */
                    woort_IRv2Value* const count = _woort_IRv2_new_value(caller, WOORT_IRv2_VALUE_RESULT, WOORT_IRv2_TYPE_INT);
                    if (count == NULL)
                    {
                        ok = false;
                        break;
                    }

                    copy->m_extra = count;
                    ok = _map_put(&k->m_values, (const woort_IRv2Value*)spread->m_extra, count);
                }

                if (ok)
                    ok = _map_put(&k->m_values, spread, copy);
            }
        }
    }

    if (!ok)
    {
        /* 已经建好的克隆块留在 order 里（*out_count 个），与表一起由 _inline_call 放掉 */
        return false;
    }

    return true;
}

/*
 * 把 source 的指令 [begin, end) 克隆追加到 to。操作数逐个映射；指令的种类、类型参数、
 * 谓词、立即数、静态槽、被调函数原样。返回 false 表示 OOM。
 */
static bool _clone_ops(_Clone* k, const woort_IRv2Block* source, uint32_t begin, uint32_t end, woort_IRv2Block* to)
{
    woort_IRv2Function* const caller = k->m_caller;

    for (uint32_t i = begin; i < end; ++i)
    {
        const woort_IRv2Op* const op = _op_at(source, i);

        /*
         * 先在副本上映射操作数，再追加到块里：映射变量读取时要在块里重新读一次，
         * 读的时刻就是这条指令的下标，追加之后块里的指令数已经是下标加一了。
         */
        woort_IRv2Op copy = *op;
        copy.m_srcloc = _map_srcloc(k, op->m_srcloc);
        copy.m_args = NULL;
        copy.m_args2 = NULL;
        copy.m_prev_consumer = UINT32_MAX;
        copy.m_prev_effect = UINT32_MAX;

        const uint32_t position = (uint32_t)woort_vector_size(&to->m_ops);

        /* 结果 */
        if (op->m_result != NULL)
        {
            woort_IRv2Value* const result = (woort_IRv2Value*)_map_get(&k->m_values, op->m_result);
            assert(result != NULL);
            result->m_def_block = to;
            result->m_def_op = position;
            copy.m_result = result;
        }

        /* 值列表 */
        if (op->m_argc != 0)
        {
            const woort_IRv2Value** const args = (const woort_IRv2Value**)malloc(op->m_argc * sizeof(const woort_IRv2Value*));
            if (args == NULL)
                return false;

            copy.m_args = args;
            for (uint32_t a = 0; a < op->m_argc; ++a)
            {
                const woort_IRv2Value* const value = op->m_args[a];

                if (_is_spread(value))
                {
                    woort_IRv2Value* const spread = (woort_IRv2Value*)_map_get(&k->m_values, value);
                    assert(spread != NULL);

                    /* 展开的容器；运行期展开的定义点是这条指令 */
                    spread->m_a = _mapped(k, value->m_a, to);
                    if (spread->m_a == NULL)
                    {
                        _free_array(copy.m_args);
                        return false;
                    }

                    if (value->m_kind == WOORT_IRv2_VALUE_SPREAD_REST)
                    {
                        spread->m_def_block = to;
                        spread->m_def_op = position;

                        /* 元素个数的值按需创建（woort_IRv2_spread_count）：被调方没有请求过时克隆也没有 */
                        if (spread->m_extra != NULL)
                        {
                            ((woort_IRv2Value*)spread->m_extra)->m_def_block = to;
                            ((woort_IRv2Value*)spread->m_extra)->m_def_op = position;
                        }
                    }

                    args[a] = spread;
                }
                else
                {
                    args[a] = _mapped(k, value, to);
                    if (args[a] == NULL)
                    {
                        _free_array(copy.m_args);
                        return false;
                    }
                }
            }
        }

        /* 单个操作数 */
        if (op->m_a != NULL)
        {
            copy.m_a = _mapped(k, op->m_a, to);
            if (copy.m_a == NULL)
                {
                    _free_array(copy.m_args);
                    return false;
                }
        }

        if (op->m_b != NULL)
        {
            copy.m_b = _mapped(k, op->m_b, to);
            if (copy.m_b == NULL)
                {
                    _free_array(copy.m_args);
                    return false;
                }
        }

        if (op->m_c != NULL)
        {
            copy.m_c = _mapped(k, op->m_c, to);
            if (copy.m_c == NULL)
                {
                    _free_array(copy.m_args);
                    return false;
                }
        }

        /* 写变量：变量换成克隆的 */
        if (op->m_kind == WOORT_IRV2_OP_STORE_VAR)
            copy.m_aux = k->m_variables[((const woort_IRv2Variable*)op->m_aux)->m_index];

        /* 直接调用：克隆出来的那条记进内联链（它是随被调方的函数体进来的） */
        else if (op->m_kind == WOORT_IRV2_OP_CALL)
        {
            if (!_extend_chain(k->m_graph, op, k->m_callee, copy.m_result))
            {
                _free_array(copy.m_args);
                return false;
            }
        }

        /* once：目标块换成克隆的 */
        if (op->m_kind == WOORT_IRV2_OP_ONCE)
        {
            copy.m_target = k->m_blocks[((const woort_IRv2Block*)op->m_target)->m_index];

            /* 目标是入口块不会发生（入口块不能是跳转目标） */
            assert(copy.m_target != NULL);
        }

        void* storage;
        if (!woort_vector_emplace_back(&to->m_ops, 1, &storage))
            {
                _free_array(copy.m_args);
                return false;
            }

        *(woort_IRv2Op*)storage = copy;
    }

    /* 使用次数由调用方在改动之后统一重算（_recompute），这里不逐个登记 */
    (void)caller;
    return true;
}

/* 映射实参数组（count 为 0 时 *out 为 NULL） */
static bool _mapped_args(
    _Clone* k,
    const woort_IRv2Value* const* args,
    uint32_t count,
    woort_IRv2Block* into,
    const woort_IRv2Value* const** out)
{
    *out = NULL;
    if (count == 0)
        return true;

    const woort_IRv2Value** const copy = (const woort_IRv2Value**)malloc(count * sizeof(const woort_IRv2Value*));
    if (copy == NULL)
        return false;

    for (uint32_t i = 0; i < count; ++i)
    {
        copy[i] = _mapped(k, args[i], into);
        if (copy[i] == NULL)
        {
            free(copy);
            return false;
        }
    }

    *out = copy;
    return true;
}

/*
 * 克隆一个块的终结指令：跳转的目标换成克隆块（接续块不在被调方里，不会出现）；
 * 返回（RET）换成跳到接续块，返回值是接续块的参数。
 */
static bool _clone_terminator(_Clone* k, const woort_IRv2Block* source, woort_IRv2Block* to)
{
    const woort_IRv2Op* const term = &source->m_term;

    if (source->m_terminator == WOORT_IRv2_TERM_RET)
    {
        if (k->m_return != NULL)
        {
            const woort_IRv2Value* const value = _mapped(k, term->m_a, to);
            if (value != NULL && woort_IRv2_br(to, k->m_continue, &value, 1))
            {
                to->m_term.m_srcloc = _map_srcloc(k, term->m_srcloc);
                return true;
            }

            return false;
        }

        if (woort_IRv2_br(to, k->m_continue, NULL, 0))
        {
            to->m_term.m_srcloc = _map_srcloc(k, term->m_srcloc);
            return true;
        }

        return false;
    }

    const woort_IRv2Value* const* true_args = NULL;
    const woort_IRv2Value* const* false_args = NULL;
    if (!_mapped_args(k, term->m_args, term->m_argc, to, &true_args))
        return false;

    bool ok = false;
    if (source->m_terminator == WOORT_IRv2_TERM_BR)
    {
        woort_IRv2Block* const target = k->m_blocks[term->m_target->m_index];
        ok = woort_IRv2_br(to, target, true_args, term->m_argc);
    }
    else
    {

        if (_mapped_args(k, term->m_args2, term->m_argc2, to, &false_args))
        {
            woort_IRv2Block* const if_true = k->m_blocks[term->m_if_true->m_index];
            woort_IRv2Block* const if_false = k->m_blocks[term->m_if_false->m_index];

            const woort_IRv2Value* const cond = _mapped(k, term->m_a, to);
            ok = cond != NULL && woort_IRv2_cond_br(to, cond, if_true, true_args, term->m_argc,
                if_false, false_args, term->m_argc2);
        }
    }

    /* 公共接口把实参拷走，这里建的两份放掉 */
    _free_array(true_args);
    _free_array(false_args);

    if (ok)
        to->m_term.m_srcloc = _map_srcloc(k, term->m_srcloc);

    return ok;
}

/*
 * 把函数里「定义在 from 块、下标不小于 first」的值的定义点改到 to 块、下标加上 delta
 * （delta 可以为负）。指令的结果、运行期展开的定义点、变量读取的读取时刻都这样挪。
 */
static void _shift_definitions(
    const woort_IRv2Function* f,
    const woort_IRv2Block* from,
    uint32_t first,
    woort_IRv2Block* to,
    int32_t delta)
{
    for (woort_IRv2Value* v = (woort_IRv2Value*)woort_linklist_iter((woort_LinkList*)&f->m_values);
         v != NULL; v = (woort_IRv2Value*)woort_linklist_next(v))
    {
        if (v->m_def_block != from || v->m_def_op < first)
            continue;

        if (v->m_kind == WOORT_IRv2_VALUE_RESULT ||
            v->m_kind == WOORT_IRv2_VALUE_VAR_REF ||
            v->m_kind == WOORT_IRv2_VALUE_SPREAD_REST)
        {
            v->m_def_block = to;
            v->m_def_op = (uint32_t)((int32_t)v->m_def_op + delta);
        }
    }
}

/* 块的指令里有没有 once */
static bool _has_once(const woort_IRv2Block* b)
{
    for (size_t i = 0; i < woort_vector_size(&b->m_ops); ++i)
    {
        if (_op_at(b, i)->m_kind == WOORT_IRV2_OP_ONCE)
            return true;
    }

    return false;
}

/*
 * 放掉一个块：释放它持有的指令实参数组与向量。块本身的存储随函数的块池释放。
 * keep_args 非零时实参数组不释放（所有权已经转给别的块）。
 */
static void _dispose_block_contents(woort_IRv2Block* b, bool keep_args)
{
    if (!keep_args)
    {
        for (size_t i = 0; i < woort_vector_size(&b->m_ops); ++i)
        {
            woort_IRv2Op* const op = _op_at_mutable(b, i);
            _free_array(op->m_args);
            _free_array(op->m_args2);
        }

        _free_array(b->m_term.m_args);
        _free_array(b->m_term.m_args2);
    }

    woort_vector_deinit(&b->m_params);
    woort_vector_deinit(&b->m_ops);
}

/* ========================================================================
 * 使用次数与位置的重算
 * ======================================================================== */

/*
 * 一个操作数对常量的使用次数加一（count 非零）或减一（count 为零）。常量在函数之间共用，
 * 它的次数跟着指令走：指令被克隆、被删除、实参被移走时在这里加减。本函数的值由 _recompute
 * 按可达块重算，这里不管。
 *
 * 减到 0 就不再减，这个保护是必要的：化简把一个值改成指向常量的别名时不记账（被替换掉的值
 * 不是常量，没有来源可退），之后读它的指令再被删除，就会在这里退一次从未记过的使用，账面偏低。
 * _recount_constants 最后按实际引用重算，偏低由此修正；若没有这里的保护，账面会下溢。
 */
static void _touch_operand(const woort_IRv2Value* value, bool count)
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
 * 本函数的值在 _recompute 里按可达块重算，这里不管。
 */
static bool _touch_operands(const woort_IRv2Op* op, woort_IRv2Terminator terminator, bool count, woort_Vector* operands)
{
    woort_vector_clear(operands);
    if (!_woort_IRv2_operands(op, terminator, operands))
        return false;

    for (size_t n = 0; n < woort_vector_size(operands); ++n)
    {
        woort_IRv2Value* const root =
            (woort_IRv2Value*)*(const woort_IRv2Value* const*)woort_vector_at(operands, n);

        _touch_operand(root, count);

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
 * 常量在函数之间共用，它的次数不走这里：指令的克隆与删除在 _touch_operands 里加减，
 * 操作数改成指向常量（折叠、传播、削减参数、调用的结果）时由改指向的地方把使用次数转过去。
 * 不可达块不在这里删（见 _remove_unreachable），但它们的使用不计。
 */
static bool _recompute(const woort_IRv2Function* f, const bool* reach)
{
    /* 块的下标 */
    for (size_t i = 0; i < woort_vector_size(&f->m_blocks); ++i)
        (*(woort_IRv2Block* const*)woort_vector_at(&f->m_blocks, i))->m_index = (uint32_t)i;

    for (woort_IRv2Value* v = (woort_IRv2Value*)woort_linklist_iter((woort_LinkList*)&f->m_values);
         v != NULL; v = (woort_IRv2Value*)woort_linklist_next(v))
    {
        v->m_use_count = 0;
        v->m_cond_use_count = 0;
    }

    woort_Vector operands;
    woort_vector_init(&operands, sizeof(const woort_IRv2Value*));

    bool ok = true;
    const uint32_t count = (uint32_t)woort_vector_size(&f->m_blocks);
    for (uint32_t i = 0; ok && i < count; ++i)
    {
        woort_IRv2Block* const b = _block_at(f, i);
        const uint32_t ops = (uint32_t)woort_vector_size(&b->m_ops);

        b->m_last_consumer = UINT32_MAX;
        b->m_last_effect = UINT32_MAX;

        for (uint32_t k = 0; ok && k <= ops; ++k)
        {
            const bool terminator = k == ops;
            woort_IRv2Op* const op = terminator ? &b->m_term : _op_at_mutable(b, k);

            if (!terminator)
            {
                op->m_prev_consumer = b->m_last_consumer;
                op->m_prev_effect = b->m_last_effect;

                if (_woort_IRv2_is_consumer(op->m_kind))
                    b->m_last_consumer = k;
                if (_woort_IRv2_is_barrier(op->m_kind))
                    b->m_last_effect = k;
            }

            if (!reach[i])
                continue;

            woort_vector_clear(&operands);
            ok = _woort_IRv2_operands(op, terminator ? b->m_terminator : WOORT_IRv2_TERM_NONE, &operands);

            for (size_t n = 0; ok && n < woort_vector_size(&operands); ++n)
            {
                woort_IRv2Value* const root =
                    (woort_IRv2Value*)*(const woort_IRv2Value* const*)woort_vector_at(&operands, n);

                if (root->m_function == NULL)
                    continue;

                ++root->m_use_count;

                /* 条件跳转的条件：第一个操作数 */
                if (terminator && b->m_terminator == WOORT_IRv2_TERM_COND_BR && n == 0)
                    ++root->m_cond_use_count;
            }
        }
    }

    woort_vector_deinit(&operands);
    return ok;
}

/*
 * 一个块里的指令（含终结指令）引用常量的次数：count 为真时加到常量身上，为假时退掉。
 * 终结指令两条边上的实参都算。
 */
static bool _recount_block(const woort_IRv2Block* b, bool count, woort_Vector* operands)
{
    const uint32_t ops = (uint32_t)woort_vector_size(&b->m_ops);
    bool ok = true;

    for (uint32_t k = 0; ok && k <= ops; ++k)
    {
        const bool terminator = k == ops;

        /* 没有终结指令的块（不可达的块可以没有） */
        if (terminator && b->m_terminator == WOORT_IRv2_TERM_NONE)
            break;

        const woort_IRv2Op* const op = terminator ? &b->m_term : _op_at(b, k);

        woort_vector_clear(operands);
        ok = _woort_IRv2_operands(op, terminator ? b->m_terminator : WOORT_IRv2_TERM_NONE, operands);

        for (size_t n = 0; ok && n < woort_vector_size(operands); ++n)
        {
            woort_IRv2Value* const root =
                (woort_IRv2Value*)*(const woort_IRv2Value* const*)woort_vector_at(operands, n);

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
 * 常量的使用次数统一重算。常量在函数之间共用一份计数，克隆与删除指令时在 _touch_operands 里加减，
 * 但化简把操作数改成指向常量（折叠、传播、削减参数）时，那些使用没有来源可加——被替换掉的值不是常量。
 * 所以所有函数处理完之后按实际引用重算一遍：先把块列表里（含不可达块）的指令记在常量身上的使用退掉
 * ——每条还在的指令克隆或构建时都记过一次——再按可达块里的指令加回来。不可达块里的使用由此去掉，
 * 它们不会再被发射。本函数的值不在其列：每个函数的 _recompute 只管自己的。
 *
 * 这里能修正的只有偏低的账面：中途少记的使用让计数低于块列表里的实际引用数，退到 0 就停
 * （_touch_operand 的保护），再加回实际引用数。账面若偏高，退完还剩多出来的那部分，这里修正不了。
 */
static bool _recount_constants(const woort_IRv2Compiler* c, bool* reach, const woort_IRv2Block** scratch)
{
    const size_t count = woort_vector_size(&c->m_functions);
    woort_Vector operands;
    woort_vector_init(&operands, sizeof(const woort_IRv2Value*));
    bool ok = true;

    /* 退掉块列表里的指令记在常量身上的使用 */
    for (size_t fi = 0; ok && fi < count; ++fi)
    {
        woort_IRv2Function* const f = *(woort_IRv2Function* const*)woort_vector_at(&c->m_functions, fi);
        for (size_t i = 0; ok && i < woort_vector_size(&f->m_blocks); ++i)
            ok = _recount_block(_block_at(f, (uint32_t)i), false, &operands);
    }

    /* 按可达块加回来 */
    for (size_t fi = 0; ok && fi < count; ++fi)
    {
        woort_IRv2Function* const f = *(woort_IRv2Function* const*)woort_vector_at(&c->m_functions, fi);
        (void)_mark_reachable(f, reach, scratch);
        for (size_t i = 0; ok && i < woort_vector_size(&f->m_blocks); ++i)
        {
            if (reach[i])
                ok = _recount_block(_block_at(f, (uint32_t)i), true, &operands);
        }
    }

    woort_vector_deinit(&operands);
    return ok;
}

/* ========================================================================
 * 内联一个调用点
 * ======================================================================== */

/*
 * 把 call_block 里第 position 条指令（一次直接调用）换成 callee 的函数体。
 * callee_size 与 reach 是 callee 当前的规模与可达块（调用方已经算好）。返回 false 表示 OOM。
 *
 * 单块的被调方（一个可达块、以 RET 结尾）直接拼进调用块：
 *
 *   B: … ; r = call f(a) ; …（读取在调用点之后）      B: … ; f 的指令 ; …（读取往后挪）
 *
 * 调用的结果改成指向返回值的别名，不新增块。
 *
 * 多块时把调用块切开：
 *
 *   B: … ; r = call f(a) ; … ; 终结          B: … ; f 的入口块指令 ; f 入口块的终结
 *                                             f 的其余可达块（按原相对顺序）
 *                                             C: … ; 终结          （接续块，r 是它的参数）
 *
 * 被调方的每个 RET 跳到接续块 C，返回值是那条边上的实参；调用的结果改成指向 C 的参数的别名。
 */
static bool _inline_call(
    _Graph* g,
    woort_IRv2Function* caller,
    woort_IRv2Block* call_block,
    uint32_t position,
    const woort_IRv2Function* callee,
    const _Size* callee_size,
    const bool* reach)
{
    woort_IRv2Compiler* const c = caller->m_compiler;
    woort_IRv2Op* const call = _op_at_mutable(call_block, position);
    woort_IRv2Value* const result = call->m_result;
    const uint32_t old_size = (uint32_t)woort_vector_size(&call_block->m_ops);

    const bool single = callee_size->m_single_block;
    const bool returns = result->m_use_count != 0 && result->m_type != WOORT_IRv2_TYPE_VOID;

    _Clone k;
    memset(&k, 0, sizeof(k));
    k.m_compiler = c;
    k.m_caller = caller;
    k.m_callee = callee;
    k.m_graph = g;

    /* 调用的实参数组：被调方的函数参数换成它们，克隆期间归这里所有，最后放掉 */
    const woort_IRv2Value* const* const call_args = call->m_args;
    k.m_args = call_args;

    woort_Vector operands;
    woort_vector_init(&operands, sizeof(const woort_IRv2Value*));

    uint32_t clone_count = 0;
    woort_IRv2Block** order = NULL;      /* 克隆块，按被调方的排布顺序 */
    uint32_t* sources = NULL;            /* 它们的源块下标 */
    bool ok = _clone_prepare(&k, reach, &clone_count, &order, &sources);

    const woort_IRv2Block* const entry = _block_at(callee, 0);
    const uint32_t entry_ops = (uint32_t)woort_vector_size(&entry->m_ops);
    const uint32_t tail = old_size - position - 1;
    woort_IRv2Op saved_term;
    woort_IRv2Terminator saved_terminator = WOORT_IRv2_TERM_NONE;

    if (ok)
    {
        /* 接续块：返回值有人要时带一个参数 */
        if (!single)
        {
            woort_IRv2Type return_type = callee->m_return_type;
            k.m_continue = _woort_IRv2_new_block(caller, returns ? &return_type : NULL, returns ? 1u : 0u);
            if (k.m_continue == NULL)
                ok = false;
            else if (returns)
                k.m_return = *(const woort_IRv2Value* const*)woort_vector_at(&k.m_continue->m_params, 0);
        }

        /* 调用的实参不再使用（数组留着，克隆还要读） */
        if (ok)
            ok = _touch_operands(call, WOORT_IRv2_TERM_NONE, false, &operands);

        call->m_args = NULL;
        call->m_argc = 0;
    }

    /*
     * 切开调用块。两种情况都先把后半段（调用点之后的指令）拿出去，再把块截到调用点、去掉终结指令：
     *   - 多块：后半段成为接续块的内容，它的终结指令也是接续块的；
     *   - 单块：后半段先放进临时数组，入口块的指令克隆进来之后再接回去。
     * 调用块先去掉终结指令，克隆入口块的指令时才能在里面重新读变量。
     */
    woort_IRv2Op* saved_tail = NULL;    /* OPTIONAL：单块时后半段的临时数组 */
    const uint32_t single_shift = entry_ops - 1u;

    if (ok && !single)
    {
        woort_IRv2Block* const cont = k.m_continue;

        if (tail != 0 && !woort_vector_resize(&cont->m_ops, tail))
            ok = false;

        if (ok)
        {
            if (tail != 0)
                memcpy(cont->m_ops.m_data, _op_at(call_block, position + 1), tail * sizeof(woort_IRv2Op));

            cont->m_terminator = call_block->m_terminator;
            cont->m_term = call_block->m_term;
        }
    }
    else if (ok && tail != 0)
    {
        saved_tail = (woort_IRv2Op*)malloc(tail * sizeof(woort_IRv2Op));
        if (saved_tail == NULL)
            ok = false;
        else
            memcpy(saved_tail, _op_at(call_block, position + 1), tail * sizeof(woort_IRv2Op));
    }

    if (ok)
    {
        saved_term = call_block->m_term;
        saved_terminator = call_block->m_terminator;

        /* 去掉终结指令，截到调用点（调用指令一并去掉） */
        call_block->m_terminator = WOORT_IRv2_TERM_NONE;
        memset(&call_block->m_term, 0, sizeof(call_block->m_term));

        if (!woort_vector_resize(&call_block->m_ops, position))
            ok = false;
    }

    /*
     * 后半段的定义点与读取位置：单块时挪了 entry_ops - 1 格，多块时挪进接续块、下标减 position + 1。
     * 必须在克隆之前做：克隆进调用块的值定义在 entry_ops 段里，不能再被平移。
     */
    if (ok)
    {
        if (single)
        {
            if (tail != 0)
                _shift_definitions(caller, call_block, position + 1u, call_block, (int32_t)single_shift);
        }
        else
        {
            _shift_definitions(caller, call_block, position + 1u, k.m_continue, -(int32_t)(position + 1u));
        }
    }

    /* 入口块的指令接在调用块后面（单块时终结指令不变，多块时换成入口块的） */
    if (ok)
        k.m_blocks[0] = call_block;
    k.m_entry_offset = position;

    if (ok)
        ok = _clone_ops(&k, entry, 0, entry_ops, call_block);

    /*
     * 单块：调用的结果改成指向返回值的别名。返回值就是被调方 RET 的那个值映射过来的样子，
     * 在调用块的这一段末尾可用。要在终结指令恢复之前做：映射时可能在块里重新读变量。
     */
    if (ok && single && returns)
    {
        const woort_IRv2Value* const value = _mapped(&k, entry->m_term.m_a, call_block);
        ok = value != NULL;

        if (ok)
        {
            result->m_kind = WOORT_IRv2_VALUE_ALIAS;
            result->m_alias = _woort_IRv2_root(value);
            result->m_def_block = NULL;
            result->m_def_op = 0;
        }
    }

    /* 单块：后半段接回去，终结指令恢复 */
    if (ok && single)
    {
        if (tail != 0)
        {
            if (!woort_vector_resize(&call_block->m_ops, position + entry_ops + tail))
                ok = false;
            else
                memcpy(_op_at_mutable(call_block, position + entry_ops), saved_tail, tail * sizeof(woort_IRv2Op));
        }

        call_block->m_term = saved_term;
        call_block->m_terminator = saved_terminator;
    }
    else if (ok)
    {
        ok = _clone_terminator(&k, entry, call_block);
    }

    _free_array(saved_tail);

    /* 其余可达块：指令与终结指令 */
    for (uint32_t i = 0; ok && i < clone_count; ++i)
    {
        const woort_IRv2Block* const source = _block_at(callee, sources[i]);
        ok = _clone_ops(&k, source, 0, (uint32_t)woort_vector_size(&source->m_ops), order[i]) &&
            _clone_terminator(&k, source, order[i]);
    }

    /* 块列表：调用块之后依次是克隆块、接续块 */
    if (ok && !single)
    {
        size_t place = _block_index(caller, call_block) + 1;
        for (uint32_t i = 0; ok && i < clone_count; ++i)
            ok = woort_vector_insert(&caller->m_blocks, place++, &order[i]);

        if (ok)
            ok = woort_vector_insert(&caller->m_blocks, place, &k.m_continue);
    }

    /*
     * 多块：调用的结果改成指向接续块参数的别名。接续块被调用块支配，原来能用调用结果的地方
     * 都在它的后面。单块的情况在上面克隆入口块时已经处理。
     */
    if (ok && returns && !single)
    {
        result->m_kind = WOORT_IRv2_VALUE_ALIAS;
        result->m_alias = _woort_IRv2_root(k.m_return);
        result->m_def_block = NULL;
        result->m_def_op = 0;
    }

    /*
     * 克隆出来的指令对常量的使用记上（本函数的值在 _recompute 里重算）。
     * 接续块里搬过来的后半段是调用方自己的指令，不算；终结指令是经公共接口建的，接口已经登记过使用。
     */
    if (ok)
    {
        for (uint32_t p = position; ok && p < position + entry_ops; ++p)
            ok = _touch_operands(_op_at(call_block, p), WOORT_IRv2_TERM_NONE, true, &operands);

        for (uint32_t i = 0; ok && i < clone_count; ++i)
        {
            const woort_IRv2Block* const b = order[i];
            const uint32_t ops = (uint32_t)woort_vector_size(&b->m_ops);
            for (uint32_t p = 0; ok && p < ops; ++p)
                ok = _touch_operands(_op_at(b, p), WOORT_IRv2_TERM_NONE, true, &operands);
        }
    }

    /* 失败：没有排进块列表的克隆块要放掉它们的向量（指令的实参数组一并释放） */
    if (!ok)
    {
        bool placed_continue = false;
        for (size_t i = 0; i < woort_vector_size(&caller->m_blocks); ++i)
            placed_continue = placed_continue || _block_at(caller, (uint32_t)i) == k.m_continue;

        for (uint32_t i = 0; order != NULL && i < clone_count; ++i)
        {
            bool placed = false;
            for (size_t b = 0; b < woort_vector_size(&caller->m_blocks); ++b)
                placed = placed || _block_at(caller, (uint32_t)b) == order[i];

            if (!placed)
                _dispose_block_contents(order[i], false);
        }

        if (k.m_continue != NULL && !placed_continue)
            _dispose_block_contents(k.m_continue, false);
    }

    _free_array(call_args);
    free(sources);
    free(order);
    free(k.m_blocks);
    free(k.m_variables);
    free(k.m_srclocs);
    woort_hashmap_deinit(&k.m_values);
    woort_vector_deinit(&operands);

    if (ok)
        caller->m_inlined = true;

    return ok;
}

/* ========================================================================
 * 结构改动：删块、删指令、挪块
 * ======================================================================== */

/*
 * 块里定义的值（指令的结果、变量读取、运行期展开）作废：它们所在的块要从块列表里拿掉了，
 * 定义点不能再指向它。变量读取改成指向 NIL 常量的别名——lowering 按变量读取的定义点找所在的块，
 * 不再有人读这些值，别名只是让它有个合法的样子。
 */
static void _detach_values(woort_IRv2Function* f, const woort_IRv2Block* block)
{
    const woort_IRv2Value* const nil = woort_IRv2_const_nil(f->m_compiler);

    for (woort_IRv2Value* v = (woort_IRv2Value*)woort_linklist_iter((woort_LinkList*)&f->m_values);
         v != NULL; v = (woort_IRv2Value*)woort_linklist_next(v))
    {
        if (v->m_def_block != block)
            continue;

        v->m_def_block = NULL;
        v->m_def_op = 0;
        v->m_extra = NULL;

        if (v->m_kind == WOORT_IRv2_VALUE_VAR_REF)
        {
            v->m_kind = WOORT_IRv2_VALUE_ALIAS;
            v->m_alias = nil;
        }
    }
}

/*
 * 从块列表里拿掉不可达的块。调用方先把 reach 算好（按块的下标）。块里的指令对常量的使用随之退掉；
 * 指令引用的本函数的值留在值池里，没有人再读它们。
 * 先按指针收集要删的块再删：删掉一个块，后面的块下标就变了，reach 不能再按下标用。
 */
static bool _remove_unreachable(woort_IRv2Function* f, const bool* reach, woort_Vector* operands)
{
    const uint32_t blocks = (uint32_t)woort_vector_size(&f->m_blocks);
    woort_IRv2Block** const dead = (woort_IRv2Block**)malloc((blocks + 1) * sizeof(woort_IRv2Block*));
    if (dead == NULL)
        return false;

    uint32_t dead_count = 0;
    for (uint32_t i = 0; i < blocks; ++i)
    {
        woort_IRv2Block* const b = _block_at(f, i);
        if (!reach[b->m_index])
            dead[dead_count++] = b;
    }

    bool ok = true;
    for (uint32_t d = 0; ok && d < dead_count; ++d)
    {
        woort_IRv2Block* const b = dead[d];

        /* 在块列表里的位置 */
        size_t i = 0;
        while (i < woort_vector_size(&f->m_blocks) && _block_at(f, (uint32_t)i) != b)
            ++i;

        const uint32_t ops = (uint32_t)woort_vector_size(&b->m_ops);
        for (uint32_t k = 0; ok && k <= ops; ++k)
        {
            const bool terminator = k == ops;
            if (terminator && b->m_terminator == WOORT_IRv2_TERM_NONE)
                continue;

            ok = _touch_operands(terminator ? &b->m_term : _op_at(b, k),
                terminator ? b->m_terminator : WOORT_IRv2_TERM_NONE, false, operands);
        }

        _detach_values(f, b);
        _dispose_block_contents(b, false);
        ok = woort_vector_erase_at(&f->m_blocks, i);

        /* 后面的块下标都变了 */
        for (size_t j = i; ok && j < woort_vector_size(&f->m_blocks); ++j)
            _block_at(f, (uint32_t)j)->m_index = (uint32_t)j;
    }

    free(dead);
    return ok;
}

/*
 * 压缩块里要删掉的指令（delete_flags 按指令下标）。留下的指令挪到前面，
 * 本块里的定义点与读取时刻按前面的删除数往前挪，被删指令对操作数的使用退掉。
 */
static bool _erase_ops(const woort_IRv2Function* f, woort_IRv2Block* b, const uint8_t* delete_flags, woort_Vector* operands)
{
    const uint32_t count = (uint32_t)woort_vector_size(&b->m_ops);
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

        woort_IRv2Op* const op = _op_at_mutable(b, i);
        if (delete_flags[i] == 0)
            continue;

        ok = _touch_operands(op, WOORT_IRv2_TERM_NONE, false, operands);
        _free_array(op->m_args);
        _free_array(op->m_args2);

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

            *_op_at_mutable(b, i - before[i]) = *_op_at(b, i);
        }

        ok = woort_vector_resize(&b->m_ops, count - deleted);

        /* 定义点与读取时刻 */
        for (woort_IRv2Value* v = (woort_IRv2Value*)woort_linklist_iter((woort_LinkList*)&f->m_values);
             v != NULL; v = (woort_IRv2Value*)woort_linklist_next(v))
        {
            if (v->m_def_block != b ||
                (v->m_kind != WOORT_IRv2_VALUE_RESULT &&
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
static bool _merge_block(woort_IRv2Function* f, uint32_t a_index, uint32_t b_index, woort_Vector* operands)
{
    woort_IRv2Block* const a = _block_at(f, a_index);
    woort_IRv2Block* const b = _block_at(f, b_index);

    const uint32_t base = (uint32_t)woort_vector_size(&a->m_ops);
    const uint32_t count = (uint32_t)woort_vector_size(&b->m_ops);

    /* a 的跳转没有实参（b 没有参数），但终结指令的条件这类字段一起清掉 */
    bool ok = _touch_operands(&a->m_term, a->m_terminator, false, operands);
    _free_array(a->m_term.m_args);
    _free_array(a->m_term.m_args2);

    if (ok && !woort_vector_resize(&a->m_ops, base + count))
        ok = false;

    if (ok)
    {
        /* b 是空块时没有指令要搬（也不能取 a 末尾那个还不存在的元素） */
        if (count != 0)
            memcpy(_op_at_mutable(a, base), b->m_ops.m_data, count * sizeof(woort_IRv2Op));

        a->m_terminator = b->m_terminator;
        a->m_term = b->m_term;

        /* 指令与终结指令的所有权转给了 a：b 的向量直接放掉，不再释放实参数组 */
        _dispose_block_contents(b, true);

        ok = woort_vector_erase_at(&f->m_blocks, b_index);
    }

    /* b 里的定义点与读取时刻挪到 a */
    if (ok)
        _shift_definitions(f, b, 0, a, (int32_t)base);

    for (size_t j = b_index; ok && j < woort_vector_size(&f->m_blocks); ++j)
        _block_at(f, (uint32_t)j)->m_index = (uint32_t)j;

    return ok;
}

/* ========================================================================
 * 化简
 * ======================================================================== */

/* 块里 position 之前（不含）对变量 v 的最后一次写 */
static const woort_IRv2Op* _last_store(const woort_IRv2Block* b, const woort_IRv2Variable* v, uint32_t position)
{
    const uint32_t end = position < woort_vector_size(&b->m_ops) ? position : (uint32_t)woort_vector_size(&b->m_ops);

    for (uint32_t i = end; i-- > 0;)
    {
        const woort_IRv2Op* const op = _op_at(b, i);
        if (op->m_kind == WOORT_IRV2_OP_STORE_VAR && op->m_aux == v)
            return op;
    }

    return NULL;
}

/*
 * 常量变量传播：读到的值是常量时，变量读取改成指向那个常量的别名。
 *   - 同一块里读取之前有写，写进去的是常量；
 *   - 否则，这个变量在整个函数里所有的写写进去的都是同一个常量（那就一定是它）。
 */
static bool _propagate_constants(const woort_IRv2Function* f, const bool* reach, bool* changed)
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

    bool any = false;

    /* 各变量的写：全部是同一个常量吗 */
    const uint32_t count = (uint32_t)woort_vector_size(&f->m_blocks);
    for (uint32_t i = 0; i < count; ++i)
    {
        if (!reach[i])
            continue;

        const woort_IRv2Block* const b = _block_at(f, i);
        for (size_t k = 0; k < woort_vector_size(&b->m_ops); ++k)
        {
            const woort_IRv2Op* const op = _op_at(b, k);
            if (op->m_kind != WOORT_IRV2_OP_STORE_VAR)
                continue;

            const uint32_t v = ((const woort_IRv2Variable*)op->m_aux)->m_index;
            const woort_IRv2Value* const root = _woort_IRv2_root(op->m_a);

            if (root->m_kind != WOORT_IRv2_VALUE_CONST || conflicting[v] != 0)
                conflicting[v] = 1;
            else if (constant[v] == NULL)
                constant[v] = root;
            else if (constant[v] != root)
                conflicting[v] = 1;
        }
    }

    for (woort_IRv2Value* w = (woort_IRv2Value*)woort_linklist_iter((woort_LinkList*)&f->m_values);
         w != NULL; w = (woort_IRv2Value*)woort_linklist_next(w))
    {
        if (w->m_kind != WOORT_IRv2_VALUE_VAR_REF || w->m_def_block == NULL ||
            !reach[w->m_def_block->m_index])
        {
            continue;
        }

        const woort_IRv2Variable* const variable = (const woort_IRv2Variable*)w->m_extra;
        const woort_IRv2Op* const store = _last_store(w->m_def_block, variable, w->m_def_op);

        const woort_IRv2Value* known = NULL;
        if (store != NULL)
        {
            const woort_IRv2Value* const root = _woort_IRv2_root(store->m_a);
            if (root->m_kind == WOORT_IRv2_VALUE_CONST)
                known = root;
        }
        else
        {
            /* 各处的写不全是同一个常量（或者根本没有写）时不知道 */
            known = conflicting[variable->m_index] ? NULL : constant[variable->m_index];
        }

        if (known == NULL)
            continue;

        w->m_kind = WOORT_IRv2_VALUE_ALIAS;
        w->m_alias = known;
        w->m_extra = NULL;
        w->m_def_block = NULL;
        w->m_def_op = 0;
        any = true;
    }

    free(constant);
    free(conflicting);
    *changed = *changed || any;
    return true;
}

/* 值的常量：是常量（或常量的别名）时返回常量表里的条目；NULL 或者不是常量时返回 NULL */
static const woort_IRv2Constant* _constant_of(const woort_IRv2Compiler* c, const woort_IRv2Value* v)
{
    (void)c;
    if (v == NULL)
        return NULL;

    const woort_IRv2Value* const root = _woort_IRv2_root(v);
    if (root->m_kind != WOORT_IRv2_VALUE_CONST)
        return NULL;

    /* 不会被读到的值：根上是 NIL 常量，类型却是别的（cast(nil, DYN) 不算）。内容没有定义，不折叠 */
    if (root->m_type == WOORT_IRv2_TYPE_NIL &&
        v->m_type != WOORT_IRv2_TYPE_NIL && v->m_type != WOORT_IRv2_TYPE_DYN)
        return NULL;

    return _woort_IRv2_constant_at(c, root->m_index);
}

/*
 * 整数族常量：INT、HANDLE，以及经别名以整数身份出现的 BOOL / NIL——它们占同一种槽，
 * 自由转换只是换一个类型，运算时就是 0 / 1 / 0 这几个整数。
 */
static bool _is_int_constant(const woort_IRv2Constant* e)
{
    return e != NULL && (e->m_kind == WOORT_IRV2_CONST_INT || e->m_kind == WOORT_IRV2_CONST_HANDLE ||
        e->m_kind == WOORT_IRV2_CONST_BOOL || e->m_kind == WOORT_IRV2_CONST_NIL);
}

static bool _is_bool_constant(const woort_IRv2Constant* e)
{
    return e != NULL && e->m_kind == WOORT_IRV2_CONST_BOOL;
}

static bool _is_real_constant(const woort_IRv2Constant* e)
{
    return e != NULL && e->m_kind == WOORT_IRV2_CONST_REAL;
}

/* 有符号比较 */
static bool _compare_int(woort_Int a, woort_IRv2Predicate predicate, woort_Int b)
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

static bool _compare_real(woort_Real a, woort_IRv2Predicate predicate, woort_Real b)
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

/* 整数（含句柄）常量：按结果自己的类型 */
static const woort_IRv2Value* _int_constant(
    woort_IRv2Compiler* c,
    woort_IRv2Type type,
    woort_Int value)
{
    return type == WOORT_IRv2_TYPE_HANDLE
        ? woort_IRv2_const_handle(c, (woort_Handle)value)
        : woort_IRv2_const_int(c, value);
}

/* 整数族常量（INT / HANDLE / BOOL / NIL）的槽值 */
static bool _is_family_constant(const woort_IRv2Constant* e)
{
    return e != NULL && (e->m_kind == WOORT_IRV2_CONST_INT || e->m_kind == WOORT_IRV2_CONST_HANDLE ||
        e->m_kind == WOORT_IRV2_CONST_BOOL || e->m_kind == WOORT_IRV2_CONST_NIL);
}

/*
 * 一条指令的操作数都是常量时算出它的结果：返回结果的常量，NULL 表示这条指令不折叠
 * （不是常量、不在折叠的范围里、或者运行时可能陷入）。整数运算按 64 位环绕计算，与 VM 一致；
 * 整数除法与取余只在除数非 0、且不是 INT64_MIN 除以 -1 时折叠，其余保留运行时的检查。
 * 每种实数运算单独算一次，不与别的运算合并成融合乘加。
 */
static const woort_IRv2Value* _fold_op(woort_IRv2Compiler* c, const woort_IRv2Op* op)
{
    const woort_IRv2OpKind kind = op->m_kind;
    const woort_IRv2Type type = op->m_result->m_type;

    const woort_IRv2Constant* const a = _constant_of(c, op->m_a);
    const woort_IRv2Constant* const b = op->m_b != NULL ? _constant_of(c, op->m_b) : NULL;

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

            return _int_constant(c, type,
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

        return _int_constant(c, type, (woort_Int)r);
    }

    case WOORT_IRV2_OP_NEG:
    {
        if (_is_real_constant(a))
            return woort_IRv2_const_real(c, -a->m_real);

        if (!_is_int_constant(a))
            return NULL;

        return _int_constant(c, type, (woort_Int)(0 - (uint64_t)a->m_int));
    }

    case WOORT_IRV2_OP_CMP:
    {
        if (_is_real_constant(a) && _is_real_constant(b))
            return woort_IRv2_const_bool(c, _compare_real(a->m_real, op->m_predicate, b->m_real));

        if (_is_int_constant(a) && _is_int_constant(b))
            return woort_IRv2_const_bool(c, _compare_int(a->m_int, op->m_predicate, b->m_int));

        /* BOOL 与 BOOL、NIL 与 NIL：只能判等，按槽里的字比较 */
        const bool equality = op->m_predicate == WOORT_IRv2_PRED_EQ || op->m_predicate == WOORT_IRv2_PRED_NE;
        const bool booleans = _is_bool_constant(a) && _is_bool_constant(b);
        const bool nils = a != NULL && b != NULL &&
            a->m_kind == WOORT_IRV2_CONST_NIL && b->m_kind == WOORT_IRV2_CONST_NIL;

        if (!equality || (!booleans && !nils))
            return NULL;

        const bool same = nils || a->m_int == b->m_int;
        return woort_IRv2_const_bool(c, op->m_predicate == WOORT_IRv2_PRED_EQ ? same : !same);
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
                return left ? _woort_IRv2_root(op->m_b) : woort_IRv2_const_bool(c, false);

            return right ? _woort_IRv2_root(op->m_a) : woort_IRv2_const_bool(c, false);
        }

        /* true || x 就是 true；false || x 就是 x */
        if (left_known)
            return left ? woort_IRv2_const_bool(c, true) : _woort_IRv2_root(op->m_b);

        return right ? woort_IRv2_const_bool(c, true) : _woort_IRv2_root(op->m_a);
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

        /* 标量装箱：按操作数自己的类型装箱（别名带着转换之后的类型），与运行期的 BOXDYN 一致 */
        if (to == WOORT_IRv2_TYPE_DYN)
        {
            if (a == NULL || !(a->m_kind == WOORT_IRV2_CONST_INT || a->m_kind == WOORT_IRV2_CONST_HANDLE ||
                a->m_kind == WOORT_IRV2_CONST_REAL || a->m_kind == WOORT_IRV2_CONST_BOOL ||
                a->m_kind == WOORT_IRV2_CONST_NIL))
            {
                return NULL;
            }

            return woort_IRv2_const_box(c, op->m_a);
        }

        if (a != NULL && a->m_kind == WOORT_IRV2_CONST_REAL)
        {
            const woort_Real x = a->m_real;

            /* 只在转换不越界时折叠：越界时 VM 的结果与 C 的转换不一定相同 */
            if (to == WOORT_IRv2_TYPE_INT || to == WOORT_IRv2_TYPE_HANDLE)
            {
                const double limit = 9223372036854775808.0;    /* 2^63 */

                if (!(x > -limit && x < limit))
                    return NULL;

                return _int_constant(c, to, (woort_Int)x);
            }

            if (to == WOORT_IRv2_TYPE_BOOL)
                return woort_IRv2_const_bool(c, x != 0.0);

            return NULL;
        }

        if (_is_family_constant(a))
        {
            if (to == WOORT_IRv2_TYPE_BOOL)
                return woort_IRv2_const_bool(c, a->m_int != 0);

            if (to == WOORT_IRv2_TYPE_REAL)
                return woort_IRv2_const_real(c, (woort_Real)a->m_int);

            /* INT 与 HANDLE 之间、BOOL 转过来：槽里的字不变（根上是 NIL 常量的只有不会被读到的值，零字照旧） */
            if (to == WOORT_IRv2_TYPE_INT || to == WOORT_IRv2_TYPE_HANDLE)
                return _int_constant(c, to, a->m_int);
        }

        return NULL;
    }

    default:
        return NULL;
    }
}

/*
 * 常量折叠：操作数都是常量的运算、比较、逻辑与转换在编译时算出，结果改成指向常量的别名，
 * 指令本身删掉。布尔运算单侧是常量的恒等式（true && x 就是 x）也在这里。
 */
static bool _fold_constants(const woort_IRv2Function* f, const bool* reach, woort_Vector* operands, bool* changed)
{
    woort_IRv2Compiler* const c = f->m_compiler;
    const uint32_t blocks = (uint32_t)woort_vector_size(&f->m_blocks);
    bool ok = true;

    for (uint32_t i = 0; ok && i < blocks; ++i)
    {
        if (!reach[i])
            continue;

        woort_IRv2Block* const b = _block_at(f, i);
        const uint32_t ops = (uint32_t)woort_vector_size(&b->m_ops);

        uint8_t* const dead = (uint8_t*)calloc(ops + 1, 1);
        ok = dead != NULL;

        for (uint32_t k = 0; ok && k < ops; ++k)
        {
            woort_IRv2Op* const op = _op_at_mutable(b, k);
            if (op->m_result == NULL)
                continue;

            const woort_IRv2Value* const value = _fold_op(c, op);
            if (value == NULL)
                continue;

            op->m_result->m_kind = WOORT_IRv2_VALUE_ALIAS;
            op->m_result->m_alias = _woort_IRv2_root(value);
            op->m_result->m_def_block = NULL;
            op->m_result->m_def_op = 0;

            dead[k] = 1;
            *changed = true;
        }

        if (ok)
            ok = _erase_ops(f, b, dead, operands);

        free(dead);
    }

    return ok;
}

/*
 * 常量条件分支：COND_BR 的条件是常量时换成那条一定走的 BR，另一条边上的实参放掉。
 * 走不到的块由随后的 _remove_unreachable 清理。
 */
static bool _prune_branches(const woort_IRv2Function* f, const bool* reach, woort_Vector* operands, bool* changed)
{
    const uint32_t blocks = (uint32_t)woort_vector_size(&f->m_blocks);
    bool ok = true;

    for (uint32_t i = 0; ok && i < blocks; ++i)
    {
        if (!reach[i])
            continue;

        woort_IRv2Block* const b = _block_at(f, i);
        if (b->m_terminator != WOORT_IRv2_TERM_COND_BR)
            continue;

        const woort_IRv2Constant* const condition = _constant_of(f->m_compiler, b->m_term.m_a);
        if (!_is_family_constant(condition))
            continue;

        const bool taken = condition->m_int != 0;

        /* 条件的使用与不走的那条边的实参退掉 */
        ok = _touch_operands(&b->m_term, WOORT_IRv2_TERM_COND_BR, false, operands);

        woort_IRv2Block* const target = taken ? b->m_term.m_if_true : b->m_term.m_if_false;
        const woort_IRv2Value* const* const args = taken ? b->m_term.m_args : b->m_term.m_args2;
        const uint32_t argc = taken ? b->m_term.m_argc : b->m_term.m_argc2;

        _free_array(taken ? b->m_term.m_args2 : b->m_term.m_args);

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
        ok = ok && _touch_operands(&b->m_term, WOORT_IRv2_TERM_BR, true, operands);

        *changed = true;
    }

    return ok;
}

/*
 * pred 的第 e 条终结边（e 为 0 或 1：BR 只有一条，COND_BR 先真后假）通向 b 时，
 * 给出那条边上的实参数组与个数。不通向 b、或者没有第 e 条边时返回 false。
 */
static bool _edge_to(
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
 * 值 v 在块 block 的入口是否一定有定义：常量、函数参数、捕获值处处有；其余的要看定义点
 * 是否支配 block。idom 是当前块列表的支配者。
 */
static bool _defined_at_entry(const int32_t* idom, const woort_IRv2Value* v, uint32_t block)
{
    v = _woort_IRv2_root(v);

    if (v->m_kind == WOORT_IRv2_VALUE_CONST || v->m_kind == WOORT_IRv2_VALUE_PARAM ||
        v->m_kind == WOORT_IRv2_VALUE_CAPTURE)
    {
        return true;
    }

    if (v->m_def_block == NULL)
        return false;

    return _dominates(idom, v->m_def_block->m_index, block);
}

/*
 * 削减平凡的块参数：各条可达入边上，不是这个参数自己的实参都是同一个值，并且那个值在块入口
 * 一定有定义（常量、函数参数，或者定义点支配本块）时，参数处处等于那个值：参数改成指向它的别名，
 * 从参数表与各条入边的实参里去掉。没人读的参数也去掉。
 * 内联出来的接续块只有一个前驱时，它的返回值参数就是这样削掉的，接续块随之可以并进前驱。
 * 「各边实参相同」不够：两个前驱各自算出同一个值对象的情况不存在，但实参可以是定义在其中一个
 * 前驱里的值——另一条路上它没有定义，所以还要看支配。
 */
static bool _prune_params(
    woort_IRv2Function* f,
    const bool* reach,
    uint32_t* order,
    uint32_t* rpo,
    int32_t* idom,
    bool* changed)
{
    const uint32_t blocks = (uint32_t)woort_vector_size(&f->m_blocks);
    bool ok = true;

    const uint32_t reachable = _reverse_postorder(f, reach, order, rpo);
    ok = reachable != UINT32_MAX && _dominators(f, order, rpo, reachable, idom);

    for (uint32_t i = 1; ok && i < blocks; ++i)
    {
        if (!reach[i])
            continue;

        woort_IRv2Block* const b = _block_at(f, i);

        for (size_t k = woort_vector_size(&b->m_params); k-- > 0 && ok;)
        {
            woort_IRv2Value* const param = *(woort_IRv2Value* const*)woort_vector_at(&b->m_params, k);
            const bool used = param->m_use_count != 0;

            /* 入边上的实参里，不是这个参数自己的那些是不是同一个值 */
            const woort_IRv2Value* other = NULL;
            bool several = false;
            bool has_edge = false;

            for (uint32_t p = 0; p < blocks; ++p)
            {
                if (!reach[p])
                    continue;

                const woort_IRv2Block* const pred = _block_at(f, p);
                for (uint32_t e = 0; e < 2; ++e)
                {
                    const woort_IRv2Value* const* args = NULL;
                    uint32_t argc = 0;

                    if (!_edge_to(pred, e, b, &args, &argc))
                        continue;

                    has_edge = true;

                    const woort_IRv2Value* const arg = _woort_IRv2_root(args[k]);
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
            if (used && !_defined_at_entry(idom, other, i))
                continue;

            /* 削掉：各条边上的这个实参去掉，参数表去掉一项 */
            for (uint32_t p = 0; ok && p < blocks; ++p)
            {
                if (!reach[p])
                    continue;

                woort_IRv2Block* const pred = _block_at(f, p);
                for (uint32_t e = 0; ok && e < 2; ++e)
                {
                    const woort_IRv2Value** args = NULL;
                    uint32_t argc = 0;
                    if (!_edge_to(pred, e, b, (const woort_IRv2Value* const**)&args, &argc))
                        continue;

                    uint32_t* const count = e == 0 ? &pred->m_term.m_argc : &pred->m_term.m_argc2;

                    /* 只退被移除的这个实参（实参就是参数自己时不算使用）：常量的次数要跟着走；
                       本函数的值由 _recompute 重算，这里不动，后面转移使用时还要靠它身上的次数 */
                    if (_woort_IRv2_root(args[k]) != param)
                        _touch_operand(_woort_IRv2_root(args[k]), false);

                    memmove(args + k, args + k + 1, (argc - k - 1) * sizeof(const woort_IRv2Value*));
                    --*count;
                }
            }

            if (!ok)
                break;

            /*
             * 参数改成别名：有人读时指向各边共同的那个值；没人读时随便指向一个常量。
             * 两种情况下它都不再是块参数，定义点不再属于这个块。
             */
            param->m_kind = WOORT_IRv2_VALUE_ALIAS;
            param->m_alias = used ? other : woort_IRv2_const_nil(f->m_compiler);
            param->m_def_block = NULL;
            param->m_extra = NULL;

            (void)woort_vector_erase_at(&b->m_params, k);
            for (size_t j = k; j < woort_vector_size(&b->m_params); ++j)
                (*(woort_IRv2Value* const*)woort_vector_at(&b->m_params, j))->m_index = (uint32_t)j;

            *changed = true;
        }
    }

    return ok;
}

/*
 * 合并直线块：a 以无条件跳转到 b 结尾，b 只有 a 这一个前驱、没有参数、不是 once 的目标时，
 * b 并入 a。反复扫到没有可合并的。调用之前不可达的块已经删掉，这里所有的块都可达。
 */
static bool _merge_blocks(woort_IRv2Function* f, woort_Vector* operands, bool* changed)
{
    bool ok = true;
    bool again = true;

    while (ok && again)
    {
        again = false;
        const uint32_t blocks = (uint32_t)woort_vector_size(&f->m_blocks);

        /* 每块的前驱数与 once 目标标记 */
        uint32_t* const preds = (uint32_t*)calloc(blocks + 1, sizeof(uint32_t));
        uint8_t* const once_target = (uint8_t*)calloc(blocks + 1, 1);
        ok = preds != NULL && once_target != NULL;

        for (uint32_t i = 0; ok && i < blocks; ++i)
        {
            const woort_IRv2Block* const b = _block_at(f, i);
            for (size_t k = 0; k < woort_vector_size(&b->m_ops); ++k)
            {
                const woort_IRv2Op* const op = _op_at(b, k);
                if (op->m_kind == WOORT_IRV2_OP_ONCE)
                    once_target[op->m_target->m_index] = 1;
            }

            for (uint32_t n = 0;; ++n)
            {
                const woort_IRv2Block* const target = _successor(b, n);
                if (target == NULL)
                    break;

                ++preds[target->m_index];
            }
        }

        for (uint32_t i = 0; ok && !again && i < blocks; ++i)
        {
            woort_IRv2Block* const a = _block_at(f, i);
            if (a->m_terminator != WOORT_IRv2_TERM_BR)
                continue;

            const uint32_t b_index = a->m_term.m_target->m_index;
            if (b_index == 0 || preds[b_index] != 1 || once_target[b_index] != 0)
                continue;

            woort_IRv2Block* const b = _block_at(f, b_index);
            if (woort_vector_size(&b->m_params) != 0)
                continue;

            if (b_index == i)
                continue;

            ok = _merge_block(f, i, b_index, operands);
            again = true;
            *changed = true;
        }

        free(preds);
        free(once_target);
    }

    return ok;
}

/*
 * 内联之后对一个函数化简，迭代到不再有变化：
 *   1. 清掉走不到的块；
 *   2. 削减平凡的块参数，合并直线块（内联出来的接续块、被剪枝的分支留下的空块都这样融掉）；
 *   3. 常量变量传播与常量折叠；
 *   4. 常量条件分支剪枝。
 */
static bool _simplify(
    woort_IRv2Function* f,
    bool* reach,
    const woort_IRv2Block** scratch,
    uint32_t* order,
    uint32_t* rpo,
    int32_t* idom)
{
    woort_Vector operands;
    woort_vector_init(&operands, sizeof(const woort_IRv2Value*));

    bool ok = true;
    bool changed = true;

    while (ok && changed)
    {
        changed = false;

        _mark_reachable(f, reach, scratch);
        ok = _remove_unreachable(f, reach, &operands);

        /* 删块之后下标变了：重新标一遍，后面的各步与 _recompute 都按新的下标用 reach；
           使用次数也先重算，削减参数时要靠它判断参数有没有人读 */
        if (ok)
            _mark_reachable(f, reach, scratch);
        if (ok)
            ok = _recompute(f, reach);

        /* 顺序：先削减参数、合并直线块（内联出来的接续块这样融进前驱），再折叠、剪枝 */
        bool stage = false;
        ok = ok && _prune_params(f, reach, order, rpo, idom, &stage);
        changed = changed || stage; stage = false;

        /* 合并会删块：后面的步骤要用 reach，先按新的块列表重标 */
        ok = ok && _merge_blocks(f, &operands, &stage);
        changed = changed || stage; stage = false;
        if (ok)
            _mark_reachable(f, reach, scratch);

        ok = ok && _fold_constants(f, reach, &operands, &stage);
        changed = changed || stage; stage = false;
        ok = ok && _propagate_constants(f, reach, &stage);
        changed = changed || stage; stage = false;
        ok = ok && _prune_branches(f, reach, &operands, &stage);
        changed = changed || stage;

        /* 剪枝之后可达性变了：按新的可达性重算使用次数 */
        if (ok)
            _mark_reachable(f, reach, scratch);
        if (ok)
            ok = _recompute(f, reach);
    }

    if (ok)
        _mark_reachable(f, reach, scratch);

    woort_vector_deinit(&operands);
    return ok;
}

/* ========================================================================
 * 一个函数里的全部调用点
 * ======================================================================== */

/*
 * 逐个调用点判断、内联。每内联一个调用点，调用方的块与指令都变了（被调方体内可能还有调用），
 * 所以每轮重新扫描：找到第一个要内联的调用点，内联，再来。没有了就结束。
 */
static bool _inline_calls(
    _Graph* g,
    woort_IRv2Function* f,
    bool* reach,
    bool* callee_reach,
    const woort_IRv2Block** scratch,
    uint32_t* order,
    uint32_t* rpo,
    int32_t* idom,
    size_t capacity)
{
    /* 进入内联时的规模：挡位 2 的增长预算按它算 */
    _Size original;
    _mark_reachable(f, reach, scratch);
    _measure(f, reach, &original);

    const int level = g_woort_settings.m_optimize_inline_call;
    const bool heuristic = level >= WOORT_SETTING_INLINE_CALL_HEURISTIC;

    /* 每个被调方的估计按函数下标缓存；调用方一轮一算 */
    const uint32_t functions = g->m_count;
    uint32_t* const peaks = (uint32_t*)calloc(functions + 1, sizeof(uint32_t));
    uint32_t* const consts = (uint32_t*)calloc(functions + 1, sizeof(uint32_t));
    uint32_t* const windows = (uint32_t*)calloc(functions + 1, sizeof(uint32_t));
    uint8_t* const estimated = (uint8_t*)calloc(functions + 1, 1);
    uint8_t* const in_loop = (uint8_t*)calloc(capacity, 1);

    bool ok = peaks != NULL && consts != NULL && windows != NULL && estimated != NULL && in_loop != NULL;

    while (ok)
    {
        _Size caller_size;
        _mark_reachable(f, reach, scratch);
        _measure(f, reach, &caller_size);

        uint32_t caller_peak = 0;
        uint32_t caller_consts = 0;
        uint32_t caller_window = 0;

        memset(estimated, 0, functions + 1);
        memset(in_loop, 0, capacity);

        if (heuristic)
        {
            ok = _estimate(f, reach, caller_size.m_blocks, order, &caller_peak, &caller_consts, &caller_window);

            /* 调用点在循环里的块 */
            for (uint32_t i = 0; ok && i < woort_vector_size(&f->m_blocks); ++i)
                in_loop[i] = reach[i] && _in_loop(f, reach, i, order, rpo, idom);
        }

        /* 扫描调用点：按排布顺序找到第一个要内联的 */
        woort_IRv2Block* chosen_block = NULL;
        uint32_t chosen_position = 0;
        _Size chosen_size;
        const woort_IRv2Function* chosen_callee = NULL;

        const uint32_t blocks = (uint32_t)woort_vector_size(&f->m_blocks);
        for (uint32_t i = 0; ok && chosen_callee == NULL && i < blocks; ++i)
        {
            if (!reach[i])
                continue;

            woort_IRv2Block* const b = _block_at(f, i);
            const uint32_t ops = (uint32_t)woort_vector_size(&b->m_ops);

            for (uint32_t k = 0; ok && k < ops; ++k)
            {
                const woort_IRv2Op* const op = _op_at(b, k);
                if (op->m_kind != WOORT_IRV2_OP_CALL)
                    continue;

                const woort_IRv2Function* const callee = (const woort_IRv2Function*)op->m_aux;
                const uint32_t index = callee->m_index;

                _Size callee_size;
                _mark_reachable((woort_IRv2Function*)callee, callee_reach, scratch);
                _measure(callee, callee_reach, &callee_size);

                if (heuristic && !estimated[index])
                {
                    ok = _estimate(callee, callee_reach, callee_size.m_blocks, order,
                        &peaks[index], &consts[index], &windows[index]);
                    estimated[index] = 1;
                }

                if (ok && _decide(g, f, op, callee, &caller_size, &callee_size,
                        peaks[index], consts[index], windows[index],
                        caller_peak, caller_consts, caller_window,
                        in_loop[i] != 0, original.m_ops))
                {
                    chosen_block = b;
                    chosen_position = k;
                    chosen_size = callee_size;

                    /* 被调方的可达位图要保留到内联：它用的是 callee_reach，换一个被调方就会覆盖 */
                    ok = _inline_call(g, f, chosen_block, chosen_position, callee, &chosen_size, callee_reach);

                    chosen_callee = callee;
                    break;
                }
            }
        }

        if (!ok || chosen_callee == NULL)
            break;

        /* 内联之后结构变了：下标、位置与使用次数重算 */
        if (ok)
        {
            _mark_reachable(f, reach, scratch);
            ok = _recompute(f, reach);
        }
    }

    free(in_loop);
    free(estimated);
    free(windows);
    free(consts);
    free(peaks);
    return ok;
}

/* ========================================================================
 * 入口
 * ======================================================================== */

WOORT_NODISCARD bool _woort_IRv2_inline_all(woort_IRv2Compiler* c)
{

    /* 调试变量模式保留变量独占的帧槽与调用栈帧的结构，不内联 */
    if (c->m_debug_variables)
        return true;

    const int level = g_woort_settings.m_optimize_inline_call;
    const uint32_t count = (uint32_t)woort_vector_size(&c->m_functions);

    /* 挡位 0：只有标注为强制内联的函数才内联 */
    if (level == WOORT_SETTING_INLINE_CALL_OFF)
    {
        bool forced = false;
        for (uint32_t i = 0; i < count && !forced; ++i)
            forced = (*(woort_IRv2Function* const*)woort_vector_at(&c->m_functions, i))->m_inline ==
                WOORT_IRv2_INLINE_ALWAYS;

        if (!forced)
            return true;
    }

    _Graph g;
    if (!_build_graph(&g, c))
    {
        _destroy_graph(&g);
        return false;
    }

    /* 缓冲区按最大的函数分配；内联会让调用方长大，按上限留 */
    size_t max_blocks = 1;
    for (uint32_t i = 0; i < count; ++i)
    {
        const size_t blocks = woort_vector_size(
            &(*(woort_IRv2Function* const*)woort_vector_at(&c->m_functions, i))->m_blocks);
        if (blocks > max_blocks)
            max_blocks = blocks;
    }

    const size_t capacity = max_blocks + _INLINED_BLOCK_LIMIT + 2;

    /* 块数大小的缓冲区：逆后序、支配者、可达位图、遍历栈 */
    uint32_t* const order = (uint32_t*)malloc(capacity * sizeof(uint32_t));
    uint32_t* const rpo = (uint32_t*)malloc(capacity * sizeof(uint32_t));
    int32_t* const idom = (int32_t*)malloc(capacity * sizeof(int32_t));
    bool* reach = (bool*)calloc(capacity, 1);
    bool* callee_reach = (bool*)calloc(capacity, 1);
    const woort_IRv2Block** scratch = (const woort_IRv2Block**)malloc(capacity * sizeof(woort_IRv2Block*));

    /* 函数的处理顺序：按分量的逆拓扑序，同一分量里按函数下标 */
    uint32_t* const by_component = (uint32_t*)malloc((count + 1) * sizeof(uint32_t));

    bool ok = order != NULL && rpo != NULL && idom != NULL && by_component != NULL &&
        reach != NULL && callee_reach != NULL && scratch != NULL;

    if (ok)
    {
        for (uint32_t i = 0; i < count; ++i)
            by_component[i] = i;

        for (uint32_t i = 1; i < count; ++i)
        {
            for (uint32_t j = i; j > 0; --j)
            {
                const uint32_t a = by_component[j - 1];
                const uint32_t b = by_component[j];
                if (g.m_scc[a] < g.m_scc[b] || (g.m_scc[a] == g.m_scc[b] && a < b))
                    break;

                by_component[j - 1] = b;
                by_component[j] = a;
            }
        }

        for (uint32_t rank = 0; ok && rank < count; ++rank)
        {
            const uint32_t index = by_component[rank];
            if (!g.m_has_calls[index])
                continue;

            woort_IRv2Function* const f =
                *(woort_IRv2Function* const*)woort_vector_at(&c->m_functions, index);

            ok = _inline_calls(&g, f, reach, callee_reach, scratch, order, rpo, idom, capacity);

            if (ok && f->m_inlined)
            {
                memset(reach, 0, capacity);
                ok = _simplify(f, reach, scratch, order, rpo, idom);
            }
        }

        /* 常量在函数之间共用，化简里改成指向常量的操作数让各函数的份额混在一起：最后统一重算一遍 */
        if (ok)
            ok = _recount_constants(c, reach, scratch);
    }

    free(scratch);
    free(callee_reach);
    free(reach);
    free(idom);
    free(rpo);
    free(order);
    free(by_component);

    _destroy_graph(&g);
    return ok;
}
