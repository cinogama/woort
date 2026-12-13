/*
 * woort_irv2_inline.c
 *
 * IRv2 的一个插槽：函数调用内联（模块层·调用图层）。在 lowering 之前运行，
 * 只处理直接调用（WOORT_IRV2_OP_CALL）。挡位取自 _woort_setting_get_optimize_inline_call()，
 * 调试变量模式不内联。调用图与处理顺序——强连通分量的逆拓扑序，先内联被调用的函数、
 * 再内联调用它们的函数，多层内联自然成立——由管线给出（woort_irv2_pipeline.c）。
 *
 *   - 对一个调用方，逐个调用点判断、克隆、拼接（见 _inline_calls / _inline_call）；
 *   - 递归的函数各展开一层：内联链上出现正在内联自身的调用就停（_inlining_self）。
 *
 * 克隆的规则（_clone_ops / _clone_terminator）：
 *   - 被调方的函数参数换成调用点的实参；捕获值不会出现（带捕获的函数不内联）；
 *   - 被调方的变量在调用方里克隆一份，名字前面带上被调方的名字；变量读取的读取时刻照原样换算（_map_read）；
 *   - 被调方只有一个可达块时直接拼进调用块：调用点之后的指令往后挪，调用的结果改成指向返回值的别名；
 *   - 多块时调用块在调用点切开，后半段成为接续块（返回值是它的一个块参数），
 *     被调方的每个 RET 改成跳到接续块，其余可达块按原相对顺序排在调用块与接续块之间；
 *   - 每次改动之后统一重算本函数的值的使用次数、块的排布下标与调用 / 内存写位置（_woort_IRv2_recompute）。
 *
 * 值的使用次数：本函数的值由 _woort_IRv2_recompute 按可达块重算；常量在函数之间共用一份计数，指令被克隆、
 * 被删除时在 _woort_IRv2_touch_operands 里加减，改成指向常量的操作数那部分由管线在模块层的收尾统一重算
 * （_woort_IRv2_recount_constants）。
 *
 * 被调方本身不动：它的函数体、闭包常量、导出符号与字节码地址都保持不变。
 */

#include "woort.h"

#include "woort_hashmap.h"
#include "woort_irv2.h"
#include "woort_irv2_cfg.h"
#include "woort_irv2_core.h"
#include "woort_irv2_edit.h"
#include "woort_irv2_pipeline.h"
#include "woort_setting.h"
#include "woort_util.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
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

WOORT_NODISCARD static bool _is_spread(const woort_IRv2Value* v)
{
    return v->m_kind == WOORT_IRv2_VALUE_SPREAD ||
        v->m_kind == WOORT_IRv2_VALUE_SPREAD_REST ||
        v->m_kind == WOORT_IRv2_VALUE_SPREAD_STRUCT;
}

/* 块在块列表里的下标；调用方保证块在列表里 */
WOORT_NODISCARD static uint32_t _block_index(const woort_IRv2Function* f, const woort_IRv2Block* b)
{
    const uint32_t index = b->m_index;
    assert(index < _woort_vector_size(&f->m_blocks) && _woort_IRv2_block_at(f, index) == b);
    return index;
}

/* 指针哈希表：键是值、块或变量的指针，值是一个指针 */
static void _map_init(woort_HashMap_t* map)
{
    _woort_hashmap_init(
        map,
        sizeof(const void*),
        sizeof(const void*),
        &_woort_util_ptr_hash,
        &_woort_util_ptr_equal);
}

/* 记下 key → value；key 已经在表里时覆盖。OOM 返回 false */
WOORT_NODISCARD static bool _map_put(woort_HashMap_t* map, const void* key, const void* value)
{
    void* slot;
    if (_woort_hashmap_get_or_emplace(map, &key, &slot) == WOORT_HASHMAP_RESULT_OUT_OF_MEMORY)
        return false;

    *(const void**)slot = value;
    return true;
}

/* key 对应的值；没有则 NULL（值不会是 NULL） */
WOORT_NODISCARD static /* OPTIONAL */ const void* _map_get(
    const woort_HashMap_t* map, const void* key)
{
    void* slot;
    return _woort_hashmap_find(map, &key, &slot) ? *(const void* const*)slot : NULL;
}

/* ========================================================================
 * 函数的规模
 * ======================================================================== */

typedef struct _woort_Size_t
{
    uint32_t m_blocks;          /* 可达块数 */
    uint32_t m_ops;             /* 可达指令数 */
    bool m_single_block;        /* 只有一个可达块，并且以 RET 结尾 */
    bool m_has_call;
    bool m_has_cond_br;
    bool m_has_div;             /* 整数的除法或取余 */
    bool m_has_once;
    bool m_has_debugtrap;

} _woort_Size_t;

/* 消费指令展开后的值的个数（变参函数的调用含计数槽）；带运行期展开时为 UINT32_MAX */
WOORT_NODISCARD static uint32_t _consumer_count(const woort_IRv2Op_t* op)
{
    if (op->m_static_count == UINT32_MAX)
        return UINT32_MAX;

    return op->m_static_count +
        (op->m_kind == WOORT_IRV2_OP_CALL && ((const woort_IRv2Function*)op->m_aux)->m_variadic ? 1u : 0u);
}

/* 统计可达块的规模与指令种类 */
static void _measure(const woort_IRv2Function* f, const bool* reach, _woort_Size_t* out)
{
    memset(out, 0, sizeof(*out));

    const uint32_t count = (uint32_t)_woort_vector_size(&f->m_blocks);
    for (uint32_t i = 0; i < count; ++i)
    {
        if (!reach[i])
            continue;

        const woort_IRv2Block* const b = _woort_IRv2_block_at(f, i);

        ++out->m_blocks;
        out->m_ops += (uint32_t)_woort_vector_size(&b->m_ops);

        if (b->m_terminator == WOORT_IRv2_TERM_COND_BR)
            out->m_has_cond_br = true;

        for (size_t k = 0; k < _woort_vector_size(&b->m_ops); ++k)
        {
            const woort_IRv2Op_t* const op = _woort_IRv2_op_at(b, k);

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
        _woort_IRv2_block_at(f, 0)->m_terminator == WOORT_IRv2_TERM_RET;
}

/*
 * _estimate 的峰值统计：把每个值的活跃区间记到差分数组上。
 * key 是键的存储地址，value 是值的存储地址（位置 + 1）。
 */
typedef struct _woort_EstimatePeak_t
{
    woort_HashMap_t* m_last;
    int32_t* m_diff;

} _woort_EstimatePeak_t;

WOORT_NODISCARD static bool _estimate_peak(const void* key, void* value, void* user_data)
{
    _woort_EstimatePeak_t* const peak = (_woort_EstimatePeak_t*)user_data;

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
WOORT_NODISCARD static bool _estimate(
    const woort_IRv2Cfg_t* cfg,
    uint32_t* out_peak,
    uint32_t* out_consts,
    uint32_t* out_window)
{
    const woort_IRv2Function* const f = cfg->m_f;
    const bool* const reach = cfg->m_reach;
    const uint32_t reachable = cfg->m_reachable_count;

    const uint32_t count = (uint32_t)_woort_vector_size(&f->m_blocks);
    uint32_t* const begin = (uint32_t*)malloc((size_t)count * sizeof(uint32_t));
    woort_HashMap_t first;    /* 值 → 它的定义位置 + 1（0 表示没有） */
    woort_HashMap_t last;     /* 值 → 它的最后一次使用位置 + 1 */
    woort_HashMap_t consts;   /* 常量 → 它自己（集合） */

    _map_init(&first);
    _map_init(&last);
    _map_init(&consts);

    bool ok = begin != NULL;

    uint32_t positions = 0;
    uint32_t window = 0;

    /* 变量的写：哪个变量、在哪条指令、写进去的值的根 */
    typedef struct _woort_Write { uint32_t m_variable; uint32_t m_block; uint32_t m_position; const woort_IRv2Value* m_value; } _woort_Write;

    woort_Vector_t operands;
    woort_Vector_t writes;
    int32_t* diff = NULL;

    memset(&operands, 0, sizeof(operands));
    memset(&writes, 0, sizeof(writes));

    if (ok)
    {
        _woort_vector_init(&operands, sizeof(const woort_IRv2Value*));
        _woort_vector_init(&writes, sizeof(_woort_Write));

        /* 各块的起始位置 */
        for (uint32_t rank = 0; rank < reachable; ++rank)
        {
            const woort_IRv2Block* const b = _woort_IRv2_block_at(f, cfg->m_order[rank]);
            begin[b->m_index] = positions;
            positions += (uint32_t)_woort_vector_size(&b->m_ops) + 1;
        }

        diff = (int32_t*)calloc((size_t)positions + 2, sizeof(int32_t));
        ok = diff != NULL;
    }

    for (uint32_t rank = 0; ok && rank < reachable; ++rank)
    {
        const woort_IRv2Block* const b = _woort_IRv2_block_at(f, cfg->m_order[rank]);
        const uint32_t base = begin[b->m_index];
        const uint32_t ops = (uint32_t)_woort_vector_size(&b->m_ops);

        /* 块参数在块首定义 */
        for (size_t k = 0; ok && k < _woort_vector_size(&b->m_params); ++k)
        {
            ok = _map_put(&first, *(const woort_IRv2Value* const*)_woort_vector_at(&b->m_params, k),
                (const void*)(uintptr_t)(base + 1));
        }

        /* 指令，然后终结指令 */
        for (uint32_t k = 0; ok && k <= ops; ++k)
        {
            const bool terminator = k == ops;
            const woort_IRv2Op_t* const op = terminator ? &b->m_term : _woort_IRv2_op_at(b, k);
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
                _woort_Write write;
                write.m_variable = ((const woort_IRv2Variable*)op->m_aux)->m_index;
                write.m_block = b->m_index;
                write.m_position = k;
                write.m_value = op->m_a;
                ok = _woort_vector_push_back(&writes, 1, &write);
            }

            _woort_vector_clear(&operands);
            if (ok)
                ok = _woort_IRv2_operands(op, terminator ? b->m_terminator : WOORT_IRv2_TERM_NONE, &operands);

            for (size_t n = 0; ok && n < _woort_vector_size(&operands); ++n)
            {
                const woort_IRv2Value* const value =
                    *(const woort_IRv2Value* const*)_woort_vector_at(&operands, n);

                if (value->m_kind == WOORT_IRv2_VALUE_CONST)
                    ok = _map_put(&consts, value, value);
                else if (value->m_kind != WOORT_IRv2_VALUE_VAR_REF &&
                    value->m_kind != WOORT_IRv2_VALUE_PARAM &&
                    value->m_kind != WOORT_IRv2_VALUE_CAPTURE &&
                    value->m_kind != WOORT_IRv2_VALUE_NEVER_READ)
                {
                    ok = _map_put(&last, value, (const void*)(uintptr_t)(position + 1));
                }
            }
        }
    }

    /*
     * 变量读取：块里读取之前有写，读的就是那个写；否则可能是任何一次写，保守地让它们都活到这里。
     * 写进去的值本身若是常量、参数、捕获值或不会被读到的值，不占寄存器槽。
     */
    for (woort_IRv2Value* w = (woort_IRv2Value*)_woort_linklist_iter((woort_LinkList_t*)&f->m_values);
         ok && w != NULL; w = (woort_IRv2Value*)_woort_linklist_next(w))
    {
        if (w->m_kind != WOORT_IRv2_VALUE_VAR_REF || w->m_def_block == NULL ||
            !reach[w->m_def_block->m_index])
        {
            continue;
        }

        const uint32_t position = begin[w->m_def_block->m_index] + w->m_def_op;
        const uint32_t variable = ((const woort_IRv2Variable*)w->m_extra)->m_index;

        /* 同块里读取之前最近的写 */
        const _woort_Write* nearest = NULL;
        bool any = false;
        for (size_t n = 0; n < _woort_vector_size(&writes); ++n)
        {
            const _woort_Write* const write = (const _woort_Write*)_woort_vector_at(&writes, n);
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

        for (size_t n = 0; ok && n < _woort_vector_size(&writes); ++n)
        {
            const _woort_Write* const write = (const _woort_Write*)_woort_vector_at(&writes, n);
            if (write->m_variable != variable || (nearest != NULL && write != nearest))
                continue;

            if (write->m_value->m_kind != WOORT_IRv2_VALUE_CONST &&
                write->m_value->m_kind != WOORT_IRv2_VALUE_PARAM &&
                write->m_value->m_kind != WOORT_IRv2_VALUE_CAPTURE &&
                write->m_value->m_kind != WOORT_IRv2_VALUE_NEVER_READ)
            {
                ok = _map_put(&last, write->m_value, (const void*)(uintptr_t)(position + 1));
            }
        }
    }

    /* 峰值：差分数组的前缀和的最大值 */
    if (ok)
    {
        _woort_EstimatePeak_t peak_state;
        peak_state.m_last = &last;
        peak_state.m_diff = diff;
        (void)_woort_hashmap_foreach(&first, &_estimate_peak, &peak_state);

        int32_t live = 0;
        int32_t peak = 0;
        for (uint32_t p = 0; p < positions; ++p)
        {
            live += diff[p];
            if (live > peak)
                peak = live;
        }

        *out_peak = (uint32_t)peak;
        *out_consts = (uint32_t)_woort_hashmap_size(&consts);
        *out_window = window > WOORT_IRV2_WINDOW_MAX ? WOORT_IRV2_WINDOW_MAX : window;
    }

    free(diff);
    _woort_vector_deinit(&writes);
    _woort_vector_deinit(&operands);

    _woort_hashmap_deinit(&first);
    _woort_hashmap_deinit(&last);
    _woort_hashmap_deinit(&consts);
    free(begin);
    return ok;
}

/*
 * 内联链的一节：这条调用是随 m_function 的函数体展开出来的，m_parent 串起其余已展开的函数。
 * 链只查成员，不区分先后。所有节点串在 woort_IRv2Inline_t::m_chains 上，统一释放。
 */
typedef struct woort_IRv2Chain_t
{
    const woort_IRv2Function* m_function;
    /* OPTIONAL */ const struct woort_IRv2Chain_t* m_parent;
    /* OPTIONAL */ struct woort_IRv2Chain_t* m_next;

} woort_IRv2Chain_t;

WOORT_NODISCARD static bool _chain_contains(
    /* OPTIONAL */ const woort_IRv2Chain_t* chain, const woort_IRv2Function* f)
{
    for (; chain != NULL; chain = chain->m_parent)
    {
        if (chain->m_function == f)
            return true;
    }

    return false;
}

/*
 * 这个调用点是不是正在内联自身：要内联的函数就是调用方自己，或者已经在调用点的链上
 * （这条调用是随那个函数的函数体一起被内联进来的）。
 */
WOORT_NODISCARD static bool _inlining_self(const woort_IRv2Inline_t* g, const woort_IRv2Function* caller, const woort_IRv2Op_t* call,
    const woort_IRv2Function* callee)
{
    return callee == caller ||
        _chain_contains((const woort_IRv2Chain_t*)_map_get(&g->m_call_chains, call->m_result), callee);
}

WOORT_NODISCARD static /* OPTIONAL */ const woort_IRv2Chain_t* _chain_push(woort_IRv2Inline_t* g,
    const woort_IRv2Function* f, /* OPTIONAL */ const woort_IRv2Chain_t* parent)
{
    woort_IRv2Chain_t* const chain = (woort_IRv2Chain_t*)malloc(sizeof(woort_IRv2Chain_t));
    if (chain == NULL)
        return NULL;

    chain->m_function = f;
    chain->m_parent = parent;
    chain->m_next = g->m_chains;
    g->m_chains = chain;
    return chain;
}

/*
 * 克隆出来的调用要保留被替换调用点的链 outer、源调用点在被调方里的链，以及当前的被调方 inlined。
 * 两条链都不改动；有外层链时共享它，只补上源链里不重复的函数。OOM 返回 false。
 */
WOORT_NODISCARD static bool _extend_chain(woort_IRv2Inline_t* g, const woort_IRv2Op_t* source_call, const woort_IRv2Function* inlined,
    /* OPTIONAL */ const woort_IRv2Chain_t* outer, const woort_IRv2Value* result)
{
    const woort_IRv2Chain_t* const source = (const woort_IRv2Chain_t*)_map_get(&g->m_call_chains, source_call->m_result);
    const woort_IRv2Chain_t* chain = outer != NULL ? outer : source;
    if (outer != NULL)
    {
        for (const woort_IRv2Chain_t* node = source; node != NULL; node = node->m_parent)
        {
            if (_chain_contains(outer, node->m_function))
                continue;

            chain = _chain_push(g, node->m_function, chain);
            if (chain == NULL)
                return false;
        }
    }

    /* 决策已确认外层链没有 inlined，但源链可能已有。 */
    if (!_chain_contains(source, inlined))
    {
        chain = _chain_push(g, inlined, chain);
        if (chain == NULL)
            return false;
    }
    return _map_put(&g->m_call_chains, result, chain);
}

/*
 * 调用点是否在自然循环里：有回边 u → h（h 支配 u），并且调用点所在的块在 h 到 u 的环上
 * （h 支配它、它支配 u）。支配树必须有效。
 */
WOORT_NODISCARD static bool _in_loop(
    const woort_IRv2Cfg_t* cfg,
    uint32_t block)
{
    const woort_IRv2Function* const f = cfg->m_f;

    for (uint32_t rank = 0; rank < cfg->m_reachable_count; ++rank)
    {
        const woort_IRv2Block* const b = _woort_IRv2_block_at(f, cfg->m_order[rank]);
        for (uint32_t n = 0;; ++n)
        {
            const woort_IRv2Block* const target = _woort_IRv2_successor(b, n);
            if (target == NULL)
                break;

            /* 回边 u → h；调用点所在的块在 h 到 u 的环上 */
            const uint32_t h = target->m_index;
            const uint32_t u = b->m_index;
            if (_woort_IRv2_cfg_dominates(cfg, h, u) && _woort_IRv2_cfg_dominates(cfg, h, block) &&
                _woort_IRv2_cfg_dominates(cfg, block, u))
                return true;
        }
    }

    return false;
}

/* ========================================================================
 * 内联决策
 * ======================================================================== */

/* 一个调用点的实参里有没有展开值 */
WOORT_NODISCARD static bool _has_spread_arg(const woort_IRv2Op_t* call)
{
    for (uint32_t i = 0; i < call->m_argc; ++i)
    {
        if (_is_spread(call->m_args[i]))
            return true;
    }

    return false;
}

/* 一个调用点的实参里有没有常量 */
WOORT_NODISCARD static bool _has_const_arg(const woort_IRv2Op_t* call)
{
    for (uint32_t i = 0; i < call->m_argc; ++i)
    {
        if (call->m_args[i]->m_kind == WOORT_IRv2_VALUE_CONST)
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
WOORT_NODISCARD static bool _decide(
    const woort_IRv2Inline_t* g,
    const woort_IRv2Function* caller,
    const woort_IRv2Op_t* call,
    const woort_IRv2Function* callee,
    const _woort_Size_t* caller_size,
    const _woort_Size_t* callee_size,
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
    const woort_SettingInlineCall_t level = _woort_setting_get_optimize_inline_call();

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

    if (g->m_graph->m_call_sites[c] == 1 &&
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

typedef struct _woort_Clone_t
{
    woort_IRv2Compiler* m_compiler;
    woort_IRv2Function* m_caller;
    const woort_IRv2Function* m_callee;

    /* 内联链：克隆出来的调用要继承被替换调用点的链 */
    woort_IRv2Inline_t* m_graph;
    /* OPTIONAL */ const woort_IRv2Chain_t* m_outer_chain;

    /* 调用点的实参：被调方的函数参数换成它们 */
    /* OPTIONAL: 调用没有实参时 */ const woort_IRv2Value* const* m_args;

    /* 被调方的块 → 调用方里的克隆块（入口块是调用块自己） */
    woort_IRv2Block** m_blocks;
    /* 被调方的变量 → 调用方里的克隆变量 */
    /* OPTIONAL: 被调方没有变量时 */ woort_IRv2Variable** m_variables;
    /* 被调方的源码位置下标 → 调用方里的下标 */
    uint32_t* m_srclocs;

    /* 被调方的值 → 调用方里的值（指令的结果、块参数、展开值、别名） */
    woort_HashMap_t m_values;

    /* 多块时的接续块：被调方的返回值经它的第一个参数流到调用点之后 */
    /* OPTIONAL: 单块的被调方 */ woort_IRv2Block* m_continue;
    /* OPTIONAL: 被调方不返回值，或者是单块的被调方 */ const woort_IRv2Value* m_return;

    /* 被调方入口块的指令拼进调用块时整体后移的量（调用点的位置） */
    uint32_t m_entry_offset;

} _woort_Clone_t;

/* 块参数的类型：types 是块参数个数大小的缓冲区 */
static void _param_types(
    const woort_IRv2Block* b, /* OPTIONAL: 块没有参数时 */ woort_IRv2Type* types)
{
    for (size_t i = 0; i < _woort_vector_size(&b->m_params); ++i)
        types[i] = (*(const woort_IRv2Value* const*)_woort_vector_at(&b->m_params, i))->m_type;
}

/*
 * 被调方变量的克隆。名字留着，前面加上被调方的名字（foo::x）：与调用方自己的同名变量分得开，
 * 调试器按短名字找时带前缀的也算。被调方没有名字时就用原名。多层内联时前缀一路累加：
 * g 的 x 在 f 里是 g::x，f 再内联进 main 就是 f::g::x。
 * 名字都在编译器的字符串池里（woort_IRv2_variable 取的名也是），调用方与被调方共用一个池。
 */
WOORT_NODISCARD static /* OPTIONAL */ woort_IRv2Variable* _clone_variable(
    woort_IRv2Function* caller,
    const woort_IRv2Variable* v,
    const woort_IRv2Function* callee)
{
    woort_IRv2Variable* const copy = _woort_IRv2_new_variable(caller, v->m_type);
    if (copy == NULL || v->m_name == NULL)
        return copy;

    if (callee->m_name == NULL)
    {
        copy->m_name = v->m_name;
        return copy;
    }

    const size_t size = strlen(callee->m_name) + strlen(v->m_name) + 3;
    char* const name = (char*)malloc(size);
    if (name == NULL)
        return NULL;

    (void)snprintf(name, size, "%s::%s", callee->m_name, v->m_name);
    copy->m_name = _woort_StringPool_intern(&caller->m_compiler->m_strings, name);
    free(name);

    return copy->m_name != NULL ? copy : NULL;
}

/* 被调方的源码位置在调用方里的下标（去重；没有源码信息时原样） */
WOORT_NODISCARD static uint32_t _map_srcloc(_woort_Clone_t* k, uint32_t index)
{
    if (index == WOORT_SRCLOC_INVALID_INDEX)
        return index;

    assert(index < _woort_vector_size(&k->m_callee->m_source_locations));

    if (k->m_srclocs[index] != WOORT_SRCLOC_INVALID_INDEX)
        return k->m_srclocs[index];

    const woort_SourceLocation* const location =
        (const woort_SourceLocation*)_woort_vector_at(&k->m_callee->m_source_locations, index);

    uint32_t mapped = WOORT_SRCLOC_INVALID_INDEX;
    for (size_t i = 0; i < _woort_vector_size(&k->m_caller->m_source_locations); ++i)
    {
        if (_woort_SourceLocation_equal(location,
                (const woort_SourceLocation*)_woort_vector_at(&k->m_caller->m_source_locations, i)))
        {
            mapped = (uint32_t)i;
            break;
        }
    }

    if (mapped == WOORT_SRCLOC_INVALID_INDEX &&
        _woort_vector_push_back(&k->m_caller->m_source_locations, 1, location))
    {
        mapped = (uint32_t)(_woort_vector_size(&k->m_caller->m_source_locations) - 1);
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
WOORT_NODISCARD static /* OPTIONAL */ const woort_IRv2Value* _map_read(_woort_Clone_t* k, const woort_IRv2Value* read)
{
    const woort_IRv2Value* mapped = (const woort_IRv2Value*)_map_get(&k->m_values, read);
    if (mapped != NULL)
        return mapped;

    const woort_IRv2Block* const where = read->m_def_block;
    assert(where != NULL && where->m_index < _woort_vector_size(&k->m_callee->m_blocks));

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
 * 被调方的一个不会被读到的值在调用方里对应的值：值属于函数，带不过来，调用方给自己的、
 * 同一个类型的这样一个值。同一个值只建一次。
 */
WOORT_NODISCARD static /* OPTIONAL */ const woort_IRv2Value* _map_never_read(
    _woort_Clone_t* k, const woort_IRv2Value* value)
{
    const woort_IRv2Value* mapped = (const woort_IRv2Value*)_map_get(&k->m_values, value);
    if (mapped != NULL)
        return mapped;

    mapped = _woort_IRv2_new_value(k->m_caller, WOORT_IRv2_VALUE_NEVER_READ, value->m_type);
    if (mapped == NULL || !_map_put(&k->m_values, value, mapped))
        return NULL;

    return mapped;
}

/*
 * 被调方的值 value 在调用方里对应的值。常量原样使用；函数参数换成实参；不会被读到的值换成调用方
 * 自己的；指令的结果、块参数、展开值查表；变量读取换成对克隆变量的另一次读取，读取的时刻
 * 照原样换算（见 _map_read）。返回 NULL 表示 OOM。
 */
WOORT_NODISCARD static /* OPTIONAL */ const woort_IRv2Value* _mapped(
    _woort_Clone_t* k, const woort_IRv2Value* value)
{

    switch (value->m_kind)
    {
    case WOORT_IRv2_VALUE_CONST:
        return value;

    case WOORT_IRv2_VALUE_PARAM:
        return k->m_args[value->m_index];

    case WOORT_IRv2_VALUE_VAR_REF:
        return _map_read(k, value);

    case WOORT_IRv2_VALUE_NEVER_READ:
        return _map_never_read(k, value);

    default:
        break;
    }

    const woort_IRv2Value* const mapped = (const woort_IRv2Value*)_map_get(&k->m_values, value);
    assert(mapped != NULL);
    return mapped;
}

/*
 * 第一遍：建克隆块，预建指令的结果与展开值。做完之后每个将被引用的值都已经在表里，
 * 第二遍填操作数时不必依赖块的排布顺序。
 * order / sources 按被调方的排布顺序记下克隆块与它们的源块下标（入口块除外），
 * *out_count 是它们的个数。
 */
WOORT_NODISCARD static bool _clone_prepare(
    _woort_Clone_t* k,
    const bool* reach,
    uint32_t* out_count,
    woort_IRv2Block*** out_order,
    uint32_t** out_sources)
{
    woort_IRv2Function* const caller = k->m_caller;
    const woort_IRv2Function* const callee = k->m_callee;

    _map_init(&k->m_values);

    const uint32_t block_count = (uint32_t)_woort_vector_size(&callee->m_blocks);
    woort_IRv2Type* types = NULL;
    uint32_t max_params = 0;

    for (uint32_t i = 0; i < block_count; ++i)
    {
        const size_t params = _woort_vector_size(&_woort_IRv2_block_at(callee, i)->m_params);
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

        const woort_IRv2Block* const source = _woort_IRv2_block_at(callee, i);
        _param_types(source, types);

        woort_IRv2Block* const copy =
            _woort_IRv2_new_block(caller, types, (uint32_t)_woort_vector_size(&source->m_params));
        if (copy == NULL)
        {
            ok = false;
            break;
        }

        k->m_blocks[i] = copy;
        order[*out_count] = copy;
        sources[*out_count] = i;
        ++*out_count;

        for (size_t p = 0; ok && p < _woort_vector_size(&source->m_params); ++p)
        {
            ok = _map_put(&k->m_values, *(const woort_IRv2Value* const*)_woort_vector_at(&source->m_params, p),
                *(const woort_IRv2Value* const*)_woort_vector_at(&copy->m_params, p));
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

    /* 变量：每个克隆一份，名字带上被调方的名字；调试变量模式下不内联 */
    if (callee->m_variable_count != 0)
    {
        k->m_variables = (woort_IRv2Variable**)calloc(callee->m_variable_count, sizeof(woort_IRv2Variable*));
        ok = k->m_variables != NULL;
    }

    for (woort_IRv2Variable* v = (woort_IRv2Variable*)_woort_linklist_iter((woort_LinkList_t*)&callee->m_variable_pool);
         ok && v != NULL; v = (woort_IRv2Variable*)_woort_linklist_next(v))
    {
        woort_IRv2Variable* const copy = _clone_variable(caller, v, callee);
        if (copy == NULL)
            ok = false;
        else
            k->m_variables[v->m_index] = copy;
    }

    /* 源码位置：先都记成「还没有」，用到时再去重登记 */
    if (ok)
    {
        const size_t srcloc_count = _woort_vector_size(&callee->m_source_locations);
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

        const woort_IRv2Block* const b = _woort_IRv2_block_at(callee, i);
        for (size_t p = 0; ok && p < _woort_vector_size(&b->m_ops); ++p)
        {
            const woort_IRv2Op_t* const op = _woort_IRv2_op_at(b, p);

            if (op->m_result != NULL)
            {
                /* 按原种类克隆：不返回值的调用的结果（NO_RESULT，不是值）跟着克隆出来的调用 */
                woort_IRv2Value* const copy =
                    _woort_IRv2_new_value(caller, op->m_result->m_kind, op->m_result->m_type);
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
WOORT_NODISCARD static bool _clone_ops(_woort_Clone_t* k, const woort_IRv2Block* source, uint32_t begin, uint32_t end, woort_IRv2Block* to)
{
    woort_IRv2Function* const caller = k->m_caller;

    for (uint32_t i = begin; i < end; ++i)
    {
        const woort_IRv2Op_t* const op = _woort_IRv2_op_at(source, i);

        /*
         * 先在副本上映射操作数，再追加到块里：映射变量读取时要在块里重新读一次，
         * 读的时刻就是这条指令的下标，追加之后块里的指令数已经是下标加一了。
         */
        woort_IRv2Op_t copy = *op;
        copy.m_srcloc = _map_srcloc(k, op->m_srcloc);
        copy.m_args = NULL;
        copy.m_args2 = NULL;
        copy.m_prev_consumer = UINT32_MAX;
        copy.m_prev_effect = UINT32_MAX;

        const uint32_t position = (uint32_t)_woort_vector_size(&to->m_ops);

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
                    spread->m_a = _mapped(k, value->m_a);
                    if (spread->m_a == NULL)
                    {
                        _woort_IRv2_free_array(copy.m_args);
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
                    args[a] = _mapped(k, value);
                    if (args[a] == NULL)
                    {
                        _woort_IRv2_free_array(copy.m_args);
                        return false;
                    }
                }
            }
        }

        /* 单个操作数 */
        if (op->m_a != NULL)
        {
            copy.m_a = _mapped(k, op->m_a);
            if (copy.m_a == NULL)
                {
                    _woort_IRv2_free_array(copy.m_args);
                    return false;
                }
        }

        if (op->m_b != NULL)
        {
            copy.m_b = _mapped(k, op->m_b);
            if (copy.m_b == NULL)
                {
                    _woort_IRv2_free_array(copy.m_args);
                    return false;
                }
        }

        if (op->m_c != NULL)
        {
            copy.m_c = _mapped(k, op->m_c);
            if (copy.m_c == NULL)
                {
                    _woort_IRv2_free_array(copy.m_args);
                    return false;
                }
        }

        /* 写变量：变量换成克隆的 */
        if (op->m_kind == WOORT_IRV2_OP_STORE_VAR)
            copy.m_aux = k->m_variables[((const woort_IRv2Variable*)op->m_aux)->m_index];

        /* 直接调用：克隆出来的那条记进内联链（它是随被调方的函数体进来的） */
        else if (op->m_kind == WOORT_IRV2_OP_CALL)
        {
            if (!_extend_chain(k->m_graph, op, k->m_callee, k->m_outer_chain, copy.m_result))
            {
                _woort_IRv2_free_array(copy.m_args);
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
        if (!_woort_vector_emplace_back(&to->m_ops, 1, &storage))
            {
                _woort_IRv2_free_array(copy.m_args);
                return false;
            }

        *(woort_IRv2Op_t*)storage = copy;
    }

    /* 使用次数由调用方在改动之后统一重算（_woort_IRv2_recompute），这里不逐个登记 */
    (void)caller;
    return true;
}

/* 映射实参数组（count 为 0 时 *out 为 NULL） */
WOORT_NODISCARD static bool _mapped_args(
    _woort_Clone_t* k,
    /* OPTIONAL: count == 0 */ const woort_IRv2Value* const* args,
    uint32_t count,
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
        copy[i] = _mapped(k, args[i]);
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
WOORT_NODISCARD static bool _clone_terminator(_woort_Clone_t* k, const woort_IRv2Block* source, woort_IRv2Block* to)
{
    const woort_IRv2Op_t* const term = &source->m_term;

    if (source->m_terminator == WOORT_IRv2_TERM_RET)
    {
        if (k->m_return != NULL)
        {
            const woort_IRv2Value* const value = _mapped(k, term->m_a);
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
    if (!_mapped_args(k, term->m_args, term->m_argc, &true_args))
        return false;

    bool ok = false;
    if (source->m_terminator == WOORT_IRv2_TERM_BR)
    {
        woort_IRv2Block* const target = k->m_blocks[term->m_target->m_index];
        ok = woort_IRv2_br(to, target, true_args, term->m_argc);
    }
    else
    {

        if (_mapped_args(k, term->m_args2, term->m_argc2, &false_args))
        {
            woort_IRv2Block* const if_true = k->m_blocks[term->m_if_true->m_index];
            woort_IRv2Block* const if_false = k->m_blocks[term->m_if_false->m_index];

            const woort_IRv2Value* const cond = _mapped(k, term->m_a);
            ok = cond != NULL && woort_IRv2_cond_br(to, cond, if_true, true_args, term->m_argc,
                if_false, false_args, term->m_argc2);
        }
    }

    /* 公共接口把实参拷走，这里建的两份放掉 */
    _woort_IRv2_free_array(true_args);
    _woort_IRv2_free_array(false_args);

    if (ok)
        to->m_term.m_srcloc = _map_srcloc(k, term->m_srcloc);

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
WOORT_NODISCARD static bool _inline_call(
    woort_IRv2Inline_t* g,
    woort_IRv2Function* caller,
    woort_IRv2Block* call_block,
    uint32_t position,
    const woort_IRv2Function* callee,
    const _woort_Size_t* callee_size,
    const bool* reach)
{
    woort_IRv2Compiler* const c = caller->m_compiler;
    woort_IRv2Op_t* const call = _woort_IRv2_op_at_mutable(call_block, position);
    woort_IRv2Value* const result = call->m_result;
    const uint32_t old_size = (uint32_t)_woort_vector_size(&call_block->m_ops);

    const bool single = callee_size->m_single_block;
    /* 不返回值的调用，结果不是值（NO_RESULT），也没有使用者 */
    const bool returns = result->m_kind != WOORT_IRv2_VALUE_NO_RESULT && result->m_use_count != 0;

    _woort_Clone_t k;
    memset(&k, 0, sizeof(k));
    k.m_compiler = c;
    k.m_caller = caller;
    k.m_callee = callee;
    k.m_graph = g;
    k.m_outer_chain = (const woort_IRv2Chain_t*)_map_get(&g->m_call_chains, result);

    /* 调用的实参数组：被调方的函数参数换成它们，克隆期间归这里所有，最后放掉 */
    const woort_IRv2Value* const* const call_args = call->m_args;
    k.m_args = call_args;

    woort_Vector_t operands;
    _woort_vector_init(&operands, sizeof(const woort_IRv2Value*));

    uint32_t clone_count = 0;
    woort_IRv2Block** order = NULL;      /* 克隆块，按被调方的排布顺序 */
    uint32_t* sources = NULL;            /* 它们的源块下标 */
    bool ok = _clone_prepare(&k, reach, &clone_count, &order, &sources);

    const woort_IRv2Block* const entry = _woort_IRv2_block_at(callee, 0);
    const uint32_t entry_ops = (uint32_t)_woort_vector_size(&entry->m_ops);
    const uint32_t tail = old_size - position - 1;
    woort_IRv2Op_t saved_term;
    woort_IRv2Terminator_t saved_terminator = WOORT_IRv2_TERM_NONE;

    if (ok)
    {
        /* 接续块：返回值有人要时直接把原调用结果复用为它的第 0 个参数 */
        if (!single)
        {
            k.m_continue = _woort_IRv2_new_block(caller, NULL, 0);
            if (k.m_continue == NULL)
                ok = false;
            else if (returns)
            {
                if (!_woort_vector_push_back(&k.m_continue->m_params, 1, &result))
                {
                    ok = false;
                }
                else
                {
                    result->m_kind = WOORT_IRv2_VALUE_BLOCK_PARAM;
                    result->m_index = 0;
                    result->m_def_block = k.m_continue;
                    result->m_def_op = 0;
                    result->m_extra = NULL;
                    k.m_return = result;
                }
            }
        }

        if (ok && !returns && result->m_kind == WOORT_IRv2_VALUE_RESULT)
        {
            result->m_def_block = NULL;
            result->m_def_op = 0;
        }

        /* 调用的实参不再使用（数组留着，克隆还要读） */
        if (ok)
            ok = _woort_IRv2_touch_operands(call, WOORT_IRv2_TERM_NONE, false, &operands);

        call->m_args = NULL;
        call->m_argc = 0;
    }

    /*
     * 切开调用块。两种情况都先把后半段（调用点之后的指令）拿出去，再把块截到调用点、去掉终结指令：
     *   - 多块：后半段成为接续块的内容，它的终结指令也是接续块的；
     *   - 单块：后半段先放进临时数组，入口块的指令克隆进来（有返回值时再接一条 COPY）之后再接回去。
     * 调用块先去掉终结指令，克隆入口块的指令时才能在里面重新读变量。
     */
    woort_IRv2Op_t* saved_tail = NULL;    /* OPTIONAL: 单块时后半段的临时数组 */
    const int32_t single_shift = (int32_t)entry_ops + (returns ? 1 : 0) - 1;

    if (ok && !single)
    {
        woort_IRv2Block* const cont = k.m_continue;

        if (tail != 0 && !_woort_vector_resize(&cont->m_ops, tail))
            ok = false;

        if (ok)
        {
            if (tail != 0)
                memcpy(cont->m_ops.m_data, _woort_IRv2_op_at(call_block, position + 1), tail * sizeof(woort_IRv2Op_t));

            cont->m_terminator = call_block->m_terminator;
            cont->m_term = call_block->m_term;
        }
    }
    else if (ok && tail != 0)
    {
        saved_tail = (woort_IRv2Op_t*)malloc(tail * sizeof(woort_IRv2Op_t));
        if (saved_tail == NULL)
            ok = false;
        else
            memcpy(saved_tail, _woort_IRv2_op_at(call_block, position + 1), tail * sizeof(woort_IRv2Op_t));
    }

    if (ok)
    {
        saved_term = call_block->m_term;
        saved_terminator = call_block->m_terminator;

        /* 去掉终结指令，截到调用点（调用指令一并去掉） */
        call_block->m_terminator = WOORT_IRv2_TERM_NONE;
        memset(&call_block->m_term, 0, sizeof(call_block->m_term));

        if (!_woort_vector_resize(&call_block->m_ops, position))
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
                _woort_IRv2_shift_definitions(caller, call_block, position + 1u, call_block, single_shift);
        }
        else
        {
            _woort_IRv2_shift_definitions(caller, call_block, position + 1u, k.m_continue, -(int32_t)(position + 1u));
        }
    }

    /* 入口块的指令接在调用块后面（单块时终结指令不变，多块时换成入口块的） */
    if (ok)
        k.m_blocks[0] = call_block;
    k.m_entry_offset = position;

    if (ok)
        ok = _clone_ops(&k, entry, 0, entry_ops, call_block);

    /*
     * 单块：有返回值时在克隆出的入口指令之后追加一条 WOORT_IRV2_OP_COPY，结果仍用原 result。
     * 返回值就是被调方 RET 的那个值映射过来的样子，要在终结指令恢复之前做：映射时可能在块里重新读变量。
     */
    if (ok && single && returns)
    {
        const woort_IRv2Value* const value = _mapped(&k, entry->m_term.m_a);
        woort_IRv2Op_t* const copy_op = value != NULL ? _woort_IRv2_emit(call_block, WOORT_IRV2_OP_COPY) : NULL;
        ok = copy_op != NULL;

        if (ok)
        {
            copy_op->m_a = value;
            copy_op->m_type = result->m_type;
            copy_op->m_result = result;
            copy_op->m_srcloc = _map_srcloc(&k, entry->m_term.m_srcloc);
            result->m_def_block = call_block;
            result->m_def_op = position + entry_ops;
        }
    }

    /* 单块：后半段接回去，终结指令恢复 */
    if (ok && single)
    {
        const uint32_t inserted = entry_ops + (returns ? 1u : 0u);
        if (tail != 0)
        {
            if (!_woort_vector_resize(&call_block->m_ops, position + inserted + tail))
                ok = false;
            else
                memcpy(_woort_IRv2_op_at_mutable(call_block, position + inserted), saved_tail, tail * sizeof(woort_IRv2Op_t));
        }

        call_block->m_term = saved_term;
        call_block->m_terminator = saved_terminator;
    }
    else if (ok)
    {
        ok = _clone_terminator(&k, entry, call_block);
    }

    _woort_IRv2_free_array(saved_tail);

    /* 其余可达块：指令与终结指令 */
    for (uint32_t i = 0; ok && i < clone_count; ++i)
    {
        const woort_IRv2Block* const source = _woort_IRv2_block_at(callee, sources[i]);
        ok = _clone_ops(&k, source, 0, (uint32_t)_woort_vector_size(&source->m_ops), order[i]) &&
            _clone_terminator(&k, source, order[i]);
    }

    /* 块列表：调用块之后依次是克隆块、接续块 */
    if (ok && !single)
    {
        size_t place = _block_index(caller, call_block) + 1;
        for (uint32_t i = 0; ok && i < clone_count; ++i)
            ok = _woort_vector_insert(&caller->m_blocks, place++, &order[i]);

        if (ok)
            ok = _woort_vector_insert(&caller->m_blocks, place, &k.m_continue);
    }

    /*
     * 克隆出来的指令对常量的使用记上（本函数的值在 _woort_IRv2_recompute 里重算）。
     * 接续块里搬过来的后半段是调用方自己的指令，不算；终结指令是经公共接口建的，接口已经登记过使用。
     */
    if (ok)
    {
        const uint32_t inserted = entry_ops + (single && returns ? 1u : 0u);
        for (uint32_t p = position; ok && p < position + inserted; ++p)
            ok = _woort_IRv2_touch_operands(_woort_IRv2_op_at(call_block, p), WOORT_IRv2_TERM_NONE, true, &operands);

        for (uint32_t i = 0; ok && i < clone_count; ++i)
        {
            const woort_IRv2Block* const b = order[i];
            const uint32_t ops = (uint32_t)_woort_vector_size(&b->m_ops);
            for (uint32_t p = 0; ok && p < ops; ++p)
                ok = _woort_IRv2_touch_operands(_woort_IRv2_op_at(b, p), WOORT_IRv2_TERM_NONE, true, &operands);
        }
    }

    /* 失败：没有排进块列表的克隆块要放掉它们的向量（指令的实参数组一并释放） */
    if (!ok)
    {
        bool placed_continue = false;
        for (size_t i = 0; i < _woort_vector_size(&caller->m_blocks); ++i)
            placed_continue = placed_continue || _woort_IRv2_block_at(caller, (uint32_t)i) == k.m_continue;

        for (uint32_t i = 0; order != NULL && i < clone_count; ++i)
        {
            bool placed = false;
            for (size_t b = 0; b < _woort_vector_size(&caller->m_blocks); ++b)
                placed = placed || _woort_IRv2_block_at(caller, (uint32_t)b) == order[i];

            if (!placed)
                _woort_IRv2_dispose_block_contents(order[i], false);
        }

        if (k.m_continue != NULL && !placed_continue)
            _woort_IRv2_dispose_block_contents(k.m_continue, false);
    }

    _woort_IRv2_free_array(call_args);
    free(sources);
    free(order);
    free(k.m_blocks);
    free(k.m_variables);
    free(k.m_srclocs);
    _woort_hashmap_deinit(&k.m_values);
    _woort_vector_deinit(&operands);

    return ok;
}

/* ========================================================================
 * 一个函数里的全部调用点
 * ======================================================================== */

/* 指向调用方（或被调方）并把分析补齐：新插入的块下标还是 0，先重编 */
WOORT_NODISCARD static bool _reach(
    woort_IRv2Cfg_t* cfg,
    const woort_IRv2Function* f)
{
    _woort_IRv2_reindex_blocks(f);
    return _woort_IRv2_cfg_reset(cfg, f) && _woort_IRv2_cfg_ensure(cfg, _WOORT_IRV2_ANALYSIS_REACH);
}

/*
 * 逐个调用点判断、内联。每内联一个调用点，调用方的块与指令都变了（被调方体内可能还有调用），
 * 所以每轮重新扫描：找到第一个要内联的调用点，内联，再来。没有了就结束。
 */
WOORT_NODISCARD static bool _inline_calls(
    woort_IRv2Inline_t* g,
    woort_IRv2Function* f)
{
    /* 进入内联时的规模：挡位 2 的增长预算按它算 */
    _woort_Size_t original;
    if (!_reach(&g->m_caller, f))
        return false;
    _measure(f, g->m_caller.m_reach, &original);

    const woort_SettingInlineCall_t level = _woort_setting_get_optimize_inline_call();
    const bool heuristic = level >= WOORT_SETTING_INLINE_CALL_HEURISTIC;

    /* 每个被调方的估计按函数下标缓存；调用方一轮一算 */
    const uint32_t functions = g->m_graph->m_count;
    uint32_t* const peaks = (uint32_t*)calloc(functions + 1, sizeof(uint32_t));
    uint32_t* const consts = (uint32_t*)calloc(functions + 1, sizeof(uint32_t));
    uint32_t* const windows = (uint32_t*)calloc(functions + 1, sizeof(uint32_t));
    uint8_t* const estimated = (uint8_t*)calloc(functions + 1, 1);

    bool ok = peaks != NULL && consts != NULL && windows != NULL && estimated != NULL;

    while (ok)
    {
        _woort_Size_t caller_size;
        ok = _reach(&g->m_caller, f);
        if (!ok)
            break;

        _measure(f, g->m_caller.m_reach, &caller_size);

        uint32_t caller_peak = 0;
        uint32_t caller_consts = 0;
        uint32_t caller_window = 0;

        memset(estimated, 0, functions + 1);

        /* 调用点在循环里的块；内联让调用方长大，每轮按当前的块数重新分配 */
        uint8_t* in_loop = NULL;
        if (heuristic)
        {
            const uint32_t blocks = (uint32_t)_woort_vector_size(&f->m_blocks);
            in_loop = (uint8_t*)calloc(blocks, 1);

            ok = in_loop != NULL && _woort_IRv2_cfg_ensure(&g->m_caller, _WOORT_IRV2_ANALYSIS_ALL) &&
                _estimate(&g->m_caller, &caller_peak, &caller_consts, &caller_window);

            for (uint32_t i = 0; ok && i < blocks; ++i)
                in_loop[i] = g->m_caller.m_reach[i] && _in_loop(&g->m_caller, i);
        }

        /* 扫描调用点：按排布顺序找到第一个要内联的 */
        woort_IRv2Block* chosen_block = NULL;
        uint32_t chosen_position = 0;
        _woort_Size_t chosen_size;
        const woort_IRv2Function* chosen_callee = NULL;

        const uint32_t blocks = (uint32_t)_woort_vector_size(&f->m_blocks);
        for (uint32_t i = 0; ok && chosen_callee == NULL && i < blocks; ++i)
        {
            if (!g->m_caller.m_reach[i])
                continue;

            woort_IRv2Block* const b = _woort_IRv2_block_at(f, i);
            const uint32_t ops = (uint32_t)_woort_vector_size(&b->m_ops);

            for (uint32_t k = 0; ok && k < ops; ++k)
            {
                const woort_IRv2Op_t* const op = _woort_IRv2_op_at(b, k);
                if (op->m_kind != WOORT_IRV2_OP_CALL)
                    continue;

                const woort_IRv2Function* const callee = (const woort_IRv2Function*)op->m_aux;
                const uint32_t index = callee->m_index;

                _woort_Size_t callee_size;
                if (!_reach(&g->m_callee, callee))
                {
                    ok = false;
                    break;
                }
                _measure(callee, g->m_callee.m_reach, &callee_size);

                if (heuristic && !estimated[index])
                {
                    ok = _woort_IRv2_cfg_ensure(&g->m_callee, _WOORT_IRV2_ANALYSIS_ORDER) &&
                        _estimate(&g->m_callee, &peaks[index], &consts[index], &windows[index]);
                    estimated[index] = 1;
                }

                if (ok && _decide(g, f, op, callee, &caller_size, &callee_size,
                        peaks[index], consts[index], windows[index],
                        caller_peak, caller_consts, caller_window,
                        in_loop != NULL && in_loop[i] != 0, original.m_ops))
                {
                    chosen_block = b;
                    chosen_position = k;
                    chosen_size = callee_size;

                    /* 被调方的可达位图要保留到内联：它用的是 m_callee，换一个被调方就会覆盖 */
                    ok = _inline_call(g, f, chosen_block, chosen_position, callee, &chosen_size,
                        g->m_callee.m_reach);

                    chosen_callee = callee;
                    break;
                }
            }
        }

        free(in_loop);

        if (!ok || chosen_callee == NULL)
            break;

        /* 内联之后结构变了：下标、位置与使用次数重算 */
        ok = _reach(&g->m_caller, f) && _woort_IRv2_recompute(f, g->m_caller.m_reach);
    }

    free(estimated);
    free(windows);
    free(consts);
    free(peaks);
    return ok;
}

/* ========================================================================
 * 插槽的入口
 * ======================================================================== */

WOORT_NODISCARD bool _woort_IRv2_inline_begin(
    woort_IRv2Inline_t* state,
    woort_IRv2Compiler* c,
    const woort_IRv2CallGraph_t* graph)
{
    _woort_IRv2_cfg_init(&state->m_caller);
    _woort_IRv2_cfg_init(&state->m_callee);
    _map_init(&state->m_call_chains);
    state->m_chains = NULL;
    state->m_compiler = NULL;
    state->m_graph = graph;

    /* 调试变量模式保留变量独占的帧槽与调用栈帧的结构，不内联 */
    if (c->m_debug_variables)
        return true;

    /* 挡位 0：只有标注为强制内联的函数才内联 */
    if (_woort_setting_get_optimize_inline_call() == WOORT_SETTING_INLINE_CALL_OFF)
    {
        bool forced = false;
        for (size_t i = 0; i < _woort_vector_size(&c->m_functions) && !forced; ++i)
        {
            forced = (*(woort_IRv2Function* const*)_woort_vector_at(&c->m_functions, i))->m_inline ==
                WOORT_IRv2_INLINE_ALWAYS;
        }

        if (!forced)
            return true;
    }

    state->m_compiler = c;
    return true;
}

void _woort_IRv2_inline_end(
    woort_IRv2Inline_t* state)
{
    _woort_hashmap_deinit(&state->m_call_chains);
    while (state->m_chains != NULL)
    {
        woort_IRv2Chain_t* const next = state->m_chains->m_next;
        free(state->m_chains);
        state->m_chains = next;
    }

    _woort_IRv2_cfg_deinit(&state->m_callee);
    _woort_IRv2_cfg_deinit(&state->m_caller);
}

WOORT_NODISCARD bool _woort_IRv2_inline_caller(
    woort_IRv2Inline_t* state,
    woort_IRv2Function* f)
{
    return _inline_calls(state, f);
}
