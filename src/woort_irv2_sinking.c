/*
 * woort_irv2_sinking.c
 *
 * IRv2 的一个插槽：下沉（下降层·发射一个块之前）。开关是 --woort-optimize-sinking。
 * 单用途的定义推迟到消费它的那条调用 / 构造，直接写进它的窗口槽：定义标成 SUNK，结果值上记 SUNK，
 * 发射核心跳过它、在消费者的窗口槽里算。
 */

#include "woort.h"

#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"
#include "woort_irv2_pipeline.h"

#include <assert.h>

/* 纯粹且不会陷入的指令：结果可以推迟到使用它的地方再算 */
WOORT_NODISCARD static bool _is_pure(const woort_IRv2Op_t* op)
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
    case WOORT_IRV2_OP_BIT_OR:
    case WOORT_IRV2_OP_BIT_AND:
    case WOORT_IRV2_OP_BIT_XOR:
    case WOORT_IRV2_OP_BIT_NOT:
    case WOORT_IRV2_OP_BIT_SHL:
    case WOORT_IRV2_OP_BIT_SHR:
    case WOORT_IRV2_OP_BIT_ASHR:
    case WOORT_IRV2_OP_COPY:
    case WOORT_IRV2_OP_CHECK:
        return true;

    case WOORT_IRV2_OP_CAST:
        return _woort_IRv2_cast_is_free(op->m_a->m_type, op->m_type);

    default:
        return false;
    }
}

WOORT_NODISCARD static bool _is_passthrough(const woort_IRv2Op_t* op)
{
    return op->m_kind == WOORT_IRV2_OP_COPY ||
        (op->m_kind == WOORT_IRV2_OP_CAST && _woort_IRv2_cast_is_free(op->m_a->m_type, op->m_type));
}

/*
 * 决定哪些单用途的定义直接写进消费它的那条调用 / 构造的窗口槽（下沉）。
 * 放不进窗口的消费者（值太多，或者带运行期展开）走压栈路径，它的值不下沉。
 *
 * 能下沉的定义必须与消费者在同一个块里，结果只在这里使用。此外：
 *
 *   - 纯粹且不会陷入的指令随时可以推迟；
 *   - 读内存（全局读、容器的长度与判空）与内层的调用 / 构造不能跨过写内存或陷入的指令，
 *     所以它们必须是自己之后、消费者之前最后一条这样的指令；
 *   - 内层的调用 / 构造自己也要占用读序靠前的窗口槽 [0, m)，
 *     而外层是从读序靠后的槽写起的，所以要求已经写好的槽都不在这个范围里。
 *     内层的结果是读完这些槽之后才写进目的槽的（调用在返回之后，构造的 MK*NP
 *     先读完元素再写目的地，见 doc/opcodes.md 的容器创建一节），
 *     所以目的槽自己可以落在 [0, m) 里。
 *   - 调试变量模式下，操作数直接读变量寄存器的定义不能推迟到本块里下一次写这个变量之后：
 *     读取的值是读取点的值，寄存器里只在那之后到下一次写之间还是它。
 */
WOORT_NODISCARD static bool _mark_sinks(woort_IRv2LowerFunc_t* L, woort_Vector_t* operands)
{
    const woort_IRv2Block* const b = L->m_block;
    const woort_IRv2Op_t* const ops = (const woort_IRv2Op_t*)b->m_ops.m_data;
    const uint32_t window = L->m_window;
    const bool debug_variables = L->m_compiler->m_debug_variables;

    for (size_t i = 0; i < _woort_vector_size(&b->m_ops); ++i)
    {
        const woort_IRv2Op_t* const op = &ops[i];

        if (L->m_op_state[i] != WOORT_IRV2_OP_STATE_NORMAL ||
            !_woort_IRv2_is_consumer(op->m_kind) ||
            op->m_static_count == UINT32_MAX)
        {
            continue;
        }

        const size_t outer_base = L->m_item_base;
        const size_t outer_next = L->m_item_next;
        uint32_t static_before;
        const uint32_t count = _woort_IRv2_expand_items(L, op, &static_before);

        /* 放不进窗口的不下沉 */
        if (count == UINT32_MAX || count > window)
        {
            L->m_item_base = outer_base;
            L->m_item_next = outer_next;
            if (count == UINT32_MAX)
                return false;

            continue;
        }

        for (uint32_t pos = count; pos-- > 0;)
        {
            const woort_IRv2Item_t* const item = _woort_IRv2_item(L, pos);
            if (item->m_from_spread)
                continue;

            const woort_IRv2Value* cur = item->m_value;
            while (cur->m_kind == WOORT_IRv2_VALUE_RESULT &&
                cur->m_use_count == 1 &&
                cur->m_cond_use_count == 0 &&
                cur->m_def_block == b)
            {
                const uint32_t def = cur->m_def_op;
                if (L->m_op_state[def] != WOORT_IRV2_OP_STATE_NORMAL)
                    break;

                const woort_IRv2OpKind_t kind = ops[def].m_kind;
                bool sink;

                /* 融合字段读取的 CAST 留在原位；ALOAD 也留在原位，必须先于后续的内存访问。 */
                if (_is_pure(&ops[def]))
                {
                    sink = true;
                }
                else if (kind == WOORT_IRV2_OP_LOAD ||
                    kind == WOORT_IRV2_OP_LEN ||
                    kind == WOORT_IRV2_OP_EMPTY ||
                    _woort_IRv2_is_consumer(kind))
                {
                    /* 没有屏障时 m_prev_effect 是 UINT32_MAX；内层调用自己是屏障，下标不大于它即可。 */
                    sink = op->m_prev_effect == UINT32_MAX || op->m_prev_effect <= def;

                    if (sink && _woort_IRv2_is_consumer(kind))
                    {
                        /*
                         * 外层按读序从靠后的槽写起：这个值之前已经写好的是读序更大的槽，
                         * 它们不能落在内层占用的 [0, inner) 里。内层自己的目的槽（读序 index）
                         * 是它读完之后才写的，可以是它用过的槽。
                         */
                        const uint32_t index = _woort_IRv2_read_index(op->m_kind, pos, count);
                        const uint32_t inner = _woort_IRv2_consumer_count(&ops[def]);
                        sink = ops[def].m_static_count != UINT32_MAX &&
                            (inner > window || inner <= index + 1);
                    }
                }
                else
                {
                    sink = false;
                }

                /*
                 * 调试变量模式：推迟到消费者处不能越过操作数里直接读变量寄存器的读取的有效范围，
                 * 已经下沉进这条定义里的指令带进来的范围（m_op_limit）也一样；下沉之后范围带给消费者。
                 */
                if (sink && debug_variables)
                {
                    uint32_t until = L->m_op_limit[def];
                    if (!_woort_IRv2_read_window(L, &ops[def], &until, operands))
                        return false;

                    sink = (uint32_t)i < until;
                    if (sink && until < L->m_op_limit[i])
                        L->m_op_limit[i] = until;
                }

                if (!sink)
                    break;

                L->m_op_state[def] = WOORT_IRV2_OP_STATE_SUNK;
                ((woort_IRv2Value*)cur)->m_flags |= WOORT_IRV2_VALUE_SUNK;

                if (!_is_passthrough(&ops[def]))
                    break;

                cur = ops[def].m_a;
            }
        }

        L->m_item_base = outer_base;
        L->m_item_next = outer_next;
    }

    L->m_rest.m_position = UINT32_MAX;
    L->m_rest.m_spread = NULL;
    return true;
}

WOORT_NODISCARD bool _woort_IRv2_sinking(woort_IRv2LowerFunc_t* L)
{
    woort_Vector_t operands;
    _woort_vector_init(&operands, sizeof(const woort_IRv2Value*));

    const bool ok = _mark_sinks(L, &operands);

    _woort_vector_deinit(&operands);
    return ok;
}
