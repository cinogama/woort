/*
 * woort_irv2_debugloc.c
 *
 * 调试信息里的变量位置：SSA 模式下变量提升之后，变量在某处的值是某个 IRv2 值（指令结果、常量、参数、捕获值，
 * 或者合流点上为它生成的块参数），那个值住在哪个栈槽里要到 LIR 的 finish 之后才知道，而且槽会被复用。
 * 这里做两件事：
 *
 *   - 发射的时候记注记（woort_irv2_emit.c 调用本文件的 _woort_IRv2_debug_*）：每条 LIR 指令定义了哪个值、
 *     写变量的位置、没有经过自己的寄存器就被读到的值；
 *   - LIR 的栈槽分配与 MOV 合并（Phase 5）之后，在最终代码上算出位置区间（_woort_IRv2_debugloc_analyze）：
 *     值的位置是它的定义指令最终写的那个 LIR 值；值只在还会被读到的范围内有效，活性按值算，写它的槽就结束；
 *     注记说的读以最终代码为准：省掉的边上搬运，块参数在它自己的块里不再被读到时不算读。
 *     块入口各变量的值以变量提升算出的表为种子，按各条入边带来的值补全，块内跟着写变量走。
 *     尾递归消除后的参数是循环头的块参数：函数入口、入口块把它搬进自己的寄存器之前，读的是参数槽里的实参。
 *     整个函数里都没有位置的具名对象留一条只有名字的区间，调试器据此回答「被优化掉了」。
 *
 * 只读最终代码，不改指令。见 doc/irv2.md 的「调试信息里的变量位置」。
 */

#include "woort.h"

#include "woort_irv2.h"
#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"

#include "woort_hashmap.h"
#include "woort_util.h"

#include <stdlib.h>
#include <string.h>
#include <assert.h>

typedef struct _woort_IRv2DebugEvent_t
{
    /* OPTIONAL: 不是 STORE */ const woort_IRv2Variable* m_variable;
    /* OPTIONAL: STORE、USE 的值，ALIAS 的来源 */ const woort_IRv2Value* m_value;
    /* OPTIONAL: ALIAS 的结果，块尾省掉的边上搬运所填的块参数 */ const woort_IRv2Value* m_result_value;
    uint32_t m_index;
    woort_IRv2DebugEventKind_t m_kind;

} _woort_IRv2DebugEvent;

/* ========================================================================
 * 发射时的注记
 * ======================================================================== */

/*
 * 这个函数要不要出变量位置表：调试等级为 FULL（不到 FULL 不出），SSA 模式下有具名的变量，
 * 或者有带调试名的块参数
 */
WOORT_NODISCARD bool _woort_IRv2_debug_wanted(const woort_IRv2Function* f)
{
    if (f->m_compiler->m_debug_level != WOORT_IRv2_DEBUG_FULL)
        return false;

    /* 调试变量模式下变量各占一个寄存器，由 woort_IRFunction_record_local_var 登记 */
    if (f->m_compiler->m_debug_variables)
        return false;

    for (woort_IRv2Variable* v = (woort_IRv2Variable*)_woort_linklist_iter(&f->m_variable_pool);
         v != NULL;
         v = (woort_IRv2Variable*)_woort_linklist_next(v))
    {
        if (v->m_name != NULL)
            return true;
    }

    for (size_t i = 0; i < _woort_vector_size(&f->m_blocks); ++i)
    {
        const woort_IRv2Block* const b = _woort_IRv2_block_at(f, (uint32_t)i);
        for (size_t k = 0; k < _woort_vector_size(&b->m_params); ++k)
        {
            if ((*(woort_IRv2Value* const*)_woort_vector_at(&b->m_params, k))->m_debug_name != NULL)
                return true;
        }
    }

    return false;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2DebugInfo_t* _woort_IRv2_debug_create(
    const woort_IRv2Function* f)
{
    woort_IRv2DebugInfo_t* const debug = (woort_IRv2DebugInfo_t*)calloc(1, sizeof(woort_IRv2DebugInfo_t));
    if (debug == NULL)
        return NULL;

    _woort_vector_init(&debug->m_named_vars, sizeof(uint32_t));
    _woort_vector_init(&debug->m_named_params, sizeof(const woort_IRv2Value*));
    _woort_vector_init(&debug->m_events, sizeof(_woort_IRv2DebugEvent));
    _woort_vector_init(&debug->m_edge_uses, sizeof(const woort_IRv2Value*));
    _woort_vector_init(&debug->m_sunk_uses, sizeof(const woort_IRv2Value*));
    _woort_hashmap_init(&debug->m_replaced, sizeof(const woort_IRv2Value*),
        sizeof(const woort_IRv2Value*), &_woort_util_ptr_hash, &_woort_util_ptr_equal);

    debug->m_function = f;
    debug->m_track.m_analyze = &_woort_IRv2_debugloc_analyze;
    debug->m_track.m_context = debug;
    return debug;
}

void _woort_IRv2_debug_destroy(woort_IRv2DebugInfo_t* debug)
{
    assert(debug != NULL);

    free(debug->m_defs);
    free(debug->m_block_begin);
    free(debug->m_var_in);
    _woort_hashmap_deinit(&debug->m_replaced);
    _woort_vector_deinit(&debug->m_named_vars);
    _woort_vector_deinit(&debug->m_named_params);
    _woort_vector_deinit(&debug->m_events);
    _woort_vector_deinit(&debug->m_edge_uses);
    _woort_vector_deinit(&debug->m_sunk_uses);
    free(debug);
}

void _woort_IRv2_debug_replaced(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Value* param,
    /* OPTIONAL */ const woort_IRv2Value* replacement)
{
    woort_IRv2DebugInfo_t* const debug = L->m_debug;

    assert(debug != NULL);

    if (replacement == NULL)
        return;

    const woort_IRv2Value* key = param;
    const woort_IRv2Value* value = replacement;
    if (_woort_hashmap_insert(&debug->m_replaced, &key, &value) == WOORT_HASHMAP_RESULT_OUT_OF_MEMORY)
        debug->m_failed = true;
}

/* 被削减的块参数已经没有人用了：读它的地方改读替代它的值，一路跟到没有被替代的为止 */
WOORT_NODISCARD static const woort_IRv2Value* _replaced_by(
    const woort_IRv2DebugInfo_t* debug,
    /* OPTIONAL */ const woort_IRv2Value* value)
{
    while (value != NULL && value->m_kind == WOORT_IRv2_VALUE_DEAD)
    {
        void* found = NULL;
        if (!_woort_hashmap_find(&debug->m_replaced, &value, &found))
            break;

        value = *(const woort_IRv2Value* const*)found;
    }

    return value;
}

/* 块入口一格的状态 */
enum
{
    ENTRY_UNKNOWN,   /* 还没有算出来 */
    ENTRY_VALUE,
    ENTRY_NONE,      /* 各条入边带来的不是一个值，或者这个块没有前驱 */

};

/*
 * 块入口处各具名变量的值。
 *
 * 变量提升只在有读取的地方按需算块入口的值，没有读的地方格子是空的；参数削减还会把它去掉了参数的格子
 * 改成替代值或者 NULL。这里以算过的格子为种子，其余的按各条入边带来的值补：全部是同一个值就是它，
 * 不然这个块入口没有单一的值。只读，不给 IR 加参数。
 *
 * 一个格子的取值自下而上只有三种：还不知道、某个值、没有单一的值。迭代时还不知道的格子不约束它的后继
 * （回边上的实参正是这样），所以循环里不改的变量能顺着回边流过去；之后各条边的值对不上再升成没有单一的值。
 */
WOORT_NODISCARD static bool _fill_var_in(
    woort_IRv2DebugInfo_t* debug,
    const woort_IRv2LowerFunc_t* L,
    uint32_t block_count)
{
    const woort_IRv2Function* const f = L->m_f;
    const size_t named = _woort_vector_size(&debug->m_named_vars);

    debug->m_var_in = (const woort_IRv2Value**)calloc((size_t)block_count * named,
        sizeof(const woort_IRv2Value*));
    uint8_t* const state = (uint8_t*)calloc((size_t)block_count * named, sizeof(uint8_t));
    bool* const seeded = (bool*)calloc((size_t)block_count * named, sizeof(bool));
    if (debug->m_var_in == NULL || state == NULL || seeded == NULL)
    {
        free(state);
        free(seeded);
        return false;
    }

    /* 种子：变量提升算过的格子 */
    for (uint32_t i = 0; i < block_count; ++i)
    {
        const woort_IRv2BlockInfo_t* const info = &L->m_infos[i];
        if (!info->m_reachable || info->m_var_in == NULL)
            continue;

        for (size_t k = 0; k < named; ++k)
        {
            const woort_IRv2Value* const value = _replaced_by(debug,
                info->m_var_in[*(const uint32_t*)_woort_vector_at(&debug->m_named_vars, k)]);

            /* 没有值，或者指向一个不知道被谁替代的旧参数 */
            if (value == NULL || value->m_kind == WOORT_IRv2_VALUE_DEAD)
                continue;

            debug->m_var_in[(size_t)i * named + k] = value;
            state[(size_t)i * named + k] = ENTRY_VALUE;
            seeded[(size_t)i * named + k] = true;
        }
    }

    bool changed = true;
    while (changed)
    {
        changed = false;

        for (uint32_t i = 0; i < block_count; ++i)
        {
            const woort_IRv2BlockInfo_t* const info = &L->m_infos[i];
            if (!info->m_reachable)
                continue;

            for (size_t k = 0; k < named; ++k)
            {
                const size_t cell = (size_t)i * named + k;
                if (seeded[cell])
                    continue;

                const uint32_t variable = *(const uint32_t*)_woort_vector_at(&debug->m_named_vars, k);

                /* 各条入边带来的值的交汇 */
                uint8_t meet = ENTRY_UNKNOWN;
                const woort_IRv2Value* value = NULL;

                if (info->m_pred_count == 0)
                    meet = ENTRY_NONE;

                for (size_t p = 0; p < info->m_pred_count && meet != ENTRY_NONE; ++p)
                {
                    const woort_IRv2PredRef_t* const ref =
                        (const woort_IRv2PredRef_t*)_woort_vector_at(&info->m_preds, p);
                    const woort_IRv2BlockInfo_t* const pred_info = &L->m_infos[ref->m_block];
                    const woort_IRv2Edge_t* const edge =
                        (const woort_IRv2Edge_t*)_woort_vector_at(&pred_info->m_edges, ref->m_edge);
                    const woort_IRv2Block* const pred = _woort_IRv2_block_at(f, ref->m_block);

                    /* 这条边上的值：前驱在这条边之前的最后一次写；没有写就是前驱入口的值 */
                    uint8_t incoming = ENTRY_UNKNOWN;
                    const woort_IRv2Value* carried = NULL;

                    const woort_IRv2Op_t* const ops = (const woort_IRv2Op_t*)pred->m_ops.m_data;
                    size_t o = _woort_vector_size(&pred->m_ops);
                    if (edge->m_position < o)
                        o = edge->m_position;

                    while (o-- > 0)
                    {
                        if (ops[o].m_kind != WOORT_IRV2_OP_STORE_VAR ||
                            ((const woort_IRv2Variable*)ops[o].m_aux)->m_index != variable)
                            continue;

                        carried = _replaced_by(debug, ops[o].m_a);
                        incoming = carried != NULL && carried->m_kind != WOORT_IRv2_VALUE_DEAD
                            ? ENTRY_VALUE : ENTRY_NONE;
                        break;
                    }

                    if (incoming == ENTRY_UNKNOWN)
                    {
                        const size_t pred_cell = (size_t)ref->m_block * named + k;
                        incoming = state[pred_cell];
                        carried = debug->m_var_in[pred_cell];
                    }

                    /* 前驱入口的值还没有算出来：这条边先不算 */
                    if (incoming == ENTRY_UNKNOWN)
                        continue;

                    if (incoming == ENTRY_NONE || (meet == ENTRY_VALUE && value != carried))
                        meet = ENTRY_NONE;
                    else if (incoming == ENTRY_VALUE)
                    {
                        meet = ENTRY_VALUE;
                        value = carried;
                    }
                }

                if (state[cell] == meet && (meet != ENTRY_VALUE || debug->m_var_in[cell] == value))
                    continue;

                state[cell] = meet;
                debug->m_var_in[cell] = meet == ENTRY_VALUE ? value : NULL;
                changed = true;
            }
        }
    }

    free(state);
    free(seeded);
    return true;
}

/* m_defs 至少容纳 count 条指令；内存不足时放弃这个函数的位置表 */
static void _def_reserve(
    woort_IRv2DebugInfo_t* debug,
    size_t count)
{
    if (debug->m_failed || debug->m_def_capacity >= count)
        return;

    size_t capacity = debug->m_def_capacity != 0 ? debug->m_def_capacity : 64;
    while (capacity < count)
        capacity *= 2;

    const woort_IRv2Value** const defs = (const woort_IRv2Value**)realloc(
        debug->m_defs, capacity * sizeof(const woort_IRv2Value*));

    if (defs == NULL)
    {
        debug->m_failed = true;
        return;
    }

    memset(defs + debug->m_def_capacity, 0,
        (capacity - debug->m_def_capacity) * sizeof(const woort_IRv2Value*));
    debug->m_defs = defs;
    debug->m_def_capacity = capacity;
}

static void _push_event(
    woort_IRv2DebugInfo_t* debug,
    const _woort_IRv2DebugEvent* event)
{
    if (!_woort_vector_push_back(&debug->m_events, 1, event))
        debug->m_failed = true;
}

void _woort_IRv2_debug_def(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Op_t* op,
    /* OPTIONAL */ const woort_IRValue* into,
    size_t begin)
{
    woort_IRv2DebugInfo_t* const debug = L->m_debug;

    if (debug == NULL || debug->m_failed || op->m_result == NULL)
        return;

    /* 目的地：指定的（下沉的槽、直接写时块参数的寄存器），否则是结果自己的寄存器 */
    const woort_IRValue* const reg =
        into != NULL ? into
        : (op->m_result->m_flags & WOORT_IRV2_VALUE_HAS_LIR) != 0 ? op->m_result->m_lir
        : NULL;

    const size_t end = _woort_vector_size(&L->m_lir->m_instructions);
    const woort_IROp_t* const instrs = (const woort_IROp_t*)L->m_lir->m_instructions.m_data;

    if (reg != NULL)
    {
        /* 这一段里最后一条写它的指令定义了这个结果（CAS 先搬进去的是别的值） */
        for (size_t i = end; i-- > begin;)
        {
            if (instrs[i].m_dst != reg)
                continue;

            _def_reserve(debug, i + 1);
            if (!debug->m_failed)
                debug->m_defs[i] = op->m_result;
            return;
        }
    }

    /* 没有指令写它的寄存器：COPY（或表示上免费的 CAST）让结果与来源共用寄存器 */
    if ((op->m_result->m_flags & WOORT_IRV2_VALUE_HAS_LIR) == 0 || op->m_a == NULL ||
        (op->m_a->m_flags & WOORT_IRV2_VALUE_HAS_LIR) == 0 ||
        op->m_result->m_lir != op->m_a->m_lir)
    {
        return;
    }

    _woort_IRv2DebugEvent event;
    event.m_kind = WOORT_IRV2_DEBUG_EVENT_ALIAS;
    event.m_variable = NULL;
    event.m_value = op->m_a;
    event.m_result_value = op->m_result;
    event.m_index = (uint32_t)begin;
    _push_event(debug, &event);
}

void _woort_IRv2_debug_store(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Variable* variable,
    const woort_IRv2Value* value)
{
    woort_IRv2DebugInfo_t* const debug = L->m_debug;

    if (debug == NULL || debug->m_failed || variable->m_name == NULL)
        return;

    _woort_IRv2DebugEvent event;
    event.m_kind = WOORT_IRV2_DEBUG_EVENT_STORE;
    event.m_variable = variable;
    event.m_value = value;
    event.m_result_value = NULL;
    event.m_index = (uint32_t)_woort_vector_size(&L->m_lir->m_instructions);
    _push_event(debug, &event);
}

void _woort_IRv2_debug_use(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Value* value)
{
    woort_IRv2DebugInfo_t* const debug = L->m_debug;

    if (debug == NULL || debug->m_failed)
        return;

    const size_t count = _woort_vector_size(&L->m_lir->m_instructions);
    assert(count != 0);

    _woort_IRv2DebugEvent event;
    event.m_kind = WOORT_IRV2_DEBUG_EVENT_USE;
    event.m_variable = NULL;
    event.m_value = value;
    event.m_result_value = NULL;
    event.m_index = (uint32_t)(count - 1);
    _push_event(debug, &event);
}

void _woort_IRv2_debug_edge_use(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Value* value,
    const woort_IRv2Value* param)
{
    woort_IRv2DebugInfo_t* const debug = L->m_debug;

    if (debug == NULL || debug->m_failed)
        return;

    /* 成对记：实参、块参数 */
    if (!_woort_vector_push_back(&debug->m_edge_uses, 1, &value) ||
        !_woort_vector_push_back(&debug->m_edge_uses, 1, &param))
        debug->m_failed = true;
}

void _woort_IRv2_debug_block_end(const woort_IRv2LowerFunc_t* L)
{
    woort_IRv2DebugInfo_t* const debug = L->m_debug;

    if (debug == NULL || debug->m_failed)
        return;

    const size_t uses = _woort_vector_size(&debug->m_edge_uses);
    if (uses == 0)
        return;

    /* 省掉的搬运是终结指令收集的，块里至少有那一条指令 */
    const size_t count = _woort_vector_size(&L->m_lir->m_instructions);
    assert(count != 0);

    for (size_t i = 0; i + 1 < uses && !debug->m_failed; i += 2)
    {
        _woort_IRv2DebugEvent event;
        event.m_kind = WOORT_IRV2_DEBUG_EVENT_USE;
        event.m_variable = NULL;
        event.m_value = *(const woort_IRv2Value* const*)_woort_vector_at(&debug->m_edge_uses, i);
        event.m_result_value = *(const woort_IRv2Value* const*)_woort_vector_at(&debug->m_edge_uses, i + 1);
        event.m_index = (uint32_t)(count - 1);
        _push_event(debug, &event);
    }

    _woort_vector_clear(&debug->m_edge_uses);
}

void _woort_IRv2_debug_sunk_use(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Value* value)
{
    woort_IRv2DebugInfo_t* const debug = L->m_debug;

    if (debug == NULL || debug->m_failed)
        return;

    if (!_woort_vector_push_back(&debug->m_sunk_uses, 1, &value))
        debug->m_failed = true;
}

void _woort_IRv2_debug_consumer(
    const woort_IRv2LowerFunc_t* L,
    size_t base)
{
    woort_IRv2DebugInfo_t* const debug = L->m_debug;

    if (debug == NULL)
        return;

    /* 自己这一段的读记在消费指令上 */
    for (size_t i = base; i < _woort_vector_size(&debug->m_sunk_uses) && !debug->m_failed; ++i)
    {
        _woort_IRv2_debug_use(L,
            *(const woort_IRv2Value* const*)_woort_vector_at(&debug->m_sunk_uses, i));
    }

    /* 排在前面的属于外层的消费者，留给它 */
    for (size_t i = _woort_vector_size(&debug->m_sunk_uses); i > base; --i)
        (void)_woort_vector_pop_back(&debug->m_sunk_uses);
}

WOORT_NODISCARD bool _woort_IRv2_debug_prepare(const woort_IRv2LowerFunc_t* L)
{
    woort_IRv2DebugInfo_t* const debug = L->m_debug;

    if (debug == NULL || debug->m_failed)
        return true;

    const woort_IRv2Function* const f = L->m_f;
    const uint32_t block_count = L->m_block_count;

    /* 具名变量，以及它们在函数变量表里的下标 */
    for (woort_IRv2Variable* v = (woort_IRv2Variable*)_woort_linklist_iter(&f->m_variable_pool);
         v != NULL;
         v = (woort_IRv2Variable*)_woort_linklist_next(v))
    {
        if (v->m_name == NULL)
            continue;

        const uint32_t index = v->m_index;
        if (!_woort_vector_push_back(&debug->m_named_vars, 1, &index))
        {
            debug->m_failed = true;
            return true;
        }
    }

    /* 带调试名的块参数：尾递归消除把参数变成了循环头的块参数，名字还留着 */
    for (uint32_t i = 0; i < block_count; ++i)
    {
        const woort_IRv2Block* const b = _woort_IRv2_block_at(f, i);
        for (size_t k = 0; k < _woort_vector_size(&b->m_params); ++k)
        {
            const woort_IRv2Value* const param =
                *(const woort_IRv2Value* const*)_woort_vector_at(&b->m_params, k);

            if (param->m_debug_name != NULL &&
                !_woort_vector_push_back(&debug->m_named_params, 1, &param))
            {
                debug->m_failed = true;
                return true;
            }
        }
    }

    const size_t named = _woort_vector_size(&debug->m_named_vars);

    /* 块入口处各具名变量的值 */
    if (named != 0 && !_fill_var_in(debug, L, block_count))
        return false;

    debug->m_block_begin = (uint32_t*)malloc(block_count * sizeof(uint32_t));
    if (debug->m_block_begin == NULL)
        return false;

    for (uint32_t i = 0; i < block_count; ++i)
        debug->m_block_begin[i] = UINT32_MAX;

    return true;
}

void _woort_IRv2_debug_block_begin(
    const woort_IRv2LowerFunc_t* L,
    uint32_t block)
{
    assert(L->m_debug != NULL);

    L->m_debug->m_block_begin[block] =
        (uint32_t)_woort_vector_size(&L->m_lir->m_instructions);
}

/* ========================================================================
 * 分析
 * ======================================================================== */

/* 一个值的位置：常量池的常量，或者某个 LIR 值的栈槽 */
typedef struct _woort_Token_t
{
    const woort_IRv2Value* m_value;

    /* OPTIONAL: 常量没有 */ const woort_IRValue* m_lir;
    int32_t m_slot;              /* m_lir 的栈槽偏移，SB 相对 */

    /*
     * 定义点：往位置里写进这个值的地方。m_def_block 是 LIR 块，m_available 是停在哪条指令上时位置里
     * 已经是它的值：指令的结果是定义指令的下一条，块参数是所在块的入口（各条入边在进块之前写）。
     * 共用同一个 LIR 值的几个值靠它区分读的是谁：定义点最晚、并且支配读指令的那个。
     */
    uint32_t m_def_block;
    uint32_t m_available;
    bool m_has_def;

    uint32_t m_const_index;
    uint32_t m_source;           /* 与它共享内容的来源（ALIAS）；没有则 UINT32_MAX */
    bool m_is_constant;

} _woort_Token_t;

/* 排序用的 (键, 活性下标) */
typedef struct _woort_LirKey_t
{
    const woort_IRValue* m_lir;
    uint32_t m_live;

} _woort_LirKey_t;

typedef struct _woort_SlotKey_t
{
    int32_t m_slot;
    uint32_t m_live;

} _woort_SlotKey_t;

/* 读到的值加到哪里：算 gen 时是 gen，走出区间时是这个停点上还会被读到的值 */
typedef struct _woort_ReadSink_t
{
    uint64_t* m_live;

} _woort_ReadSink_t;

/* 正在输出的区间：从 m_end 往前走，m_begin 一路往前推 */
typedef struct _woort_OpenRange_t
{
    uint32_t m_begin;
    uint32_t m_end;
    uint32_t m_token;
    bool m_open;

} _woort_OpenRange_t;

typedef struct _woort_DebugLoc_t
{
    woort_IRv2DebugInfo_t* m_debug;
    const woort_IRFunction* m_lir;
    const woort_IROp_t* m_instrs;
    uint32_t m_instr_count;
    uint32_t m_block_count;
    bool m_ok;

    /* 具名的对象：先是具名变量（按 m_debug->m_named_vars 的顺序），然后是带调试名的块参数 */
    size_t m_named_vars;
    size_t m_item_count;
    /* OPTIONAL */ const char** m_names;
    /* OPTIONAL */ uint32_t* m_var_item;      /* 函数变量表下标 -> 对象下标，不是具名变量为 UINT32_MAX */
    /* OPTIONAL */ uint32_t* m_entry_arg;     /* 带调试名的块参数 -> 函数入口带来的实参（值的下标），没有为 UINT32_MAX */
    /* OPTIONAL */ bool* m_from_entry;        /* 带调试名的块参数 -> 入口带来的是不是参数槽里的实参 */

    woort_HashMap_t m_token_of;                 /* const woort_IRv2Value* -> 值的下标 */
    woort_Vector_t m_tokens;                    /* Token */

    /* 有栈槽位置的值：活性位图以它们的活性下标为下标（常量随时有效，不参与） */
    /* OPTIONAL */ uint32_t* m_located;       /* 活性下标 -> 值的下标 */
    /* OPTIONAL */ uint32_t* m_live_of;       /* 值的下标 -> 活性下标；没有为 UINT32_MAX */
    uint32_t m_located_count;

    /* 读：按值自己的寄存器（IRv2 的 m_lir）排好序的有位置的值，哈希表给出第一个 */
    woort_HashMap_t m_group_of;                 /* const woort_IRValue* -> m_by_lir 里的下标 */
    /* OPTIONAL */ uint32_t* m_by_lir;
    uint32_t m_lir_count;

    /* 写：按栈槽排好序的有位置的值 */
    /* OPTIONAL */ int64_t* m_slot_sorted;
    /* OPTIONAL */ uint32_t* m_by_slot;
    uint32_t m_slot_count;

    /* 每条 LIR 指令所在的块 */
    /* OPTIONAL */ uint32_t* m_block_of_instr;

    uint32_t m_words;
    /* OPTIONAL */ uint64_t* m_sets;          /* 每个块 4 张：gen、kill、live_in、live_out */
    /* OPTIONAL */ uint64_t* m_scratch;       /* 2 × words */
    /* OPTIONAL */ uint8_t* m_use_valid;      /* 每条注记：块尾省掉的边上搬运的读算不算数 */

} _woort_DebugLoc_t;

enum
{
    SET_GEN,
    SET_KILL,
    SET_LIVE_IN,
    SET_LIVE_OUT,
    SETS_PER_BLOCK,

};

static void _set_add(
    uint64_t* set,
    uint32_t bit)
{
    set[bit >> 6] |= UINT64_C(1) << (bit & 63);
}

WOORT_NODISCARD static bool _set_has(
    const uint64_t* set,
    uint32_t bit)
{
    return ((set[bit >> 6] >> (bit & 63)) & 1u) != 0;
}

/* 升序数组里第一个大于等于 wanted 的位置 */
WOORT_NODISCARD static size_t _lower_bound(
    const int64_t* keys,
    size_t count,
    int64_t wanted)
{
    size_t lo = 0;
    size_t hi = count;

    while (lo < hi)
    {
        const size_t mid = lo + (hi - lo) / 2;
        if (keys[mid] < wanted)
            lo = mid + 1;
        else
            hi = mid;
    }

    return lo;
}

/* 找值的下标；add 为真时没有就加进去。add 为真时返回 false 表示内存不足 */
WOORT_NODISCARD static bool _token_of(
    _woort_DebugLoc_t* d,
    const woort_IRv2Value* value,
    bool add,
    uint32_t* out_id)
{
    void* found = NULL;
    if (_woort_hashmap_find(&d->m_token_of, &value, &found))
    {
        *out_id = *(const uint32_t*)found;
        return true;
    }

    if (!add)
        return false;

    const uint32_t id = (uint32_t)_woort_vector_size(&d->m_tokens);

    _woort_Token_t token;
    memset(&token, 0, sizeof(token));
    token.m_value = value;
    token.m_lir = NULL;
    token.m_slot = 0;
    token.m_def_block = 0;
    token.m_available = 0;
    token.m_has_def = false;
    token.m_const_index = 0;
    token.m_source = UINT32_MAX;
    token.m_is_constant = false;

    if (!_woort_vector_push_back(&d->m_tokens, 1, &token))
        return false;

    if (_woort_hashmap_insert(&d->m_token_of, &value, &id) != WOORT_HASHMAP_RESULT_OK)
    {
        (void)_woort_vector_pop_back(&d->m_tokens);
        return false;
    }

    *out_id = id;
    return true;
}

WOORT_NODISCARD static const _woort_IRv2DebugEvent* _event_at(
    const woort_IRv2DebugInfo_t* debug,
    size_t index)
{
    return (const _woort_IRv2DebugEvent*)_woort_vector_at(&debug->m_events, index);
}

/* m_index >= wanted 的第一条注记 */
WOORT_NODISCARD static size_t _event_lower_bound(
    const woort_IRv2DebugInfo_t* debug,
    uint32_t wanted)
{
    size_t lo = 0;
    size_t hi = _woort_vector_size(&debug->m_events);

    while (lo < hi)
    {
        const size_t mid = lo + (hi - lo) / 2;
        if (_event_at(debug, mid)->m_index < wanted)
            lo = mid + 1;
        else
            hi = mid;
    }

    return lo;
}

/* 要跟踪的值：某处是某个具名变量的当前值、是带调试名的块参数，或者与这样的值共享内容 */
WOORT_NODISCARD static bool _collect(_woort_DebugLoc_t* d)
{
    woort_IRv2DebugInfo_t* const debug = d->m_debug;
    const woort_IRv2Function* const f = debug->m_function;

    d->m_named_vars = _woort_vector_size(&debug->m_named_vars);
    d->m_item_count = d->m_named_vars + _woort_vector_size(&debug->m_named_params);

    if (d->m_item_count == 0)
        return true;

    d->m_names = (const char**)calloc(d->m_item_count, sizeof(const char*));
    d->m_var_item = (uint32_t*)malloc(f->m_variable_count * sizeof(uint32_t));
    if (d->m_names == NULL || d->m_var_item == NULL)
        return false;

    for (uint32_t v = 0; v < f->m_variable_count; ++v)
        d->m_var_item[v] = UINT32_MAX;

    for (woort_IRv2Variable* v = (woort_IRv2Variable*)_woort_linklist_iter(&f->m_variable_pool);
         v != NULL;
         v = (woort_IRv2Variable*)_woort_linklist_next(v))
    {
        if (v->m_name == NULL)
            continue;

        for (size_t k = 0; k < d->m_named_vars; ++k)
        {
            if (*(const uint32_t*)_woort_vector_at(&debug->m_named_vars, k) != v->m_index)
                continue;

            d->m_names[k] = v->m_name;
            d->m_var_item[v->m_index] = (uint32_t)k;
            break;
        }
    }

    /* 块入口的值（按 IRv2 的块编的，不是 LIR 的块） */
    const size_t ir_block_count = _woort_vector_size(&debug->m_function->m_blocks);
    for (size_t i = 0; debug->m_var_in != NULL && i < ir_block_count; ++i)
    {
        for (size_t k = 0; k < d->m_named_vars; ++k)
        {
            const woort_IRv2Value* const value = debug->m_var_in[i * d->m_named_vars + k];

            if (value == NULL)
                continue;

            uint32_t id;
            if (!_token_of(d, value, true, &id))
                return false;
        }
    }

    /* 省掉的边上搬运所填的块参数：实参的读算不算数，看它在自己的块里还会不会被读到 */
    for (size_t i = 0; i < _woort_vector_size(&debug->m_events); ++i)
    {
        const _woort_IRv2DebugEvent* const event = _event_at(debug, i);

        if (event->m_kind != WOORT_IRV2_DEBUG_EVENT_USE || event->m_result_value == NULL)
            continue;

        uint32_t id;
        if (!_token_of(d, event->m_result_value, true, &id))
            return false;
    }

    for (size_t k = 0; k < _woort_vector_size(&debug->m_named_params); ++k)
    {
        const woort_IRv2Value* const param =
            *(const woort_IRv2Value* const*)_woort_vector_at(&debug->m_named_params, k);

        d->m_names[d->m_named_vars + k] = param->m_debug_name;

        uint32_t id;
        if (!_token_of(d, param, true, &id))
            return false;
    }

    /*
     * 写进变量的值。COPY 的结果与来源共享内容，来源也跟着跟踪：
     * 链上靠后的结果先被跟踪到时，它的来源要再转一圈才轮得到，所以转到不再有新的值为止。
     */
    bool again = true;
    while (again)
    {
        again = false;

        for (size_t i = 0; i < _woort_vector_size(&debug->m_events); ++i)
        {
            const _woort_IRv2DebugEvent* const event = _event_at(debug, i);

            if (event->m_kind == WOORT_IRV2_DEBUG_EVENT_USE)
                continue;

            if (event->m_kind == WOORT_IRV2_DEBUG_EVENT_STORE)
            {
                /* 写进去的可能是被削减的块参数：跟到替代它的值 */
                uint32_t id;
                if (!_token_of(d, _replaced_by(debug, event->m_value), true, &id))
                    return false;
                continue;
            }

            /* 结果没有被跟踪的 COPY 不用管 */
            uint32_t result;
            if (!_token_of(d, event->m_result_value, false, &result))
                continue;

            const size_t before = _woort_vector_size(&d->m_tokens);

            uint32_t source;
            if (!_token_of(d, _replaced_by(debug, event->m_value), true, &source))
                return false;

            ((_woort_Token_t*)_woort_vector_at(&d->m_tokens, result))->m_source = source;
            again = again || _woort_vector_size(&d->m_tokens) != before;
        }
    }

    /*
     * 尾递归消除把参数变成了循环头的块参数，另建入口块把它搬进块参数的寄存器（woort_irv2_tail.c）。
     * 搬之前它还是调用方填好的参数槽里的实参：记下这个值的下标，停在函数入口的指令上时读它（_walk）。
     * 实参与块参数共用寄存器时不用另记：块参数自己的区间从函数的第一条指令起就有。
     * 两种情况下它都从函数的第一条字节码指令起就在（m_from_entry），见 woort_VarLocation_t。
     */
    const size_t named_params = _woort_vector_size(&debug->m_named_params);

    if (named_params == 0)
        return true;

    d->m_entry_arg = (uint32_t*)malloc(named_params * sizeof(uint32_t));
    d->m_from_entry = (bool*)calloc(named_params, sizeof(bool));
    if (d->m_entry_arg == NULL || d->m_from_entry == NULL)
        return false;

    for (size_t k = 0; k < named_params; ++k)
        d->m_entry_arg[k] = UINT32_MAX;

    const woort_IRv2Block* const first = _woort_vector_size(&debug->m_function->m_blocks) == 0
        ? NULL
        : _woort_IRv2_block_at(debug->m_function, 0);

    if (first == NULL || first->m_terminator != WOORT_IRv2_TERM_BR)
        return true;

    const woort_IRv2Block* const head = first->m_term.m_target;
    const size_t head_params = _woort_vector_size(&head->m_params);

    for (size_t j = 0; j < first->m_term.m_argc && j < head_params; ++j)
    {
        const woort_IRv2Value* const param =
            *(const woort_IRv2Value* const*)_woort_vector_at(&head->m_params, j);
        const woort_IRv2Value* const arg = first->m_term.m_args[j];

        /* 只有参数槽里的实参在这里读得到：别处算出来的值，入口搬进块参数之前还不算这个块参数 */
        if (arg->m_kind != WOORT_IRv2_VALUE_PARAM || (arg->m_flags & WOORT_IRV2_VALUE_HAS_LIR) == 0)
            continue;

        for (size_t k = 0; k < named_params; ++k)
        {
            if (*(const woort_IRv2Value* const*)_woort_vector_at(&debug->m_named_params, k) != param)
                continue;

            d->m_from_entry[k] = true;

            if ((param->m_flags & WOORT_IRV2_VALUE_HAS_LIR) != 0 && param->m_lir == arg->m_lir)
                break;

            uint32_t id;
            if (!_token_of(d, arg, true, &id))
                return false;

            d->m_entry_arg[k] = id;
            break;
        }
    }

    return true;
}

WOORT_NODISCARD static int _compare_lir_keys(const void* a, const void* b)
{
    const _woort_LirKey_t* const lhs = (const _woort_LirKey_t*)a;
    const _woort_LirKey_t* const rhs = (const _woort_LirKey_t*)b;

    if ((uintptr_t)lhs->m_lir < (uintptr_t)rhs->m_lir)
        return -1;
    return (uintptr_t)lhs->m_lir > (uintptr_t)rhs->m_lir ? 1 : 0;
}

WOORT_NODISCARD static int _compare_slot_keys(const void* a, const void* b)
{
    const _woort_SlotKey_t* const lhs = (const _woort_SlotKey_t*)a;
    const _woort_SlotKey_t* const rhs = (const _woort_SlotKey_t*)b;

    if (lhs->m_slot < rhs->m_slot)
        return -1;
    return lhs->m_slot > rhs->m_slot ? 1 : 0;
}

/* 每个值的位置与定义点，以及按寄存器、按栈槽的索引 */
WOORT_NODISCARD static bool _locate(_woort_DebugLoc_t* d)
{
    woort_IRv2DebugInfo_t* const debug = d->m_debug;
    const uint32_t count = (uint32_t)_woort_vector_size(&d->m_tokens);

    if (count == 0)
        return true;

    d->m_block_of_instr = (uint32_t*)malloc((d->m_instr_count + 1) * sizeof(uint32_t));
    uint32_t* const def_index = (uint32_t*)malloc(count * sizeof(uint32_t));
    if (d->m_block_of_instr == NULL || def_index == NULL)
    {
        free(def_index);
        return false;
    }

    /* 各块的范围首尾相接，按指令扫过去就是它所在的块（中间可能有空块） */
    {
        uint32_t block = 0;
        for (uint32_t i = 0; i < d->m_instr_count; ++i)
        {
            const woort_IRBlock_t* blk =
                (const woort_IRBlock_t*)_woort_vector_at(&d->m_lir->m_blocks, block);
            while (i >= blk->m_end && block + 1 < d->m_block_count)
            {
                ++block;
                blk = (const woort_IRBlock_t*)_woort_vector_at(&d->m_lir->m_blocks, block);
            }

            d->m_block_of_instr[i] = block;
        }
    }

    for (uint32_t i = 0; i < count; ++i)
        def_index[i] = UINT32_MAX;

    for (size_t i = 0; i < debug->m_def_capacity && i < d->m_instr_count; ++i)
    {
        const woort_IRv2Value* const value = debug->m_defs[i];
        if (value == NULL)
            continue;

        uint32_t id;
        if (!_token_of(d, value, false, &id))
            continue;

        assert(def_index[id] == UINT32_MAX && "a value is defined by two instructions");
        def_index[id] = (uint32_t)i;
    }

    for (uint32_t i = 0; i < count; ++i)
    {
        _woort_Token_t* const token = (_woort_Token_t*)_woort_vector_at(&d->m_tokens, i);
        const woort_IRv2Value* const value = token->m_value;

        switch (value->m_kind)
        {
        case WOORT_IRv2_VALUE_CONST:
            token->m_is_constant = true;
            token->m_const_index = value->m_index;
            break;

        case WOORT_IRv2_VALUE_PARAM:
        case WOORT_IRv2_VALUE_CAPTURE:
            /* 调用方在函数入口填好，函数里没有指令写它 */
            if ((value->m_flags & WOORT_IRV2_VALUE_HAS_LIR) != 0)
            {
                token->m_lir = value->m_lir;
                token->m_def_block = 0;
                token->m_available = 0;
                token->m_has_def = true;
            }
            break;

        case WOORT_IRv2_VALUE_BLOCK_PARAM:
            /* 各条入边在进块之前搬进它的寄存器：定义点是它所在 LIR 块的入口 */
            if ((value->m_flags & WOORT_IRV2_VALUE_HAS_LIR) != 0 &&
                debug->m_block_begin[value->m_def_block->m_index] != UINT32_MAX)
            {
                const uint32_t begin = debug->m_block_begin[value->m_def_block->m_index];
                token->m_lir = value->m_lir;
                token->m_def_block = d->m_block_of_instr[begin];
                token->m_available = begin;
                token->m_has_def = true;
            }
            break;

        case WOORT_IRv2_VALUE_RESULT:
            if (def_index[i] != UINT32_MAX)
            {
                /* 定义指令最终写的 LIR 值：MOV 并进生产者之后可能已经不是结果自己的寄存器 */
                token->m_lir = d->m_instrs[def_index[i]].m_dst;
                if (token->m_lir != NULL)
                {
                    token->m_def_block = d->m_block_of_instr[def_index[i]];
                    token->m_available = def_index[i] + 1;
                    token->m_has_def = true;
                }
            }
            break;

        default:
            /* 被替换掉的旧值、展开值：没有位置 */
            break;
        }

        /* 没有自己的定义指令的 COPY 结果：与来源同一个位置、同一个定义点 */
        if (token->m_lir == NULL && !token->m_is_constant && token->m_source != UINT32_MAX)
        {
            const _woort_Token_t* const source = (const _woort_Token_t*)_woort_vector_at(&d->m_tokens, token->m_source);

            token->m_lir = source->m_lir;
            token->m_def_block = source->m_def_block;
            token->m_available = source->m_available;
            token->m_has_def = source->m_has_def;
        }

        /* 没有分到栈槽的 LIR 值不算有位置 */
        if (token->m_lir != NULL && token->m_lir->m_assigned_stack_offset == WOORT_IRVALUE_STACK_NOT_ASSIGN)
            token->m_lir = NULL;

        if (token->m_lir != NULL)
            token->m_slot = token->m_lir->m_assigned_stack_offset;
    }

    free(def_index);

    /* 有栈槽位置的值 */
    d->m_live_of = (uint32_t*)malloc((count + 1) * sizeof(uint32_t));
    if (d->m_live_of == NULL)
        return false;

    uint32_t located = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const _woort_Token_t* const token = (const _woort_Token_t*)_woort_vector_at(&d->m_tokens, i);

        d->m_live_of[i] = UINT32_MAX;
        if (token->m_is_constant || token->m_lir == NULL)
            continue;

        d->m_live_of[i] = located;
        ++located;
    }

    d->m_located_count = located;
    if (located == 0)
        return true;

    d->m_located = (uint32_t*)malloc(located * sizeof(uint32_t));
    _woort_LirKey_t* const lir_keys = (_woort_LirKey_t*)malloc(located * sizeof(_woort_LirKey_t));
    _woort_SlotKey_t* const slot_keys = (_woort_SlotKey_t*)malloc(located * sizeof(_woort_SlotKey_t));
    if (d->m_located == NULL || lir_keys == NULL || slot_keys == NULL)
    {
        free(lir_keys);
        free(slot_keys);
        return false;
    }

    d->m_slot_count = 0;

    for (uint32_t i = 0; i < count; ++i)
    {
        if (d->m_live_of[i] == UINT32_MAX)
            continue;

        const _woort_Token_t* const token = (const _woort_Token_t*)_woort_vector_at(&d->m_tokens, i);
        const uint32_t live = d->m_live_of[i];

        d->m_located[live] = i;

        /* 值自己的寄存器：指令的操作数按它找到读 */
        if ((token->m_value->m_flags & WOORT_IRV2_VALUE_HAS_LIR) != 0 && token->m_value->m_lir != NULL)
        {
            lir_keys[d->m_lir_count].m_lir = token->m_value->m_lir;
            lir_keys[d->m_lir_count].m_live = live;
            ++d->m_lir_count;
        }

        slot_keys[d->m_slot_count].m_slot = token->m_slot;
        slot_keys[d->m_slot_count].m_live = live;
        ++d->m_slot_count;
    }

    /* 读：同一个 LIR 值的值挨着 */
    qsort(lir_keys, d->m_lir_count, sizeof(_woort_LirKey_t), &_compare_lir_keys);

    d->m_by_lir = (uint32_t*)malloc((d->m_lir_count + 1) * sizeof(uint32_t));
    d->m_slot_sorted = (int64_t*)malloc((d->m_slot_count + 1) * sizeof(int64_t));
    d->m_by_slot = (uint32_t*)malloc((d->m_slot_count + 1) * sizeof(uint32_t));
    if (d->m_by_lir == NULL || d->m_slot_sorted == NULL || d->m_by_slot == NULL)
    {
        free(lir_keys);
        free(slot_keys);
        return false;
    }

    for (uint32_t k = 0; k < d->m_lir_count; ++k)
    {
        d->m_by_lir[k] = lir_keys[k].m_live;

        /* 同一个 LIR 值的第一个 */
        if (k == 0 || lir_keys[k - 1].m_lir != lir_keys[k].m_lir)
        {
            const uint32_t first = k;
            (void)_woort_hashmap_insert(&d->m_group_of, &lir_keys[first].m_lir, &first);
        }
    }

    free(lir_keys);

    /* 写：同一个栈槽的值挨着 */
    qsort(slot_keys, d->m_slot_count, sizeof(_woort_SlotKey_t), &_compare_slot_keys);

    for (uint32_t k = 0; k < d->m_slot_count; ++k)
    {
        d->m_by_slot[k] = slot_keys[k].m_live;
        d->m_slot_sorted[k] = slot_keys[k].m_slot;
    }

    free(slot_keys);
    return true;
}

/*
 * 写栈槽 slot：住在这个槽里的值从这里起都不再有效，从 live 里去掉。
 * killed 不为 NULL 时把它们记进去（算一个块的 kill 集时用）。
 */
static void _write_slot(
    _woort_DebugLoc_t* d,
    uint64_t* live,
    /* OPTIONAL */ uint64_t* killed,
    int32_t slot)
{
    const size_t first = _lower_bound(d->m_slot_sorted, d->m_slot_count, slot);

    for (size_t k = first; k < d->m_slot_count && d->m_slot_sorted[k] == slot; ++k)
    {
        const uint32_t index = d->m_by_slot[k];
        const uint64_t bit = UINT64_C(1) << (index & 63);

        live[index >> 6] &= ~bit;

        if (killed != NULL)
            killed[index >> 6] |= bit;
    }
}

/* a 支配 b：沿 b 的直接支配块往上走到 a 的深度 */
WOORT_NODISCARD static bool _dominates(
    const woort_IRFunction* lir,
    const woort_IRBlock_t* a,
    const woort_IRBlock_t* b)
{
    const woort_IRBlock_t* x = b;

    while (x->m_dom_depth > a->m_dom_depth)
    {
        if (x->m_idom < 0)
            return false;

        x = (const woort_IRBlock_t*)_woort_vector_at(&lir->m_blocks, (uint32_t)x->m_idom);
    }

    return x == a;
}

/* 停到 LIR 块 block 的第 index 条指令上时，值 token 的位置里已经是它的值 */
WOORT_NODISCARD static bool _defined_before(
    _woort_DebugLoc_t* d,
    uint32_t token,
    uint32_t block,
    uint32_t index)
{
    const _woort_Token_t* const value = (const _woort_Token_t*)_woort_vector_at(&d->m_tokens, token);

    if (!value->m_has_def)
        return false;

    if (value->m_def_block == block)
        return value->m_available <= index;

    return _dominates(
        d->m_lir,
        (const woort_IRBlock_t*)_woort_vector_at(&d->m_lir->m_blocks, value->m_def_block),
        (const woort_IRBlock_t*)_woort_vector_at(&d->m_lir->m_blocks, block));
}

static void _sink_add(
    const _woort_ReadSink_t* sink,
    uint32_t live)
{
    _set_add(sink->m_live, live);
}

/*
 * LIR 块 block 里的第 index 条指令读了 LIR 值 lir：读的是哪个值。
 * 共用这个 LIR 值的值有好几个（循环携带值的寄存器被直接写进去的新值共用、共用的块参数、共用的 COPY），
 * 寄存器里是定义点最晚、并且支配这条指令的那一个的值。没有这样的值（读到的是别的 LIR 值的内容）就不算读。
 */
static void _read_lir(
    _woort_DebugLoc_t* d,
    const _woort_ReadSink_t* sink,
    uint32_t block,
    uint32_t index,
    const woort_IRValue* lir)
{
    void* found = NULL;
    if (!_woort_hashmap_find(&d->m_group_of, &lir, &found))
        return;

    const uint32_t first = *(const uint32_t*)found;

    /* 最晚的支配定义点：都在同一条支配链上，块深的晚；同在一个块里的，位置靠后的晚 */
    uint32_t best = UINT32_MAX;
    uint32_t best_depth = 0;
    uint32_t best_available = 0;

    for (uint32_t k = first; k < d->m_lir_count; ++k)
    {
        const uint32_t live = d->m_by_lir[k];
        const uint32_t token = d->m_located[live];
        const _woort_Token_t* const value = (const _woort_Token_t*)_woort_vector_at(&d->m_tokens, token);

        if (k != first && value->m_value->m_lir != lir)
            break;

        if (!_defined_before(d, token, block, index))
            continue;

        const woort_IRBlock_t* const def_block =
            (const woort_IRBlock_t*)_woort_vector_at(&d->m_lir->m_blocks, value->m_def_block);

        if (best == UINT32_MAX || def_block->m_dom_depth > best_depth ||
            (def_block->m_dom_depth == best_depth && value->m_available > best_available))
        {
            best = token;
            best_depth = def_block->m_dom_depth;
            best_available = value->m_available;
        }
    }

    if (best == UINT32_MAX)
        return;

    const uint32_t best_block =
        ((const _woort_Token_t*)_woort_vector_at(&d->m_tokens, best))->m_def_block;

    /* 定义点相同的（共用的 COPY 结果与来源）都是它 */
    for (uint32_t k = first; k < d->m_lir_count; ++k)
    {
        const uint32_t live = d->m_by_lir[k];
        const _woort_Token_t* const value = (const _woort_Token_t*)_woort_vector_at(&d->m_tokens, d->m_located[live]);

        if (k != first && value->m_value->m_lir != lir)
            break;

        if (value->m_def_block == best_block && value->m_available == best_available)
            _sink_add(sink, live);
    }

    /* 与它共享内容的来源：COPY 的 MOV 并进了生产者时，来源的值跟着结果的寄存器走 */
    uint32_t source = ((const _woort_Token_t*)_woort_vector_at(&d->m_tokens, best))->m_source;
    while (source != UINT32_MAX)
    {
        if (d->m_live_of[source] != UINT32_MAX)
            _sink_add(sink, d->m_live_of[source]);

        source = ((const _woort_Token_t*)_woort_vector_at(&d->m_tokens, source))->m_source;
    }
}

/* 注记里说这条指令读了 value（没有经过它自己的寄存器）：读它，也读与它共享内容的来源 */
static void _read_value(
    _woort_DebugLoc_t* d,
    const _woort_ReadSink_t* sink,
    const woort_IRv2Value* value)
{
    uint32_t id;
    if (!_token_of(d, value, false, &id))
        return;

    while (id != UINT32_MAX)
    {
        const _woort_Token_t* const token = (const _woort_Token_t*)_woort_vector_at(&d->m_tokens, id);

        if (d->m_live_of[id] != UINT32_MAX)
            _sink_add(sink, d->m_live_of[id]);

        id = token->m_source;
    }
}

/* 一条指令读到的值：操作数按寄存器找到的 */
static void _read_stop(
    _woort_DebugLoc_t* d,
    const _woort_ReadSink_t* sink,
    uint32_t block,
    uint32_t index)
{
    const woort_IROp_t* const op = &d->m_instrs[index];

    for (uint32_t s = 0; s < 3; ++s)
    {
        if (op->m_src[s] != NULL)
            _read_lir(d, sink, block, index, op->m_src[s]);
    }
}

/* 这条指令写了槽的话，住在槽里的值到这条指令为止；killed 见 _write_slot */
static void _write_stop(
    _woort_DebugLoc_t* d,
    uint64_t* live,
    /* OPTIONAL */ uint64_t* killed,
    uint32_t index)
{
    const woort_IROp_t* const op = &d->m_instrs[index];

    if (op->m_dst != NULL)
        _write_slot(d, live, killed, op->m_dst->m_assigned_stack_offset);
}

/* 注记的读算不算数：只有块尾省掉的边上搬运要看块参数还活不活（_liveness 里定的） */
WOORT_NODISCARD static bool _use_counts(
    _woort_DebugLoc_t* d,
    size_t event)
{
    const _woort_IRv2DebugEvent* const note = _event_at(d->m_debug, event);

    if (note->m_kind != WOORT_IRV2_DEBUG_EVENT_USE)
        return false;

    return note->m_result_value == NULL || d->m_use_valid[event] != 0;
}

/* 块参数在它自己的块入口还会被读到：那之后实参的值才真的有人用 */
WOORT_NODISCARD static bool _param_live(
    _woort_DebugLoc_t* d,
    const woort_IRv2Value* param)
{
    uint32_t id;
    if (!_token_of(d, param, false, &id))
        return false;

    const _woort_Token_t* const token = (const _woort_Token_t*)_woort_vector_at(&d->m_tokens, id);

    if (!token->m_has_def || d->m_live_of[id] == UINT32_MAX)
        return false;

    const uint64_t* const live_in =
        d->m_sets + (size_t)token->m_def_block * SETS_PER_BLOCK * d->m_words + SET_LIVE_IN * d->m_words;

    return _set_has(live_in, d->m_live_of[id]);
}

/*
 * 倒着扫一个块：kill 是块里写过的槽里住着的值，gen 是块入口处还会被读到的值。
 * 块头的常量加载先于所有指令写槽。
 */
static void _scan_block(
    _woort_DebugLoc_t* d,
    uint32_t bi,
    uint64_t* gen,
    uint64_t* kill)
{
    const woort_IRv2DebugInfo_t* const debug = d->m_debug;
    const woort_IRBlock_t* const blk =
        (const woort_IRBlock_t*)_woort_vector_at(&d->m_lir->m_blocks, bi);

    const _woort_ReadSink_t sink = { gen };

    for (size_t k = 0; k < _woort_vector_size(&blk->m_const_loads); ++k)
    {
        _write_slot(d, gen, kill,
            ((const woort_ConstLoadInfo_t*)_woort_vector_at(&blk->m_const_loads, k))->m_stack_offset);
    }

    size_t e = _event_lower_bound(debug, blk->m_end);
    for (uint32_t i = blk->m_end; i > blk->m_begin;)
    {
        --i;

        /* 先写后读：写指令之后（已经扫过的）读到的不是槽里原来的值，把它从 gen 里撤掉；写过的槽记进 kill */
        _write_stop(d, gen, kill, i);

        /* 停在这条指令上的读：读在写之前，就地更新的指令读到的仍是原来的值 */
        while (e != 0 && _event_at(debug, e - 1)->m_index == i)
        {
            --e;
            if (_use_counts(d, e))
                _read_value(d, &sink, _event_at(debug, e)->m_value);
        }

        _read_stop(d, &sink, bi, i);
    }
}

/* 各块的 gen / kill，再迭代到不动点求 live_in / live_out */
WOORT_NODISCARD static bool _liveness(_woort_DebugLoc_t* d)
{
    const woort_IRv2DebugInfo_t* const debug = d->m_debug;
    const size_t bytes = (size_t)((d->m_located_count + 63) / 64) * sizeof(uint64_t);

    d->m_use_valid = (uint8_t*)calloc(_woort_vector_size(&debug->m_events) + 1, sizeof(uint8_t));
    if (d->m_use_valid == NULL)
        return false;

    if (d->m_located_count == 0)
        return true;

    const uint32_t words = (d->m_located_count + 63) / 64;

    d->m_words = words;

    d->m_sets = (uint64_t*)calloc((size_t)d->m_block_count * SETS_PER_BLOCK * words, sizeof(uint64_t));
    d->m_scratch = (uint64_t*)malloc((size_t)2 * bytes);
    if (d->m_sets == NULL || d->m_scratch == NULL)
        return false;

    /* 块尾省掉的搬运先都不算：gen 只来自操作数的读和别的注记 */
    for (uint32_t bi = 0; bi < d->m_block_count; ++bi)
    {
        uint64_t* const sets = d->m_sets + (size_t)bi * SETS_PER_BLOCK * words;
        _scan_block(d, bi, sets + SET_GEN * words, sets + SET_KILL * words);
    }

    /*
     * 不动点：live_out 是后继的 live_in 的并，live_in 是 gen 并上 live_out 去掉 kill。
     * 块尾省掉的搬运读不读实参，看块参数在它自己的块里的 live_in，所以一起迭代。
     * 实参在块尾真的被读，却没有人真的去读块参数时（后面被优化掉的读），实参的槽可能已经被别的值用走了。
     */
    bool changed = true;
    while (changed)
    {
        changed = false;

        for (uint32_t bi = d->m_block_count; bi-- > 0;)
        {
            const woort_IRBlock_t* const blk =
                (const woort_IRBlock_t*)_woort_vector_at(&d->m_lir->m_blocks, bi);
            uint64_t* const sets = d->m_sets + (size_t)bi * SETS_PER_BLOCK * words;
            uint64_t* const out_new = d->m_scratch;
            uint64_t* const in_new = d->m_scratch + words;

            /* 只会从不算变成算：参数的 live_in 只会长 */
            bool recount = false;

            for (size_t e = _event_lower_bound(debug, blk->m_begin);
                 e < _event_lower_bound(debug, blk->m_end); ++e)
            {
                const _woort_IRv2DebugEvent* const event = _event_at(debug, e);

                if (event->m_kind != WOORT_IRV2_DEBUG_EVENT_USE || event->m_result_value == NULL ||
                    d->m_use_valid[e] != 0)
                    continue;

                if (_param_live(d, event->m_result_value))
                {
                    d->m_use_valid[e] = 1;
                    recount = true;
                }
            }

            if (recount)
            {
                memset(sets + SET_GEN * words, 0, bytes);
                _scan_block(d, bi, sets + SET_GEN * words, sets + SET_KILL * words);
            }

            memset(out_new, 0, bytes);
            for (size_t k = 0; k < _woort_vector_size(&blk->m_successors); ++k)
            {
                const uint32_t successor = *(const uint32_t*)_woort_vector_at(&blk->m_successors, k);
                assert(successor < d->m_block_count);

                const uint64_t* const successor_in =
                    d->m_sets + (size_t)successor * SETS_PER_BLOCK * words + SET_LIVE_IN * words;
                for (uint32_t w = 0; w < words; ++w)
                    out_new[w] |= successor_in[w];
            }

            for (uint32_t w = 0; w < words; ++w)
                in_new[w] = sets[SET_GEN * words + w] |
                    (out_new[w] & ~sets[SET_KILL * words + w]);

            if (memcmp(out_new, sets + SET_LIVE_OUT * words, bytes) != 0 ||
                memcmp(in_new, sets + SET_LIVE_IN * words, bytes) != 0)
            {
                memcpy(sets + SET_LIVE_OUT * words, out_new, bytes);
                memcpy(sets + SET_LIVE_IN * words, in_new, bytes);
                changed = true;
            }
        }
    }

    return true;
}

/* 两个值在同一个位置（常量池的同一个常量，或者同一个 LIR 值的栈槽） */
WOORT_NODISCARD static bool _same_location(
    const _woort_DebugLoc_t* d,
    uint32_t a,
    uint32_t b)
{
    const _woort_Token_t* const lhs = (const _woort_Token_t*)_woort_vector_at(&d->m_tokens, a);
    const _woort_Token_t* const rhs = (const _woort_Token_t*)_woort_vector_at(&d->m_tokens, b);

    if (lhs->m_is_constant != rhs->m_is_constant)
        return false;

    return lhs->m_is_constant ? lhs->m_const_index == rhs->m_const_index : lhs->m_lir == rhs->m_lir;
}

/* 一个区间的终点定了 */
static void _close_range(
    _woort_DebugLoc_t* d,
    uint32_t item,
    _woort_OpenRange_t* range,
    woort_Vector_t* out)
{
    if (!range->m_open)
        return;

    range->m_open = false;

    const _woort_Token_t* const token = (const _woort_Token_t*)_woort_vector_at(&d->m_tokens, range->m_token);

    woort_VarLocation_t location;
    location.m_name = d->m_names[item];
    location.m_is_constant = token->m_is_constant;
    location.m_const_index = token->m_is_constant ? token->m_const_index : 0;
    location.m_stack_offset = token->m_is_constant ? 0 : token->m_slot;
    location.m_begin = range->m_begin;
    location.m_end = range->m_end;

    /* 从函数的第一条指令起、入口带来的是参数槽里的实参：序言之前就在（见 _collect） */
    location.m_from_entry = range->m_begin == 0 && item >= d->m_named_vars &&
        d->m_from_entry[item - d->m_named_vars];

    if (!_woort_vector_push_back(out, 1, &location))
        d->m_ok = false;
}

/*
 * 按排布顺序走一遍最终代码，出位置区间（LIR 指令下标，LIR 编译器再换成字节码偏移）。
 * 每个具名的对象有一个当前的值：IRv2 块的开头取块入口的值，块内跟着写变量的注记走。
 * 停在某条指令上时某个对象可读，当且仅当它当前的值是常量，
 * 或者值在某个栈槽里，并且从这条指令起它还会被读到、中间没有别的写。
 * 所以每个块：先顺着把注记走到块尾，再倒着扫，边扫边撤掉停点上的写变量。
 */
WOORT_NODISCARD static bool _walk(_woort_DebugLoc_t* d, woort_IRFunction* f)
{
    const size_t items = d->m_item_count;

    if (items == 0)
        return true;

    const woort_IRv2DebugInfo_t* const debug = d->m_debug;
    const size_t named = d->m_named_vars;
    const size_t params = items - named;
    const size_t events = _woort_vector_size(&debug->m_events);
    const size_t item_bytes = items * sizeof(uint32_t);
    const size_t live_bytes = (size_t)d->m_words * sizeof(uint64_t);

    uint32_t* const cur = (uint32_t*)malloc(item_bytes);          /* 当前停点上的值 */
    uint32_t* const carry = (uint32_t*)malloc(item_bytes);        /* 上一个块结束时的值 */
    uint32_t* const state_end = (uint32_t*)malloc(item_bytes);    /* 本块结束时的值 */
    uint32_t* const param_token = (uint32_t*)malloc(params * sizeof(uint32_t));
    _woort_OpenRange_t* const open = (_woort_OpenRange_t*)calloc(items, sizeof(_woort_OpenRange_t));
    uint32_t* const undo_index = (uint32_t*)malloc((events + 1) * sizeof(uint32_t));
    uint32_t* const undo_item = (uint32_t*)malloc((events + 1) * sizeof(uint32_t));
    uint32_t* const undo_old = (uint32_t*)malloc((events + 1) * sizeof(uint32_t));
    uint64_t* const live = (uint64_t*)malloc(live_bytes + sizeof(uint64_t));

    woort_Vector_t out;
    _woort_vector_init(&out, sizeof(woort_VarLocation_t));

    bool ok = cur != NULL && carry != NULL && state_end != NULL && param_token != NULL &&
        open != NULL && undo_index != NULL && undo_item != NULL && undo_old != NULL && live != NULL;

    if (ok)
    {
        const _woort_ReadSink_t sink = { live };

        for (size_t k = 0; k < items; ++k)
            cur[k] = carry[k] = UINT32_MAX;

        /* 块参数的值不会变 */
        for (size_t k = 0; k < params; ++k)
        {
            uint32_t id;
            (void)_token_of(d,
                *(const woort_IRv2Value* const*)_woort_vector_at(&debug->m_named_params, k), false, &id);
            param_token[k] = id;
        }

        size_t e = 0;      /* 还没有生效的注记 */

        for (uint32_t bi = 0; bi < d->m_block_count && ok; ++bi)
        {
            const woort_IRBlock_t* const blk =
                (const woort_IRBlock_t*)_woort_vector_at(&f->m_blocks, bi);
            const uint32_t begin = blk->m_begin;
            const uint32_t end = blk->m_end;

            if (begin >= end)
                continue;

            /*
             * 起点的值：LIR 块正好从某个 IRv2 块的开头起，取那个块入口的值（几个 IRv2 块挤在同一个下标的，
             * 取最后一个，前面的块里只有不产生代码的写变量）；否则这是 IRv2 块发射中间分出来的小块
             * （只含搬运和跳转），沿用上一个块结束时的值。
             */
            const size_t ir_block_count = _woort_vector_size(&debug->m_function->m_blocks);
            size_t lo = 0;
            size_t hi = ir_block_count;
            while (lo < hi)
            {
                const size_t mid = lo + (hi - lo) / 2;
                if (debug->m_block_begin[mid] <= begin)
                    lo = mid + 1;
                else
                    hi = mid;
            }

            if (lo != 0 && debug->m_block_begin[lo - 1] == begin)
            {
                const uint32_t owner = (uint32_t)(lo - 1);

                for (size_t k = 0; k < named; ++k)
                {
                    cur[k] = UINT32_MAX;

                    const woort_IRv2Value* const value = debug->m_var_in[(size_t)owner * named + k];
                    uint32_t id;
                    if (value != NULL && _token_of(d, value, false, &id))
                        cur[k] = id;
                }

                memcpy(cur + named, param_token, params * sizeof(uint32_t));

                /* 函数入口：尾递归消除后的块参数此刻还是参数槽里的实参，入口块把它搬进自己的寄存器之后才是块参数 */
                if (owner == 0)
                {
                    for (size_t k = 0; k < params; ++k)
                        if (d->m_entry_arg[k] != UINT32_MAX)
                            cur[named + k] = d->m_entry_arg[k];
                }
            }
            else
            {
                /* 分出来的小块沿用上一个块结束时的值，块参数的值不变，也在里面 */
                memcpy(cur, carry, item_bytes);
            }

            /* 顺着走到块尾：下标小于 end 的注记都生效。本块里的记下来，倒着走时要撤 */
            size_t undo_count = 0;

            while (e < events && _event_at(debug, e)->m_index < end)
            {
                const _woort_IRv2DebugEvent* const event = _event_at(debug, e);

                if (event->m_kind == WOORT_IRV2_DEBUG_EVENT_STORE)
                {
                    const uint32_t item = d->m_var_item[event->m_variable->m_index];

                    if (event->m_index >= begin)
                    {
                        undo_index[undo_count] = event->m_index;
                        undo_item[undo_count] = item;
                        undo_old[undo_count] = cur[item];
                        ++undo_count;
                    }

                    uint32_t id;
                    cur[item] = _token_of(d, _replaced_by(debug, event->m_value), false, &id)
                        ? id : UINT32_MAX;
                }

                ++e;
            }

            memcpy(state_end, cur, item_bytes);

            /* 本块里的注记是 [e_block_begin, e_block)，倒着扫 */
            size_t e_block = e;
            const size_t e_block_begin = _event_lower_bound(debug, begin);

            /* 块出口处还会被读到的值 */
            const uint64_t* const sets = d->m_sets + (size_t)bi * SETS_PER_BLOCK * d->m_words;
            memcpy(live, sets + SET_LIVE_OUT * d->m_words, live_bytes);

            /* 块头的常量加载先于块里所有指令：停在这块里的任何指令上，那些槽里已经是常量 */
            for (size_t k = 0; k < _woort_vector_size(&blk->m_const_loads); ++k)
            {
                _write_slot(d, live, NULL,
                    ((const woort_ConstLoadInfo_t*)_woort_vector_at(&blk->m_const_loads, k))->m_stack_offset);
            }

            for (uint32_t i = end; i > begin;)
            {
                --i;

                /* 先写后读：读在写之前，就地更新的指令读到的仍是原来的值 */
                _write_stop(d, live, NULL, i);

                /* 停在这条指令上的读 */
                while (e_block > e_block_begin && _event_at(debug, e_block - 1)->m_index == i)
                {
                    --e_block;
                    if (_use_counts(d, e_block))
                        _read_value(d, &sink, _event_at(debug, e_block)->m_value);
                }

                _read_stop(d, &sink, bi, i);

                /* 停在这条指令上 */
                for (size_t item = 0; item < items; ++item)
                {
                    const uint32_t id = cur[item];
                    bool show = false;

                    if (id != UINT32_MAX)
                    {
                        const _woort_Token_t* const token = (const _woort_Token_t*)_woort_vector_at(&d->m_tokens, id);
                        show = token->m_is_constant ||
                            (d->m_live_of[id] != UINT32_MAX && _set_has(live, d->m_live_of[id]));
                    }

                    _woort_OpenRange_t* const range = &open[item];

                    if (show && range->m_open && range->m_begin == i + 1 &&
                        _same_location(d, range->m_token, id))
                    {
                        range->m_begin = i;
                        continue;
                    }

                    _close_range(d, (uint32_t)item, range, &out);

                    if (show)
                    {
                        range->m_open = true;
                        range->m_begin = i;
                        range->m_end = i + 1;
                        range->m_token = id;
                    }
                }

                /* 下标为 i 的写变量只对停点 i 及以后有效：再往前是旧的值 */
                while (undo_count != 0 && undo_index[undo_count - 1] == i)
                {
                    --undo_count;
                    cur[undo_item[undo_count]] = undo_old[undo_count];
                }
            }

            for (size_t item = 0; item < items; ++item)
                _close_range(d, (uint32_t)item, &open[item], &out);

            /* 块里的区间是从后往前找到的，倒回来接在表上 */
            for (size_t k = _woort_vector_size(&out); k-- > 0 && ok;)
                ok = _woort_vector_push_back(&f->m_var_locations, 1, _woort_vector_at(&out, k));

            _woort_vector_clear(&out);

            memcpy(carry, state_end, item_bytes);
        }
    }

    ok = ok && d->m_ok;

    free(cur);
    free(carry);
    free(state_end);
    free(param_token);
    free(open);
    free(undo_index);
    free(undo_item);
    free(undo_old);
    free(live);
    _woort_vector_deinit(&out);

    return ok;
}

/*
 * 整个函数里都没有位置的具名对象留一条只有名字的区间（两头都是 0，不含任何停点，读不到值）：
 * 调试器据此回答「被优化掉了」，而不是「没有这个变量」。
 */
WOORT_NODISCARD static bool _name_only(_woort_DebugLoc_t* d, woort_IRFunction* f)
{
    const size_t items = d->m_item_count;
    if (items == 0)
        return true;

    bool* const ranged = (bool*)calloc(items, sizeof(bool));
    if (ranged == NULL)
        return false;

    for (size_t k = 0; k < _woort_vector_size(&f->m_var_locations); ++k)
    {
        const char* const name =
            ((const woort_VarLocation_t*)_woort_vector_at(&f->m_var_locations, k))->m_name;

        for (size_t item = 0; item < items; ++item)
        {
            if (d->m_names[item] == name)
            {
                ranged[item] = true;
                break;
            }
        }
    }

    bool ok = true;

    for (size_t item = 0; item < items && ok; ++item)
    {
        if (ranged[item])
            continue;

        woort_VarLocation_t location;
        location.m_name = d->m_names[item];
        location.m_stack_offset = 0;
        location.m_const_index = 0;
        location.m_begin = 0;
        location.m_end = 0;
        location.m_is_constant = false;
        location.m_from_entry = false;

        ok = _woort_vector_push_back(&f->m_var_locations, 1, &location);
    }

    free(ranged);
    return ok;
}

void _woort_IRv2_debugloc_analyze(
    void* context,
    woort_IRFunction* f)
{
    woort_IRv2DebugInfo_t* const debug = (woort_IRv2DebugInfo_t*)context;

    assert(debug != NULL);
    assert(f != NULL);
    assert(_woort_vector_size(&f->m_var_locations) == 0);

    /* 注记没有记全（发射时内存不足）：不出位置表 */
    if (debug->m_failed)
        return;

    _woort_DebugLoc_t d;
    memset(&d, 0, sizeof(d));
    d.m_debug = debug;
    d.m_lir = f;
    d.m_instrs = (const woort_IROp_t*)f->m_instructions.m_data;
    d.m_instr_count = (uint32_t)_woort_vector_size(&f->m_instructions);
    d.m_block_count = (uint32_t)_woort_vector_size(&f->m_blocks);
    d.m_ok = true;

    _woort_hashmap_init(&d.m_token_of, sizeof(const woort_IRv2Value*), sizeof(uint32_t),
        &_woort_util_ptr_hash, &_woort_util_ptr_equal);
    _woort_hashmap_init(&d.m_group_of, sizeof(const woort_IRValue*), sizeof(uint32_t),
        &_woort_util_ptr_hash, &_woort_util_ptr_equal);
    _woort_vector_init(&d.m_tokens, sizeof(_woort_Token_t));

    /* 内存不足就丢掉整个表：缺一段的表会让调试器读错地方 */
    const bool ok =
        _collect(&d) && _locate(&d) && _liveness(&d) && _walk(&d, f) && _name_only(&d, f);
    if (!ok)
        _woort_vector_clear(&f->m_var_locations);

    _woort_hashmap_deinit(&d.m_token_of);
    _woort_hashmap_deinit(&d.m_group_of);
    _woort_vector_deinit(&d.m_tokens);
    free(d.m_names);
    free(d.m_var_item);
    free(d.m_located);
    free(d.m_live_of);
    free(d.m_by_lir);
    free(d.m_slot_sorted);
    free(d.m_by_slot);
    free(d.m_block_of_instr);
    free(d.m_sets);
    free(d.m_scratch);
    free(d.m_use_valid);
    free(d.m_entry_arg);
    free(d.m_from_entry);
}
