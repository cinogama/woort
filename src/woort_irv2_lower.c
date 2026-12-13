/*
 * woort_irv2_lower.c
 *
 * IRv2 的下降核心：finish() 的流程，以及每个函数下降时必要的处理——CFG（可达块、出边与入边、逆后序、
 * 支配树）、变量提升（或者调试模式的变量）、出 SSA 的基础（块参数登记寄存器、块参数的活性）、操作数窗口，
 * 常量池与静态槽的分配，往 CodeEnv 里填常量、发布导出符号。
 * 可选的优化不在这里：模块层的插槽由管线跑（woort_irv2_pipeline.c），下降层的插槽由发射核心与这里
 * 经 _woort_IRv2_run_slots 按阶段调用。指令与终结指令的发射在 woort_irv2_emit.c，校验在 woort_irv2_verify.c。
 * 层级见 doc/irv2.md 的「层级框架」。
 */

#include "woort.h"

#include "woort_irv2.h"
#include "woort_irv2_core.h"
#include "woort_irv2_edit.h"
#include "woort_irv2_lower.h"
#include "woort_irv2_pipeline.h"

#include <stdlib.h>
#include <string.h>
#include <assert.h>

/* ========================================================================
 * 内部工具
 * ======================================================================== */

WOORT_NODISCARD woort_IRv2BlockInfo_t* _woort_IRv2_info(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Block* b)
{
    assert(b->m_function == L->m_f);
    assert(b->m_index < L->m_block_count);
    return &L->m_infos[b->m_index];
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRLabel* _woort_IRv2_label(
    woort_IRv2LowerFunc_t* L,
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

WOORT_NODISCARD static bool _add_edge(
    woort_IRv2LowerFunc_t* L,
    woort_IRv2Block* from,
    woort_IRv2Block* target,
    /* OPTIONAL */ const woort_IRv2Value* const* explicit_args,
    uint32_t explicit_count,
    uint32_t position,
    bool if_true)
{
    woort_IRv2BlockInfo_t* const from_info = _woort_IRv2_info(L, from);
    woort_IRv2BlockInfo_t* const target_info = _woort_IRv2_info(L, target);

    woort_IRv2Edge_t edge;
    edge.m_target = target;
    edge.m_explicit = explicit_args;
    edge.m_explicit_count = explicit_count;
    edge.m_position = position;
    edge.m_terminator = position == UINT32_MAX;
    edge.m_if_true = if_true;
    _woort_vector_init(&edge.m_promoted, sizeof(const woort_IRv2Value*));

    const size_t edge_count = _woort_vector_size(&from_info->m_edges);
    const size_t pred_count = _woort_vector_size(&target_info->m_preds);
    if (!_woort_vector_reserve(&from_info->m_edges, edge_count + 1) ||
        !_woort_vector_reserve(&target_info->m_preds, pred_count + 1))
    {
        _woort_vector_deinit(&edge.m_promoted);
        return false;
    }

    const uint32_t edge_index = (uint32_t)edge_count;
    if (!_woort_vector_push_back(&from_info->m_edges, 1, &edge))
    {
        _woort_vector_deinit(&edge.m_promoted);
        return false;
    }

    const woort_IRv2PredRef_t ref = { from->m_index, edge_index };
    if (!_woort_vector_push_back(&target_info->m_preds, 1, &ref))
    {
        (void)_woort_vector_pop_back(&from_info->m_edges);
        _woort_vector_deinit(&edge.m_promoted);
        return false;
    }

    ++target_info->m_pred_count;
    return true;
}

/*
 * 建可达块的出边与入边。终结指令的边在块尾；ONCE 的边在指令所在的位置，
 * 变量在那条边上的值要按这个位置往前找。
 */
WOORT_NODISCARD static bool _build_cfg(woort_IRv2LowerFunc_t* L)
{
    /* 可达块、逆后序、支配树（块的下标由此有效）；分析在下降这个函数期间有效 */
    _woort_IRv2_reindex_blocks(L->m_f);
    if (!_woort_IRv2_cfg_reset(&L->m_cfg, L->m_f) ||
        !_woort_IRv2_cfg_ensure(&L->m_cfg, _WOORT_IRV2_ANALYSIS_ALL))
    {
        return false;
    }

    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        L->m_infos[i].m_reachable = L->m_cfg.m_reach[i];
        _woort_vector_init(&L->m_infos[i].m_edges, sizeof(woort_IRv2Edge_t));
        _woort_vector_init(&L->m_infos[i].m_preds, sizeof(woort_IRv2PredRef_t));
        _woort_vector_init(&L->m_infos[i].m_snapshots, sizeof(const woort_IRv2Value*));
    }

    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        woort_IRv2Block* const b = _woort_IRv2_block_at(L->m_f, i);
        if (!L->m_infos[i].m_reachable)
            continue;

        for (size_t k = 0; k < _woort_vector_size(&b->m_ops); ++k)
        {
            const woort_IRv2Op_t* const op =
                (const woort_IRv2Op_t*)_woort_vector_at(&b->m_ops, k);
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

static void _destroy_infos(const woort_IRv2LowerFunc_t* L)
{
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        woort_IRv2BlockInfo_t* const info = &L->m_infos[i];

        for (size_t k = 0; k < _woort_vector_size(&info->m_edges); ++k)
        {
            _woort_vector_deinit(
                &((woort_IRv2Edge_t*)_woort_vector_at(&info->m_edges, k))->m_promoted);
        }

        _woort_vector_deinit(&info->m_edges);
        _woort_vector_deinit(&info->m_preds);
        _woort_vector_deinit(&info->m_snapshots);
    }
}

/* ========================================================================
 * 变量提升（SSA 模式）
 * ======================================================================== */

/* 块里 position 之前（不含）对变量 v 的最后一次写；position 为 UINT32_MAX 时扫到块尾 */
WOORT_NODISCARD static /* OPTIONAL */ const woort_IRv2Op_t* _last_store(
    const woort_IRv2Block* b,
    const woort_IRv2Variable* v,
    uint32_t position)
{
    const uint32_t end =
        position < _woort_vector_size(&b->m_ops) ? position : (uint32_t)_woort_vector_size(&b->m_ops);

    for (uint32_t i = end; i-- > 0;)
    {
        const woort_IRv2Op_t* const op = (const woort_IRv2Op_t*)_woort_vector_at(&b->m_ops, i);
        if (op->m_kind == WOORT_IRV2_OP_STORE_VAR && op->m_aux == v)
            return op;
    }

    return NULL;
}

/* 一趟扫出块里对各变量的最后一次写 */
static void _scan_stores(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Block* b)
{
    woort_IRv2BlockInfo_t* const info = _woort_IRv2_info(L, b);
    const woort_IRv2Value** const stores = info->m_var_store;

    for (size_t i = 0; i < _woort_vector_size(&b->m_ops); ++i)
    {
        const woort_IRv2Op_t* const op = (const woort_IRv2Op_t*)_woort_vector_at(&b->m_ops, i);
        if (op->m_kind == WOORT_IRV2_OP_STORE_VAR)
            stores[((const woort_IRv2Variable*)op->m_aux)->m_index] = op->m_a;
    }

    info->m_store_scanned = true;
}

/*
 * 变量在块里 position 处的值（position 为 UINT32_MAX 时是块尾）：
 * 之前有写就是写进去的值，否则是块入口的值。NULL 表示这里没有可用的值。
 */
WOORT_NODISCARD static /* OPTIONAL */ const woort_IRv2Value* _value_at(
    woort_IRv2LowerFunc_t* L,
    const woort_IRv2Block* b,
    const woort_IRv2Variable* v,
    uint32_t position)
{
    woort_IRv2BlockInfo_t* const info = _woort_IRv2_info(L, b);

    if (position == UINT32_MAX)
    {
        if (!info->m_store_scanned)
            _scan_stores(L, b);

        if (info->m_var_store[v->m_index] != NULL)
            return info->m_var_store[v->m_index];
    }
    else
    {
        const woort_IRv2Op_t* const store = _last_store(b, v, position);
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
 * 返回 NULL 表示 OOM；有条路径上没写过是无效的 IR，断言。
 */
WOORT_NODISCARD static /* OPTIONAL */ const woort_IRv2Value* _value_at_entry(
    woort_IRv2LowerFunc_t* L,
    woort_IRv2Block* b,
    const woort_IRv2Variable* v)
{
    const uint32_t index = v->m_index;
    woort_IRv2Block* const start = b;
    size_t depth = 0;    /* 从 start 沿单前驱链走到锚点经过的块数 */
    woort_IRv2BlockInfo_t* info;

    /* 锚点：入口值已经算出的块、前驱末尾有写的块，或者需要加参数的块 */
    for (;;)
    {
        info = _woort_IRv2_info(L, b);

        if (info->m_var_in[index] != NULL)
            break;

        if (info->m_pred_count != 1)
            break;

        const woort_IRv2PredRef_t* const ref =
            (const woort_IRv2PredRef_t*)_woort_vector_at(&info->m_preds, 0);
        if (ref->m_block == b->m_index)
            break;

        woort_IRv2Block* const pred = _woort_IRv2_block_at(L->m_f, ref->m_block);
        const uint32_t position = ((const woort_IRv2Edge_t*)
            _woort_vector_at(&_woort_IRv2_info(L, pred)->m_edges, ref->m_edge))->m_position;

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
        /* 到了入口块还是没有值：有路径上没写过，是无效的 IR，不是 OOM */
        assert(info->m_pred_count != 0 && "a variable is read where no write reaches it");

        if (info->m_pred_count == 0)
            return NULL;

        param = _woort_IRv2_new_value(L->m_f, WOORT_IRv2_VALUE_BLOCK_PARAM, v->m_type);
        if (param == NULL)
            return NULL;

        param->m_index = (uint32_t)_woort_vector_size(&b->m_params);
        param->m_def_block = b;
        param->m_extra = v;   /* 提升出来的参数共用变量的寄存器 */

        if (!_woort_vector_push_back(&b->m_params, 1, &param))
            return NULL;

        info->m_var_in[index] = param;
        value = param;
    }

    /* 链上从 start 到锚点之前的块：入口值就是锚点的入口值 */
    b = start;
    for (size_t k = 0; k < depth; ++k)
    {
        _woort_IRv2_info(L, b)->m_var_in[index] = value;
        b = _woort_IRv2_block_at(L->m_f, ((const woort_IRv2PredRef_t*)
            _woort_vector_at(&_woort_IRv2_info(L, b)->m_preds, 0))->m_block);
    }

    if (param == NULL)
        return value;

    /* 新参数在各个前驱边上的实参 */
    for (uint32_t k = 0; k < info->m_pred_count; ++k)
    {
        const woort_IRv2PredRef_t* const ref =
            (const woort_IRv2PredRef_t*)_woort_vector_at(&info->m_preds, k);
        woort_IRv2Block* const pred = _woort_IRv2_block_at(L->m_f, ref->m_block);
        woort_IRv2BlockInfo_t* const pred_info = _woort_IRv2_info(L, pred);
        const uint32_t position = ((const woort_IRv2Edge_t*)
            _woort_vector_at(&pred_info->m_edges, ref->m_edge))->m_position;

        /* 前驱里在此之前没有写：值是前驱入口的值（入口值可能要递归才能算出来） */
        const woort_IRv2Value* arg = _value_at(L, pred, v, position);
        if (arg == NULL)
            arg = _value_at_entry(L, pred, v);
        if (arg == NULL)
            return NULL;

        _woort_IRv2_use(L->m_f, arg);

        /* 递归可能给别的前驱追加了参数，这条边要重新取 */
        woort_IRv2Edge_t* const edge = (woort_IRv2Edge_t*)
            _woort_vector_at(&pred_info->m_edges, ref->m_edge);
        if (!_woort_vector_push_back(&edge->m_promoted, 1, &arg))
            return NULL;
    }

    return param;
}

/*
 * 解析一次变量读取：记录 read -> 最终值 的映射，并把使用次数转给那个值。
 * 返回 1 表示已解析，0 表示读到的值自己还没解析（有效的 IR 下不会发生），-1 表示 OOM。
 */
WOORT_NODISCARD static int _resolve_read(
    woort_IRv2LowerFunc_t* L,
    const woort_IRv2Block* b,
    woort_IRv2Value* read,
    woort_HashMap_t* resolved)
{
    const woort_IRv2Variable* const v = (const woort_IRv2Variable*)read->m_extra;
    const woort_IRv2Op_t* const store = _last_store(b, v, read->m_def_op);

    const woort_IRv2Value* const raw =
        store != NULL
            ? store->m_a
            : _woort_IRv2_info(L, b)->m_var_in[v->m_index];

    /* 没有值可读是无效的 IR（有路径上没写过），不是 OOM */
    assert(raw != NULL && "a variable is read where no write reaches it");

    const woort_IRv2Value* const value = _woort_IRv2_replace_resolve(resolved, raw);
    if (value->m_kind == WOORT_IRv2_VALUE_VAR_REF)
        return 0;

    if (!_woort_IRv2_replace_put(resolved, read, value))
        return -1;

    woort_IRv2Value* const target = (woort_IRv2Value*)value;
    target->m_use_count += read->m_use_count;
    target->m_cond_use_count += read->m_cond_use_count;
    read->m_use_count = 0;
    read->m_cond_use_count = 0;
    return 1;
}

WOORT_NODISCARD static bool _resolve_reads(woort_IRv2LowerFunc_t* L)
{
    woort_IRv2Function* const f = L->m_f;
    const uint32_t count = L->m_block_count;

    woort_Vector_t* const lists = (woort_Vector_t*)calloc(count, sizeof(woort_Vector_t));
    woort_Vector_t pending;
    woort_Vector_t later;
    woort_HashMap_t resolved;
    _woort_vector_init(&pending, sizeof(woort_IRv2Value*));
    _woort_vector_init(&later, sizeof(woort_IRv2Value*));
    _woort_IRv2_replace_init(&resolved);

    bool ok = lists != NULL;

    do
    {
        if (!ok)
            break;

        /* 各块的读取按创建顺序放好：同一块里创建顺序就是指令下标的顺序 */
        for (uint32_t i = 0; i < count; ++i)
            _woort_vector_init(&lists[i], sizeof(woort_IRv2Value*));

        for (woort_IRv2Value* w = (woort_IRv2Value*)_woort_linklist_iter(&f->m_values);
             w != NULL;
             w = (woort_IRv2Value*)_woort_linklist_next(w))
        {
            if (w->m_kind != WOORT_IRv2_VALUE_VAR_REF ||
                !_woort_IRv2_info(L, w->m_def_block)->m_reachable)
            {
                continue;
            }

            if (!_woort_vector_push_back(&lists[w->m_def_block->m_index], 1, &w))
            {
                ok = false;
                break;
            }
        }

        for (uint32_t rank = 0; ok && rank < L->m_cfg.m_reachable_count; ++rank)
        {
            woort_IRv2Block* const b = _woort_IRv2_block_at(L->m_f, L->m_cfg.m_order[rank]);
            woort_Vector_t* const list = &lists[b->m_index];

            for (size_t i = 0; i < _woort_vector_size(list); ++i)
            {
                woort_IRv2Value* const w = *(woort_IRv2Value* const*)_woort_vector_at(list, i);

                const int result = _resolve_read(L, b, w, &resolved);
                if (result < 0 || (result == 0 && !_woort_vector_push_back(&pending, 1, &w)))
                {
                    ok = false;
                    break;
                }
            }
        }

        /* 逆后序下不该剩下；真有就反复重试到不再有进展 */
        bool progress = true;
        while (ok && _woort_vector_size(&pending) != 0 && progress)
        {
            progress = false;
            _woort_vector_clear(&later);

            for (size_t i = 0; i < _woort_vector_size(&pending); ++i)
            {
                woort_IRv2Value* const w = *(woort_IRv2Value* const*)_woort_vector_at(&pending, i);

                const int result = _resolve_read(L, w->m_def_block, w, &resolved);
                if (result < 0 || (result == 0 && !_woort_vector_push_back(&later, 1, &w)))
                {
                    ok = false;
                    break;
                }

                progress = progress || result > 0;
            }

            const woort_Vector_t swap = pending;
            pending = later;
            later = swap;
        }

        ok = ok && _woort_vector_size(&pending) == 0;

        if (ok && !_woort_hashmap_is_empty(&resolved))
        {
            _woort_IRv2_rewrite_uses(f, &resolved);

            for (uint32_t i = 0; i < count; ++i)
            {
                woort_IRv2BlockInfo_t* const info = &L->m_infos[i];
                if (!info->m_reachable)
                    continue;

                for (size_t e = 0; e < _woort_vector_size(&info->m_edges); ++e)
                {
                    woort_IRv2Edge_t* const edge = (woort_IRv2Edge_t*)_woort_vector_at(&info->m_edges, e);
                    for (size_t j = 0; j < _woort_vector_size(&edge->m_promoted); ++j)
                    {
                        const woort_IRv2Value** const slot =
                            (const woort_IRv2Value**)_woort_vector_at(&edge->m_promoted, j);
                        *slot = _woort_IRv2_replace_resolve(&resolved, *slot);
                    }
                }

                if (info->m_var_in != NULL)
                {
                    for (uint32_t v = 0; v < f->m_variable_count; ++v)
                        info->m_var_in[v] = _woort_IRv2_replace_resolve(&resolved, info->m_var_in[v]);
                }
            }

            for (woort_IRv2Value* w = (woort_IRv2Value*)_woort_linklist_iter(&f->m_values);
                 w != NULL;
                 w = (woort_IRv2Value*)_woort_linklist_next(w))
            {
                if (w->m_kind == WOORT_IRv2_VALUE_VAR_REF &&
                    _woort_hashmap_contains(&resolved, &w))
                {
                    w->m_kind = WOORT_IRv2_VALUE_DEAD;
                    w->m_extra = NULL;
                    w->m_def_block = NULL;
                    w->m_def_op = 0;
                }
            }
        }
    } while (0);

    if (lists != NULL)
    {
        for (uint32_t i = 0; i < count; ++i)
            _woort_vector_deinit(&lists[i]);
        free(lists);
    }

    _woort_hashmap_deinit(&resolved);
    _woort_vector_deinit(&pending);
    _woort_vector_deinit(&later);
    return ok;
}

/*
 * 把函数里每个变量的读取都解析成值，按需生成块参数。
 * 读取的值在块里之前有写时就是那个写，所以只有真正跨块读取的地方才会出现参数。
 */
WOORT_NODISCARD static bool _promote(woort_IRv2LowerFunc_t* L)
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

    for (woort_IRv2Value* w = (woort_IRv2Value*)_woort_linklist_iter(&f->m_values);
         w != NULL;
         w = (woort_IRv2Value*)_woort_linklist_next(w))
    {
        if (w->m_kind != WOORT_IRv2_VALUE_VAR_REF ||
            !_woort_IRv2_info(L, w->m_def_block)->m_reachable)
        {
            continue;
        }

        const woort_IRv2Variable* const v = (const woort_IRv2Variable*)w->m_extra;
        if (_last_store(w->m_def_block, v, w->m_def_op) != NULL)
            continue;

        /* 没有值是无效的 IR，_value_at_entry 里断言；这里只剩 OOM */
        if (_value_at_entry(L, w->m_def_block, v) == NULL)
            return false;
    }

    return _resolve_reads(L);
}

/* ========================================================================
 * 出 SSA 的基础：块参数的登记与活性（削减、共用寄存器、直接写入是插槽，见 doc/irv2.md 的「出 SSA」）
 * ======================================================================== */

/* 块声明的参数个数，也就是入边上显式实参的个数；变量提升追加的参数排在它们之后 */
WOORT_NODISCARD uint32_t _woort_IRv2_declared_count(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Block* b)
{
    const woort_IRv2PredRef_t* const ref =
        (const woort_IRv2PredRef_t*)_woort_vector_at(&_woort_IRv2_info(L, b)->m_preds, 0);
    const woort_IRv2Edge_t* const edge = (const woort_IRv2Edge_t*)_woort_vector_at(
        &_woort_IRv2_info(L, _woort_IRv2_block_at(L->m_f, ref->m_block))->m_edges, ref->m_edge);

    return edge->m_explicit_count;
}

/* 边上第 k 个参数的实参（声明的在前，提升追加的在后） */
WOORT_NODISCARD const woort_IRv2Value* _woort_IRv2_edge_arg(
    const woort_IRv2Edge_t* edge,
    uint32_t k)
{
    return k < edge->m_explicit_count
        ? edge->m_explicit[k]
        : *(const woort_IRv2Value* const*)_woort_vector_at(&edge->m_promoted, k - edge->m_explicit_count);
}

/* SSA 模式下写变量不产生代码：这些指令对操作数的使用在这里一次性去掉 */
static void _forget_stores(const woort_IRv2LowerFunc_t* L)
{
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        if (!L->m_infos[i].m_reachable)
            continue;

        const woort_IRv2Block* const b = _woort_IRv2_block_at(L->m_f, i);
        for (size_t k = 0; k < _woort_vector_size(&b->m_ops); ++k)
        {
            const woort_IRv2Op_t* const op = (const woort_IRv2Op_t*)_woort_vector_at(&b->m_ops, k);
            if (op->m_kind == WOORT_IRV2_OP_STORE_VAR)
            {
                woort_IRv2Value* const val = (woort_IRv2Value*)op->m_a;
                assert(val->m_use_count != 0);
                --val->m_use_count;
            }
        }
    }
}

/* 给可达块的块参数编号（m_live）；共用寄存器的参数最后有同一个编号 */
static void _index_params(woort_IRv2LowerFunc_t* L)
{
    L->m_param_count = 0;
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        if (!L->m_infos[i].m_reachable)
            continue;

        const woort_IRv2Block* const b = _woort_IRv2_block_at(L->m_f, i);
        for (size_t k = 0; k < _woort_vector_size(&b->m_params); ++k)
        {
            (*(woort_IRv2Value* const*)_woort_vector_at(&b->m_params, k))->m_live = L->m_param_count++;
        }
    }
}

/*
 * 活性位图的存储：各块的 m_uses（块里直接读到的参数）、m_live_out（块末还活着的参数）、
 * 各块自己的参数掩码，三张，按当时的编号。编号之后只会合并，所以分配一次就够。
 */
WOORT_NODISCARD static bool _alloc_liveness(woort_IRv2LowerFunc_t* L)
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
WOORT_NODISCARD static uint64_t* _own_mask(const woort_IRv2LowerFunc_t* L, uint32_t block)
{
    return L->m_liveness + ((size_t)L->m_block_count * 2 + block) * L->m_param_words;
}

/*
 * 各块读到的块参数：指令（写变量的不算，它们不发射）、终结指令、出边上追加的实参。
 * 三张表一起清零：共用寄存器之后编号变了，上一次算出的块末活性不能再用。返回 false 表示 OOM。
 */
WOORT_NODISCARD static bool _collect_uses(woort_IRv2LowerFunc_t* L)
{
    if (L->m_param_count == 0)
        return true;

    const size_t blocks = L->m_block_count;
    (void)memset(L->m_liveness, 0, blocks * L->m_param_words * 3 * sizeof(uint64_t));

    woort_Vector_t operands;
    _woort_vector_init(&operands, sizeof(const woort_IRv2Value*));
    bool ok = true;

    for (uint32_t i = 0; ok && i < blocks; ++i)
    {
        woort_IRv2BlockInfo_t* const info = &L->m_infos[i];
        if (!info->m_reachable)
            continue;

        const woort_IRv2Block* const b = _woort_IRv2_block_at(L->m_f, i);
        uint64_t* const own = _own_mask(L, i);

        for (size_t k = 0; k < _woort_vector_size(&b->m_params); ++k)
        {
            _BIT_SET(own, (*(const woort_IRv2Value* const*)_woort_vector_at(&b->m_params, k))->m_live);
        }

        _woort_vector_clear(&operands);
        for (size_t k = 0; ok && k < _woort_vector_size(&b->m_ops); ++k)
        {
            const woort_IRv2Op_t* const op = (const woort_IRv2Op_t*)_woort_vector_at(&b->m_ops, k);
            if (op->m_kind == WOORT_IRV2_OP_STORE_VAR)
                continue;

            ok = _woort_IRv2_operands(op, WOORT_IRv2_TERM_NONE, &operands);
        }

        ok = ok && _woort_IRv2_operands(&b->m_term, b->m_terminator, &operands);

        for (size_t e = 0; ok && e < _woort_vector_size(&info->m_edges); ++e)
        {
            const woort_IRv2Edge_t* const edge =
                (const woort_IRv2Edge_t*)_woort_vector_at(&info->m_edges, e);
            ok = _woort_vector_size(&edge->m_promoted) == 0 ||
                _woort_vector_push_back(&operands, _woort_vector_size(&edge->m_promoted), edge->m_promoted.m_data);
        }

        for (size_t j = 0; ok && j < _woort_vector_size(&operands); ++j)
        {
            const woort_IRv2Value* const value =
                *(const woort_IRv2Value* const*)_woort_vector_at(&operands, j);
            if (value->m_kind == WOORT_IRv2_VALUE_BLOCK_PARAM)
                _BIT_SET(info->m_uses, value->m_live);
        }
    }

    _woort_vector_deinit(&operands);
    return ok;
}

/*
 * 块末之后，参数的旧值还会不会被读：逆着逆后序迭代到不再变化。
 * 进一个块的每条边都会改写这个块的全部参数，之后读到的都是新值，所以沿着一条出边走出去，
 * 旧值还活着当且仅当：目标块读了它、或者目标块末还活着，并且它不是目标块的参数。
 * 返回 false 表示 OOM（位图没有算完，不能拿去规划直接写）。
 */
WOORT_NODISCARD static bool _fixpoint(const woort_IRv2LowerFunc_t* L)
{
    const uint32_t words = L->m_param_words;
    uint64_t* const scratch = (uint64_t*)malloc(words * sizeof(uint64_t));
    if (scratch == NULL)
        return false;

    bool changed = true;
    while (changed)
    {
        changed = false;

        for (uint32_t rank = L->m_cfg.m_reachable_count; rank-- > 0;)
        {
            const uint32_t i = L->m_cfg.m_order[rank];
            const woort_IRv2BlockInfo_t* const info = &L->m_infos[i];
            uint64_t* const out = (uint64_t*)info->m_live_out;

            (void)memset(scratch, 0, words * sizeof(uint64_t));
            for (size_t e = 0; e < _woort_vector_size(&info->m_edges); ++e)
            {
                const woort_IRv2Edge_t* const edge =
                    (const woort_IRv2Edge_t*)_woort_vector_at(&info->m_edges, e);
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

/* 编号 bit 的参数在块里活着：块里读到它，或者块末它还活着 */
WOORT_NODISCARD bool _woort_IRv2_live_in_block(const woort_IRv2BlockInfo_t* info, uint32_t bit)
{
    return _BIT_TEST(info->m_uses, bit) || _BIT_TEST(info->m_live_out, bit);
}

WOORT_NODISCARD bool _woort_IRv2_live_in(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Block* b,
    const woort_IRv2Value* param)
{
    /* 没有活性位图——没有块参数，或者调试变量模式没有给块参数编号：块参数不共用寄存器，哪个块都不读它 */
    if (L->m_liveness == NULL)
        return false;

    return _woort_IRv2_live_in_block(_woort_IRv2_info(L, b), param->m_live);
}

/*
 * 把块参数的活性算到最新：块参数登记寄存器之后第一次用到时分配位图并计算，插槽改了参数的编号之后重算。
 * 返回 false 表示 OOM。
 */
WOORT_NODISCARD bool _woort_IRv2_ensure_live(woort_IRv2LowerFunc_t* L)
{
    if (L->m_live_valid)
        return true;

    if (L->m_param_count == 0)
    {
        L->m_live_valid = true;
        return true;
    }

    /* 位图的存储按登记时的个数分配一次：之后编号只会合并 */
    if (L->m_liveness == NULL && !_alloc_liveness(L))
        return false;

    if (!_collect_uses(L) || !_fixpoint(L))
        return false;

    L->m_live_valid = true;
    return true;
}

/* 块 a 是否支配块 b（两者都可达）；支配树在下降开始时算好 */
WOORT_NODISCARD bool _woort_IRv2_dominates(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Block* a,
    const woort_IRv2Block* b)
{
    assert(_woort_IRv2_info(L, a)->m_reachable && _woort_IRv2_info(L, b)->m_reachable);

    return _woort_IRv2_cfg_dominates(&L->m_cfg, a->m_index, b->m_index);
}

/* 块的终结指令与各条出边上追加的实参读 value 的次数；返回 -1 表示 OOM */
WOORT_NODISCARD int _woort_IRv2_count_exit_reads(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Block* b,
    const woort_IRv2Value* value,
    woort_Vector_t* operands)
{
    int count = _woort_IRv2_count_reads(&b->m_term, b->m_terminator, value, operands);
    if (count < 0)
        return -1;

    const woort_IRv2BlockInfo_t* const info = _woort_IRv2_info(L, b);
    for (size_t e = 0; e < _woort_vector_size(&info->m_edges); ++e)
    {
        const woort_IRv2Edge_t* const edge = (const woort_IRv2Edge_t*)_woort_vector_at(&info->m_edges, e);
        for (size_t j = 0; j < _woort_vector_size(&edge->m_promoted); ++j)
        {
            count += *(const woort_IRv2Value* const*)_woort_vector_at(&edge->m_promoted, j) == value;
        }
    }

    return count;
}

/* ========================================================================
 * 调试模式的变量
 * ======================================================================== */

/*
 * 调试模式：每个变量独占一个寄存器。有名字的变量是调试变量的寄存器：读它的 MOV 不并进生产者，
 * 槽里一直是变量当前的值；按名字登记进调试信息要看等级，不到 FULL 不留变量名。
 * m_is_debug_variable 是登记时置位的，所以等级不到 FULL 时在这里置位，指令不随等级变。
 */
WOORT_NODISCARD static bool _create_homes(woort_IRv2LowerFunc_t* L)
{
    for (woort_IRv2Variable* v =
             (woort_IRv2Variable*)_woort_linklist_iter(&L->m_f->m_variable_pool);
         v != NULL;
         v = (woort_IRv2Variable*)_woort_linklist_next(v))
    {
        v->m_home = woort_IRFunction_new_vreg(L->m_lir);
        if (v->m_home == NULL)
            return false;

        if (v->m_name == NULL)
            continue;

        if (L->m_compiler->m_debug_level == WOORT_IRv2_DEBUG_FULL)
            woort_IRFunction_record_local_var(L->m_lir, v->m_name, v->m_home);
        else
            v->m_home->m_is_debug_variable = true;
    }

    return true;
}

/* ========================================================================
 * 调试信息里的参数与捕获值
 * ======================================================================== */

/*
 * 取了名字的参数与捕获值登记进调试信息，调试等级为 FULL 时任何模式下都做：它们住在调用方填好的槽里，
 * 函数里没有指令写这些槽，调试器从函数的第一条指令起就能按名字读到，登记也不多出指令。
 * 放不下帧窗口、由序言搬走的捕获值不登记：序言执行之前那个槽里还没有值。
 * 等级不到 FULL 时整个不登记；参数与捕获值的寄存器没有生产者，登记与否不改指令。
 */
static void _record_input_names(const woort_IRv2LowerFunc_t* L)
{
    const woort_IRv2Function* const f = L->m_f;

    if (L->m_compiler->m_debug_level != WOORT_IRv2_DEBUG_FULL)
        return;

    for (uint32_t i = 0; i < f->m_param_count; ++i)
    {
        const woort_IRv2Value* const param = f->m_param_values[i];
        const char* const name = param->m_debug_name;

        if (name == NULL)
            continue;

        /* OPTIONAL */ woort_IRValue* const slot =
            woort_IRFunction_get_argument(L->m_lir, i + L->m_variadic_shift);

        /* 取不到寄存器是内存不足：调试信息缺失不影响正确性 */
        if (slot != NULL)
            woort_IRFunction_record_local_var(L->m_lir, name, slot);
    }

    /* 被搬走的是下标 126 起的几个，见 _woort_captured_relocate_count */
    const uint32_t relocated = _woort_captured_relocate_count(f->m_captured_count);

    for (uint32_t i = 0; i < f->m_captured_count; ++i)
    {
        const woort_IRv2Value* const capture = f->m_capture_values[i];
        const char* const name = capture->m_debug_name;

        if (name == NULL || (i >= 126 && i < 126 + relocated))
            continue;

        /* OPTIONAL */ woort_IRValue* const slot =
            woort_IRFunction_get_captured(L->m_lir, i);

        if (slot != NULL)
            woort_IRFunction_record_local_var(L->m_lir, name, slot);
    }
}

/* 块里第 position 条指令起对变量 v 的第一次写；没有则 UINT32_MAX */
WOORT_NODISCARD static uint32_t _next_store(
    const woort_IRv2Block* b,
    const woort_IRv2Variable* v,
    uint32_t position)
{
    const woort_IRv2Op_t* const ops = (const woort_IRv2Op_t*)b->m_ops.m_data;

    for (uint32_t i = position; i < _woort_vector_size(&b->m_ops); ++i)
    {
        if (ops[i].m_kind == WOORT_IRV2_OP_STORE_VAR && ops[i].m_aux == v)
            return i;
    }

    return UINT32_MAX;
}

/* 沿出边往前走的一步：到哪个块，一路上有没有写过变量 */
typedef struct _woort_IRv2Reach_t
{
    uint32_t m_block;
    bool m_clobbered;

} _woort_IRv2Reach_t;

/*
 * 块 b 第 from 条指令起、第 until 条之前的出边的目标压进队列：ONCE 在指令的位置；until 为 UINT32_MAX 时
 * 连同块末终结指令的边。clobbered 是走这条边出去之后变量算不算写过。返回 false 表示 OOM。
 */
WOORT_NODISCARD static bool _push_exits(
    const woort_IRv2Block* b,
    uint32_t from,
    uint32_t until,
    bool clobbered,
    woort_Vector_t* queue)
{
    _woort_IRv2Reach_t reach;
    reach.m_clobbered = clobbered;

    const woort_IRv2Op_t* const ops = (const woort_IRv2Op_t*)b->m_ops.m_data;
    const uint32_t count = (uint32_t)_woort_vector_size(&b->m_ops);
    for (uint32_t i = from; i < until && i < count; ++i)
    {
        if (ops[i].m_kind != WOORT_IRV2_OP_ONCE)
            continue;

        reach.m_block = ops[i].m_target->m_index;
        if (!_woort_vector_push_back(queue, 1, &reach))
            return false;
    }

    if (until != UINT32_MAX)
        return true;

    if (b->m_terminator == WOORT_IRv2_TERM_BR)
    {
        reach.m_block = b->m_term.m_target->m_index;
        return _woort_vector_push_back(queue, 1, &reach);
    }

    if (b->m_terminator == WOORT_IRv2_TERM_COND_BR)
    {
        reach.m_block = b->m_term.m_if_true->m_index;
        if (!_woort_vector_push_back(queue, 1, &reach))
            return false;

        reach.m_block = b->m_term.m_if_false->m_index;
        return _woort_vector_push_back(queue, 1, &reach);
    }

    return true;
}

/* 块 x 从第 from 条指令到块尾、连同终结指令，读 value 的次数（找到一次就停）；-1 表示 OOM */
WOORT_NODISCARD static int _reads_from(
    const woort_IRv2Block* x,
    uint32_t from,
    const woort_IRv2Value* value,
    woort_Vector_t* operands)
{
    for (uint32_t i = from; i < _woort_vector_size(&x->m_ops); ++i)
    {
        const int reads = _woort_IRv2_count_reads((const woort_IRv2Op_t*)_woort_vector_at(&x->m_ops, i),
            WOORT_IRv2_TERM_NONE, value, operands);
        if (reads != 0)
            return reads;
    }

    return _woort_IRv2_count_reads(&x->m_term, x->m_terminator, value, operands);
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
WOORT_NODISCARD static int _later_use_clobbered(
    woort_IRv2LowerFunc_t* L,
    const woort_IRv2Value* read,
    woort_Vector_t* operands,
    woort_Vector_t* queue)
{
    const woort_IRv2Block* const b = read->m_def_block;
    const woort_IRv2Variable* const v = (const woort_IRv2Variable*)read->m_extra;

    const uint32_t clean = ++L->m_stamp;      /* 到达时一路上没写过 */
    const uint32_t clobbered = ++L->m_stamp;  /* 到达时一路上写过 */

    _woort_vector_clear(queue);
    if (!_push_exits(b, read->m_def_op, UINT32_MAX, false, queue))
        return -1;

    while (_woort_vector_size(queue) != 0)
    {
        const _woort_IRv2Reach_t reach =
            *(const _woort_IRv2Reach_t*)_woort_vector_at(queue, _woort_vector_size(queue) - 1);
        (void)_woort_vector_pop_back(queue);

        const woort_IRv2Block* const x = _woort_IRv2_block_at(L->m_f, reach.m_block);
        woort_IRv2BlockInfo_t* const info = _woort_IRv2_info(L, x);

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

typedef struct _woort_IRv2DebugRead_t
{
    woort_IRv2Value* m_read;

} _woort_IRv2DebugRead_t;

WOORT_NODISCARD static int _compare_debug_reads(const void* a, const void* b)
{
    const woort_IRv2Value* const lhs = ((const _woort_IRv2DebugRead_t*)a)->m_read;
    const woort_IRv2Value* const rhs = ((const _woort_IRv2DebugRead_t*)b)->m_read;

    if (lhs->m_def_block->m_index != rhs->m_def_block->m_index)
        return lhs->m_def_block->m_index < rhs->m_def_block->m_index ? -1 : 1;

    if (lhs->m_def_op != rhs->m_def_op)
        return lhs->m_def_op < rhs->m_def_op ? -1 : 1;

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
 *
 * 块合并或插块之后，f->m_values 里的读取顺序不一定与块内 m_def_op 递增顺序一致，
 * 因此先按 (m_def_block->m_index, m_def_op) 排好再扫描。
 * 返回 false 表示 OOM。
 */
WOORT_NODISCARD static bool _plan_debug_reads(woort_IRv2LowerFunc_t* L)
{
    woort_IRv2Function* const f = L->m_f;

    /* 每个变量最近一次找到的下一次写：同一个块里更靠后的读取点之前没有别的写时直接复用 */
    typedef struct _woort_NextStore
    {
        const woort_IRv2Block* m_block;
        uint32_t m_next;

    } _woort_NextStore;

    _woort_NextStore* const found = (_woort_NextStore*)calloc(f->m_variable_count, sizeof(_woort_NextStore));
    woort_Vector_t reads;
    woort_Vector_t operands;
    woort_Vector_t queue;
    _woort_vector_init(&reads, sizeof(_woort_IRv2DebugRead_t));
    _woort_vector_init(&operands, sizeof(const woort_IRv2Value*));
    _woort_vector_init(&queue, sizeof(_woort_IRv2Reach_t));

    bool ok = found != NULL;

    for (woort_IRv2Value* w = (woort_IRv2Value*)_woort_linklist_iter(&f->m_values);
         ok && w != NULL;
         w = (woort_IRv2Value*)_woort_linklist_next(w))
    {
        if (w->m_kind != WOORT_IRv2_VALUE_VAR_REF ||
            !_woort_IRv2_info(L, w->m_def_block)->m_reachable)
        {
            continue;
        }

        const _woort_IRv2DebugRead_t entry = { w };
        ok = _woort_vector_push_back(&reads, 1, &entry);
    }

    if (ok && _woort_vector_size(&reads) > 1)
        qsort(reads.m_data, _woort_vector_size(&reads), sizeof(_woort_IRv2DebugRead_t), &_compare_debug_reads);

    for (size_t idx = 0; ok && idx < _woort_vector_size(&reads); ++idx)
    {
        woort_IRv2Value* const w = ((const _woort_IRv2DebugRead_t*)_woort_vector_at(&reads, idx))->m_read;
        const woort_IRv2Block* const b = w->m_def_block;
        const woort_IRv2Variable* const v = (const woort_IRv2Variable*)w->m_extra;
        const woort_IRv2Op_t* const ops = (const woort_IRv2Op_t*)b->m_ops.m_data;
        const uint32_t count = (uint32_t)_woort_vector_size(&b->m_ops);

        _woort_NextStore* const next = &found[v->m_index];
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
            const int op_reads = _woort_IRv2_count_reads(&ops[i], WOORT_IRv2_TERM_NONE, w, &operands);
            if (op_reads < 0)
                ok = false;
            else
                safe += (uint32_t)op_reads;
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
                const int term_reads = _woort_IRv2_count_reads(&b->m_term, b->m_terminator, w, &operands);
                if (term_reads < 0)
                {
                    ok = false;
                }
                else if (safe + (uint32_t)term_reads != w->m_use_count)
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

        woort_IRv2BlockInfo_t* const info = _woort_IRv2_info(L, b);
        const size_t kept = _woort_vector_size(&info->m_snapshots);

        /* 同一块里的读取已按读取位置升序排列 */
        assert(kept == 0 ||
            (*(const woort_IRv2Value* const*)_woort_vector_at(&info->m_snapshots, kept - 1))->m_def_op <=
                w->m_def_op);

        w->m_lir = woort_IRFunction_new_vreg(L->m_lir);
        ok = w->m_lir != NULL && _woort_vector_push_back(&info->m_snapshots, 1, &w);

        if (ok)
            w->m_flags |= WOORT_IRV2_VALUE_HAS_LIR | WOORT_IRV2_VALUE_SNAPSHOT;
    }

    free(found);
    _woort_vector_deinit(&reads);
    _woort_vector_deinit(&operands);
    _woort_vector_deinit(&queue);
    return ok;
}

/* 窗口取函数里最大的静态操作数个数，不超过 WOORT_IRV2_WINDOW_MAX；放不进的消费者走压栈路径 */
static void _plan_window(woort_IRv2LowerFunc_t* L)
{
    for (uint32_t i = 0; i < L->m_block_count; ++i)
    {
        if (!L->m_infos[i].m_reachable)
            continue;

        const woort_IRv2Block* const b = _woort_IRv2_block_at(L->m_f, i);
        for (size_t k = 0; k < _woort_vector_size(&b->m_ops); ++k)
        {
            const woort_IRv2Op_t* const op = (const woort_IRv2Op_t*)_woort_vector_at(&b->m_ops, k);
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

/*
 * 下降一个函数。必要的处理不可关闭；可选的优化是插槽，经 _woort_IRv2_run_slots 按阶段运行：
 *
 *   1. CFG：可达块、出边与入边、逆后序、支配树，校验；
 *   2. 变量：调试模式给每个变量一个寄存器并规划读取；否则把读取解析成值，按需生成块参数（变量提升）；
 *   3. 出 SSA（SSA 模式）：[削减平凡的块参数]，退掉写变量的使用，块参数登记寄存器，
 *      [块参数共用寄存器][直接写入]；
 *   4. 操作数窗口；
 *   5. 逐块发射（woort_irv2_emit.c），发射时跑发射层的插槽。
 */
WOORT_NODISCARD static bool _lower_function(woort_IRv2LowerFunc_t* L)
{
    woort_IRv2Function* const f = L->m_f;
    const bool debug_variables = L->m_compiler->m_debug_variables;

    L->m_block_count = (uint32_t)_woort_vector_size(&f->m_blocks);
    L->m_infos = (woort_IRv2BlockInfo_t*)calloc(L->m_block_count, sizeof(woort_IRv2BlockInfo_t));

    bool ok = false;
    bool emitted_all = false;

    do
    {
        if (L->m_infos == NULL)
            break;

        if (!_build_cfg(L) || !_woort_IRv2_verify_lowered(L))
            break;

        /* 调试模式：每个变量一个寄存器，读取决定是直接读它还是在读取点先读出来 */
        if (f->m_variable_count != 0 && debug_variables)
        {
            L->m_first_store = (uint32_t*)malloc(f->m_variable_count * sizeof(uint32_t));
            if (L->m_first_store == NULL || !_create_homes(L) || !_plan_debug_reads(L))
                break;
        }

        /* 普通模式：把读取解析成值，按需生成块参数 */
        if (f->m_variable_count != 0 && !debug_variables && !_promote(L))
            break;

        /*
         * 出 SSA：去掉平凡的块参数（插槽），算块参数的活性，让同一个变量互不干扰的块参数共用寄存器（插槽），
         * 再按寄存器重算活性，定下哪些定义直接写进目标参数的寄存器（插槽）。
         * 都要在发射之前做完：一条链上前面的块先发射。
         */
        if (!debug_variables)
        {
            if (!_woort_IRv2_run_slots(L, WOORT_IRV2_STAGE_PARAM_PRUNING) || !_woort_IRv2_verify_lowered(L))
                break;

            _forget_stores(L);

            _index_params(L);

            if (!_woort_IRv2_run_slots(L, WOORT_IRV2_STAGE_OUT_OF_SSA))
                break;
        }

        /* 变量位置表的注记：块入口各变量的值到这时才定下来 */
        if (!_woort_IRv2_debug_prepare(L))
            break;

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

            const woort_IRv2BlockInfo_t* const info = &L->m_infos[i];
            for (size_t k = 0; k < _woort_vector_size(&info->m_edges); ++k)
            {
                const woort_IRv2Edge_t* const edge = (woort_IRv2Edge_t*)_woort_vector_at(&info->m_edges, k);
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
                    L->m_next_block = _woort_IRv2_block_at(f, k);
                    break;
                }
            }

            emitted_all = _woort_IRv2_emit_block(L, _woort_IRv2_block_at(f, i));
        }

        ok = emitted_all;

        /* 注记记全了才交给 LIR：finish 的最后一步在最终代码上算位置表（woort_irv2_debugloc.c） */
        if (ok && L->m_debug != NULL && !L->m_debug->m_failed)
            L->m_lir->m_debug_track = &L->m_debug->m_track;
    } while (0);

    if (L->m_infos != NULL)
        _destroy_infos(L);

    free(L->m_infos);
    free(L->m_var_in_table);
    free(L->m_var_store_table);
    free(L->m_op_state);
    free(L->m_op_limit);
    free(L->m_op_flags);
    free(L->m_first_store);
    free(L->m_liveness);
    _woort_IRv2_cfg_deinit(&L->m_cfg);
    _woort_vector_deinit(&L->m_items);
    _woort_vector_deinit(&L->m_copies);
    _woort_vector_deinit(&L->m_hoisted_pairs);
    return ok;
}

WOORT_NODISCARD static bool _lower_all(woort_IRv2Compiler* c)
{
    for (size_t i = 0; i < _woort_vector_size(&c->m_functions); ++i)
    {
        woort_IRv2Function* const f = *(woort_IRv2Function* const*)_woort_vector_at(&c->m_functions, i);

        woort_IRv2LowerFunc_t L;
        memset(&L, 0, sizeof(L));
        L.m_compiler = c;
        L.m_slots = _woort_IRv2_lower_slots(c);
        L.m_f = f;
        L.m_variadic_shift = f->m_variadic ? 1 : 0;
        L.m_rest.m_position = UINT32_MAX;
        L.m_current_srcloc = WOORT_SRCLOC_INVALID_INDEX;
        _woort_vector_init(&L.m_copies, sizeof(woort_IRv2Copy_t));
        _woort_vector_init(&L.m_hoisted_pairs, sizeof(const woort_IRv2Value*));
        _woort_vector_init(&L.m_items, sizeof(woort_IRv2Item_t));

        bool ok = woort_IRCompiler_add_function(
            c->m_lir, f->m_param_count + L.m_variadic_shift, f->m_captured_count, &L.m_lir);

        if (ok)
        {
            f->m_lir = L.m_lir;

            /*
             * 调试等级决定交给 LIR 的调试信息（LIR 的 finish 据此建 CodeEnv 的调试数据库）：
             *   NONE       函数名、源码位置、变量与静态变量的名字都不交，函数也不进调试信息（没有函数边界）；
             *   FUNCTIONS  只交函数名；
             *   LOCATIONS  交函数名与源码位置；
             *   FULL       全部交。源码位置在发射时截断（woort_irv2_emit.c 的 _set_srcloc）。
             */
            L.m_lir->m_no_debug_info = c->m_debug_level == WOORT_IRv2_DEBUG_NONE;

            if (f->m_name != NULL && !L.m_lir->m_no_debug_info)
                woort_IRFunction_set_name(L.m_lir, f->m_name);

            _record_input_names(&L);

            /* 变量位置表：有具名的变量、或者有带调试名的块参数的函数才记注记 */
            if (_woort_IRv2_debug_wanted(f))
            {
                L.m_debug = _woort_IRv2_debug_create(f);
                f->m_debug = L.m_debug;
                ok = L.m_debug != NULL;
            }

            if (ok)
                ok = _lower_function(&L);
        }

        _woort_vector_deinit(&L.m_copies);
        _woort_vector_deinit(&L.m_hoisted_pairs);
        _woort_vector_deinit(&L.m_items);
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
WOORT_NODISCARD static size_t _alloc_constants(const woort_IRv2Compiler* c, size_t from)
{
    for (size_t i = from; i < _woort_vector_size(&c->m_constants); ++i)
        (void)woort_IRCompiler_add_constant(c->m_lir);

    return _woort_vector_size(&c->m_constants);
}

/* 静态存储区：下标同样是创建顺序；有名字的记进调试信息（调试等级为 FULL 时才记） */
static void _alloc_statics(const woort_IRv2Compiler* c)
{
    for (size_t i = 0; i < _woort_vector_size(&c->m_globals); ++i)
    {
        const woort_IRv2Global* const g = *(const woort_IRv2Global* const*)_woort_vector_at(&c->m_globals, i);
        const woort_IRStaticIndex index = woort_IRCompiler_add_static(c->m_lir);
        assert(index == g->m_index);
        (void)index;

        if (g->m_name != NULL && c->m_debug_level == WOORT_IRv2_DEBUG_FULL)
            woort_IRCompiler_record_static_var(c->m_lir, g->m_name, g->m_index);
    }
}

/*
 * 以闭包的形式出现的函数（作为值、作为 mk_closure 的模板、作为导出符号）各占一个
 * 常量池槽。woort_IRv2_const_closure() 建过值的已经有了；其余的（导出、模板与入口函数）
 * 在这里补上，排在数据常量之后；近调用的目标常量在 lowering 期间按需创建，排在最后。
 */
WOORT_NODISCARD static bool _alloc_closure_constants(woort_IRv2Compiler* c)
{
    for (size_t i = 0; i < _woort_vector_size(&c->m_functions); ++i)
    {
        woort_IRv2Function* const f = *(woort_IRv2Function* const*)_woort_vector_at(&c->m_functions, i);
        if (f->m_closure_const != UINT32_MAX)
            continue;

        if (!f->m_exported && !f->m_used_as_template && f != c->m_entry)
            continue;

        woort_IRv2Constant_t e;
        memset(&e, 0, sizeof(e));
        e.m_kind = WOORT_IRV2_CONST_CLOSURE;
        e.m_type = WOORT_IRv2_TYPE_CLOSURE;
        e.m_pool_index = (uint32_t)_woort_vector_size(&c->m_constants);
        e.m_function = f;

        if (!_woort_vector_push_back(&c->m_constants, 1, &e))
            return false;

        f->m_closure_const = e.m_pool_index;
    }

    return true;
}

WOORT_NODISCARD static bool _fill_constants(const woort_IRv2Compiler* c, woort_CodeEnv* cenv)
{
    /* 空字符串常量没有数据，而 set_const_buffer 要求指针非空 */
    static const char empty[1] = { 0 };

    bool ok = true;

    /* 常量经写屏障写进常量池：调用方要处在 GC 作用域里，当前线程没有 VM 时（编译一般发生在
       宿主线程上）就是持标记同步锁 */
    const bool marking_scope = woort_GC_sync_marking_lock();

    for (size_t i = 0; ok && i < _woort_vector_size(&c->m_constants); ++i)
    {
        const woort_IRv2Constant_t* const e = (const woort_IRv2Constant_t*)_woort_vector_at(&c->m_constants, i);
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

        case WOORT_IRV2_CONST_STRUCT:
            /* 成员是数据常量或闭包常量，下标都在前面，已经填好 */
            woort_CodeEnv_set_const_struct(cenv, index, e->m_struct.m_members, e->m_struct.m_count);
            break;

        case WOORT_IRV2_CONST_FUNCTION:
        case WOORT_IRV2_CONST_CLOSURE:
        {
            /* 下降时每个函数都进了这个 CodeEnv：查不到是内部错误 */
            const woort_Bytecode* address = NULL;
            const bool found = woort_CodeEnv_query_function(cenv, e->m_function->m_lir, &address);
            assert(found);
            (void)found;

            if (e->m_kind == WOORT_IRV2_CONST_FUNCTION)
                woort_CodeEnv_set_const_script_function(cenv, index, address);
            else
                woort_CodeEnv_set_const_script_closure(cenv, index, address);
            break;
        }

        case WOORT_IRV2_CONST_NATIVE:
            ok = woort_CodeEnv_set_const_extern_function(cenv, index,
                e->m_native.m_function, e->m_native.m_library_name, e->m_native.m_symbol_name);
            break;

        case WOORT_IRV2_CONST_NATIVE_CLOSURE:
            ok = woort_CodeEnv_set_const_extern_closure(cenv, index,
                e->m_native.m_function, e->m_native.m_library_name, e->m_native.m_symbol_name);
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

        for (size_t i = 0; ok && i < _woort_vector_size(&c->m_functions); ++i)
        {
            const woort_IRv2Function* const f = *(const woort_IRv2Function* const*)_woort_vector_at(&c->m_functions, i);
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

    /* 模块层：内联、化简、尾递归消除、循环旋转，可选的优化逐项开关（woort_irv2_pipeline.c）；都在 lowering 之前 */
    if (!_woort_IRv2_run_module(c))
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
