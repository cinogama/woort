/*
 * woort_irv2_lower.c
 *
 * IRv2 的 finish()：常量池与静态槽的分配，每个函数的 lowering 流程（CFG、校验、
 * 变量提升、操作数窗口），LIR 编译，以及往 CodeEnv 里填常量、发布导出符号。
 * 指令与终结指令的发射在 woort_irv2_emit.c，校验在 woort_irv2_verify.c。
 */

#include "woort.h"

#include "woort_irv2.h"
#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"

#include <stdlib.h>
#include <string.h>
#include <assert.h>

/* ========================================================================
 * 内部工具
 * ======================================================================== */

WOORT_NODISCARD _woort_IRv2BlockInfo* _woort_IRv2_info(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b)
{
    assert(b->m_function == L->m_f);
    assert(b->m_index < L->m_block_count);
    return &L->m_infos[b->m_index];
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRLabel* _woort_IRv2_label(
    _woort_IRv2LowerFunc* L,
    woort_IRv2Block* b)
{
    assert(_woort_IRv2_info(L, b)->m_reachable);

    if (b->m_lir_label == NULL)
        b->m_lir_label = woort_IRFunction_new_label(L->m_lir);
    return b->m_lir_label;
}

WOORT_NODISCARD bool _woort_IRv2_type_needs_boxing(woort_IRv2Type type)
{
    return type == WOORT_IRv2_TYPE_INT ||
        type == WOORT_IRv2_TYPE_REAL ||
        type == WOORT_IRv2_TYPE_BOOL;
}

static woort_IRv2Block* _block_at(
    const _woort_IRv2LowerFunc* L,
    uint32_t index)
{
    return *(woort_IRv2Block* const*)woort_vector_at(&L->m_f->m_blocks, index);
}

/* 把一个操作数的根追加到列表：展开值给被展开的容器，别名跟到底 */
static bool _push_root(
    woort_Vector* out,
    const woort_IRv2Value* v)
{
    if (v->m_kind == WOORT_IRv2_VALUE_SPREAD ||
        v->m_kind == WOORT_IRv2_VALUE_SPREAD_REST ||
        v->m_kind == WOORT_IRv2_VALUE_SPREAD_STRUCT)
    {
        v = v->m_a;
    }

    v = _woort_IRv2_root(v);
    return woort_vector_push_back(out, 1, &v);
}

static bool _push_roots(
    woort_Vector* out,
    /* OPTIONAL */ const woort_IRv2Value* const* values,
    uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i)
    {
        if (!_push_root(out, values[i]))
            return false;
    }

    return true;
}

WOORT_NODISCARD bool _woort_IRv2_operands(
    const woort_IRv2Op* op,
    woort_IRv2Terminator terminator,
    woort_Vector* out)
{
    if (terminator != WOORT_IRv2_TERM_NONE)
    {
        switch (terminator)
        {
        case WOORT_IRv2_TERM_BR:
            return _push_roots(out, op->m_args, op->m_argc);

        case WOORT_IRv2_TERM_COND_BR:
            return _push_root(out, op->m_a) &&
                _push_roots(out, op->m_args, op->m_argc) &&
                _push_roots(out, op->m_args2, op->m_argc2);

        case WOORT_IRv2_TERM_RET:
            return op->m_a == NULL || _push_root(out, op->m_a);

        default:
            assert(false && "unknown terminator");
            return false;
        }
    }

    switch (op->m_kind)
    {
    case WOORT_IRV2_OP_STORE_VAR:
    case WOORT_IRV2_OP_STORE:
    case WOORT_IRV2_OP_MKPVALUE:
    case WOORT_IRV2_OP_LOADPVALUE:
    case WOORT_IRV2_OP_NEG:
    case WOORT_IRV2_OP_NOT:
    case WOORT_IRV2_OP_CAST:
    case WOORT_IRV2_OP_UNBOX:
    case WOORT_IRV2_OP_CHECK:
    case WOORT_IRV2_OP_ASSERT_TYPE:
    case WOORT_IRV2_OP_MKUNION:
    case WOORT_IRV2_OP_ASTORE:
    case WOORT_IRV2_OP_PANIC:
        return _push_root(out, op->m_a);

    case WOORT_IRV2_OP_ADD:
    case WOORT_IRV2_OP_SUB:
    case WOORT_IRV2_OP_MUL:
    case WOORT_IRV2_OP_DIV:
    case WOORT_IRV2_OP_MOD:
    case WOORT_IRV2_OP_CMP:
    case WOORT_IRV2_OP_AND:
    case WOORT_IRV2_OP_OR:
    case WOORT_IRV2_OP_STOREPVALUE:
    case WOORT_IRV2_OP_CAS:
        return _push_root(out, op->m_a) && _push_root(out, op->m_b);

    case WOORT_IRV2_OP_GET:
        return _push_root(out, op->m_a) && (op->m_b == NULL || _push_root(out, op->m_b));

    case WOORT_IRV2_OP_SET:
    case WOORT_IRV2_OP_SET_OR_INSERT:
        return _push_root(out, op->m_a) && _push_root(out, op->m_b) && _push_root(out, op->m_c);

    case WOORT_IRV2_OP_MKVEC:
    case WOORT_IRV2_OP_MKMAP:
    case WOORT_IRV2_OP_MKSTRUCT:
    case WOORT_IRV2_OP_MKCLOSURE:
    case WOORT_IRV2_OP_CALL:
    case WOORT_IRV2_OP_CALL_VALUE:
        /* CALL_VALUE 的被调方在 m_a 里 */
        return (op->m_kind != WOORT_IRV2_OP_CALL_VALUE || _push_root(out, op->m_a)) &&
            _push_roots(out, op->m_args, op->m_argc);

    case WOORT_IRV2_OP_CALL_NATIVE:
        return _push_roots(out, op->m_args, op->m_argc);

    case WOORT_IRV2_OP_LOAD:
    case WOORT_IRV2_OP_ALOAD:
    case WOORT_IRV2_OP_PACKARGS:
    case WOORT_IRV2_OP_ONCE:
    case WOORT_IRV2_OP_DEBUGTRAP:
    case WOORT_IRV2_OP_NOP:
        return true;

    default:
        assert(false && "unknown instruction");
        return false;
    }
}

/* ========================================================================
 * CFG
 * ======================================================================== */

/* 把块压进遍历栈；已经访问过的不再压 */
static bool _visit(
    _woort_IRv2LowerFunc* L,
    woort_Vector* stack,
    uint32_t stamp,
    const woort_IRv2Block* b)
{
    _woort_IRv2BlockInfo* const info = _woort_IRv2_info(L, b);

    if (info->m_visit_stamp == stamp)
        return true;

    info->m_visit_stamp = stamp;
    return woort_vector_push_back(stack, 1, &b);
}

/* 把块的全部后继压进遍历栈 */
static bool _visit_successors(
    _woort_IRv2LowerFunc* L,
    woort_Vector* stack,
    uint32_t stamp,
    const woort_IRv2Block* b)
{
    for (size_t i = 0; i < woort_vector_size(&b->m_ops); ++i)
    {
        const woort_IRv2Op* const op = (const woort_IRv2Op*)woort_vector_at(&b->m_ops, i);
        if (op->m_kind == WOORT_IRV2_OP_ONCE &&
            !_visit(L, stack, stamp, op->m_target))
        {
            return false;
        }
    }

    if (b->m_terminator == WOORT_IRv2_TERM_BR)
        return _visit(L, stack, stamp, b->m_term.m_target);

    if (b->m_terminator == WOORT_IRv2_TERM_COND_BR)
        return _visit(L, stack, stamp, b->m_term.m_if_true) &&
            _visit(L, stack, stamp, b->m_term.m_if_false);

    return true;
}

/* 从入口出发标记可达的块 */
static bool _mark_reachable(_woort_IRv2LowerFunc* L)
{
    woort_Vector stack;
    woort_vector_init(&stack, sizeof(woort_IRv2Block*));

    const uint32_t stamp = ++L->m_stamp;
    bool ok = _visit(L, &stack, stamp, _block_at(L, 0));

    while (ok && woort_vector_size(&stack) != 0)
    {
        woort_IRv2Block* const b =
            *(woort_IRv2Block* const*)woort_vector_at(&stack, woort_vector_size(&stack) - 1);
        (void)woort_vector_pop_back(&stack);

        _woort_IRv2_info(L, b)->m_reachable = true;
        ok = _visit_successors(L, &stack, stamp, b);
    }

    woort_vector_deinit(&stack);
    return ok;
}

static bool _add_edge(
    _woort_IRv2LowerFunc* L,
    woort_IRv2Block* from,
    woort_IRv2Block* target,
    /* OPTIONAL */ const woort_IRv2Value* const* explicit_args,
    uint32_t explicit_count,
    uint32_t position,
    bool if_true)
{
    _woort_IRv2BlockInfo* const from_info = _woort_IRv2_info(L, from);
    _woort_IRv2BlockInfo* const target_info = _woort_IRv2_info(L, target);

    _woort_IRv2Edge edge;
    edge.m_target = target;
    edge.m_explicit = explicit_args;
    edge.m_explicit_count = explicit_count;
    edge.m_position = position;
    edge.m_terminator = position == UINT32_MAX;
    edge.m_if_true = if_true;
    woort_vector_init(&edge.m_promoted, sizeof(const woort_IRv2Value*));

    const size_t edge_count = woort_vector_size(&from_info->m_edges);
    const size_t pred_count = woort_vector_size(&target_info->m_preds);
    if (!woort_vector_reserve(&from_info->m_edges, edge_count + 1) ||
        !woort_vector_reserve(&target_info->m_preds, pred_count + 1))
    {
        woort_vector_deinit(&edge.m_promoted);
        return false;
    }

    const uint32_t edge_index = (uint32_t)edge_count;
    if (!woort_vector_push_back(&from_info->m_edges, 1, &edge))
    {
        woort_vector_deinit(&edge.m_promoted);
        return false;
    }

    const _woort_IRv2PredRef ref = { from->m_index, edge_index };
    if (!woort_vector_push_back(&target_info->m_preds, 1, &ref))
    {
        (void)woort_vector_pop_back(&from_info->m_edges);
        woort_vector_deinit(&edge.m_promoted);
        return false;
    }

    ++target_info->m_pred_count;
    return true;
}

/*
 * 建可达块的出边与入边。终结指令的边在块尾；ONCE 的边在指令所在的位置，
 * 变量在那条边上的值要按这个位置往前找。
 */
static bool _build_cfg(_woort_IRv2LowerFunc* L)
{
    if (!_mark_reachable(L))
        return false;

    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        woort_vector_init(&L->m_infos[i].m_edges, sizeof(_woort_IRv2Edge));
        woort_vector_init(&L->m_infos[i].m_preds, sizeof(_woort_IRv2PredRef));
        woort_vector_init(&L->m_infos[i].m_snapshots, sizeof(const woort_IRv2Value*));
    }

    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        woort_IRv2Block* const b = _block_at(L, i);
        if (!L->m_infos[i].m_reachable)
            continue;

        for (size_t k = 0; k < woort_vector_size(&b->m_ops); ++k)
        {
            const woort_IRv2Op* const op =
                (const woort_IRv2Op*)woort_vector_at(&b->m_ops, k);
            if (op->m_kind == WOORT_IRV2_OP_ONCE &&
                !_add_edge(L, b, op->m_target, NULL, 0, (uint32_t)k, true))
            {
                return false;
            }
        }

        if (b->m_terminator == WOORT_IRv2_TERM_BR)
        {
            if (!_add_edge(L, b, b->m_term.m_target, b->m_term.m_args, b->m_term.m_argc,
                    UINT32_MAX, true))
                return false;
        }
        else if (b->m_terminator == WOORT_IRv2_TERM_COND_BR)
        {
            if (!_add_edge(L, b, b->m_term.m_if_true, b->m_term.m_args, b->m_term.m_argc,
                    UINT32_MAX, true) ||
                !_add_edge(L, b, b->m_term.m_if_false, b->m_term.m_args2, b->m_term.m_argc2,
                    UINT32_MAX, false))
            {
                return false;
            }
        }
    }

    return true;
}

static void _destroy_infos(const _woort_IRv2LowerFunc* L)
{
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        _woort_IRv2BlockInfo* const info = &L->m_infos[i];

        for (size_t k = 0; k < woort_vector_size(&info->m_edges); ++k)
        {
            woort_vector_deinit(
                &((_woort_IRv2Edge*)woort_vector_at(&info->m_edges, k))->m_promoted);
        }

        woort_vector_deinit(&info->m_edges);
        woort_vector_deinit(&info->m_preds);
        woort_vector_deinit(&info->m_snapshots);
    }
}

/*
 * 可达块的逆后序。被支配的块排在支配它的块之后，变量读取按这个顺序解析，
 * 读到的值一定已经解析过。迭代式的深度优先，不用递归。
 */
WOORT_NODISCARD bool _woort_IRv2_order(_woort_IRv2LowerFunc* L)
{
    typedef struct _Frame
    {
        uint32_t m_block;
        size_t m_next;

    } _Frame;

    const uint32_t count = L->m_block_count;

    L->m_order = (uint32_t*)calloc(count, sizeof(uint32_t));
    L->m_rpo = (uint32_t*)calloc(count, sizeof(uint32_t));
    _Frame* const stack = (_Frame*)malloc(count * sizeof(_Frame));

    bool ok = L->m_order != NULL && L->m_rpo != NULL && stack != NULL;
    if (ok)
    {
        const uint32_t stamp = ++L->m_stamp;
        size_t depth = 0;
        size_t position = count;    /* 后序倒着填：先离开的块名次靠后 */

        L->m_infos[0].m_visit_stamp = stamp;
        stack[depth].m_block = 0;
        stack[depth].m_next = 0;
        ++depth;

        while (depth != 0)
        {
            _Frame* const frame = &stack[depth - 1];
            const _woort_IRv2BlockInfo* const info = &L->m_infos[frame->m_block];

            if (frame->m_next < woort_vector_size(&info->m_edges))
            {
                const _woort_IRv2Edge* const edge = (const _woort_IRv2Edge*)
                    woort_vector_at(&info->m_edges, frame->m_next);
                ++frame->m_next;

                const uint32_t target = edge->m_target->m_index;
                if (L->m_infos[target].m_visit_stamp != stamp)
                {
                    L->m_infos[target].m_visit_stamp = stamp;
                    stack[depth].m_block = target;
                    stack[depth].m_next = 0;
                    ++depth;
                }
            }
            else
            {
                --depth;
                --position;
                L->m_order[position] = frame->m_block;
                L->m_rpo[frame->m_block] = (uint32_t)position;
            }
        }

        /*
         * 不可达的块没有被访问，名次数组的前面留着一串 0，看起来像入口块排了好几次：
         * 把可达块的逆后序挪到前面，名次从 0 起、入口块在首位；不可达的块没有名次。
         */
        L->m_reachable_count = (uint32_t)(count - position);
        if (position != 0)
        {
            const uint32_t* const first = L->m_order + position;

            memmove(L->m_order, first, L->m_reachable_count * sizeof(uint32_t));
            for (uint32_t rank = 0; rank < L->m_reachable_count; ++rank)
                L->m_rpo[L->m_order[rank]] = rank;
        }
    }

    free(stack);
    return ok;
}

/*
 * 支配树：按逆后序迭代求直接支配者（Cooper、Harvey、Kennedy 的做法）。
 * 入口块的直接支配者记成它自己，不可达的块保持 -1。
 */
static uint32_t _common_dominator(
    const _woort_IRv2LowerFunc* L,
    uint32_t a,
    uint32_t b)
{
    const uint32_t* const rpo = L->m_rpo;

    while (a != b)
    {
        while (rpo[a] > rpo[b])
            a = (uint32_t)L->m_idom[a];
        while (rpo[b] > rpo[a])
            b = (uint32_t)L->m_idom[b];
    }

    return a;
}

WOORT_NODISCARD bool _woort_IRv2_dominators(_woort_IRv2LowerFunc* L)
{
    const uint32_t count = L->m_block_count;

    L->m_idom = (int32_t*)calloc(count, sizeof(int32_t));
    if (L->m_idom == NULL)
        return false;

    for (uint32_t i = 0; i < count; ++i)
        L->m_idom[i] = -1;
    L->m_idom[0] = 0;

    bool changed = true;
    while (changed)
    {
        changed = false;

        for (uint32_t rank = 1; rank < L->m_reachable_count; ++rank)
        {
            const uint32_t b = L->m_order[rank];
            const _woort_IRv2BlockInfo* const info = &L->m_infos[b];

            int32_t idom = -1;
            for (uint32_t k = 0; k < info->m_pred_count; ++k)
            {
                const _woort_IRv2PredRef* const ref =
                    (const _woort_IRv2PredRef*)woort_vector_at(&info->m_preds, k);
                const int32_t pred = (int32_t)ref->m_block;

                if (L->m_idom[pred] == -1)
                    continue;

                idom = idom == -1 ? pred : (int32_t)_common_dominator(L, (uint32_t)pred, (uint32_t)idom);
            }

            if (idom != -1 && L->m_idom[b] != idom)
            {
                L->m_idom[b] = idom;
                changed = true;
            }
        }
    }

    return true;
}

WOORT_NODISCARD bool _woort_IRv2_dominates(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* a,
    const woort_IRv2Block* b)
{
    assert(_woort_IRv2_info(L, a)->m_reachable && _woort_IRv2_info(L, b)->m_reachable);

    uint32_t node = b->m_index;
    for (;;)
    {
        if (a->m_index == node)
            return true;

        /* 入口块的直接支配者是它自己：到顶了 */
        if (L->m_idom[node] == (int32_t)node)
            return false;

        node = (uint32_t)L->m_idom[node];
    }
}

/* ========================================================================
 * 变量提升（SSA 模式）
 * ======================================================================== */

/* 块里 position 之前（不含）对变量 v 的最后一次写；position 为 UINT32_MAX 时扫到块尾 */
static const woort_IRv2Op* _last_store(
    const woort_IRv2Block* b,
    const woort_IRv2Variable* v,
    uint32_t position)
{
    const uint32_t end =
        position < woort_vector_size(&b->m_ops) ? position : (uint32_t)woort_vector_size(&b->m_ops);

    for (uint32_t i = end; i-- > 0;)
    {
        const woort_IRv2Op* const op = (const woort_IRv2Op*)woort_vector_at(&b->m_ops, i);
        if (op->m_kind == WOORT_IRV2_OP_STORE_VAR && op->m_aux == v)
            return op;
    }

    return NULL;
}

/* 一趟扫出块里对各变量的最后一次写 */
static void _scan_stores(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b)
{
    _woort_IRv2BlockInfo* const info = _woort_IRv2_info(L, b);
    const woort_IRv2Value** const stores = info->m_var_store;

    for (size_t i = 0; i < woort_vector_size(&b->m_ops); ++i)
    {
        const woort_IRv2Op* const op = (const woort_IRv2Op*)woort_vector_at(&b->m_ops, i);
        if (op->m_kind == WOORT_IRV2_OP_STORE_VAR)
            stores[((const woort_IRv2Variable*)op->m_aux)->m_index] = op->m_a;
    }

    info->m_store_scanned = true;
}

/*
 * 变量在块里 position 处的值（position 为 UINT32_MAX 时是块尾）：
 * 之前有写就是写进去的值，否则是块入口的值。NULL 表示这里没有可用的值。
 */
static const woort_IRv2Value* _value_at(
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b,
    const woort_IRv2Variable* v,
    uint32_t position)
{
    _woort_IRv2BlockInfo* const info = _woort_IRv2_info(L, b);

    if (position == UINT32_MAX)
    {
        if (!info->m_store_scanned)
            _scan_stores(L, b);

        if (info->m_var_store[v->m_index] != NULL)
            return info->m_var_store[v->m_index];
    }
    else
    {
        const woort_IRv2Op* const store = _last_store(b, v, position);
        if (store != NULL)
            return store->m_a;
    }

    return info->m_var_in[v->m_index];
}

/*
 * 变量在块入口的值（按需计算）。
 *
 * 只有一个前驱（且不是自己）时就是它在前驱末尾的值，沿着单前驱链往前找，
 * 链上经过的块入口值都相同，一并记下；有多个前驱或者自环时给块加一个参数，
 * 再从各个前驱求值。参数先登记再递归，所以回边上的实参就是这个参数本身。
 * NULL 表示有条路径上没有写过。
 */
static const woort_IRv2Value* _value_at_entry(
    _woort_IRv2LowerFunc* L,
    woort_IRv2Block* b,
    const woort_IRv2Variable* v)
{
    const uint32_t index = v->m_index;
    woort_IRv2Block* const start = b;
    size_t depth = 0;    /* 从 start 沿单前驱链走到锚点经过的块数 */
    _woort_IRv2BlockInfo* info;

    /* 锚点：入口值已经算出的块、前驱末尾有写的块，或者需要加参数的块 */
    for (;;)
    {
        info = _woort_IRv2_info(L, b);

        if (info->m_var_in[index] != NULL)
            break;

        if (info->m_pred_count != 1)
            break;

        const _woort_IRv2PredRef* const ref =
            (const _woort_IRv2PredRef*)woort_vector_at(&info->m_preds, 0);
        if (ref->m_block == b->m_index)
            break;

        woort_IRv2Block* const pred = _block_at(L, ref->m_block);
        const uint32_t position = ((const _woort_IRv2Edge*)
            woort_vector_at(&_woort_IRv2_info(L, pred)->m_edges, ref->m_edge))->m_position;

        const woort_IRv2Value* const stored = _value_at(L, pred, v, position);
        if (stored != NULL)
        {
            info->m_var_in[index] = stored;
            break;
        }

        /* 前驱的末尾也没有：接着看前驱的入口 */
        b = pred;
        ++depth;
    }

    woort_IRv2Value* param = NULL;   /* 给锚点新加的参数 */
    const woort_IRv2Value* value = info->m_var_in[index];

    if (value == NULL)
    {
        if (info->m_pred_count == 0)
            return NULL;

        param = _woort_IRv2_new_value(L->m_f, WOORT_IRv2_VALUE_BLOCK_PARAM, v->m_type);
        if (param == NULL)
            return NULL;

        param->m_index = (uint32_t)woort_vector_size(&b->m_params);
        param->m_def_block = b;
        param->m_extra = v;   /* 提升出来的参数共用变量的寄存器 */

        if (!woort_vector_push_back(&b->m_params, 1, &param))
            return NULL;

        info->m_var_in[index] = param;
        value = param;
    }

    /* 链上从 start 到锚点之前的块：入口值就是锚点的入口值 */
    b = start;
    for (size_t k = 0; k < depth; ++k)
    {
        _woort_IRv2_info(L, b)->m_var_in[index] = value;
        b = _block_at(L, ((const _woort_IRv2PredRef*)
            woort_vector_at(&_woort_IRv2_info(L, b)->m_preds, 0))->m_block);
    }

    if (param == NULL)
        return value;

    /* 新参数在各个前驱边上的实参 */
    for (uint32_t k = 0; k < info->m_pred_count; ++k)
    {
        const _woort_IRv2PredRef* const ref =
            (const _woort_IRv2PredRef*)woort_vector_at(&info->m_preds, k);
        woort_IRv2Block* const pred = _block_at(L, ref->m_block);
        _woort_IRv2BlockInfo* const pred_info = _woort_IRv2_info(L, pred);
        const uint32_t position = ((const _woort_IRv2Edge*)
            woort_vector_at(&pred_info->m_edges, ref->m_edge))->m_position;

        /* 前驱里在此之前没有写：值是前驱入口的值（入口值可能要递归才能算出来） */
        const woort_IRv2Value* arg = _value_at(L, pred, v, position);
        if (arg == NULL)
            arg = _value_at_entry(L, pred, v);
        if (arg == NULL)
            return NULL;

        _woort_IRv2_use(L->m_f, arg);

        /* 递归可能给别的前驱追加了参数，这条边要重新取 */
        _woort_IRv2Edge* const edge = (_woort_IRv2Edge*)
            woort_vector_at(&pred_info->m_edges, ref->m_edge);
        if (!woort_vector_push_back(&edge->m_promoted, 1, &arg))
            return NULL;
    }

    return param;
}

/*
 * 解析一次变量读取：把它变成指向那个值的别名，使用次数转给那个值。
 * 返回 1 表示已解析，0 表示读到的值自己还没解析（有效的 IR 下不会发生），
 * -1 表示没有值可读。
 */
static int _resolve_read(
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b,
    woort_IRv2Value* read)
{
    const woort_IRv2Variable* const v = (const woort_IRv2Variable*)read->m_extra;
    const woort_IRv2Op* const store = _last_store(b, v, read->m_def_op);

    const woort_IRv2Value* const root =
        store != NULL
            ? _woort_IRv2_root(store->m_a)
            : _woort_IRv2_info(L, b)->m_var_in[v->m_index];

    if (root == NULL)
    {
        assert(false && "a variable is read where no write reaches it");
        return -1;
    }

    if (root->m_kind == WOORT_IRv2_VALUE_VAR_REF)
        return 0;

    /* 块入口的值可能自己也是一次读取、已经解析成了别名：使用次数要记到最终的根上，删除时减的才是同一个值 */
    const woort_IRv2Value* const value = _woort_IRv2_root(root);

    read->m_kind = WOORT_IRv2_VALUE_ALIAS;
    read->m_alias = value;
    read->m_extra = NULL;

    woort_IRv2Value* const target = (woort_IRv2Value*)value;
    target->m_use_count += read->m_use_count;
    target->m_cond_use_count += read->m_cond_use_count;
    read->m_use_count = 0;
    read->m_cond_use_count = 0;
    return 1;
}

static bool _resolve_reads(_woort_IRv2LowerFunc* L)
{
    woort_IRv2Function* const f = L->m_f;
    const uint32_t count = L->m_block_count;

    woort_Vector* const lists = (woort_Vector*)calloc(count, sizeof(woort_Vector));
    woort_Vector pending;
    woort_Vector later;
    woort_vector_init(&pending, sizeof(woort_IRv2Value*));
    woort_vector_init(&later, sizeof(woort_IRv2Value*));

    bool ok = lists != NULL;

    do
    {
        if (!ok)
            break;

        /* 各块的读取按创建顺序放好：同一块里创建顺序就是指令下标的顺序 */
        for (uint32_t i = 0; i < count; ++i)
            woort_vector_init(&lists[i], sizeof(woort_IRv2Value*));

        for (woort_IRv2Value* w = (woort_IRv2Value*)woort_linklist_iter(&f->m_values);
             w != NULL;
             w = (woort_IRv2Value*)woort_linklist_next(w))
        {
            if (w->m_kind != WOORT_IRv2_VALUE_VAR_REF ||
                !_woort_IRv2_info(L, w->m_def_block)->m_reachable)
            {
                continue;
            }

            if (!woort_vector_push_back(&lists[w->m_def_block->m_index], 1, &w))
            {
                ok = false;
                break;
            }
        }

        for (uint32_t rank = 0; ok && rank < L->m_reachable_count; ++rank)
        {
            woort_IRv2Block* const b = _block_at(L, L->m_order[rank]);
            woort_Vector* const list = &lists[b->m_index];

            for (size_t i = 0; i < woort_vector_size(list); ++i)
            {
                woort_IRv2Value* const w = *(woort_IRv2Value* const*)woort_vector_at(list, i);

                const int result = _resolve_read(L, b, w);
                if (result < 0 || (result == 0 && !woort_vector_push_back(&pending, 1, &w)))
                {
                    ok = false;
                    break;
                }
            }
        }

        /* 逆后序下不该剩下；真有就反复重试到不再有进展 */
        bool progress = true;
        while (ok && woort_vector_size(&pending) != 0 && progress)
        {
            progress = false;
            woort_vector_clear(&later);

            for (size_t i = 0; i < woort_vector_size(&pending); ++i)
            {
                woort_IRv2Value* const w = *(woort_IRv2Value* const*)woort_vector_at(&pending, i);

                const int result = _resolve_read(L, w->m_def_block, w);
                if (result < 0 || (result == 0 && !woort_vector_push_back(&later, 1, &w)))
                {
                    ok = false;
                    break;
                }

                progress = progress || result > 0;
            }

            const woort_Vector swap = pending;
            pending = later;
            later = swap;
        }

        ok = ok && woort_vector_size(&pending) == 0;
    } while (0);

    if (lists != NULL)
    {
        for (uint32_t i = 0; i < count; ++i)
            woort_vector_deinit(&lists[i]);
        free(lists);
    }

    woort_vector_deinit(&pending);
    woort_vector_deinit(&later);
    return ok;
}

/*
 * 把函数里每个变量的读取都解析成值，按需生成块参数。
 * 读取的值在块里之前有写时就是那个写，所以只有真正跨块读取的地方才会出现参数。
 */
static bool _promote(_woort_IRv2LowerFunc* L)
{
    woort_IRv2Function* const f = L->m_f;
    const size_t table_size = (size_t)L->m_block_count * f->m_variable_count;

    L->m_var_in_table = (const woort_IRv2Value**)calloc(table_size, sizeof(const woort_IRv2Value*));
    L->m_var_store_table = (const woort_IRv2Value**)calloc(table_size, sizeof(const woort_IRv2Value*));
    if (L->m_var_in_table == NULL || L->m_var_store_table == NULL)
        return false;

    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        L->m_infos[i].m_var_in = L->m_var_in_table + (size_t)i * f->m_variable_count;
        L->m_infos[i].m_var_store = L->m_var_store_table + (size_t)i * f->m_variable_count;
    }

    for (woort_IRv2Value* w = (woort_IRv2Value*)woort_linklist_iter(&f->m_values);
         w != NULL;
         w = (woort_IRv2Value*)woort_linklist_next(w))
    {
        if (w->m_kind != WOORT_IRv2_VALUE_VAR_REF ||
            !_woort_IRv2_info(L, w->m_def_block)->m_reachable)
        {
            continue;
        }

        const woort_IRv2Variable* const v = (const woort_IRv2Variable*)w->m_extra;
        if (_last_store(w->m_def_block, v, w->m_def_op) != NULL)
            continue;

        if (_value_at_entry(L, w->m_def_block, v) == NULL)
        {
            assert(false && "a variable is read where no write reaches it");
            return false;
        }
    }

    return _resolve_reads(L);
}

/* ========================================================================
 * 出 SSA：块参数的削减、活性与直接写入（见 doc/irv2.md 的「出 SSA」）
 * ======================================================================== */

/* 块声明的参数个数，也就是入边上显式实参的个数；变量提升追加的参数排在它们之后 */
static uint32_t _declared_count(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b)
{
    const _woort_IRv2PredRef* const ref =
        (const _woort_IRv2PredRef*)woort_vector_at(&_woort_IRv2_info(L, b)->m_preds, 0);
    const _woort_IRv2Edge* const edge = (const _woort_IRv2Edge*)woort_vector_at(
        &_woort_IRv2_info(L, _block_at(L, ref->m_block))->m_edges, ref->m_edge);

    return edge->m_explicit_count;
}

/* 边上第 k 个参数的实参（声明的在前，提升追加的在后），已经是根 */
WOORT_NODISCARD const woort_IRv2Value* _woort_IRv2_edge_arg(
    const _woort_IRv2Edge* edge,
    uint32_t k)
{
    return _woort_IRv2_root(k < edge->m_explicit_count
        ? edge->m_explicit[k]
        : *(const woort_IRv2Value* const*)woort_vector_at(&edge->m_promoted, k - edge->m_explicit_count));
}

/*
 * 去掉块 b 的第 k 个提升参数。replacement 非空时，读它的地方改读 replacement。
 * 各条边上以它为实参的用途随参数一起去掉。
 */
static void _remove_promoted_param(
    const _woort_IRv2LowerFunc* L,
    woort_IRv2Block* b,
    uint32_t k,
    /* OPTIONAL */ const woort_IRv2Value* replacement)
{
    woort_IRv2Function* const f = L->m_f;
    const uint32_t declared = _declared_count(L, b);
    woort_IRv2Value* const param =
        *(woort_IRv2Value* const*)woort_vector_at(&b->m_params, k);

    /*
     * 各条出边上以它为实参的：进本块的边上只有它自己那一格的用途去掉（那一格随后删掉），
     * 别的边上的改读 replacement。进本块的边上别的变量也可以带着同一个值（一次读取的别名），
     * 那些不算去掉，留给下面跟读取一起转给 replacement。
     */
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        const _woort_IRv2BlockInfo* const info = &L->m_infos[i];
        if (!info->m_reachable)
            continue;

        for (size_t e = 0; e < woort_vector_size(&info->m_edges); ++e)
        {
            _woort_IRv2Edge* const edge = (_woort_IRv2Edge*)woort_vector_at(&info->m_edges, e);
            for (size_t j = 0; j < woort_vector_size(&edge->m_promoted); ++j)
            {
                const woort_IRv2Value** const slot =
                    (const woort_IRv2Value**)woort_vector_at(&edge->m_promoted, j);
                if (_woort_IRv2_root(*slot) != param)
                    continue;

                --param->m_use_count;
                if (edge->m_target == b && j == k - declared)
                    continue;

                assert(replacement != NULL);
                *slot = replacement;
                ++((woort_IRv2Value*)replacement)->m_use_count;
            }
        }
    }

    /* 进本块的边：实参一行去掉 */
    const _woort_IRv2BlockInfo* const info = _woort_IRv2_info(L, b);
    for (size_t p = 0; p < info->m_pred_count; ++p)
    {
        const _woort_IRv2PredRef* const ref =
            (const _woort_IRv2PredRef*)woort_vector_at(&info->m_preds, p);
        _woort_IRv2Edge* const edge = (_woort_IRv2Edge*)woort_vector_at(
            &_woort_IRv2_info(L, _block_at(L, ref->m_block))->m_edges, ref->m_edge);
        const size_t j = k - declared;
        const woort_IRv2Value* const arg = _woort_IRv2_root(
            *(const woort_IRv2Value* const*)woort_vector_at(&edge->m_promoted, j));

        /* 进本块的边上的用途在上面已经去掉了 */
        if (arg != param)
            --((woort_IRv2Value*)arg)->m_use_count;

        (void)woort_vector_erase_at(&edge->m_promoted, j);
    }

    /* 剩下的用途都是读：转给 replacement */
    if (replacement != NULL)
    {
        for (woort_IRv2Value* w = (woort_IRv2Value*)woort_linklist_iter(&f->m_values);
             w != NULL;
             w = (woort_IRv2Value*)woort_linklist_next(w))
        {
            if (w->m_kind == WOORT_IRv2_VALUE_ALIAS && w->m_alias == param)
                w->m_alias = replacement;
        }

        ((woort_IRv2Value*)replacement)->m_use_count += param->m_use_count;
        ((woort_IRv2Value*)replacement)->m_cond_use_count += param->m_cond_use_count;
    }
    else
        assert(param->m_use_count == 0 && param->m_cond_use_count == 0);

    param->m_use_count = 0;
    param->m_cond_use_count = 0;

    /* 块入口的值 */
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        const woort_IRv2Value** const row = L->m_infos[i].m_var_in;
        if (row == NULL)
            continue;

        for (uint32_t v = 0; v < f->m_variable_count; ++v)
        {
            if (row[v] == param)
                row[v] = replacement;
        }
    }

    (void)woort_vector_erase_at(&b->m_params, k);
    for (size_t j = k; j < woort_vector_size(&b->m_params); ++j)
        (*(woort_IRv2Value* const*)woort_vector_at(&b->m_params, j))->m_index = (uint32_t)j;

}

/*
 * 去掉平凡的块参数，反复扫到不再有变化：
 *   - 没人读的参数；
 *   - 其余实参只有一个的参数：各条入边上，不是它自己的实参都是同一个值。
 * 后者处处等于那个值：读它的地方改读那个值，各条边上也就不用再搬。
 * 变量提升只在合流点按需生成参数，一个变量经过合流点时若在哪条路上都没被改写，
 * 生成的参数就是这种。参数可能链在一起（外层循环头的参数以内层循环头的参数为实参），
 * 所以前一层去掉之后，后一层才变得平凡。
 */
static bool _prune_trivial_params(const _woort_IRv2LowerFunc* L)
{
    bool again = true;

    while (again)
    {
        again = false;

        for (uint32_t i = 0; i < L->m_block_count && !again; ++i)
        {
            const _woort_IRv2BlockInfo* const info = &L->m_infos[i];
            if (!info->m_reachable || info->m_pred_count == 0)
                continue;

            woort_IRv2Block* const b = _block_at(L, i);
            const size_t declared = _declared_count(L, b);

            for (size_t k = woort_vector_size(&b->m_params); k-- > declared;)
            {
                woort_IRv2Value* const param =
                    *(woort_IRv2Value* const*)woort_vector_at(&b->m_params, k);
                const bool used = param->m_use_count != 0;

                /* 入边上的实参里，不是这个参数自己的那些是不是同一个值 */
                const woort_IRv2Value* other = NULL;
                bool several = false;

                for (size_t p = 0; p < info->m_pred_count; ++p)
                {
                    const _woort_IRv2PredRef* const ref =
                        (const _woort_IRv2PredRef*)woort_vector_at(&info->m_preds, p);
                    const _woort_IRv2Edge* const edge = (const _woort_IRv2Edge*)woort_vector_at(
                        &_woort_IRv2_info(L, _block_at(L, ref->m_block))->m_edges, ref->m_edge);
                    const woort_IRv2Value* const arg = _woort_IRv2_root(
                        *(const woort_IRv2Value* const*)woort_vector_at(&edge->m_promoted, k - declared));

                    if (arg == param)
                        continue;

                    if (other == NULL)
                        other = arg;
                    else
                        several = several || arg != other;
                }

                if (used && (other == NULL || several))
                    continue;

                _remove_promoted_param(L, b, (uint32_t)k, used ? other : NULL);
                again = true;
                break;
            }
        }
    }

    return true;
}

/* SSA 模式下写变量不产生代码：这些指令对操作数的使用在这里一次性去掉 */
static void _forget_stores(const _woort_IRv2LowerFunc* L)
{
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        if (!L->m_infos[i].m_reachable)
            continue;

        const woort_IRv2Block* const b = _block_at(L, i);
        for (size_t k = 0; k < woort_vector_size(&b->m_ops); ++k)
        {
            const woort_IRv2Op* const op = (const woort_IRv2Op*)woort_vector_at(&b->m_ops, k);
            if (op->m_kind == WOORT_IRV2_OP_STORE_VAR)
            {
                woort_IRv2Value* const root = (woort_IRv2Value*)_woort_IRv2_root(op->m_a);
                assert(root->m_use_count != 0);
                --root->m_use_count;
            }
        }
    }
}

/* 位图：置位、测试 */
#define _BIT_SET(set, bit) ((set)[(bit) >> 6] |= UINT64_C(1) << ((bit) & 63))
#define _BIT_TEST(set, bit) ((((set)[(bit) >> 6] >> ((bit) & 63)) & 1u) != 0u)

/* 给可达块的块参数编号（m_live）；共用寄存器的参数最后有同一个编号 */
static void _index_params(_woort_IRv2LowerFunc* L)
{
    L->m_param_count = 0;
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        if (!L->m_infos[i].m_reachable)
            continue;

        const woort_IRv2Block* const b = _block_at(L, i);
        for (size_t k = 0; k < woort_vector_size(&b->m_params); ++k)
        {
            (*(woort_IRv2Value* const*)woort_vector_at(&b->m_params, k))->m_live = L->m_param_count++;
        }
    }
}

/*
 * 活性位图的存储：各块的 m_uses（块里直接读到的参数）、m_live_out（块末还活着的参数）、
 * 各块自己的参数掩码，三张，按当时的编号。编号之后只会合并，所以分配一次就够。
 */
static bool _alloc_liveness(_woort_IRv2LowerFunc* L)
{
    L->m_param_words = (L->m_param_count + 63) / 64;
    L->m_liveness = NULL;

    if (L->m_param_count == 0)
        return true;

    const size_t blocks = L->m_block_count;
    uint64_t* const sets = (uint64_t*)calloc(blocks * L->m_param_words * 3, sizeof(uint64_t));
    if (sets == NULL)
        return false;

    L->m_liveness = sets;
    for (uint32_t i = 0; i < blocks; ++i)
    {
        L->m_infos[i].m_uses = sets + (size_t)i * L->m_param_words;
        L->m_infos[i].m_live_out = sets + (blocks + (size_t)i) * L->m_param_words;
    }

    return true;
}

/* 块自己的参数的掩码 */
static uint64_t* _own_mask(const _woort_IRv2LowerFunc* L, uint32_t block)
{
    return L->m_liveness + ((size_t)L->m_block_count * 2 + block) * L->m_param_words;
}

/*
 * 各块读到的块参数：指令（写变量的不算，它们不发射）、终结指令、出边上追加的实参。
 * 三张表一起清零：共用寄存器之后编号变了，上一次算出的块末活性不能再用。返回 false 表示 OOM。
 */
static bool _collect_uses(_woort_IRv2LowerFunc* L)
{
    if (L->m_param_count == 0)
        return true;

    const size_t blocks = L->m_block_count;
    (void)memset(L->m_liveness, 0, blocks * L->m_param_words * 3 * sizeof(uint64_t));

    woort_Vector operands;
    woort_vector_init(&operands, sizeof(const woort_IRv2Value*));
    bool ok = true;

    for (uint32_t i = 0; ok && i < blocks; ++i)
    {
        _woort_IRv2BlockInfo* const info = &L->m_infos[i];
        if (!info->m_reachable)
            continue;

        const woort_IRv2Block* const b = _block_at(L, i);
        uint64_t* const own = _own_mask(L, i);

        for (size_t k = 0; k < woort_vector_size(&b->m_params); ++k)
        {
            _BIT_SET(own, (*(const woort_IRv2Value* const*)woort_vector_at(&b->m_params, k))->m_live);
        }

        woort_vector_clear(&operands);
        for (size_t k = 0; ok && k < woort_vector_size(&b->m_ops); ++k)
        {
            const woort_IRv2Op* const op = (const woort_IRv2Op*)woort_vector_at(&b->m_ops, k);
            if (op->m_kind == WOORT_IRV2_OP_STORE_VAR)
                continue;

            ok = _woort_IRv2_operands(op, WOORT_IRv2_TERM_NONE, &operands);
        }

        ok = ok && _woort_IRv2_operands(&b->m_term, b->m_terminator, &operands);

        for (size_t e = 0; ok && e < woort_vector_size(&info->m_edges); ++e)
        {
            const _woort_IRv2Edge* const edge =
                (const _woort_IRv2Edge*)woort_vector_at(&info->m_edges, e);
            ok = woort_vector_size(&edge->m_promoted) == 0 ||
                woort_vector_push_back(&operands, woort_vector_size(&edge->m_promoted), edge->m_promoted.m_data);
        }

        for (size_t j = 0; ok && j < woort_vector_size(&operands); ++j)
        {
            const woort_IRv2Value* const value = _woort_IRv2_root(
                *(const woort_IRv2Value* const*)woort_vector_at(&operands, j));
            if (value->m_kind == WOORT_IRv2_VALUE_BLOCK_PARAM)
                _BIT_SET(info->m_uses, value->m_live);
        }
    }

    woort_vector_deinit(&operands);
    return ok;
}

/*
 * 块末之后，参数的旧值还会不会被读：逆着逆后序迭代到不再变化。
 * 进一个块的每条边都会改写这个块的全部参数，之后读到的都是新值，所以沿着一条出边走出去，
 * 旧值还活着当且仅当：目标块读了它、或者目标块末还活着，并且它不是目标块的参数。
 * 返回 false 表示 OOM（位图没有算完，不能拿去规划直接写）。
 */
static bool _fixpoint(const _woort_IRv2LowerFunc* L)
{
    const uint32_t words = L->m_param_words;
    uint64_t* const scratch = (uint64_t*)malloc(words * sizeof(uint64_t));
    if (scratch == NULL)
        return false;

    bool changed = true;
    while (changed)
    {
        changed = false;

        for (uint32_t rank = L->m_reachable_count; rank-- > 0;)
        {
            const uint32_t i = L->m_order[rank];
            const _woort_IRv2BlockInfo* const info = &L->m_infos[i];
            uint64_t* const out = (uint64_t*)info->m_live_out;

            (void)memset(scratch, 0, words * sizeof(uint64_t));
            for (size_t e = 0; e < woort_vector_size(&info->m_edges); ++e)
            {
                const _woort_IRv2Edge* const edge =
                    (const _woort_IRv2Edge*)woort_vector_at(&info->m_edges, e);
                const uint32_t t = edge->m_target->m_index;
                const uint64_t* const uses = L->m_infos[t].m_uses;
                const uint64_t* const next = L->m_infos[t].m_live_out;
                const uint64_t* const own = _own_mask(L, t);

                for (uint32_t w = 0; w < words; ++w)
                    scratch[w] |= (uses[w] | next[w]) & ~own[w];
            }

            if (memcmp(scratch, out, words * sizeof(uint64_t)) != 0)
            {
                (void)memcpy(out, scratch, words * sizeof(uint64_t));
                changed = true;
            }
        }
    }

    free(scratch);
    return true;
}

/* 并查集：共用寄存器的块参数。查找时顺手把路径压缩（所以 parent 不是 const） */
static uint32_t _class_of(uint32_t* parent, uint32_t x)
{
    while (parent[x] != x)
    {
        parent[x] = parent[parent[x]];
        x = parent[x];
    }

    return x;
}

/* 编号 bit 的参数在块里活着：块里读到它，或者块末它还活着 */
static bool _live_in_block(const _woort_IRv2BlockInfo* info, uint32_t bit)
{
    return _BIT_TEST(info->m_uses, bit) || _BIT_TEST(info->m_live_out, bit);
}

WOORT_NODISCARD bool _woort_IRv2_live_in(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b,
    const woort_IRv2Value* param)
{
    return _live_in_block(_woort_IRv2_info(L, b), param->m_live);
}

/*
 * 同一个变量的两个块参数不在任何一个块里同时活着时，共用一个寄存器。
 * 一个参数是另一个参数在入边上的实参（变量在这条路上没有被改写）时，共用之后这条边上的搬运
 * 「后 = 前」就没有了；循环体的参数与循环出口的参数带着同一个新值时，新值直接写进这个寄存器，
 * 两条边上都不用搬。同一个变量的两个版本是可以同时活着的——合流点之前读出来的值留到合流点
 * 之后再用——那时它们各要各的寄存器。共用按类进行：两类合并之前，任何一对成员都不干扰。
 *
 * 做完之后重新编号：共用寄存器的参数有同一个 m_live，活性按寄存器算，规划直接写入时
 * 「这个寄存器之后还会不会被读」就把同类的参数都算进去。
 * 在第一次活性分析之后、规划之前做。返回 false 表示 OOM。
 */
static bool _classes_clash(const uint64_t* where, uint32_t words, uint32_t a, uint32_t b)
{
    for (uint32_t w = 0; w < words; ++w)
    {
        if ((where[(size_t)a * words + w] & where[(size_t)b * words + w]) != 0)
            return true;
    }

    return false;
}

static bool _coalesce_params(_woort_IRv2LowerFunc* L)
{
    const uint32_t count = L->m_param_count;
    if (count == 0)
        return true;

    uint32_t* const parent = (uint32_t*)malloc(count * sizeof(uint32_t));
    const woort_IRv2Value** const params =
        (const woort_IRv2Value**)malloc(count * sizeof(woort_IRv2Value*));
    const uint32_t words = (L->m_block_count + 63) / 64;
    uint64_t* const where = (uint64_t*)calloc((size_t)count * words, sizeof(uint64_t));
    if (parent == NULL || params == NULL || where == NULL)
    {
        free(parent);
        free(params);
        free(where);
        return false;
    }

    for (uint32_t i = 0; i < count; ++i)
        parent[i] = i;

    /* 参数按下标；每一类在哪些块里活着（位图，按块） */
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        const _woort_IRv2BlockInfo* const info = &L->m_infos[i];
        if (!info->m_reachable)
            continue;

        const woort_IRv2Block* const b = _block_at(L, i);
        for (size_t k = 0; k < woort_vector_size(&b->m_params); ++k)
        {
            const woort_IRv2Value* const param =
                *(const woort_IRv2Value* const*)woort_vector_at(&b->m_params, k);
            params[param->m_live] = param;
        }

        for (uint32_t x = 0; x < count; ++x)
        {
            if (_live_in_block(info, x))
                where[(size_t)x * words + i / 64] |= UINT64_C(1) << (i % 64);
        }
    }

    /* 排在前面的块里的参数并入后面的块里的参数：结果里的指令在后面的块里直接写进这个寄存器 */
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        if (!L->m_infos[i].m_reachable || L->m_infos[i].m_pred_count == 0)
            continue;

        const woort_IRv2Block* const b = _block_at(L, i);
        const uint32_t declared = _declared_count(L, b);

        for (size_t k = declared; k < woort_vector_size(&b->m_params); ++k)
        {
            const woort_IRv2Value* const later =
                *(const woort_IRv2Value* const*)woort_vector_at(&b->m_params, k);
            const uint32_t later_class = _class_of(parent, later->m_live);

            for (uint32_t j = 0; j < i; ++j)
            {
                if (!L->m_infos[j].m_reachable || L->m_infos[j].m_pred_count == 0)
                    continue;

                const woort_IRv2Block* const e = _block_at(L, j);
                const uint32_t e_declared = _declared_count(L, e);

                for (size_t m = e_declared; m < woort_vector_size(&e->m_params); ++m)
                {
                    const woort_IRv2Value* const earlier =
                        *(const woort_IRv2Value* const*)woort_vector_at(&e->m_params, m);
                    const uint32_t earlier_class = _class_of(parent, earlier->m_live);

                    if (earlier->m_extra != later->m_extra || earlier_class == later_class ||
                        _classes_clash(where, words, earlier_class, later_class))
                    {
                        continue;
                    }

                    for (uint32_t w = 0; w < words; ++w)
                        where[(size_t)later_class * words + w] |= where[(size_t)earlier_class * words + w];

                    parent[earlier_class] = later_class;
                }
            }
        }
    }

    /* 重新编号：每一类一个下标；共用寄存器的参数拿到代表的寄存器 */
    uint32_t* const index = (uint32_t*)malloc(count * sizeof(uint32_t));
    free(where);
    if (index == NULL)
    {
        free(parent);
        free(params);
        return false;
    }

    uint32_t classes = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t root = _class_of(parent, i);
        if (root == i)
            index[i] = classes++;
    }

    bool ok = true;
    for (uint32_t i = 0; i < count && ok; ++i)
    {
        const uint32_t root = _class_of(parent, i);
        woort_IRv2Value* const param = (woort_IRv2Value*)params[i];
        param->m_live = index[root];

        if (root == i)
            continue;

        woort_IRv2Value* const representative = (woort_IRv2Value*)params[root];
        if ((representative->m_flags & WOORT_IRV2_VALUE_HAS_LIR) == 0)
        {
            representative->m_lir = woort_IRFunction_new_vreg(L->m_lir);
            representative->m_flags |= WOORT_IRV2_VALUE_HAS_LIR;
        }

        ok = representative->m_lir != NULL;
        param->m_lir = representative->m_lir;
        param->m_flags |= WOORT_IRV2_VALUE_HAS_LIR;
    }

    L->m_param_count = classes;

    free(index);
    free(parent);
    free(params);
    return ok;
}

/* 一条指令读 value 的次数（操作数里出现几次）；返回 -1 表示 OOM */
static int _count_reads(
    const woort_IRv2Op* op,
    woort_IRv2Terminator terminator,
    const woort_IRv2Value* value,
    woort_Vector* operands)
{
    woort_vector_clear(operands);
    if (!_woort_IRv2_operands(op, terminator, operands))
        return -1;

    int count = 0;
    for (size_t k = 0; k < woort_vector_size(operands); ++k)
    {
        count += *(const woort_IRv2Value* const*)woort_vector_at(operands, k) == value;
    }

    return count;
}

/* 块的终结指令与各条出边上追加的实参读 value 的次数；返回 -1 表示 OOM */
static int _count_exit_reads(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b,
    const woort_IRv2Value* value,
    woort_Vector* operands)
{
    int count = _count_reads(&b->m_term, b->m_terminator, value, operands);
    if (count < 0)
        return -1;

    const _woort_IRv2BlockInfo* const info = _woort_IRv2_info(L, b);
    for (size_t e = 0; e < woort_vector_size(&info->m_edges); ++e)
    {
        const _woort_IRv2Edge* const edge = (const _woort_IRv2Edge*)woort_vector_at(&info->m_edges, e);
        for (size_t j = 0; j < woort_vector_size(&edge->m_promoted); ++j)
        {
            count += _woort_IRv2_root(
                *(const woort_IRv2Value* const*)woort_vector_at(&edge->m_promoted, j)) == value;
        }
    }

    return count;
}

/* 与 param 共用寄存器的块参数被一条指令读的次数；返回 -1 表示 OOM */
static int _count_register_reads(
    const woort_IRv2Op* op,
    woort_IRv2Terminator terminator,
    const woort_IRv2Value* param,
    woort_Vector* operands)
{
    woort_vector_clear(operands);
    if (!_woort_IRv2_operands(op, terminator, operands))
        return -1;

    int count = 0;
    for (size_t k = 0; k < woort_vector_size(operands); ++k)
    {
        const woort_IRv2Value* const value =
            *(const woort_IRv2Value* const*)woort_vector_at(operands, k);
        count += value->m_kind == WOORT_IRv2_VALUE_BLOCK_PARAM && value->m_live == param->m_live;
    }

    return count;
}

/* 与 param 共用寄存器的块参数被块 b 的终结指令与各条出边上追加的实参读的次数；-1 表示 OOM */
static int _count_register_exit_reads(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b,
    const woort_IRv2Value* param,
    woort_Vector* operands)
{
    int count = _count_register_reads(&b->m_term, b->m_terminator, param, operands);
    if (count < 0)
        return -1;

    const _woort_IRv2BlockInfo* const info = _woort_IRv2_info(L, b);
    for (size_t e = 0; e < woort_vector_size(&info->m_edges); ++e)
    {
        const _woort_IRv2Edge* const edge = (const _woort_IRv2Edge*)woort_vector_at(&info->m_edges, e);
        for (size_t j = 0; j < woort_vector_size(&edge->m_promoted); ++j)
        {
            const woort_IRv2Value* const arg = _woort_IRv2_root(
                *(const woort_IRv2Value* const*)woort_vector_at(&edge->m_promoted, j));
            count += arg->m_kind == WOORT_IRv2_VALUE_BLOCK_PARAM && arg->m_live == param->m_live;
        }
    }

    return count;
}

/*
 * 链：以 b 结尾的一串块，块块相接：从 b 往前，每一块只有一个前驱，并且都排布在后面那块之前。
 * 中间的块只有一条出边；链首可以有多条出边——for (;;) { …; if (c) break; } 的循环体就是这样，
 * 回边隔着 continue 的合流块与尾块两个空块才发出——它的指令结果沿着这一条路原样流到 b。
 * 链上的块在 b 之前发射，b 的终结指令的边上可以用它们定义的值。
 * chain[0] 是链首，chain[count - 1] 是 b；返回块数。
 */
static uint32_t _chain(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b,
    const woort_IRv2Block** chain)
{
    uint32_t count = 0;
    chain[count++] = b;

    for (;;)
    {
        /* 往前走：最后放进去的那块的前驱 */
        const woort_IRv2Block* const last = chain[count - 1];
        const _woort_IRv2BlockInfo* const info = _woort_IRv2_info(L, last);
        if (info->m_pred_count != 1)
            break;

        const _woort_IRv2PredRef* const ref =
            (const _woort_IRv2PredRef*)woort_vector_at(&info->m_preds, 0);
        const woort_IRv2Block* const pred = _block_at(L, ref->m_block);
        if (pred->m_index >= last->m_index)
            break;

        chain[count++] = pred;

        /* 多条出边的是链首 */
        if (woort_vector_size(&_woort_IRv2_info(L, pred)->m_edges) != 1)
            break;
    }

    for (uint32_t i = 0; i < count / 2; ++i)
    {
        const woort_IRv2Block* const swap = chain[i];
        chain[i] = chain[count - 1 - i];
        chain[count - 1 - i] = swap;
    }

    return count;
}

/*
 * param 的寄存器（连同与它共用寄存器的块参数），从链的第 j 块里第 def_op 条指令之后
 * 是否还会被读。定义要占用这个寄存器，之后读它的地方拿到的就是新值，所以一处都不能有：
 *   - 定义所在块的块末还活着（链上后面的块读它，或者出了链还读它）；
 *   - 定义所在块里，定义之后的指令读它；定义之前、但要到后面的消费者处才发射的指令读它
 *     （结果只用一次、读者在定义之后的那些）；终结指令与出边上的实参读它；
 *   - 定义自己读 desired：CAS 写目的地在先（见函数里的注释）。
 * 返回 1 表示还会被读，0 表示不会，-1 表示 OOM。
 */
static int _param_read_after(
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* const* chain,
    uint32_t j,
    uint32_t def_op,
    const woort_IRv2Value* param,
    woort_Vector* operands)
{
    const woort_IRv2Block* const c = chain[j];
    const _woort_IRv2BlockInfo* const info = _woort_IRv2_info(L, c);

    if (_BIT_TEST(info->m_live_out, param->m_live))
        return 1;

    const woort_IRv2Op* const ops = (const woort_IRv2Op*)c->m_ops.m_data;
    for (size_t q = 0; q < woort_vector_size(&c->m_ops); ++q)
    {
        const woort_IRv2Op* const op = &ops[q];
        if (op->m_kind == WOORT_IRV2_OP_STORE_VAR)
            continue;

        const int reads = _count_register_reads(op, WOORT_IRv2_TERM_NONE, param, operands);
        if (reads < 0)
            return -1;

        /*
         * 定义自己的读取不算：指令读完操作数才写结果槽。只有 CAS 例外，它展开成
         * MOV(dst, expected)、CAS(slot, dst, desired)，写目的地之后才读 desired：
         * desired 在这个寄存器里时直接写，CAS 读到的是 expected，换进去的值就错了
         */
        if (q == def_op)
        {
            if (op->m_kind == WOORT_IRV2_OP_CAS)
            {
                const woort_IRv2Value* const desired = _woort_IRv2_root(op->m_b);
                if (desired->m_kind == WOORT_IRv2_VALUE_BLOCK_PARAM && desired->m_live == param->m_live)
                    return 1;
            }

            continue;
        }

        if (reads == 0)
            continue;

        /* 定义之后读它 */
        if (q > def_op)
            return 1;

        /* 定义之前读它：结果只用一次时这条指令可能推迟到读者那里才发射，读者在定义之后才算 */
        if (op->m_result == NULL || op->m_result->m_use_count != 1)
            continue;

        /* 读者是终结指令的条件：块尾才读 */
        if (op->m_result->m_cond_use_count == 1)
            return 1;

        size_t reader = woort_vector_size(&c->m_ops);
        for (size_t r = q + 1; r < woort_vector_size(&c->m_ops); ++r)
        {
            if (ops[r].m_kind == WOORT_IRV2_OP_STORE_VAR)
                continue;

            const int n = _count_reads(&ops[r], WOORT_IRv2_TERM_NONE, op->m_result, operands);
            if (n < 0)
                return -1;

            if (n != 0)
            {
                reader = r;
                break;
            }
        }

        /* 读者是终结指令或边上的实参（块尾），或者在定义之后 */
        if (reader == woort_vector_size(&c->m_ops) || reader > def_op)
            return 1;
    }

    const int exits = _count_register_exit_reads(L, c, param, operands);
    return exits < 0 ? -1 : (exits != 0 ? 1 : 0);
}

/* value 在链上（第 j 块的 def_op 起）与链上各块的终结边上被读的次数；返回 -1 表示 OOM */
static int _chain_reads(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* const* chain,
    uint32_t count,
    uint32_t j,
    uint32_t def_op,
    const woort_IRv2Value* value,
    woort_Vector* operands)
{
    int total = 0;

    for (uint32_t t = j; t < count; ++t)
    {
        const woort_IRv2Block* const c = chain[t];
        for (size_t q = t == j ? def_op : 0; q < woort_vector_size(&c->m_ops); ++q)
        {
            const woort_IRv2Op* const op = (const woort_IRv2Op*)woort_vector_at(&c->m_ops, q);
            if (op->m_kind == WOORT_IRV2_OP_STORE_VAR)
                continue;

            const int reads = _count_reads(op, WOORT_IRv2_TERM_NONE, value, operands);
            if (reads < 0)
                return -1;
            total += reads;
        }

        const int exits = _count_exit_reads(L, c, value, operands);
        if (exits < 0)
            return -1;
        total += exits;
    }

    return total;
}

/*
 * x 的出边里，不通向 next 的那些上，有没有与 param 共用寄存器的块参数要搬进 src 以外的值。
 */
static bool _other_edge_writes(
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* x,
    const woort_IRv2Block* next,
    const woort_IRv2Value* src,
    const woort_IRv2Value* param)
{
    const _woort_IRv2BlockInfo* const info = _woort_IRv2_info(L, x);

    for (size_t e = 0; e < woort_vector_size(&info->m_edges); ++e)
    {
        const _woort_IRv2Edge* const edge =
            (const _woort_IRv2Edge*)woort_vector_at(&info->m_edges, e);
        if (edge->m_target == next)
            continue;

        for (size_t k = 0; k < woort_vector_size(&edge->m_target->m_params); ++k)
        {
            const woort_IRv2Value* const q =
                *(const woort_IRv2Value* const*)woort_vector_at(&edge->m_target->m_params, k);

            if (q->m_use_count != 0 && q->m_live == param->m_live &&
                _woort_IRv2_root(_woort_IRv2_edge_arg(edge, (uint32_t)k)) != src)
            {
                return true;
            }
        }
    }

    return false;
}

/*
 * 规划哪些定义直接写进目标块参数的寄存器。
 *
 * 边上的搬运是「参数 = 实参」。实参是链上一条指令的结果时，若参数的寄存器从那条指令之后
 * 到跳转都不再被读，就让那条指令直接以参数的寄存器为目标，这条搬运就不需要了。
 * 结果可以还有别的用途，只要都在这条链上和链尾的终结边上：那之后它的寄存器被进目标块的边改写。
 * 一个寄存器在一条链上只直接写一次；多条出边的链首被它的每条出边各算一次，所以一个块里也只直接写一次
 * （x0 = a; x2 = b; if (c) { x2 = x0 } else { x2 = x2 % m }：x0 与 x2 的新值都直接写进 x2 的寄存器就互相盖掉）。
 * 都要在发射之前做完：一条链上前面的块先发射。
 */
static bool _plan_direct(_woort_IRv2LowerFunc* L)
{
    if (L->m_param_count == 0)
        return true;

    const size_t blocks = L->m_block_count;
    const size_t words = L->m_param_words;
    const woort_IRv2Block** const chain =
        (const woort_IRv2Block**)malloc(blocks * sizeof(woort_IRv2Block*));
    const woort_IRv2Value** const taken =
        (const woort_IRv2Value**)malloc(L->m_param_count * sizeof(woort_IRv2Value*));
    /* 各块里已经有定义直接写进去的寄存器（位图，按块） */
    uint64_t* const taken_in = (uint64_t*)calloc(blocks * words, sizeof(uint64_t));
    woort_Vector operands;
    woort_vector_init(&operands, sizeof(const woort_IRv2Value*));

    bool ok = chain != NULL && taken != NULL && taken_in != NULL;

    for (uint32_t i = 0; ok && i < blocks; ++i)
    {
        const _woort_IRv2BlockInfo* const info = &L->m_infos[i];
        if (!info->m_reachable)
            continue;

        woort_IRv2Block* const b = _block_at(L, i);
        const uint32_t count = _chain(L, b, chain);
        size_t taken_count = 0;

        for (size_t e = 0; ok && e < woort_vector_size(&info->m_edges); ++e)
        {
            const _woort_IRv2Edge* const edge = (const _woort_IRv2Edge*)woort_vector_at(&info->m_edges, e);
            if (!edge->m_terminator)
                continue;

            for (size_t k = 0; ok && k < woort_vector_size(&edge->m_target->m_params); ++k)
            {
                const woort_IRv2Value* const param =
                    *(const woort_IRv2Value* const*)woort_vector_at(&edge->m_target->m_params, k);
                if (param->m_use_count == 0)
                    continue;

                const woort_IRv2Value* const src = _woort_IRv2_edge_arg(edge, (uint32_t)k);
                /* 一条定义只直接写一个寄存器：后面的边再要它（比如循环出口），搬一次 */
                if (src->m_kind != WOORT_IRv2_VALUE_RESULT || src->m_cond_use_count != 0 ||
                    (src->m_flags & WOORT_IRV2_VALUE_DIRECT) != 0)
                {
                    continue;
                }

                /* 定义在链上的哪一块 */
                uint32_t j = count;
                for (uint32_t t = 0; t < count; ++t)
                {
                    if (chain[t] == src->m_def_block)
                    {
                        j = t;
                        break;
                    }
                }
                if (j == count)
                    continue;

                /*
                 * 定义所在的块不是链尾时，它的其它出边上不能有写这个寄存器的搬运（可能提前到分支之前，
                 * 链上这条路也会执行）：目标块里共用这个寄存器的参数，实参得就是 src 本身。
                 */
                if (j + 1 < count && _other_edge_writes(L, chain[j], chain[j + 1], src, param))
                    continue;

                /* 这个寄存器在链上、在定义所在的块里都已经有定义直接写进来了 */
                bool already = _BIT_TEST(taken_in + (size_t)src->m_def_block->m_index * words, param->m_live);
                for (size_t n = 0; n < taken_count && !already; ++n)
                    already = taken[n]->m_live == param->m_live;
                if (already)
                    continue;

                const int read_after =
                    _param_read_after(L, chain, j, src->m_def_op, param, &operands);
                const int reads =
                    read_after == 0 ? _chain_reads(L, chain, count, j, src->m_def_op, src, &operands) : 0;

                if (read_after < 0 || reads < 0)
                {
                    ok = false;
                    break;
                }

                if (read_after != 0 || (uint32_t)reads != src->m_use_count)
                    continue;

                ((woort_IRv2Value*)src)->m_flags |= WOORT_IRV2_VALUE_DIRECT;
                ((woort_IRv2Value*)src)->m_extra = param;
                taken[taken_count++] = param;
                _BIT_SET(taken_in + (size_t)src->m_def_block->m_index * words, param->m_live);
            }
        }
    }

    woort_vector_deinit(&operands);
    free(taken_in);
    free((void*)chain);
    free((void*)taken);

    return ok;
}

/* ========================================================================
 * 调试模式的变量
 * ======================================================================== */

/* 调试模式：每个变量独占一个寄存器，有名字的记进调试信息 */
static bool _create_homes(_woort_IRv2LowerFunc* L)
{
    for (woort_IRv2Variable* v =
             (woort_IRv2Variable*)woort_linklist_iter(&L->m_f->m_variable_pool);
         v != NULL;
         v = (woort_IRv2Variable*)woort_linklist_next(v))
    {
        v->m_home = woort_IRFunction_new_vreg(L->m_lir);
        if (v->m_home == NULL)
            return false;

        if (v->m_name != NULL)
            woort_IRFunction_record_local_var(L->m_lir, v->m_name, v->m_home);
    }

    return true;
}

/* 块里第 position 条指令起对变量 v 的第一次写；没有则 UINT32_MAX */
static uint32_t _next_store(
    const woort_IRv2Block* b,
    const woort_IRv2Variable* v,
    uint32_t position)
{
    const woort_IRv2Op* const ops = (const woort_IRv2Op*)b->m_ops.m_data;

    for (uint32_t i = position; i < woort_vector_size(&b->m_ops); ++i)
    {
        if (ops[i].m_kind == WOORT_IRV2_OP_STORE_VAR && ops[i].m_aux == v)
            return i;
    }

    return UINT32_MAX;
}

/* 沿出边往前走的一步：到哪个块，一路上有没有写过变量 */
typedef struct _woort_IRv2Reach
{
    uint32_t m_block;
    bool m_clobbered;

} _woort_IRv2Reach;

/*
 * 块 b 第 from 条指令起、第 until 条之前的出边的目标压进队列：ONCE 在指令的位置；until 为 UINT32_MAX 时
 * 连同块末终结指令的边。clobbered 是走这条边出去之后变量算不算写过。返回 false 表示 OOM。
 */
static bool _push_exits(
    const woort_IRv2Block* b,
    uint32_t from,
    uint32_t until,
    bool clobbered,
    woort_Vector* queue)
{
    _woort_IRv2Reach reach;
    reach.m_clobbered = clobbered;

    const woort_IRv2Op* const ops = (const woort_IRv2Op*)b->m_ops.m_data;
    const uint32_t count = (uint32_t)woort_vector_size(&b->m_ops);
    for (uint32_t i = from; i < until && i < count; ++i)
    {
        if (ops[i].m_kind != WOORT_IRV2_OP_ONCE)
            continue;

        reach.m_block = ops[i].m_target->m_index;
        if (!woort_vector_push_back(queue, 1, &reach))
            return false;
    }

    if (until != UINT32_MAX)
        return true;

    if (b->m_terminator == WOORT_IRv2_TERM_BR)
    {
        reach.m_block = b->m_term.m_target->m_index;
        return woort_vector_push_back(queue, 1, &reach);
    }

    if (b->m_terminator == WOORT_IRv2_TERM_COND_BR)
    {
        reach.m_block = b->m_term.m_if_true->m_index;
        if (!woort_vector_push_back(queue, 1, &reach))
            return false;

        reach.m_block = b->m_term.m_if_false->m_index;
        return woort_vector_push_back(queue, 1, &reach);
    }

    return true;
}

/* 块 x 从第 from 条指令到块尾、连同终结指令，读 value 的次数（找到一次就停）；-1 表示 OOM */
static int _reads_from(
    const woort_IRv2Block* x,
    uint32_t from,
    const woort_IRv2Value* value,
    woort_Vector* operands)
{
    for (uint32_t i = from; i < woort_vector_size(&x->m_ops); ++i)
    {
        const int reads = _count_reads((const woort_IRv2Op*)woort_vector_at(&x->m_ops, i),
            WOORT_IRv2_TERM_NONE, value, operands);
        if (reads != 0)
            return reads;
    }

    return _count_reads(&x->m_term, x->m_terminator, value, operands);
}

/*
 * 读取 read 在别的块里的用途会不会读到变量被改写之后的值：从读取点沿出边往前走，
 * 带着一路上有没有写过这个变量。
 *   - 没写过时进到的块：块内第一次写之前的用途读到的还是读取点的值，之后的（含终结指令）是新值；
 *   - 写过之后到达的块：里面只要有用途就是新值。
 * once 的边在块中间出去，按它在块里相对于那个块内第一次写的位置算写过没写过。
 * 用途只能在读取所在的块支配的块里，别的块只是路过。回到读取所在的块不算，那是下一轮的读取。
 * 返回 1 表示有用途会读到新值，0 表示没有，-1 表示 OOM。
 */
static int _later_use_clobbered(
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Value* read,
    woort_Vector* operands,
    woort_Vector* queue)
{
    const woort_IRv2Block* const b = read->m_def_block;
    const woort_IRv2Variable* const v = (const woort_IRv2Variable*)read->m_extra;

    const uint32_t clean = ++L->m_stamp;      /* 到达时一路上没写过 */
    const uint32_t clobbered = ++L->m_stamp;  /* 到达时一路上写过 */

    woort_vector_clear(queue);
    if (!_push_exits(b, read->m_def_op, UINT32_MAX, false, queue))
        return -1;

    while (woort_vector_size(queue) != 0)
    {
        const _woort_IRv2Reach reach =
            *(const _woort_IRv2Reach*)woort_vector_at(queue, woort_vector_size(queue) - 1);
        (void)woort_vector_pop_back(queue);

        const woort_IRv2Block* const x = _block_at(L, reach.m_block);
        _woort_IRv2BlockInfo* const info = _woort_IRv2_info(L, x);

        /* 被支配的块的前驱也被支配：不被支配的块后面没有要看的块，不进去 */
        if (!_woort_IRv2_dominates(L, b, x))
            continue;

        if (x == b ||
            info->m_visit_stamp == clobbered ||
            (!reach.m_clobbered && info->m_visit_stamp == clean))
        {
            continue;
        }

        info->m_visit_stamp = reach.m_clobbered ? clobbered : clean;

        const uint32_t next = _next_store(x, v, 0);

        /* 进来时没写过：块内第一次写之前的用途读到的还是读取点的值 */
        if (reach.m_clobbered || next != UINT32_MAX)
        {
            const int reads = _reads_from(x, reach.m_clobbered ? 0 : next, read, operands);
            if (reads < 0)
                return -1;

            if (reads != 0)
                return 1;
        }

        /* 往后走：once 的边按它在块里的位置算，块内写过之后才出去的（以及终结指令的边）算写过 */
        const bool pushed = reach.m_clobbered ? _push_exits(x, 0, UINT32_MAX, true, queue)
            : next == UINT32_MAX ? _push_exits(x, 0, UINT32_MAX, false, queue)
            : _push_exits(x, 0, next, false, queue) &&
                _push_exits(x, next + 1, UINT32_MAX, true, queue);
        if (!pushed)
            return -1;
    }

    return 0;
}

/*
 * 调试模式的变量读取在使用它的指令里读变量的寄存器，读到的是那时的值；而读取的值是读取点的值
 * （woort_IRv2_load_var），所以从读取点到用途之间这个寄存器不能被改写。
 *
 * 本块里，读取点之后、对同一个变量的下一次写之前的用途没有问题，之后的用途（含终结指令）读到的是新值；
 * 别的块里的用途看从本块末尾过去的路上有没有写过（_later_use_clobbered）。
 * 有用途会读到新值的读取，在读取点先把寄存器里的值读进自己的寄存器（m_lir，设有 SNAPSHOT），
 * 记进所在块的 m_snapshots，发射到读取位置时读出来。其余的读取直接读寄存器，m_index 记下本块里
 * 读取点之后第一次写的位置：读它的指令推迟到后面发射（下沉、融进条件跳转的比较）时不能越过它，
 * 在别的块里推迟时看那个块里的第一次写（m_first_store，_read_limit）。
 * 返回 false 表示 OOM。
 */
static bool _plan_debug_reads(_woort_IRv2LowerFunc* L)
{
    woort_IRv2Function* const f = L->m_f;

    /* 每个变量最近一次找到的下一次写：同一个块里更靠后的读取点之前没有别的写时直接复用 */
    typedef struct _NextStore
    {
        const woort_IRv2Block* m_block;
        uint32_t m_next;

    } _NextStore;

    _NextStore* const found = (_NextStore*)calloc(f->m_variable_count, sizeof(_NextStore));
    woort_Vector operands;
    woort_Vector queue;
    woort_vector_init(&operands, sizeof(const woort_IRv2Value*));
    woort_vector_init(&queue, sizeof(_woort_IRv2Reach));

    bool ok = found != NULL;

    for (woort_IRv2Value* w = (woort_IRv2Value*)woort_linklist_iter(&f->m_values);
         ok && w != NULL;
         w = (woort_IRv2Value*)woort_linklist_next(w))
    {
        if (w->m_kind != WOORT_IRv2_VALUE_VAR_REF ||
            !_woort_IRv2_info(L, w->m_def_block)->m_reachable)
        {
            continue;
        }

        const woort_IRv2Block* const b = w->m_def_block;
        const woort_IRv2Variable* const v = (const woort_IRv2Variable*)w->m_extra;
        const woort_IRv2Op* const ops = (const woort_IRv2Op*)b->m_ops.m_data;
        const uint32_t count = (uint32_t)woort_vector_size(&b->m_ops);

        _NextStore* const next = &found[v->m_index];
        if (next->m_block != b || next->m_next < w->m_def_op)
        {
            next->m_block = b;
            next->m_next = _next_store(b, v, w->m_def_op);
        }

        /* 下一次写之前的用途 */
        const uint32_t end = next->m_next < count ? next->m_next : count;
        uint32_t safe = 0;
        for (uint32_t i = w->m_def_op; ok && i < end && safe != w->m_use_count; ++i)
        {
            const int reads = _count_reads(&ops[i], WOORT_IRv2_TERM_NONE, w, &operands);
            if (reads < 0)
                ok = false;
            else
                safe += (uint32_t)reads;
        }

        bool snapshot = false;
        if (ok && safe != w->m_use_count)
        {
            /* 本块里用途之前就写了：别的块里的用途也在写之后 */
            if (next->m_next != UINT32_MAX)
            {
                snapshot = true;
            }
            else
            {
                const int reads = _count_reads(&b->m_term, b->m_terminator, w, &operands);
                if (reads < 0)
                {
                    ok = false;
                }
                else if (safe + (uint32_t)reads != w->m_use_count)
                {
                    /* 用途在别的块里 */
                    const int clobbered = _later_use_clobbered(L, w, &operands, &queue);
                    ok = clobbered >= 0;
                    snapshot = clobbered > 0;
                }
            }
        }

        if (!ok)
            break;

        if (!snapshot)
        {
            w->m_index = next->m_next;
            continue;
        }

        _woort_IRv2BlockInfo* const info = _woort_IRv2_info(L, b);
        const size_t kept = woort_vector_size(&info->m_snapshots);

        /* 同一块里的读取按创建顺序排，创建顺序就是读取位置的顺序 */
        assert(kept == 0 ||
            (*(const woort_IRv2Value* const*)woort_vector_at(&info->m_snapshots, kept - 1))->m_def_op <=
                w->m_def_op);

        w->m_lir = woort_IRFunction_new_vreg(L->m_lir);
        ok = w->m_lir != NULL && woort_vector_push_back(&info->m_snapshots, 1, &w);

        if (ok)
            w->m_flags |= WOORT_IRV2_VALUE_HAS_LIR | WOORT_IRV2_VALUE_SNAPSHOT;
    }

    free(found);
    woort_vector_deinit(&operands);
    woort_vector_deinit(&queue);
    return ok;
}

/* 窗口取函数里最大的静态操作数个数，不超过 WOORT_IRV2_WINDOW_MAX；放不进的消费者走压栈路径 */
static void _plan_window(_woort_IRv2LowerFunc* L)
{
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        if (!L->m_infos[i].m_reachable)
            continue;

        const woort_IRv2Block* const b = _block_at(L, i);
        for (size_t k = 0; k < woort_vector_size(&b->m_ops); ++k)
        {
            const woort_IRv2Op* const op = (const woort_IRv2Op*)woort_vector_at(&b->m_ops, k);
            if (!_woort_IRv2_is_consumer(op->m_kind))
                continue;

            uint32_t need = op->m_static_count;
            if (need == UINT32_MAX)
                continue;

            /* 变参函数多一个计数实参 */
            if (op->m_kind == WOORT_IRV2_OP_CALL &&
                ((const woort_IRv2Function*)op->m_aux)->m_variadic)
            {
                ++need;
            }

            if (need > WOORT_IRV2_WINDOW_MAX)
                need = WOORT_IRV2_WINDOW_MAX;
            if (need > L->m_window)
                L->m_window = need;
        }
    }

    L->m_lir->m_operand_window = L->m_window;
}

/* ========================================================================
 * 循环旋转
 * ======================================================================== */

/*
 * 循环头的指令只有条件的计算时，把回边改成直接回到条件跳转的两边，条件在循环尾再算一遍：
 *
 *   entry → H: c = f(…); cond_br(c, A, B)        entry → H: c = f(…); cond_br(c, A, B)
 *   …                                             …
 *   L: br H                                       L: c' = f'(…); cond_br(c', A, B)
 *
 * 每轮迭代少一条无条件的回边跳转；woolang 的 for / while 循环（条件在循环头）由此与手写 LIR 的
 * 循环（条件在底部）每轮指令数相同。H 里的指令必须可以重算（运算与比较，不会陷入、没有副作用），
 * 结果只在 H 里用（后面的指令、条件、H 出边上的实参）：回边不再经过 H，别处读到的会是上一轮的值。
 * 在 H 里创建的变量读取、H 自己声明的参数，在 L 里换成读 L 末尾的变量、读回边上的实参——那正是
 * 下一轮进 H 时的值；H 用的是在之前块里创建的值（比如循环前读出一次的变量）时照用那个值，
 * 那次读取发生在循环之前，不是每轮重读。在 H 里创建、却在 H 之外用的读取换不了，这样的回边不旋转。
 */

/* 可以搬到最后再算一遍的指令：运算、比较与逻辑，INT 转 BOOL 的 cast（与 0 比较），不会陷入、没有副作用 */
static bool _recomputable(const woort_IRv2Op* op)
{
    switch (op->m_kind)
    {
    case WOORT_IRV2_OP_ADD:
    case WOORT_IRV2_OP_SUB:
    case WOORT_IRV2_OP_MUL:
    case WOORT_IRV2_OP_NEG:
    case WOORT_IRV2_OP_CMP:
    case WOORT_IRV2_OP_AND:
    case WOORT_IRV2_OP_OR:
    case WOORT_IRV2_OP_NOT:
        return true;

    case WOORT_IRV2_OP_CAST:
        return op->m_type == WOORT_IRv2_TYPE_BOOL && op->m_a->m_type == WOORT_IRv2_TYPE_INT;

    default:
        return false;
    }
}

typedef struct _woort_IRv2Rotation
{
    _woort_IRv2LowerFunc* m_l;
    const woort_IRv2Block* m_head;          /* 循环头 */
    const _woort_IRv2Edge* m_back;          /* 回边 latch → head，带着 head 声明的参数的实参 */
    woort_IRv2Block* m_latch;               /* 循环尾：拷贝追加在它后面 */
    /* OPTIONAL */ const woort_IRv2Value* const* m_copies;   /* head 第 k 条指令的结果在 latch 里的拷贝 */

} _woort_IRv2Rotation;

/*
 * head 里用的值，在 latch 里对应什么。别名换成同样类型的别名。NULL 表示出错（不认识的值或 OOM）。
 * 变量读取按读取位置区分：在 head 里创建的是每轮进 head 时的重读，换成 latch 末尾的读取；
 * 在别的块（循环之前）创建的读取只发生过一次，照用那个值。
 */
static const woort_IRv2Value* _at_latch(const _woort_IRv2Rotation* r, const woort_IRv2Value* value)
{
    const woort_IRv2Value* const root = _woort_IRv2_root(value);
    const woort_IRv2Value* mapped = NULL;

    switch (root->m_kind)
    {
    case WOORT_IRv2_VALUE_RESULT:
        mapped = root->m_def_block == r->m_head ? r->m_copies[root->m_def_op] : value;
        break;

    case WOORT_IRv2_VALUE_BLOCK_PARAM:
        /* head 声明的参数：回边上的实参 */
        if (root->m_def_block != r->m_head || root->m_index >= r->m_back->m_explicit_count)
            mapped = value;
        else
            mapped = _woort_IRv2_root(r->m_back->m_explicit[root->m_index]);
        break;

    case WOORT_IRv2_VALUE_VAR_REF:
        /* 读取位置在 head 里才是下一轮进 head 时的重读 */
        mapped = root->m_def_block == r->m_head
                     ? woort_IRv2_load_var(r->m_latch, (const woort_IRv2Variable*)root->m_extra)
                     : value;
        break;

    default:
        /* 常量、函数参数、捕获值、别的块的参数：latch 里照用 */
        mapped = value;
        break;
    }

    if (mapped == NULL)
        return NULL;

    return value == root ? mapped : woort_IRv2_cast(r->m_latch, mapped, value->m_type);
}

/* 在 latch 里照 op 的样子再算一遍，操作数已经换好 */
static const woort_IRv2Value* _copy_op(
    woort_IRv2Block* latch,
    const woort_IRv2Op* op,
    const woort_IRv2Value* a,
    /* OPTIONAL */ const woort_IRv2Value* b)
{
    switch (op->m_kind)
    {
    case WOORT_IRV2_OP_ADD:
        return woort_IRv2_add(latch, a, b);

    case WOORT_IRV2_OP_SUB:
        return woort_IRv2_sub(latch, a, b);

    case WOORT_IRV2_OP_MUL:
        return woort_IRv2_mul(latch, a, b);

    case WOORT_IRV2_OP_NEG:
        return woort_IRv2_neg(latch, a);

    case WOORT_IRV2_OP_CMP:
        return woort_IRv2_cmp(latch, op->m_predicate, a, b);

    case WOORT_IRV2_OP_AND:
        return woort_IRv2_and(latch, a, b);

    case WOORT_IRV2_OP_OR:
        return woort_IRv2_or(latch, a, b);

    case WOORT_IRV2_OP_CAST:
        /* 只有 INT 转 BOOL 会到这里（_recomputable） */
        return woort_IRv2_cast(latch, a, op->m_type);

    default:
    {
        assert(op->m_kind == WOORT_IRV2_OP_NOT);
        return woort_IRv2_not(latch, a);
    }
    }
}

/*
 * 值在 head 里的使用次数：head 的指令、条件、出边上的实参。返回 -1 表示 OOM。
 */
static int _uses_in_head(
    const woort_IRv2Block* head,
    const _woort_IRv2BlockInfo* info,
    const woort_IRv2Value* value,
    woort_Vector* operands)
{
    int uses = head->m_terminator == WOORT_IRv2_TERM_COND_BR && _woort_IRv2_root(head->m_term.m_a) == value;

    for (size_t k = 0; k < woort_vector_size(&head->m_ops) && uses >= 0; ++k)
    {
        const int n = _count_reads((const woort_IRv2Op*)woort_vector_at(&head->m_ops, k),
            WOORT_IRv2_TERM_NONE, value, operands);
        uses = n < 0 ? -1 : uses + n;
    }

    if (uses < 0)
        return -1;

    for (size_t e = 0; e < woort_vector_size(&info->m_edges); ++e)
    {
        const _woort_IRv2Edge* const edge = (const _woort_IRv2Edge*)woort_vector_at(&info->m_edges, e);
        for (uint32_t j = 0; j < edge->m_explicit_count; ++j)
            uses += _woort_IRv2_root(edge->m_explicit[j]) == value;
    }

    return uses;
}

/*
 * 每个块里有没有在它里面创建、却在它之外使用的变量读取，按块下标记进 escaping（都先清零）：
 * 扫一遍各块用到的值（指令的操作数、条件、出边上的实参），读到别的块里创建的读取就给那个块打上标记。
 * 旋转回边时循环头里创建的读取得留在头里用（_rotatable）。返回 false 表示 OOM。
 */
static bool _mark_escaping_reads(
    const _woort_IRv2LowerFunc* L,
    bool* escaping,
    woort_Vector* operands)
{
    (void)memset(escaping, 0, L->m_block_count * sizeof(bool));

    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        if (!L->m_infos[i].m_reachable)
            continue;

        const woort_IRv2Block* const b = _block_at(L, i);

        woort_vector_clear(operands);
        bool ok = true;
        for (size_t k = 0; ok && k < woort_vector_size(&b->m_ops); ++k)
        {
            ok = _woort_IRv2_operands((const woort_IRv2Op*)woort_vector_at(&b->m_ops, k),
                WOORT_IRv2_TERM_NONE, operands);
        }

        ok = ok && _woort_IRv2_operands(&b->m_term, b->m_terminator, operands);
        if (!ok)
            return false;

        for (size_t j = 0; j < woort_vector_size(operands); ++j)
        {
            const woort_IRv2Value* const root =
                *(const woort_IRv2Value* const*)woort_vector_at(operands, j);

            if (root->m_kind == WOORT_IRv2_VALUE_VAR_REF && root->m_def_block != b)
                escaping[root->m_def_block->m_index] = true;
        }
    }

    return true;
}

/*
 * 回边 back（latch → head）能不能旋转：head 以条件跳转结尾、两边不是它自己也不相同；latch 被 head
 * 支配、以 br 回到 head；head 的指令都可以重算。head 的指令结果、它声明的参数、在它里面创建的变量读取
 * （escaping）只能在 head 里用（指令、条件、出边上的实参）：回边不再经过 head，别处读到的会是进循环
 * 那一轮的值。返回 1 表示可以，0 表示不可以，-1 表示 OOM。
 */
static int _rotatable(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* head,
    woort_IRv2Block* latch,
    const _woort_IRv2Edge* back,
    const bool* escaping,
    woort_Vector* operands)
{
    const _woort_IRv2BlockInfo* const info = _woort_IRv2_info(L, head);

    if (head->m_terminator != WOORT_IRv2_TERM_COND_BR || latch->m_terminator != WOORT_IRv2_TERM_BR ||
        !back->m_terminator || back->m_target != head || !_woort_IRv2_dominates(L, head, latch) ||
        head->m_term.m_if_true == head || head->m_term.m_if_false == head ||
        head->m_term.m_if_true == head->m_term.m_if_false || escaping[head->m_index])
    {
        return 0;
    }

    int ok = 1;
    for (size_t k = 0; ok == 1 && k < woort_vector_size(&head->m_ops); ++k)
    {
        const woort_IRv2Op* const op = (const woort_IRv2Op*)woort_vector_at(&head->m_ops, k);
        if (!_recomputable(op))
            return 0;

        const int uses = _uses_in_head(head, info, op->m_result, operands);
        if (uses < 0)
            ok = -1;
        else if (uses != (int)op->m_result->m_use_count)
            return 0;
    }

    for (size_t k = 0; ok == 1 && k < woort_vector_size(&head->m_params); ++k)
    {
        const woort_IRv2Value* const param =
            *(const woort_IRv2Value* const*)woort_vector_at(&head->m_params, k);

        const int uses = _uses_in_head(head, info, param, operands);
        if (uses < 0)
            ok = -1;
        else if (uses != (int)param->m_use_count)
            return 0;
    }

    return ok;
}

/* 旋转一条回边：latch 的 br head 换成「head 的指令的拷贝 + cond_br(两边)」 */
static bool _rotate(
    _woort_IRv2LowerFunc* L,
    woort_IRv2Block* head,
    woort_IRv2Block* latch,
    const _woort_IRv2Edge* back,
    const _woort_IRv2Edge* in,
    const _woort_IRv2Edge* out)
{
    const size_t count = woort_vector_size(&head->m_ops);
    const size_t arg_count = in->m_explicit_count + out->m_explicit_count;

    /* 拷贝的结果，之后是两边上映射过的实参 */
    const woort_IRv2Value** const block =
        (const woort_IRv2Value**)malloc((count + arg_count + 1) * sizeof(const woort_IRv2Value*));
    if (block == NULL)
        return false;

    const woort_IRv2Value** const copies = block;
    const woort_IRv2Value** const mapped = block + count;

    /* 回边原来的实参不再使用（映射还要读它们，数组等映射完再放掉） */
    for (uint32_t k = 0; k < latch->m_term.m_argc; ++k)
        --((woort_IRv2Value*)_woort_IRv2_root(latch->m_term.m_args[k]))->m_use_count;

    /* 拿掉终结指令，拷贝追加在 latch 的指令后面 */
    latch->m_terminator = WOORT_IRv2_TERM_NONE;

    const _woort_IRv2Rotation r = { L, head, back, latch, copies };
    const woort_IRv2Op* const ops = (const woort_IRv2Op*)head->m_ops.m_data;
    bool ok = true;

    for (size_t k = 0; ok && k < count; ++k)
    {
        const woort_IRv2Value* const a = _at_latch(&r, ops[k].m_a);
        const woort_IRv2Value* const b = ops[k].m_b != NULL ? _at_latch(&r, ops[k].m_b) : NULL;

        ok = a != NULL && (ops[k].m_b == NULL || b != NULL);
        copies[k] = ok ? _copy_op(latch, &ops[k], a, b) : NULL;
        ok = ok && copies[k] != NULL;

        if (ok)
            ((woort_IRv2Op*)woort_vector_at(&latch->m_ops, copies[k]->m_def_op))->m_srcloc = ops[k].m_srcloc;
    }

    const woort_IRv2Value* const cond = ok ? _at_latch(&r, head->m_term.m_a) : NULL;

    size_t n = 0;
    for (uint32_t j = 0; ok && j < in->m_explicit_count; ++j)
        ok = (mapped[n++] = _at_latch(&r, in->m_explicit[j])) != NULL;

    for (uint32_t j = 0; ok && j < out->m_explicit_count; ++j)
        ok = (mapped[n++] = _at_latch(&r, out->m_explicit[j])) != NULL;

    /* cond_br 把实参拷走，回边原来的实参数组在这里放掉 */
    free((void*)latch->m_term.m_args);

    ok = ok && cond != NULL &&
        woort_IRv2_cond_br(latch, cond, in->m_target, mapped, in->m_explicit_count,
            out->m_target, mapped + in->m_explicit_count, out->m_explicit_count);

    free(block);

    if (ok)
        latch->m_term.m_srcloc = head->m_term.m_srcloc;

    return ok;
}

/*
 * 对每个循环头、每条回边试一次；旋转之后 CFG 变了，重建之后再找。回边旋转之后就不再是 br，
 * 所以总会停。返回 1 表示旋转过，0 表示没有可旋转的回边，-1 表示 OOM。
 */
static int _rotate_loops(_woort_IRv2LowerFunc* L)
{
    woort_Vector operands;
    woort_vector_init(&operands, sizeof(const woort_IRv2Value*));

    /*
     * 各块里创建、却在块外使用的变量读取。旋转只在尾块里新建读取，它们都用在尾块里，
     * 所以标记算一次就够；旋转让某个读取不再越出所在块时标记偏保守，只是少转一条回边。
     */
    bool* const escaping = (bool*)calloc(L->m_block_count, sizeof(bool));

    int result = escaping != NULL && _mark_escaping_reads(L, escaping, &operands) ? 0 : -1;
    bool again = true;

    while (result >= 0 && again)
    {
        again = false;

        for (uint32_t i = 0; i < L->m_block_count && result >= 0 && !again; ++i)
        {
            const _woort_IRv2BlockInfo* const info = &L->m_infos[i];
            if (!info->m_reachable)
                continue;

            woort_IRv2Block* const head = _block_at(L, i);

            for (size_t p = 0; p < info->m_pred_count && result >= 0 && !again; ++p)
            {
                const _woort_IRv2PredRef* const ref =
                    (const _woort_IRv2PredRef*)woort_vector_at(&info->m_preds, p);
                woort_IRv2Block* const latch = _block_at(L, ref->m_block);
                const _woort_IRv2Edge* const back =
                    (_woort_IRv2Edge*)woort_vector_at(&_woort_IRv2_info(L, latch)->m_edges, ref->m_edge);

                /* head 的两条终结边：真是 in，假是 out */
                const _woort_IRv2Edge* in = NULL;
                const _woort_IRv2Edge* out = NULL;

                for (size_t e = 0; e < woort_vector_size(&info->m_edges); ++e)
                {
                    const _woort_IRv2Edge* const edge =
                        (const _woort_IRv2Edge*)woort_vector_at(&info->m_edges, e);
                    if (edge->m_terminator)
                    {
                        if (edge->m_if_true)
                            in = edge;
                        else
                            out = edge;
                    }
                }

                const int rotatable = _rotatable(L, head, latch, back, escaping, &operands);
                if (rotatable < 0)
                {
                    result = -1;
                    break;
                }

                if (rotatable == 0)
                    continue;

                if (!_rotate(L, head, latch, back, in, out))
                {
                    result = -1;
                    break;
                }

                result = 1;
                again = true;
            }
        }

        if (result >= 0 && again)
        {
            /* 出边、入边、可达标记全部重算（_build_cfg 要求块信息是清零的） */
            _destroy_infos(L);
            (void)memset(L->m_infos, 0, L->m_block_count * sizeof(_woort_IRv2BlockInfo));

            free(L->m_order);
            free(L->m_rpo);
            free(L->m_idom);
            L->m_order = NULL;
            L->m_rpo = NULL;
            L->m_idom = NULL;

            if (!_build_cfg(L) || !_woort_IRv2_order(L) || !_woort_IRv2_dominators(L))
                result = -1;
        }
    }

    woort_vector_deinit(&operands);
    free(escaping);
    return result;
}


/* ========================================================================
 * 单个函数的 lowering
 * ======================================================================== */

static bool _lower_function(_woort_IRv2LowerFunc* L)
{
    woort_IRv2Function* const f = L->m_f;

    L->m_block_count = (uint32_t)woort_vector_size(&f->m_blocks);
    L->m_infos = (_woort_IRv2BlockInfo*)calloc(L->m_block_count, sizeof(_woort_IRv2BlockInfo));

    bool ok = false;
    bool emitted_all = false;

    do
    {
        if (L->m_infos == NULL)
            break;

        if (!_build_cfg(L) || !_woort_IRv2_order(L) || !_woort_IRv2_dominators(L) ||
            !_woort_IRv2_verify(L))
        {
            break;
        }

        /* 循环旋转在变量提升之前做：新的合流点（循环体的第一块）由提升补上参数 */
        const int rotated = _rotate_loops(L);
        if (rotated < 0 || (rotated != 0 && !_woort_IRv2_verify(L)))
            break;

        /* 调试模式：每个变量一个寄存器，读取决定是直接读它还是在读取点先读出来 */
        if (f->m_variable_count != 0 && L->m_compiler->m_debug_variables)
        {
            L->m_first_store = (uint32_t*)malloc(f->m_variable_count * sizeof(uint32_t));
            if (L->m_first_store == NULL || !_create_homes(L) || !_plan_debug_reads(L))
                break;
        }

        /* 普通模式：把读取解析成值，按需生成块参数 */
        if (f->m_variable_count != 0 && !L->m_compiler->m_debug_variables && !_promote(L))
            break;

        /*
         * 出 SSA：去掉平凡的块参数，算块参数的活性，让同一个变量互不干扰的块参数共用寄存器，
         * 再按寄存器重算活性，定下哪些定义直接写进目标参数的寄存器。
         * 都要在发射之前做完：一条链上前面的块先发射。
         */
        if (!L->m_compiler->m_debug_variables)
        {
            if (!_prune_trivial_params(L) || !_woort_IRv2_verify(L))
                break;

            _forget_stores(L);

            _index_params(L);
            if (!_alloc_liveness(L) || !_collect_uses(L) || !_fixpoint(L))
                break;

            if (!_coalesce_params(L) || !_collect_uses(L) || !_fixpoint(L))
                break;

            if (!_plan_direct(L))
                break;
        }

        _plan_window(L);
        emitted_all = true;

        /*
         * 目标块排在本块之前（或者就是本块）的边只能靠跳转，而目标块的代码已经（或马上）
         * 发射完了，所以这些目标块的标签要先建好，等到发射它们时在块首绑定。
         * 其余的边目标块都排在后面，发跳转时再建标签。
         */
        for (uint32_t i = 0; i < L->m_block_count && emitted_all; ++i)
        {
            if (!L->m_infos[i].m_reachable)
                continue;

            const _woort_IRv2BlockInfo* const info = &L->m_infos[i];
            for (size_t k = 0; k < woort_vector_size(&info->m_edges); ++k)
            {
                const _woort_IRv2Edge* const edge = (_woort_IRv2Edge*)woort_vector_at(&info->m_edges, k);
                if (edge->m_target->m_index <= i && _woort_IRv2_label(L, edge->m_target) == NULL)
                    emitted_all = false;
            }
        }

        /* 按排布顺序发射可达块；不可达的块连同里面的指令一起丢弃 */
        for (uint32_t i = 0; i < L->m_block_count && emitted_all; ++i)
        {
            if (!L->m_infos[i].m_reachable)
                continue;

            L->m_next_block = NULL;
            for (uint32_t k = i + 1; k < L->m_block_count; ++k)
            {
                if (L->m_infos[k].m_reachable)
                {
                    L->m_next_block = _block_at(L, k);
                    break;
                }
            }

            emitted_all = _woort_IRv2_emit_block(L, _block_at(L, i));
        }

        ok = emitted_all;
    } while (0);

    if (L->m_infos != NULL)
        _destroy_infos(L);

    free(L->m_infos);
    free(L->m_var_in_table);
    free(L->m_var_store_table);
    free(L->m_order);
    free(L->m_rpo);
    free(L->m_idom);
    free(L->m_op_state);
    free(L->m_op_limit);
    free(L->m_first_store);
    free(L->m_liveness);
    woort_vector_deinit(&L->m_items);
    woort_vector_deinit(&L->m_copies);
    woort_vector_deinit(&L->m_hoisted_pairs);
    return ok;
}

static bool _lower_all(woort_IRv2Compiler* c)
{
    for (size_t i = 0; i < woort_vector_size(&c->m_functions); ++i)
    {
        woort_IRv2Function* const f = *(woort_IRv2Function* const*)woort_vector_at(&c->m_functions, i);

        _woort_IRv2LowerFunc L;
        memset(&L, 0, sizeof(L));
        L.m_compiler = c;
        L.m_f = f;
        L.m_variadic_shift = f->m_variadic ? 1 : 0;
        L.m_rest.m_position = UINT32_MAX;
        L.m_current_srcloc = WOORT_SRCLOC_INVALID_INDEX;
        woort_vector_init(&L.m_copies, sizeof(_woort_IRv2Copy));
        woort_vector_init(&L.m_hoisted_pairs, sizeof(const woort_IRv2Value*));
        woort_vector_init(&L.m_items, sizeof(_woort_IRv2Item));

        bool ok = woort_IRCompiler_add_function(
            c->m_lir, f->m_param_count + L.m_variadic_shift, f->m_captured_count, &L.m_lir);

        if (ok)
        {
            f->m_lir = L.m_lir;
            if (f->m_name != NULL)
                woort_IRFunction_set_name(L.m_lir, f->m_name);

            ok = _lower_function(&L);
        }

        woort_vector_deinit(&L.m_copies);
        woort_vector_deinit(&L.m_hoisted_pairs);
        woort_vector_deinit(&L.m_items);
        if (!ok)
            return false;
    }

    return true;
}

/* ========================================================================
 * finish
 * ======================================================================== */

/*
 * 常量池：槽的下标就是 IRv2 这边的下标，LIR 只需要知道总个数。
 * lowering 期间还会补上常量（展开用的下标、变参的计数、近调用的目标），
 * 所以分两次分配，返回这次分到了多少个。
 */
static size_t _alloc_constants(const woort_IRv2Compiler* c, size_t from)
{
    for (size_t i = from; i < woort_vector_size(&c->m_constants); ++i)
        (void)woort_IRCompiler_add_constant(c->m_lir);

    return woort_vector_size(&c->m_constants);
}

/* 静态存储区：下标同样是创建顺序；有名字的记进调试信息 */
static void _alloc_statics(const woort_IRv2Compiler* c)
{
    for (size_t i = 0; i < woort_vector_size(&c->m_globals); ++i)
    {
        const woort_IRv2Global* const g = *(const woort_IRv2Global* const*)woort_vector_at(&c->m_globals, i);
        const woort_IRStaticIndex index = woort_IRCompiler_add_static(c->m_lir);
        assert(index == g->m_index);

        if (g->m_name != NULL)
            woort_IRCompiler_record_static_var(c->m_lir, g->m_name, g->m_index);
    }
}

/*
 * 以闭包的形式出现的函数（作为值、作为 mkclosure 的模板、作为导出符号）各占一个
 * 常量池槽。woort_IRv2_const_closure() 建过值的已经有了；其余的（导出、模板与入口函数）
 * 在这里补上，排在数据常量之后；近调用的目标常量在 lowering 期间按需创建，排在最后。
 */
static bool _alloc_closure_constants(woort_IRv2Compiler* c)
{
    for (size_t i = 0; i < woort_vector_size(&c->m_functions); ++i)
    {
        woort_IRv2Function* const f = *(woort_IRv2Function* const*)woort_vector_at(&c->m_functions, i);
        if (f->m_closure_const != UINT32_MAX)
            continue;

        if (!f->m_exported && !f->m_used_as_template && f != c->m_entry)
            continue;

        woort_IRv2Constant e;
        memset(&e, 0, sizeof(e));
        e.m_kind = WOORT_IRV2_CONST_CLOSURE;
        e.m_type = WOORT_IRv2_TYPE_CLOSURE;
        e.m_pool_index = (uint32_t)woort_vector_size(&c->m_constants);
        e.m_function = f;

        if (!woort_vector_push_back(&c->m_constants, 1, &e))
            return false;

        f->m_closure_const = e.m_pool_index;
    }

    return true;
}

static bool _fill_constants(const woort_IRv2Compiler* c, woort_CodeEnv* cenv)
{
    /* 空字符串常量没有数据，而 set_const_buffer 要求指针非空 */
    static const char empty[1] = { 0 };

    bool ok = true;

    /* 常量经写屏障写进常量池：调用方要处在 GC 作用域里，当前线程没有 VM 时（编译一般发生在
       宿主线程上）就是持标记同步锁 */
    const bool marking_scope = woort_GC_sync_marking_lock();

    for (size_t i = 0; ok && i < woort_vector_size(&c->m_constants); ++i)
    {
        const woort_IRv2Constant* const e = (const woort_IRv2Constant*)woort_vector_at(&c->m_constants, i);
        const woort_IRConstantIndex index = (woort_IRConstantIndex)e->m_pool_index;

        switch (e->m_kind)
        {
        case WOORT_IRV2_CONST_INT:
        case WOORT_IRV2_CONST_BOOL:
        case WOORT_IRV2_CONST_NIL:
            woort_CodeEnv_set_const_int(cenv, index, e->m_int);
            break;

        case WOORT_IRV2_CONST_REAL:
            woort_CodeEnv_set_const_real(cenv, index, e->m_real);
            break;

        case WOORT_IRV2_CONST_STRING:
            woort_CodeEnv_set_const_buffer(
                cenv, index, e->m_string.m_data != NULL ? e->m_string.m_data : empty,
                e->m_string.m_length);
            break;

        case WOORT_IRV2_CONST_BOX_INT:
            woort_CodeEnv_set_const_box_int(cenv, index, e->m_int);
            break;

        case WOORT_IRV2_CONST_BOX_REAL:
            woort_CodeEnv_set_const_box_real(cenv, index, e->m_real);
            break;

        case WOORT_IRV2_CONST_BOX_BOOL:
            woort_CodeEnv_set_const_box_bool(cenv, index, e->m_int != 0);
            break;

        case WOORT_IRV2_CONST_BOX_NIL:
            /* 装箱的 nil 是零字，常量池本来就是零 */
            break;

        case WOORT_IRV2_CONST_STRUCT:
            /* 成员是数据常量或闭包常量，下标都在前面，已经填好 */
            woort_CodeEnv_set_const_struct(cenv, index, e->m_struct.m_members, e->m_struct.m_count);
            break;

        case WOORT_IRV2_CONST_FUNCTION:
        case WOORT_IRV2_CONST_CLOSURE:
        {
            const woort_Bytecode* address;
            if (!woort_CodeEnv_query_function(cenv, e->m_function->m_lir, &address))
            {
                ok = false;
                break;
            }

            if (e->m_kind == WOORT_IRV2_CONST_FUNCTION)
                woort_CodeEnv_set_const_script_function(cenv, index, address);
            else
                woort_CodeEnv_set_const_script_closure(cenv, index, address);
            break;
        }

        case WOORT_IRV2_CONST_NATIVE:
            ok = woort_CodeEnv_set_const_extern_function(cenv, index,
                e->m_extern.m_function, e->m_extern.m_library_name, e->m_extern.m_symbol_name);
            break;

        case WOORT_IRV2_CONST_EXTERN_CLOSURE:
            ok = woort_CodeEnv_set_const_extern_closure(cenv, index,
                e->m_extern.m_function, e->m_extern.m_library_name, e->m_extern.m_symbol_name);
            break;

        case WOORT_IRV2_CONST_CLOSURE_AT:
            /* 别的 CodeEnv 里的函数：闭包按地址认它自己的 CodeEnv */
            woort_CodeEnv_set_const_script_closure(cenv, index, e->m_address);
            break;

        default:
            assert(false && "unknown constant kind");
            ok = false;
            break;
        }
    }

    /* 导出符号：入口函数固定叫 WOORT_DEFAULT_ENTRY */
    if (ok)
    {
        ok = woort_CodeEnv_register_extern_constant(cenv, WOORT_DEFAULT_ENTRY, c->m_entry->m_closure_const);

        for (size_t i = 0; ok && i < woort_vector_size(&c->m_functions); ++i)
        {
            const woort_IRv2Function* const f = *(const woort_IRv2Function* const*)woort_vector_at(&c->m_functions, i);
            if (f->m_exported)
                ok = woort_CodeEnv_register_extern_constant(cenv, f->m_export_name, f->m_closure_const);
        }
    }

    if (marking_scope)
        woort_GC_sync_marking_unlock();

    return ok;
}

WOORT_NODISCARD bool woort_IRv2_finish(
    woort_IRv2Compiler* c,
    woort_CodeEnv** out_cenv)
{
    assert(c != NULL && out_cenv != NULL);
    assert(!c->m_finished);
    assert(c->m_entry != NULL);

    /* 返回之后编译器只读；中途失败也一样，只能 close */
    c->m_finished = true;
    *out_cenv = NULL;

    c->m_lir = woort_IRCompiler_create();
    if (c->m_lir == NULL)
        return false;

    /* 内联并化简，再消除尾递归；都在 lowering 之前 */
    if (!_woort_IRv2_inline_all(c) || !_woort_IRv2_tailrec_all(c))
        return false;

    /* lowering 之前先把已有的常量和静态槽报给 LIR，之后再把 lowering 补出来的常量补上 */
    if (!_alloc_closure_constants(c))
        return false;

    const size_t allocated = _alloc_constants(c, 0);
    _alloc_statics(c);

    if (!_lower_all(c))
        return false;

    (void)_alloc_constants(c, allocated);

    woort_CodeEnv* cenv = NULL;
    if (!woort_IRCompiler_finish(c->m_lir, &cenv))
        return false;

    if (!_fill_constants(c, cenv))
    {
        woort_CodeEnv_drop(cenv);
        return false;
    }

    c->m_cenv = cenv;
    *out_cenv = cenv;
    return true;
}
