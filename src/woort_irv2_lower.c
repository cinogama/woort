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

WOORT_NODISCARD bool _woort_IRv2_type_needs_boxing(uint8_t type)
{
    return type == WOORT_IRv2_TYPE_INT ||
        type == WOORT_IRv2_TYPE_HANDLE ||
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
    uint8_t terminator,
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
    case WOORT_IRV2_OP_GET:
    case WOORT_IRV2_OP_CAS:
        return _push_root(out, op->m_a) && _push_root(out, op->m_b);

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
    woort_IRv2Block* b)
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
    for (size_t i = 0; i < b->m_ops.m_size; ++i)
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

    while (ok && stack.m_size != 0)
    {
        woort_IRv2Block* const b =
            *(woort_IRv2Block* const*)woort_vector_at(&stack, stack.m_size - 1);
        woort_vector_erase_at(&stack, stack.m_size - 1);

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

    if (!woort_vector_push_back(&from_info->m_edges, 1, &edge))
    {
        woort_vector_deinit(&edge.m_promoted);
        return false;
    }

    const _woort_IRv2PredRef ref = { from->m_index, (uint32_t)(from_info->m_edges.m_size - 1) };
    if (!woort_vector_push_back(&target_info->m_preds, 1, &ref))
        return false;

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
    }

    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        woort_IRv2Block* const b = _block_at(L, i);
        if (!L->m_infos[i].m_reachable)
            continue;

        for (size_t k = 0; k < b->m_ops.m_size; ++k)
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

static void _destroy_infos(_woort_IRv2LowerFunc* L)
{
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        _woort_IRv2BlockInfo* const info = &L->m_infos[i];

        for (size_t k = 0; k < info->m_edges.m_size; ++k)
        {
            woort_vector_deinit(
                &((_woort_IRv2Edge*)woort_vector_at(&info->m_edges, k))->m_promoted);
        }

        woort_vector_deinit(&info->m_edges);
        woort_vector_deinit(&info->m_preds);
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

            if (frame->m_next < info->m_edges.m_size)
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
        position < b->m_ops.m_size ? position : (uint32_t)b->m_ops.m_size;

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
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b)
{
    _woort_IRv2BlockInfo* const info = _woort_IRv2_info(L, b);
    const woort_IRv2Value** const stores = info->m_var_store;

    for (size_t i = 0; i < b->m_ops.m_size; ++i)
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

        param->m_index = (uint32_t)b->m_params.m_size;
        param->m_def_block = b;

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

            for (size_t i = 0; i < list->m_size; ++i)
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
        while (ok && pending.m_size != 0 && progress)
        {
            progress = false;
            woort_vector_clear(&later);

            for (size_t i = 0; i < pending.m_size; ++i)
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

        ok = ok && pending.m_size == 0;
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

/* 窗口取函数里最大的静态操作数个数，不超过 WOORT_IRV2_WINDOW_MAX；放不进的消费者走压栈路径 */
static void _plan_window(_woort_IRv2LowerFunc* L)
{
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        if (!L->m_infos[i].m_reachable)
            continue;

        const woort_IRv2Block* const b = _block_at(L, i);
        for (size_t k = 0; k < b->m_ops.m_size; ++k)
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
 * 单个函数的 lowering
 * ======================================================================== */

static bool _lower_function(_woort_IRv2LowerFunc* L)
{
    woort_IRv2Function* const f = L->m_f;

    L->m_block_count = (uint32_t)f->m_blocks.m_size;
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

        if (f->m_variable_count != 0 &&
            !(L->m_compiler->m_debug_variables ? _create_homes(L) : _promote(L)))
        {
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
            for (size_t k = 0; k < info->m_edges.m_size; ++k)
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
    free(L->m_direct);
    free(L->m_items);
    woort_vector_deinit(&L->m_copies);
    return ok;
}

static bool _lower_all(woort_IRv2Compiler* c)
{
    for (size_t i = 0; i < c->m_functions.m_size; ++i)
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
    for (size_t i = from; i < c->m_constants.m_size; ++i)
        (void)woort_IRCompiler_add_constant(c->m_lir);

    return c->m_constants.m_size;
}

/* 静态存储区：下标同样是创建顺序；有名字的记进调试信息 */
static void _alloc_statics(const woort_IRv2Compiler* c)
{
    for (size_t i = 0; i < c->m_globals.m_size; ++i)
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
 * 常量池槽，排在数据常量之后；近调用的目标常量在 lowering 期间按需创建，排在它们之后。
 */
static bool _alloc_closure_constants(woort_IRv2Compiler* c)
{
    for (size_t i = 0; i < c->m_functions.m_size; ++i)
    {
        woort_IRv2Function* const f = *(woort_IRv2Function* const*)woort_vector_at(&c->m_functions, i);
        if (f->m_closure_value == NULL && !f->m_exported && !f->m_used_as_template &&
            f != c->m_entry)
        {
            continue;
        }

        woort_IRv2Constant e;
        memset(&e, 0, sizeof(e));
        e.m_kind = WOORT_IRV2_CONST_CLOSURE;
        e.m_type = WOORT_IRv2_TYPE_CLOSURE;
        e.m_pool_index = (uint32_t)c->m_constants.m_size;
        e.m_function = f;

        if (!woort_vector_push_back(&c->m_constants, 1, &e))
            return false;

        f->m_closure_const = e.m_pool_index;
        if (f->m_closure_value != NULL)
            ((woort_IRv2Value*)f->m_closure_value)->m_index = e.m_pool_index;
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

    for (size_t i = 0; ok && i < c->m_constants.m_size; ++i)
    {
        const woort_IRv2Constant* const e = (const woort_IRv2Constant*)woort_vector_at(&c->m_constants, i);
        const woort_IRConstantIndex index = (woort_IRConstantIndex)e->m_pool_index;

        switch (e->m_kind)
        {
        case WOORT_IRV2_CONST_INT:
        case WOORT_IRV2_CONST_HANDLE:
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
            /* 成员的下标都在前面，已经填好 */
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

        case WOORT_IRV2_CONST_RAW:
            /* 调用方自己填 */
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

        for (size_t i = 0; ok && i < c->m_functions.m_size; ++i)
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

WOORT_NODISCARD WOORT_IRv2_API bool woort_IRv2_finish(
    woort_IRv2Compiler* c,
    woort_CodeEnv** out_cenv)
{
    assert(c != NULL && out_cenv != NULL);
    assert(!c->m_finished);
    assert(c->m_entry != NULL);

    /* 返回之后编译器只读；中途失败也一样，只能 close */
    c->m_finished = 1;
    *out_cenv = NULL;

    c->m_lir = woort_IRCompiler_create();
    if (c->m_lir == NULL)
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
