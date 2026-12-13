/*
 * woort_irv2_direct_write.c
 *
 * IRv2 的一个插槽：直接写入（下降层·出 SSA，在块参数共用寄存器之后）。定下哪些定义直接写进
 * 目标块参数的寄存器，省掉边上的一条搬运；结果值上记 DIRECT，目标参数在 m_extra 里，发射核心只读。
 * 开关是 --woort-optimize-direct-write；调试变量模式不运行。
 */

#include "woort.h"

#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"
#include "woort_irv2_pipeline.h"

#include <assert.h>
#include <stdlib.h>

/* 与 param 共用寄存器的块参数被一条指令读的次数；返回 -1 表示 OOM */
WOORT_NODISCARD static int _count_register_reads(
    const woort_IRv2Op_t* op,
    woort_IRv2Terminator_t terminator,
    const woort_IRv2Value* param,
    woort_Vector_t* operands)
{
    _woort_vector_clear(operands);
    if (!_woort_IRv2_operands(op, terminator, operands))
        return -1;

    int count = 0;
    for (size_t k = 0; k < _woort_vector_size(operands); ++k)
    {
        const woort_IRv2Value* const value =
            *(const woort_IRv2Value* const*)_woort_vector_at(operands, k);
        count += value->m_kind == WOORT_IRv2_VALUE_BLOCK_PARAM && value->m_live == param->m_live;
    }

    return count;
}

/* 与 param 共用寄存器的块参数被块 b 的终结指令与各条出边上追加的实参读的次数；-1 表示 OOM */
WOORT_NODISCARD static int _count_register_exit_reads(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Block* b,
    const woort_IRv2Value* param,
    woort_Vector_t* operands)
{
    int count = _count_register_reads(&b->m_term, b->m_terminator, param, operands);
    if (count < 0)
        return -1;

    const woort_IRv2BlockInfo_t* const info = _woort_IRv2_info(L, b);
    for (size_t e = 0; e < _woort_vector_size(&info->m_edges); ++e)
    {
        const woort_IRv2Edge_t* const edge = (const woort_IRv2Edge_t*)_woort_vector_at(&info->m_edges, e);
        for (size_t j = 0; j < _woort_vector_size(&edge->m_promoted); ++j)
        {
            const woort_IRv2Value* const arg =
                *(const woort_IRv2Value* const*)_woort_vector_at(&edge->m_promoted, j);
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
WOORT_NODISCARD static uint32_t _chain(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Block* b,
    const woort_IRv2Block** chain)
{
    uint32_t count = 0;
    chain[count++] = b;

    for (;;)
    {
        /* 往前走：最后放进去的那块的前驱 */
        const woort_IRv2Block* const last = chain[count - 1];
        const woort_IRv2BlockInfo_t* const info = _woort_IRv2_info(L, last);
        if (info->m_pred_count != 1)
            break;

        const woort_IRv2PredRef_t* const ref =
            (const woort_IRv2PredRef_t*)_woort_vector_at(&info->m_preds, 0);
        const woort_IRv2Block* const pred = _woort_IRv2_block_at(L->m_f, ref->m_block);
        if (pred->m_index >= last->m_index)
            break;

        chain[count++] = pred;

        /* 多条出边的是链首 */
        if (_woort_vector_size(&_woort_IRv2_info(L, pred)->m_edges) != 1)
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
 * 直写在逐块规划之前决定，此时还没有下沉和融合的注记。逆序求每条指令最晚发射位置的上界：
 * 下沉进消费者的定义跟着消费者走，消费者若又下沉，也要带上已经下沉进它的定义。
 * 这里只用必要条件：例如操作数查询也包含被展开的容器、闭包调用的被调方，不必从中排除。
 * 后续删除死代码可能让多用途的值变成单用途。UINT32_MAX 是块尾。
 * 按需计算，每个块至多算一次；NULL 表示 OOM。
 */
WOORT_NODISCARD static /* OPTIONAL */ uint32_t* _latest_emission(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Block* b,
    woort_Vector_t* operands)
{
    const uint32_t slots = L->m_slots;
    const bool sinking = (slots & WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_SINKING)) != 0;
    const bool load_box = (slots & WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_LOAD_BOX_FUSION)) != 0;
    const bool branch = (slots & WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_BRANCH_FUSION)) != 0;
    const bool dead = (slots & WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_DEAD_CODE)) != 0;
    const size_t count = _woort_vector_size(&b->m_ops);
    const woort_IRv2Op_t* const ops = (const woort_IRv2Op_t*)b->m_ops.m_data;
    uint32_t* const latest = (uint32_t*)calloc(count, sizeof(uint32_t));
    if (latest == NULL)
        return NULL;

    if (branch && b->m_terminator == WOORT_IRv2_TERM_COND_BR && b->m_term.m_if_true != b->m_term.m_if_false)
    {
        const woort_IRv2Value* const cond = b->m_term.m_a;
        if (cond->m_kind == WOORT_IRv2_VALUE_RESULT && cond->m_def_block == b &&
            cond->m_cond_use_count == 1 && (dead || cond->m_use_count == 1))
        {
            const woort_IRv2Op_t* const cmp = &ops[cond->m_def_op];
            if ((cmp->m_kind == WOORT_IRV2_OP_CMP || cmp->m_kind == WOORT_IRV2_OP_CAST) &&
                cmp->m_a->m_type == WOORT_IRv2_TYPE_INT)
            {
                latest[cond->m_def_op] = UINT32_MAX;
            }
        }
    }

    for (size_t i = count; i-- > 0;)
    {
        const woort_IRv2Op_t* const op = &ops[i];
        if (latest[i] < i)
            latest[i] = (uint32_t)i;

        const bool window = sinking && _woort_IRv2_is_consumer(op->m_kind) &&
            op->m_static_count != UINT32_MAX && _woort_IRv2_consumer_count(op) <= WOORT_IRV2_WINDOW_MAX;
        const bool box = load_box && op->m_kind == WOORT_IRV2_OP_CAST && op->m_type == WOORT_IRv2_TYPE_DYN &&
            _woort_IRv2_type_needs_boxing(op->m_a->m_type);
        const bool passthrough = sinking && latest[i] > i && latest[i] < count &&
            (op->m_kind == WOORT_IRV2_OP_COPY ||
             (op->m_kind == WOORT_IRV2_OP_CAST && _woort_IRv2_cast_is_free(op->m_a->m_type, op->m_type)));
        if (!window && !box && !passthrough)
            continue;

        _woort_vector_clear(operands);
        if (!_woort_IRv2_operands(op, WOORT_IRv2_TERM_NONE, operands))
        {
            free(latest);
            return NULL;
        }

        const uint32_t consumer_prev_effect = passthrough ? ops[latest[i]].m_prev_effect : op->m_prev_effect;

        for (size_t k = 0; k < _woort_vector_size(operands); ++k)
        {
            const woort_IRv2Value* const value =
                *(const woort_IRv2Value* const*)_woort_vector_at(operands, k);
            if (value->m_kind != WOORT_IRv2_VALUE_RESULT || value->m_def_block != b ||
                value->m_cond_use_count != 0 || (!dead && value->m_use_count != 1))
            {
                continue;
            }

            const uint32_t def = value->m_def_op;
            const woort_IRv2Op_t* const source = &ops[def];
            if (box)
            {
                if (source->m_kind != WOORT_IRV2_OP_GET || op->m_prev_effect != def)
                    continue;
            }
            else if (_woort_IRv2_is_consumer(source->m_kind))
            {
                /* 内层消费者本身不能带运行期展开，也不能越过屏障。 */
                if (source->m_static_count == UINT32_MAX ||
                    (consumer_prev_effect != UINT32_MAX && consumer_prev_effect > def))
                {
                    continue;
                }
            }
            else if (_woort_IRv2_is_barrier(source))
            {
                continue;
            }

            if (latest[def] < latest[i])
                latest[def] = latest[i];
        }
    }

    return latest;
}

/*
 * param 的寄存器（连同与它共用寄存器的块参数）从第 def_op 条指令之后是否还会被读。
 * 定义要占用这个寄存器，之后读它的地方拿到的就是新值，所以一处都不能有：
 *   - 定义所在块的块末还活着（链上后面的块读它，或者出了链还读它）；
 *   - 本块里晚于定义发射的指令读它（含下沉和融合）；终结指令与出边上的实参读它；
 *   - 定义自己读 desired：CAS 写目的地在先（见函数里的注释）。
 * latest 为 NULL 时不查推迟发射（没有下沉、融合这些插槽时指令不会推迟）。
 * 返回 1 表示还会被读，0 表示不会，-1 表示 OOM。
 */
WOORT_NODISCARD static int _param_read_after(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Block* c,
    uint32_t def_op,
    const woort_IRv2Value* param,
    /* OPTIONAL: 不查推迟发射时 */ uint32_t** latest,
    woort_Vector_t* operands)
{
    const woort_IRv2BlockInfo_t* const info = _woort_IRv2_info(L, c);

    if (_BIT_TEST(info->m_live_out, param->m_live))
        return 1;

    const woort_IRv2Op_t* const ops = (const woort_IRv2Op_t*)c->m_ops.m_data;
    for (size_t q = 0; q < _woort_vector_size(&c->m_ops); ++q)
    {
        const woort_IRv2Op_t* const op = &ops[q];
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
                const woort_IRv2Value* const desired = op->m_b;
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

        /* 定义之前读它，但整条指令可能推迟到写点之后发射 */
        if (latest != NULL)
        {
            if (*latest == NULL)
            {
                *latest = _latest_emission(L, c, operands);
                if (*latest == NULL)
                    return -1;
            }

            if ((*latest)[q] > def_op)
                return 1;
        }
    }

    const int exits = _count_register_exit_reads(L, c, param, operands);
    return exits < 0 ? -1 : (exits != 0 ? 1 : 0);
}

/* value 在链上（第 j 块的 def_op 起）与链上各块的终结边上被读的次数；返回 -1 表示 OOM */
WOORT_NODISCARD static int _chain_reads(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Block* const* chain,
    uint32_t count,
    uint32_t j,
    uint32_t def_op,
    const woort_IRv2Value* value,
    woort_Vector_t* operands)
{
    int total = 0;

    for (uint32_t t = j; t < count; ++t)
    {
        const woort_IRv2Block* const c = chain[t];
        for (size_t q = t == j ? def_op : 0; q < _woort_vector_size(&c->m_ops); ++q)
        {
            const woort_IRv2Op_t* const op = (const woort_IRv2Op_t*)_woort_vector_at(&c->m_ops, q);
            if (op->m_kind == WOORT_IRV2_OP_STORE_VAR)
                continue;

            const int reads = _woort_IRv2_count_reads(op, WOORT_IRv2_TERM_NONE, value, operands);
            if (reads < 0)
                return -1;
            total += reads;
        }

        const int exits = _woort_IRv2_count_exit_reads(L, c, value, operands);
        if (exits < 0)
            return -1;
        total += exits;
    }

    return total;
}

/*
 * x 的出边里，不通向 next 的那些上，有没有与 param 共用寄存器的块参数要搬进 src 以外的值。
 */
WOORT_NODISCARD static bool _other_edge_writes(
    woort_IRv2LowerFunc_t* L,
    const woort_IRv2Block* x,
    const woort_IRv2Block* next,
    const woort_IRv2Value* src,
    const woort_IRv2Value* param)
{
    const woort_IRv2BlockInfo_t* const info = _woort_IRv2_info(L, x);

    for (size_t e = 0; e < _woort_vector_size(&info->m_edges); ++e)
    {
        const woort_IRv2Edge_t* const edge =
            (const woort_IRv2Edge_t*)_woort_vector_at(&info->m_edges, e);
        if (edge->m_target == next)
            continue;

        for (size_t k = 0; k < _woort_vector_size(&edge->m_target->m_params); ++k)
        {
            const woort_IRv2Value* const q =
                *(const woort_IRv2Value* const*)_woort_vector_at(&edge->m_target->m_params, k);

            if (q->m_use_count != 0 && q->m_live == param->m_live &&
                _woort_IRv2_edge_arg(edge, (uint32_t)k) != src)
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
WOORT_NODISCARD static bool _plan_direct(woort_IRv2LowerFunc_t* L)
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
    const bool delays = (L->m_slots & (WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_SINKING) |
        WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_LOAD_BOX_FUSION) |
        WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_BRANCH_FUSION))) != 0;
    /* 每个块的发射位置上界，不随直写候选而变 */
    uint32_t** const latest = delays ? (uint32_t**)calloc(blocks, sizeof(uint32_t*)) : NULL;
    woort_Vector_t operands;
    _woort_vector_init(&operands, sizeof(const woort_IRv2Value*));

    bool ok = chain != NULL && taken != NULL && taken_in != NULL && (!delays || latest != NULL);

    for (uint32_t i = 0; ok && i < blocks; ++i)
    {
        const woort_IRv2BlockInfo_t* const info = &L->m_infos[i];
        if (!info->m_reachable)
            continue;

        woort_IRv2Block* const b = _woort_IRv2_block_at(L->m_f, i);
        const uint32_t count = _chain(L, b, chain);
        size_t taken_count = 0;

        for (size_t e = 0; ok && e < _woort_vector_size(&info->m_edges); ++e)
        {
            const woort_IRv2Edge_t* const edge = (const woort_IRv2Edge_t*)_woort_vector_at(&info->m_edges, e);
            if (!edge->m_terminator)
                continue;

            for (size_t k = 0; ok && k < _woort_vector_size(&edge->m_target->m_params); ++k)
            {
                const woort_IRv2Value* const param =
                    *(const woort_IRv2Value* const*)_woort_vector_at(&edge->m_target->m_params, k);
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

                const int read_after = _param_read_after(L, chain[j], src->m_def_op, param,
                    latest != NULL ? &latest[src->m_def_block->m_index] : NULL, &operands);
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

    _woort_vector_deinit(&operands);
    if (latest != NULL)
    {
        for (size_t i = 0; i < blocks; ++i)
            free(latest[i]);
        free(latest);
    }
    free(taken_in);
    free((void*)chain);
    free((void*)taken);

    return ok;
}

WOORT_NODISCARD bool _woort_IRv2_direct_write(woort_IRv2LowerFunc_t* L)
{
    /* 规划要知道每个寄存器在哪些块里还活着 */
    return _woort_IRv2_ensure_live(L) && _plan_direct(L);
}
