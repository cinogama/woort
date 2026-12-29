/*
 * woort_ir_super.c
 *
 * LIR 的超指令合并：finish 的最后一个阶段，栈槽分配与 MOV 合并之后。开关是
 * --woort-optimize-super-instruction。把两条指令合成一条超级指令：
 *
 *   LDIDSTRUCT a = st.n；ADDI d = a (op) r    ->  LDIDSTEX*  d = st.n (op) r
 *     字段号不超过 1023，a 只被这条算术读；读取挪到算术的位置，中间不能有写 st
 *     所在栈槽的指令，也不能有调用或写这个字段的指令（结构体经别的寄存器别名时认不出来，同下标的都算）。
 *     可交换的加乘允许字段在右边，减只有「字段 - r」一种形式。
 *   VECLEN d = len(v)，v 是常量的寄存器       ->  LDEX*  d = len(G[常量])
 *   VECLEN d = len(v)，v 只被它读，由 LOAD / LOADCONST 定义
 *                                             ->  LDEX*  d = len(G[槽])
 *     LOAD 读的是静态槽时，中间不能有调用，也不能有写这个槽的指令。加载不再有人读时去掉：
 *     寄存器里的那条指令置空，常量在块头的加载记录删除。
 *
 * 只删指令、把一条指令换成另一条，不改任何寄存器的栈槽，所以栈槽分配不用重算。
 * 内存不足时跳过，不影响正确性。
 */

#include "woort.h"

#include "woort_ir_block.h"
#include "woort_ir_compiler.h"
#include "woort_ir_function.h"
#include "woort_ir_op.h"
#include "woort_ir_value.h"
#include "woort_irv2_pass.h"
#include "woort_setting.h"
#include "woort_vector.h"

#include <assert.h>
#include <stdlib.h>

/* LDIDSTEX 的字段号占 10 位 */
#define WOORT_SUPER_FIELD_MAX ((1u << 10) - 1u)

/* 能与结构体字段读取合成的运算：算术指令、合成后的指令、是否可交换 */
typedef struct _woort_SuperArith_t
{
    woort_IROpKind_t m_arith;
    woort_IROpKind_t m_merged;
    bool m_commutative;

} _woort_SuperArith_t;

static const _woort_SuperArith_t WOORT_SUPER_ARITH[] =
{
    { WOORT_IROP_KIND_ADDI, WOORT_IROP_KIND_LDIDSTEXADDI, true  },
    { WOORT_IROP_KIND_SUBI, WOORT_IROP_KIND_LDIDSTEXSUBI, false },
    { WOORT_IROP_KIND_MULI, WOORT_IROP_KIND_LDIDSTEXMULI, true  },
    { WOORT_IROP_KIND_ADDR, WOORT_IROP_KIND_LDIDSTEXADDR, true  },
    { WOORT_IROP_KIND_SUBR, WOORT_IROP_KIND_LDIDSTEXSUBR, false },
    { WOORT_IROP_KIND_MULR, WOORT_IROP_KIND_LDIDSTEXMULR, true  },
};

/* 长度与判空的 LDEX 变体，下标是相对 WOORT_IROP_KIND_VECLEN 的偏移 */
static const woort_IROpKind_t WOORT_SUPER_LEX[] =
{
    WOORT_IROP_KIND_LDEXVECLEN,
    WOORT_IROP_KIND_LDEXMAPLEN,
    WOORT_IROP_KIND_LDEXSTRLEN,
    WOORT_IROP_KIND_LDEXVECEMPTY,
    WOORT_IROP_KIND_LDEXMAPEMPTY,
};

_Static_assert(WOORT_IROP_KIND_MAPEMPTY - WOORT_IROP_KIND_VECLEN + 1 ==
    (int)(sizeof(WOORT_SUPER_LEX) / sizeof(WOORT_SUPER_LEX[0])), "");

/* 指令不再发射：位置保留，操作数清掉 */
static void _erase(woort_IROp_t* op)
{
    op->m_op = WOORT_IROP_KIND_EMPTY;
    op->m_dst = NULL;
    op->m_src[0] = NULL;
}

/* 长度与判空的指令：VECLEN 到 MAPEMPTY */
WOORT_NODISCARD static bool _is_len(woort_IROpKind_t kind)
{
    return kind >= WOORT_IROP_KIND_VECLEN && kind <= WOORT_IROP_KIND_MAPEMPTY;
}

/* 寄存器所在的栈槽：别名按栈槽判断，不按虚拟寄存器 */
WOORT_NODISCARD static int32_t _slot(const woort_IRValue* v)
{
    return _woort_IR_fact_offset(v->m_assigned_stack_offset);
}

/* 块里 index 之前最后一次写 v 的指令；没有时返回 false */
WOORT_NODISCARD static bool _last_def(
    const woort_IROp_t* instrs,
    const woort_IRBlock_t* blk,
    uint32_t index,
    const woort_IRValue* v,
    uint32_t* out_index)
{
    for (uint32_t j = index; j-- > blk->m_begin;)
    {
        if (instrs[j].m_dst == v)
        {
            *out_index = j;
            return true;
        }
    }

    return false;
}

/* from 到 to 之间（不含两端）有指令写这个栈槽 */
WOORT_NODISCARD static bool _slot_written_between(
    const woort_IROp_t* instrs,
    uint32_t from,
    uint32_t to,
    int32_t slot)
{
    for (uint32_t k = from + 1; k < to; ++k)
    {
        const woort_IRValue* const dst = instrs[k].m_dst;
        if (dst != NULL && _slot(dst) == slot)
            return true;
    }

    return false;
}

/*
 * from 到 to 之间（不含两端）可能改写 load 读到的那处内存：调用，或者写它的指令。
 * LOAD 读的是静态槽 G[static]，写它的是 STORE / ASTORE / CAS；LDIDSTRUCT 读的是结构体的第 index 个字段，
 * 写它的是 SDIDSTRUCT——结构体经别的寄存器别名时认不出来，同一个下标的都算。
 */
WOORT_NODISCARD static bool _source_written_between(
    const woort_IROp_t* instrs,
    uint32_t from,
    uint32_t to,
    const woort_IROp_t* load)
{
    const bool field = load->m_op == WOORT_IROP_KIND_LDIDSTRUCT;

    for (uint32_t k = from + 1; k < to; ++k)
    {
        switch (instrs[k].m_op)
        {
        case WOORT_IROP_KIND_CALLNWO:
        case WOORT_IROP_KIND_CALLNFP:
        case WOORT_IROP_KIND_CALLNJIT:
        case WOORT_IROP_KIND_CALL:
            return true;

        case WOORT_IROP_KIND_SDIDSTRUCT:
            if (field && instrs[k].m_index == load->m_index)
                return true;
            break;

        case WOORT_IROP_KIND_STORE:
        case WOORT_IROP_KIND_ASTORE:
        case WOORT_IROP_KIND_CAS:
            if (!field && instrs[k].m_static_index == load->m_static_index)
                return true;
            break;

        default:
            break;
        }
    }

    return false;
}

/*
 * 算术的操作数是只被它读的结构体字段读取时，两者合成一条 LDIDSTEX*。
 * 字段在 src[pos]（可交换的运算两种位置都试），右操作数在另一边。
 */
static void _merge_arith(
    woort_IROp_t* instrs,
    const woort_IRBlock_t* blk,
    uint32_t index,
    uint32_t* use_count)
{
    woort_IROp_t* const op = &instrs[index];

    for (size_t n = 0; n < sizeof(WOORT_SUPER_ARITH) / sizeof(WOORT_SUPER_ARITH[0]); ++n)
    {
        const _woort_SuperArith_t* const entry = &WOORT_SUPER_ARITH[n];
        if (entry->m_arith != op->m_op)
            continue;

        const uint32_t positions = entry->m_commutative ? 2u : 1u;
        for (uint32_t pos = 0; pos < positions; ++pos)
        {
            const woort_IRValue* const field = op->m_src[pos];
            const woort_IRValue* const rhs = op->m_src[1u - pos];

            /* 两边都是字段时右操作数没有来源；窗口槽会被消费指令隐式地读 */
            if (field == NULL || rhs == NULL || field == rhs ||
                use_count[field->m_id] != 1 ||
                field->m_source == WOORT_IRVALUE_SOURCE_SLOT ||
                field->m_is_debug_variable)
            {
                continue;
            }

            uint32_t read;
            if (!_last_def(instrs, blk, index, field, &read))
                continue;

            woort_IROp_t* const load = &instrs[read];
            if (load->m_op != WOORT_IROP_KIND_LDIDSTRUCT ||
                load->m_src[0] == NULL ||
                load->m_index > WOORT_SUPER_FIELD_MAX)
            {
                continue;
            }

            const woort_IRValue* const st = load->m_src[0];

            /* st 与字段都改在算术处才读：st 的槽从读取到算术不能被写（st 若到读取就死了，槽可能已分给别的
               寄存器），中间也不能有调用或写这个字段。右操作数仍在算术处读，不受读取挪位影响 */
            const int32_t st_slot = _slot(st);
            if (_slot_written_between(instrs, read, index, st_slot) ||
                _source_written_between(instrs, read, index, load))
                continue;

            op->m_op = entry->m_merged;
            op->m_src[0] = st;
            op->m_src[1] = rhs;
            op->m_index = load->m_index;
            _erase(load);
            use_count[field->m_id] = 0;
            return;
        }
    }
}

/*
 * 长度或判空读的寄存器来自常量或 G 的槽时，改成 LDEX*，直接读 G。
 * 加载只被这条指令读时去掉，否则留着（LDEX 多占一个字，加载还得有人用才划算）。
 */
static void _merge_len(
    const woort_IRFunction* f,
    woort_IROp_t* instrs,
    const woort_IRBlock_t* blk,
    uint32_t index,
    uint32_t* use_count)
{
    woort_IROp_t* const op = &instrs[index];
    const woort_IRValue* const v = op->m_src[0];

    /* 窗口槽会被消费指令隐式地读 */
    if (v == NULL || v->m_source == WOORT_IRVALUE_SOURCE_SLOT || v->m_is_debug_variable ||
        use_count[v->m_id] != 1)
    {
        return;
    }

    uint32_t global_index;

    if (v->m_source == WOORT_IRVALUE_SOURCE_CONST)
    {
        global_index = v->m_const_idx;
    }
    else
    {
        uint32_t def;
        if (!_last_def(instrs, blk, index, v, &def))
            return;

        woort_IROp_t* const load = &instrs[def];
        if (load->m_op == WOORT_IROP_KIND_LOAD)
        {
            if (_source_written_between(instrs, def, index, load))
                return;

            global_index = load->m_static_index + f->m_ircompiler->m_constant_alloc_count;
        }
        else if (load->m_op == WOORT_IROP_KIND_LOADCONST)
        {
            global_index = load->m_calln_target;
        }
        else
        {
            return;
        }

        _erase(load);
    }

    op->m_op = WOORT_SUPER_LEX[op->m_op - WOORT_IROP_KIND_VECLEN];
    op->m_src[0] = NULL;
    op->m_global_index = global_index;
    use_count[v->m_id] = 0;
}

/* 块头的常量加载：常量的寄存器已经没有人读时删掉那条记录 */
static void _drop_dead_const_loads(const woort_IRFunction* f, const uint32_t* use_count)
{
    const size_t const_count = _woort_vector_size(&f->m_const_vreg_table);
    const uint32_t block_count = (uint32_t)_woort_vector_size(&f->m_blocks);

    for (uint32_t b = 0; b < block_count; ++b)
    {
        woort_IRBlock_t* const blk = (woort_IRBlock_t*)_woort_vector_at(&f->m_blocks, b);

        size_t n = 0;
        while (n < _woort_vector_size(&blk->m_const_loads))
        {
            const woort_ConstLoadInfo_t* const info =
                (const woort_ConstLoadInfo_t*)_woort_vector_at(&blk->m_const_loads, n);
            const woort_IRValue* const v = info->m_const_index < const_count
                ? *(const woort_IRValue* const*)_woort_vector_at(&f->m_const_vreg_table, info->m_const_index)
                : NULL;

            if (v != NULL && use_count[v->m_id] == 0)
                (void)_woort_vector_erase_at(&blk->m_const_loads, n);
            else
                ++n;
        }
    }
}

void _woort_IR_merge_super(woort_IRFunction* f)
{
    if ((_woort_setting_get_optimize_passes() &
        WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_SUPER_INSTRUCTION)) == 0)
    {
        return;
    }

    const uint32_t vreg_count = f->m_next_vreg_id;
    if (vreg_count == 0)
        return;

    /* 每个寄存器被多少条指令读；同一条指令里重复出现只算一次 */
    uint32_t* const use_count = (uint32_t*)calloc(vreg_count, sizeof(uint32_t));
    if (use_count == NULL)
        return;

    woort_IROp_t* const instrs = (woort_IROp_t*)f->m_instructions.m_data;
    const uint32_t block_count = (uint32_t)_woort_vector_size(&f->m_blocks);

    for (uint32_t b = 0; b < block_count; ++b)
    {
        const woort_IRBlock_t* const blk =
            (const woort_IRBlock_t*)_woort_vector_at(&f->m_blocks, b);

        for (uint32_t i = blk->m_begin; i < blk->m_end; ++i)
        {
            for (int s = 0; s < 3; ++s)
            {
                const woort_IRValue* const src = instrs[i].m_src[s];

                bool again = false;
                for (int t = 0; t < s; ++t)
                    again = again || instrs[i].m_src[t] == src;

                if (src != NULL && !again)
                    ++use_count[src->m_id];
            }
        }
    }

    for (uint32_t b = 0; b < block_count; ++b)
    {
        const woort_IRBlock_t* const blk =
            (const woort_IRBlock_t*)_woort_vector_at(&f->m_blocks, b);

        for (uint32_t i = blk->m_begin; i < blk->m_end; ++i)
        {
            if (_is_len(instrs[i].m_op))
                _merge_len(f, instrs, blk, i, use_count);
            else
                _merge_arith(instrs, blk, i, use_count);
        }
    }

    _drop_dead_const_loads(f, use_count);

    free(use_count);
}
