/*
 * woort_ir_compiler.c
 *
 * IR 编译器：字节码发射引擎。
 * 将 IR 函数（经过分析和栈槽分配后）翻译为最终的字节码序列。
 *
 * 主要流程：
 *   1. 对每个函数调用 _woort_IRFunction_analyze_and_allocate() 进行分析+栈槽分配
 *   2. 对每个函数发射字节码（常量加载 + 指令翻译 + 跳转占位）
 *   3. 跳转修正（前跳/后跳 + 溢出展开）
 *   4. 拼接所有字节码，创建 CodeEnv
 */

#include "woort_ir_compiler.h"
#include "woort_ir_function.h"
#include "woort_ir_block.h"
#include "woort_ir_value.h"
#include "woort_ir_op.h"
#include "woort_ir_srcloc.h"
#include "woort_opcode.h"
#include "woort_opcode_builder.h"
#include "woort_opcode_formal.h"
#include "woort_codeenv.h"
#include "woort_value.h"
#include "woort_vector.h"
#include "woort_linklist.h"

#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <limits.h>

/*
 * 静态变量名 -> IRStaticIndex 的编译期记录。
 * finish 阶段转移到 CodeEnv 的 m_pdb.m_static_var_debug_info。
 */
typedef struct _woort_StaticVarRecord_t
{
    /* OPTIONAL */ const char* m_name;
    woort_IRStaticIndex m_static_idx;

} _woort_StaticVarRecord_t;

 /* ========================================================================
  * 私有类型
  * ======================================================================== */

  /*
   * 跳转修正记录
    */
typedef struct _woort_JumpPatch_t
{
    uint32_t m_block_idx;       /* 跳转指令所在 block 的索引 */
    uint32_t m_bc_idx;          /* 在 block 的 m_bytecodes 中的索引 */
    woort_IRLabel* m_target;    /* 跳转目标 label */
    woort_IROpKind_t m_kind;     /* 原始 IR 跳转类型 */
    int32_t m_src0_off;         /* 条件跳转的操作数偏移 (cond / a) */
    int32_t m_src1_off;         /* 比较跳转的第二操作数偏移 (b) */
} _woort_JumpPatch_t;

/*
 * 字节码插入事件（由 _patch_jumps 在展开跳转时记录）
 * 用于修正 _emit_function 阶段记录的 source_map_entries 偏移。
 */
typedef struct _woort_InsertionEvent_t
{
    uint32_t m_block_idx;    /* 插入所在 block 的索引 */
    uint32_t m_insert_pos;   /* 在 block 的 m_bytecodes 中的插入位置（当时坐标） */
} _woort_InsertionEvent_t;

/* ========================================================================
 * 编码范围常量
 * ======================================================================== */

#define WOORT_UINT8_MAX_VAL   ((1u << 8) - 1)
#define WOORT_UINT10_MAX_VAL  ((1u << 10) - 1)
#define WOORT_UINT16_MAX_VAL  ((1u << 16) - 1)
#define WOORT_UINT18_MAX_VAL  ((1u << 18) - 1)
#define WOORT_UINT24_MAX_VAL  ((1u << 24) - 1)
#define WOORT_UINT26_MAX_VAL  ((1u << 26) - 1)

/* ========================================================================
 * 辅助函数：字节码发射
 * ======================================================================== */

WOORT_NODISCARD static bool _emit_bc(woort_IRBlock_t* blk, woort_Bytecode bc)
{
    return _woort_vector_push_back(&blk->m_bytecodes, 1, &bc);
}

WOORT_NODISCARD static bool _emit_bc_ex32(woort_IRBlock_t* blk, woort_Bytecode bc, uint32_t ex32)
{
    const uint32_t pair[2] = { bc, ex32 };
    return _woort_vector_push_back(&blk->m_bytecodes, 2, pair);
}

/* ========================================================================
 * 辅助函数：操作数加载到 S8 临时槽
 * ======================================================================== */

 /*
  * 将 vreg 的值加载到 S8 可寻址的位置。
  * 如果 vreg 的实际偏移在 S8 范围内，直接返回该偏移。
  * 否则，发射 MOV 到临时槽（temp_slot），返回临时槽偏移。
  */
WOORT_NODISCARD static bool _load_to_s8(
    woort_IRBlock_t* blk,
    const woort_IRValue* v,
    int8_t temp_slot,
    int8_t* out_s8)
{
    assert(temp_slot == -126 || temp_slot == -127 || temp_slot == -128);
    assert(v->m_assigned_stack_offset != WOORT_IRVALUE_STACK_NOT_ASSIGN);

    const int32_t fact = _woort_IR_fact_offset(v->m_assigned_stack_offset);

    if (fact >= INT8_MIN && fact <= INT8_MAX)
    {
        *out_s8 = (int8_t)fact;
        return true;
    }

    /* 需要搬运到临时槽 */
    if (fact >= INT16_MIN && fact <= INT16_MAX)
    {
        if (!_emit_bc(blk, _woort_OpCode_MOVLD(temp_slot, (int16_t)fact)))
            return false;
    }
    else
    {
        if (!_emit_bc_ex32(blk,
            _woort_OpCode_MOVLDEXT(temp_slot),
            (uint32_t)fact))
            return false;
    }
    *out_s8 = temp_slot;
    return true;
}

/*
 * 将 vreg 的值加载到 S16 可寻址的位置。
 */
WOORT_NODISCARD static bool _load_to_s16(
    woort_IRBlock_t* blk,
    const woort_IRValue* v,
    int8_t temp_slot,
    int16_t* out_s16)
{
    assert(temp_slot == -126 || temp_slot == -127 || temp_slot == -128);
    assert(v->m_assigned_stack_offset != WOORT_IRVALUE_STACK_NOT_ASSIGN);

    const int32_t fact = _woort_IR_fact_offset(v->m_assigned_stack_offset);

    if (fact >= INT16_MIN && fact <= INT16_MAX)
    {
        *out_s16 = (int16_t)fact;
        return true;
    }

    if (!_emit_bc_ex32(blk,
        _woort_OpCode_MOVLDEXT(temp_slot),
        (uint32_t)fact))
        return false;
    *out_s16 = temp_slot;
    return true;
}

/*
 * 获取用于写入结果的 S8 位置。
 * 如果 vreg 的实际偏移在 S8 范围内，直接返回；否则返回临时槽。
 * 调用方在操作后需要调用 _apply_store 将结果搬回。
 */
WOORT_NODISCARD static int8_t _get_store_s8(const woort_IRValue* v, int8_t temp_slot)
{
    assert(temp_slot == -126 || temp_slot == -127 || temp_slot == -128);
    assert(v->m_assigned_stack_offset != WOORT_IRVALUE_STACK_NOT_ASSIGN);

    const int32_t fact = _woort_IR_fact_offset(v->m_assigned_stack_offset);
    if (fact >= INT8_MIN && fact <= INT8_MAX)
        return (int8_t)fact;
    return temp_slot;
}

/*
 * 获取用于写入结果的 S16 位置。
 */
WOORT_NODISCARD static int16_t _get_store_s16(const woort_IRValue* v, int8_t temp_slot)
{
    assert(temp_slot == -126 || temp_slot == -127 || temp_slot == -128);
    assert(v->m_assigned_stack_offset != WOORT_IRVALUE_STACK_NOT_ASSIGN);

    const int32_t fact = _woort_IR_fact_offset(v->m_assigned_stack_offset);
    if (fact >= INT16_MIN && fact <= INT16_MAX)
        return (int16_t)fact;
    return temp_slot;
}

/*
 * 将临时槽的值搬运回 vreg 的实际栈位置。
 * 如果 storage == vreg 的实际偏移，则不需要搬运。
 */
WOORT_NODISCARD static bool _apply_store(
    woort_IRBlock_t* blk,
    const woort_IRValue* v,
    int32_t storage)
{
    assert(v->m_assigned_stack_offset != WOORT_IRVALUE_STACK_NOT_ASSIGN);

    const int32_t fact = _woort_IR_fact_offset(v->m_assigned_stack_offset);

    if (fact == storage)
        return true;

    assert(storage == -126 || storage == -127 || storage == -128);

    if (fact >= INT16_MIN && fact <= INT16_MAX)
    {
        return _emit_bc(blk,
            _woort_OpCode_MOVST((int8_t)storage, (int16_t)fact));
    }
    else
    {
        return _emit_bc_ex32(blk,
            _woort_OpCode_MOVSTEXT((int16_t)storage),
            (uint32_t)fact);
    }
}

/* ========================================================================
 * 辅助函数：常量加载发射
 * ======================================================================== */

WOORT_NODISCARD static bool _emit_const_load(
    woort_IRBlock_t* blk,
    int32_t stack_offset,
    uint32_t const_index)
{
    const int32_t fact = _woort_IR_fact_offset(stack_offset);

    if ((fact >= INT8_MIN && fact <= INT8_MAX) && const_index <= WOORT_UINT18_MAX_VAL)
    {
        return _emit_bc(blk, _woort_OpCode_LOAD(const_index, (int8_t)fact));
    }
    else if (fact >= INT16_MIN && fact <= INT16_MAX)
    {
        return _emit_bc_ex32(blk,
            _woort_OpCode_LOADEX((int16_t)fact), const_index);
    }
    else if (const_index <= WOORT_UINT18_MAX_VAL)
    {
        if (!_emit_bc(blk, _woort_OpCode_LOAD(const_index, -128)))
            return false;
        return _emit_bc_ex32(blk,
            _woort_OpCode_MOVSTEXT(-128), (uint32_t)fact);
    }
    else
    {
        if (!_emit_bc_ex32(blk, _woort_OpCode_LOADEX(-128), const_index))
            return false;
        return _emit_bc_ex32(blk,
            _woort_OpCode_MOVSTEXT(-128), (uint32_t)fact);
    }
}

/* ========================================================================
 * 辅助函数：静态存储 LOAD/STORE 发射
 * ======================================================================== */

WOORT_NODISCARD static bool _emit_static_store(
    woort_IRBlock_t* blk,
    int32_t stack_offset,
    uint32_t storage_place)
{
    const int32_t fact = _woort_IR_fact_offset(stack_offset);

    if ((fact >= INT8_MIN && fact <= INT8_MAX) && storage_place <= WOORT_UINT18_MAX_VAL)
    {
        return _emit_bc(blk, _woort_OpCode_STORE(storage_place, (int8_t)fact));
    }
    else if (fact >= INT16_MIN && fact <= INT16_MAX)
    {
        return _emit_bc_ex32(blk,
            _woort_OpCode_STOREEX((int16_t)fact), storage_place);
    }
    else if (storage_place <= WOORT_UINT18_MAX_VAL)
    {
        if (!_emit_bc_ex32(blk,
            _woort_OpCode_MOVLDEXT(-128), (uint32_t)fact))
            return false;
        return _emit_bc(blk, _woort_OpCode_STORE(storage_place, -128));
    }
    else
    {
        if (!_emit_bc_ex32(blk,
            _woort_OpCode_MOVLDEXT(-128), (uint32_t)fact))
            return false;
        return _emit_bc_ex32(blk, _woort_OpCode_STOREEX(-128), storage_place);
    }
}

/* ========================================================================
 * 辅助函数：类型转换 A8/BC16 双变体发射
 *
 * 将 src -> dst 的类型转换指令发射出来。
 * ST 变体: a8=src(S8), bc16=dst(S16)
 * LD 变体: a8=dst(S8), bc16=src(S16)
 * ======================================================================== */

#define _EMIT_CAST_BODY(blk, op, c, ST_MACRO, LD_MACRO) \
    do { \
        const int32_t r = _woort_IR_fact_offset(op->m_src[0]->m_assigned_stack_offset); \
        const int32_t w = _woort_IR_fact_offset(op->m_dst->m_assigned_stack_offset); \
        \
        if (r >= INT8_MIN && r <= INT8_MAX && w >= INT16_MIN && w <= INT16_MAX) \
        { \
            return _emit_bc(blk, ST_MACRO((int8_t)r, (int16_t)w)); \
        } \
        if (w >= INT8_MIN && w <= INT8_MAX && r >= INT16_MIN && r <= INT16_MAX) \
        { \
            return _emit_bc(blk, LD_MACRO((int8_t)w, (int16_t)r)); \
        } \
        if (r >= INT8_MIN && r <= INT8_MAX) \
        { \
            const int16_t w16 = _get_store_s16(op->m_dst, -127); \
            if (!_emit_bc(blk, ST_MACRO((int8_t)r, w16))) \
                return false; \
            return _apply_store(blk, op->m_dst, w16); \
        } \
        if (w >= INT8_MIN && w <= INT8_MAX) \
        { \
            int16_t r16; \
            if (!_load_to_s16(blk, op->m_src[0], -128, &r16)) \
                return false; \
            return _emit_bc(blk, LD_MACRO((int8_t)w, r16)); \
        } \
        if (w >= INT16_MIN && w <= INT16_MAX) \
        { \
            int8_t r8; \
            if (!_load_to_s8(blk, op->m_src[0], -128, &r8)) \
                return false; \
            return _emit_bc(blk, ST_MACRO(r8, (int16_t)w)); \
        } \
        if (r >= INT16_MIN && r <= INT16_MAX) \
        { \
            const int8_t w8 = _get_store_s8(op->m_dst, -127); \
            if (!_emit_bc(blk, LD_MACRO(w8, (int16_t)r))) \
                return false; \
            return _apply_store(blk, op->m_dst, w8); \
        } \
        { \
            int8_t r8; \
            if (!_load_to_s8(blk, op->m_src[0], -128, &r8)) \
                return false; \
            const int16_t w16 = _get_store_s16(op->m_dst, -127); \
            if (!_emit_bc(blk, ST_MACRO(r8, w16))) \
                return false; \
            return _apply_store(blk, op->m_dst, w16); \
        } \
    } while(0)

 /* ========================================================================
  * 辅助函数：二元运算发射
  *
  * 可交换运算(ADDI/MULI/ADDR/MULR/LAND/LOR): dst==src0 或 dst==src1 均可使用复合形式
  * 不可交换运算(SUBI/DIVI/MODI/SUBR/DIVR/MODR): 仅 dst==src0 时可使用复合形式
  * ======================================================================== */

#define _EMIT_BINOP_COMMUTATIVE(blk, op, c, OP_MACRO, COP_MACRO) \
    do { \
        (void)(c); \
        const int32_t wf = _woort_IR_fact_offset(op->m_dst->m_assigned_stack_offset); \
        if (wf >= INT16_MIN && wf <= INT16_MAX) \
        { \
            /* 裸相等比较依赖逻辑偏移全局不别名：参数/捕获（含重映射后） \
             * 恒 > -captured_count，vreg 槽恒 <= -captured_count（见 \
             * _remap_captured_window 的不变量说明） */ \
            if (op->m_dst->m_assigned_stack_offset == op->m_src[0]->m_assigned_stack_offset) \
            { \
                int8_t r; \
                if (!_load_to_s8(blk, op->m_src[1], -128, &r)) \
                    return false; \
                return _emit_bc(blk, COP_MACRO(r, (int16_t)wf)); \
            } \
            else if (op->m_dst->m_assigned_stack_offset == op->m_src[1]->m_assigned_stack_offset) \
            { \
                int8_t r; \
                if (!_load_to_s8(blk, op->m_src[0], -128, &r)) \
                    return false; \
                return _emit_bc(blk, COP_MACRO(r, (int16_t)wf)); \
            } \
        } \
        int8_t r1, r2; \
        if (!_load_to_s8(blk, op->m_src[0], -128, &r1)) \
            return false; \
        if (!_load_to_s8(blk, op->m_src[1], -127, &r2)) \
            return false; \
        const int8_t w = _get_store_s8(op->m_dst, -126); \
        if (!_emit_bc(blk, OP_MACRO(r1, r2, w))) \
            return false; \
        return _apply_store(blk, op->m_dst, w); \
    } while(0)

#define _EMIT_BINOP_NON_COMMUTATIVE(blk, op, c, OP_MACRO, COP_MACRO) \
    do { \
        (void)(c); \
        const int32_t wf = _woort_IR_fact_offset(op->m_dst->m_assigned_stack_offset); \
        if (wf >= INT16_MIN && wf <= INT16_MAX) \
        { \
            if (op->m_dst->m_assigned_stack_offset == op->m_src[0]->m_assigned_stack_offset) \
            { \
                int8_t r; \
                if (!_load_to_s8(blk, op->m_src[1], -128, &r)) \
                    return false; \
                return _emit_bc(blk, COP_MACRO(r, (int16_t)wf)); \
            } \
        } \
        int8_t r1, r2; \
        if (!_load_to_s8(blk, op->m_src[0], -128, &r1)) \
            return false; \
        if (!_load_to_s8(blk, op->m_src[1], -127, &r2)) \
            return false; \
        const int8_t w = _get_store_s8(op->m_dst, -126); \
        if (!_emit_bc(blk, OP_MACRO(r1, r2, w))) \
            return false; \
        return _apply_store(blk, op->m_dst, w); \
    } while(0)

  /* 纯三地址二元运算（无复合形式，适用于比较与索引加载） */
#define _EMIT_BINOP_NO_COMPOUND(blk, op, c, OP_MACRO) \
    do { \
        (void)(c); \
        int8_t r1, r2; \
        if (!_load_to_s8(blk, op->m_src[0], -128, &r1)) \
            return false; \
        if (!_load_to_s8(blk, op->m_src[1], -127, &r2)) \
            return false; \
        const int8_t w = _get_store_s8(op->m_dst, -126); \
        if (!_emit_bc(blk, OP_MACRO(r1, r2, w))) \
            return false; \
        return _apply_store(blk, op->m_dst, w); \
    } while(0)

/* 索引存储专用：VM 约定 A=container B=idx C=val */
#define _EMIT_STORE_ID_3SRC_VM(blk, op, c, OP_MACRO) \
    do { \
        (void)(c); \
        int8_t r1, r2, r3; \
        if (!_load_to_s8(blk, op->m_src[0], -128, &r1)) \
            return false; \
        if (!_load_to_s8(blk, op->m_src[1], -127, &r2)) \
            return false; \
        if (!_load_to_s8(blk, op->m_src[2], -126, &r3)) \
            return false; \
        return _emit_bc(blk, OP_MACRO(r1, r2, r3)); \
    } while(0)

/* 超级指令·一读一写：[SB+w] = op([SB+r])，r 与 w 都是 S8 */
#define _EMIT_SUPER_UNARY(blk, op, OP_MACRO) \
    do { \
        int8_t r; \
        if (!_load_to_s8(blk, op->m_src[0], -128, &r)) \
            return false; \
        const int8_t w = _get_store_s8(op->m_dst, -127); \
        if (!_emit_bc(blk, OP_MACRO(r, w))) \
            return false; \
        return _apply_store(blk, op->m_dst, w); \
    } while(0)

/* 超级指令·BIT：[SB+w] = [SB+a] op [SB+b]；a 占 AB16，b 与 w 各占 EX 字的 16 位，三个操作数都是 S16。
   两个源都可能在临时槽里，所以左操作数用 -128、右操作数用 -127 */
#define _EMIT_SUPER_BIT(blk, op, OP_MACRO) \
    do { \
        int16_t a; \
        if (!_load_to_s16(blk, op->m_src[0], -128, &a)) \
            return false; \
        int16_t b; \
        if (!_load_to_s16(blk, op->m_src[1], -127, &b)) \
            return false; \
        const int16_t w = _get_store_s16(op->m_dst, -126); \
        if (!_emit_bc_ex32(blk, OP_MACRO((uint16_t)a), ((uint32_t)(uint16_t)b << 16) | (uint16_t)w)) \
            return false; \
        return _apply_store(blk, op->m_dst, w); \
    } while(0)

/* 超级指令·LDEX：[SB+w] = len / empty(G[ex])，w 是 S16，EX 字是 G 的下标 */
#define _EMIT_SUPER_LDEX(blk, op, OP_MACRO) \
    do { \
        const int16_t w = _get_store_s16(op->m_dst, -127); \
        if (!_emit_bc_ex32(blk, OP_MACRO(w), op->m_global_index)) \
            return false; \
        return _apply_store(blk, op->m_dst, w); \
    } while(0)

/* 超级指令·LDIDSTEX：[SB+w] = [SB+st].n (op) [SB+r]；n 占 10 位，st 与 w 各占 EX 字的 16 位，r 是 S8。
   两个源都可能在临时槽里，所以结构体用 -128、右操作数用 -126 */
#define _EMIT_SUPER_LDIDSTEX(blk, op, OP_MACRO) \
    do { \
        assert(op->m_index <= WOORT_UINT10_MAX_VAL); \
        int16_t st; \
        if (!_load_to_s16(blk, op->m_src[0], -128, &st)) \
            return false; \
        int8_t r; \
        if (!_load_to_s8(blk, op->m_src[1], -126, &r)) \
            return false; \
        const int16_t w = _get_store_s16(op->m_dst, -127); \
        const uint32_t slots = ((uint32_t)(uint16_t)st << 16) | (uint16_t)w; \
        if (!_emit_bc_ex32(blk, OP_MACRO((uint16_t)op->m_index, r), slots)) \
            return false; \
        return _apply_store(blk, op->m_dst, w); \
    } while(0)

/* ========================================================================
 * 单条 IR 指令的字节码发射
 * ======================================================================== */

WOORT_NODISCARD static bool _emit_op(
    woort_IRBlock_t* blk,
    woort_IROp_t* op,
    const woort_IRCompiler* c,
    woort_Vector_t* jump_patches,
    uint32_t block_idx)
{
    switch (op->m_op)
    {
        /* ============ LABEL & EMPTY: 跳过 ============ */
    case WOORT_IROP_KIND_LABEL:
    case WOORT_IROP_KIND_EMPTY:
        return true;

    /* ============ MOV ============ */
    case WOORT_IROP_KIND_MOV:
    {
        assert(op->m_dst != NULL && op->m_src[0] != NULL);
        if (op->m_src[0]->m_is_const_direct)
        {
            const uint32_t cidx = op->m_src[0]->m_const_idx;
            return _emit_const_load(blk, op->m_dst->m_assigned_stack_offset, cidx);
        }

        const int32_t src_f = _woort_IR_fact_offset(op->m_src[0]->m_assigned_stack_offset);
        const int32_t dst_f = _woort_IR_fact_offset(op->m_dst->m_assigned_stack_offset);

        if (src_f == dst_f)
            return true; /* 同一位置，不需要搬运 */

        /* MOVLD: [SB + a8] = [SB + bc16]  (a8=dst, bc16=src) */
        if (dst_f >= INT8_MIN && dst_f <= INT8_MAX && src_f >= INT16_MIN && src_f <= INT16_MAX)
        {
            return _emit_bc(blk, _woort_OpCode_MOVLD((int8_t)dst_f, (int16_t)src_f));
        }
        /* MOVST: [SB + bc16] = [SB + a8]  (a8=src, bc16=dst) */
        if (src_f >= INT8_MIN && src_f <= INT8_MAX && dst_f >= INT16_MIN && dst_f <= INT16_MAX)
        {
            return _emit_bc(blk, _woort_OpCode_MOVST((int8_t)src_f, (int16_t)dst_f));
        }
        /* 两者都不在范围内，通过临时槽中转 */
        if (src_f >= INT16_MIN && src_f <= INT16_MAX)
        {
            if (!_emit_bc(blk, _woort_OpCode_MOVLD(-128, (int16_t)src_f)))
                return false;
            if (dst_f >= INT16_MIN && dst_f <= INT16_MAX)
                return _emit_bc(blk, _woort_OpCode_MOVST(-128, (int16_t)dst_f));
            return _emit_bc_ex32(blk, _woort_OpCode_MOVSTEXT(-128), (uint32_t)dst_f);
        }
        /* src 超出 S16 */
        if (!_emit_bc_ex32(blk, _woort_OpCode_MOVLDEXT(-128), (uint32_t)src_f))
            return false;
        if (dst_f >= INT16_MIN && dst_f <= INT16_MAX)
            return _emit_bc(blk, _woort_OpCode_MOVST(-128, (int16_t)dst_f));
        return _emit_bc_ex32(blk, _woort_OpCode_MOVSTEXT(-128), (uint32_t)dst_f);
    }

    /* ============ LOAD (静态存储) ============ */
    case WOORT_IROP_KIND_LOAD:
    {
        assert(op->m_dst != NULL);
        const uint32_t storage = op->m_static_index + c->m_constant_alloc_count;
        const int32_t w = op->m_dst->m_assigned_stack_offset;
        return _emit_const_load(blk, w, storage);
    }

    /* ============ LOADCONST（直接加载常量，IRv2 lowering 使用） ============ */
    case WOORT_IROP_KIND_LOADCONST:
    {
        (void)c;
        assert(op->m_dst != NULL);
        return _emit_const_load(blk, op->m_dst->m_assigned_stack_offset, op->m_calln_target);
    }

    /* ============ STORE (静态存储) ============ */
    case WOORT_IROP_KIND_STORE:
    {
        assert(op->m_src[0] != NULL);
        const uint32_t storage = op->m_static_index + c->m_constant_alloc_count;
        const int32_t r = op->m_src[0]->m_assigned_stack_offset;
        return _emit_static_store(blk, r, storage);
    }

    /* ============ LOADPVALUE (解指针加载) ============ */
    case WOORT_IROP_KIND_LOADPVALUE:
    {
        assert(op->m_dst != NULL && op->m_src[0] != NULL);
        int16_t ptr;
        if (!_load_to_s16(blk, op->m_src[0], -128, &ptr))
            return false;
        const int8_t w = _get_store_s8(op->m_dst, -127);
        if (!_emit_bc(blk, _woort_OpCode_LOADPVALUE(w, ptr)))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }

    /* ============ STOREPVALUE (解指针存储，带写屏障) ============ */
    case WOORT_IROP_KIND_STOREPVALUE:
    {
        assert(op->m_src[0] != NULL && op->m_src[1] != NULL);
        int8_t val;
        if (!_load_to_s8(blk, op->m_src[1], -128, &val))
            return false;
        int16_t ptr;
        if (!_load_to_s16(blk, op->m_src[0], -127, &ptr))
            return false;
        return _emit_bc(blk, _woort_OpCode_STOREPVALUE(val, ptr));
    }

    /* ============ MKPVALUE (装箱为 pvalue 指针) ============ */
    case WOORT_IROP_KIND_MKPVALUE:
    {
        assert(op->m_dst != NULL && op->m_src[0] != NULL);
        int8_t val;
        if (!_load_to_s8(blk, op->m_src[0], -128, &val))
            return false;
        const int16_t w = _get_store_s16(op->m_dst, -127);
        if (!_emit_bc(blk, _woort_OpCode_MKPVALUE(val, w)))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }

    /* ============ PUSHCHK ============ */
    case WOORT_IROP_KIND_PUSHCHK:
    {
        assert(op->m_src[0] != NULL);

        /* 常量直连优化：直接发 PUSHCCHK，跳过 LOAD + PUSHSCHK */
        if (op->m_src[0]->m_is_const_direct)
        {
            uint32_t cidx = op->m_src[0]->m_const_idx;
            if (cidx <= WOORT_UINT24_MAX_VAL)
                return _emit_bc(blk, _woort_OpCode_PUSHCCHK(cidx));
            return _emit_bc_ex32(blk, _woort_OpCode_PUSHCCHKEXT(), cidx);
        }

        int16_t r;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        return _emit_bc(blk, _woort_OpCode_PUSHSCHK(r));
    }

    /* ============ PUSHSTATICCHK ============ */
    case WOORT_IROP_KIND_PUSHSTATICCHK:
    {
        const uint32_t storage = op->m_static_index + c->m_constant_alloc_count;
        if (storage <= WOORT_UINT24_MAX_VAL)
            return _emit_bc(blk, _woort_OpCode_PUSHCCHK(storage));
        return _emit_bc_ex32(blk, _woort_OpCode_PUSHCCHKEXT(), storage);
    }

    /* ============ POP ============ */
    case WOORT_IROP_KIND_POP:
    {
        assert(op->m_dst != NULL);
        const int16_t w = _get_store_s16(op->m_dst, -128);
        if (!_emit_bc(blk, _woort_OpCode_POPS(w)))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }

    /* ============ POPR ============ */
    case WOORT_IROP_KIND_POPR:
    {
        if (op->m_pop_count == 0)
            return true;

        assert(op->m_pop_count <= WOORT_UINT24_MAX_VAL);
        return _emit_bc(blk, _woort_OpCode_POPR(op->m_pop_count));
    }

    /* ============ POPRS ============ */
    case WOORT_IROP_KIND_POPRS:
    {
        assert(op->m_src[0] != NULL);
        int16_t r;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        return _emit_bc(blk, _woort_OpCode_POPRS(r));
    }

    /* ============ 类型转换 ============ */
    case WOORT_IROP_KIND_ITOR:
        _EMIT_CAST_BODY(blk, op, c, _woort_OpCode_ITORST, _woort_OpCode_ITORLD);

    case WOORT_IROP_KIND_ITOS:
        _EMIT_CAST_BODY(blk, op, c, _woort_OpCode_ITOSST, _woort_OpCode_ITOSLD);

    case WOORT_IROP_KIND_RTOI:
        _EMIT_CAST_BODY(blk, op, c, _woort_OpCode_RTOIST, _woort_OpCode_RTOILD);

    case WOORT_IROP_KIND_RTOS:
        _EMIT_CAST_BODY(blk, op, c, _woort_OpCode_RTOSST, _woort_OpCode_RTOSLD);

        /* ============ 函数调用 ============ */
    case WOORT_IROP_KIND_CALLNWO:
    {
        (void)c;
        const uint32_t target = op->m_calln_target;
        assert(target <= WOORT_UINT26_MAX_VAL);
        if (!_emit_bc(blk, _woort_OpCode_CALLNWO(target)))
            return false;
        goto _handle_call_result;
    }
    case WOORT_IROP_KIND_CALLNFP:
    {
        (void)c;
        const uint32_t target = op->m_calln_target;
        assert(target <= WOORT_UINT26_MAX_VAL);
        if (!_emit_bc(blk, _woort_OpCode_CALLNFP(target)))
            return false;
        goto _handle_call_result;
    }
    case WOORT_IROP_KIND_CALLNJIT:
    {
        (void)c;
        const uint32_t target = op->m_calln_target;
        assert(target <= WOORT_UINT26_MAX_VAL);
        if (!_emit_bc(blk, _woort_OpCode_CALLNJIT(target)))
            return false;
        goto _handle_call_result;
    }

_handle_call_result:
    {
        if (op->m_dst != NULL)
        {
            const int16_t w16 = _get_store_s16(op->m_dst, -128);
            if (op->m_argument_count != 0
                && op->m_argument_count <= WOORT_UINT8_MAX_VAL)
            {
                if (!_emit_bc(blk, _woort_OpCode_RESULT(op->m_argument_count, w16)))
                    return false;
            }
            else
            {
                /*
                 * 没有实参要弹，或超出 RESULT 的 8 位计数：只取结果（RESULTNP）；
                 * 后者再用 POPR 弹出实参。
                 */
                assert(op->m_argument_count <= WOORT_UINT24_MAX_VAL);
                if (!_emit_bc(blk, _woort_OpCode_RESULTNP(w16)))
                    return false;
                if (op->m_argument_count != 0
                    && !_emit_bc(blk, _woort_OpCode_POPR(op->m_argument_count)))
                    return false;
            }
            return _apply_store(blk, op->m_dst, w16);
        }
        else
        {
            assert(op->m_argument_count <= WOORT_UINT24_MAX_VAL);
            return op->m_argument_count == 0 ||
                _emit_bc(blk, _woort_OpCode_POPR(op->m_argument_count));
        }
    }

    /* ============ CALL (间接调用) ============ */
    case WOORT_IROP_KIND_CALL:
    {
        (void)c;
        assert(op->m_src[0] != NULL);

        /* 常量直连优化：直接发 CALLC（按常量区下标调用），跳过 LOAD + CALLS */
        if (op->m_src[0]->m_is_const_direct)
        {
            const uint32_t cidx = op->m_src[0]->m_const_idx;
            assert(cidx <= WOORT_UINT24_MAX_VAL); /* CALLC 操作数为 C24 */
            if (!_emit_bc(blk, _woort_OpCode_CALLC(cidx)))
                return false;
        }
        else
        {
            int16_t f16;
            if (!_load_to_s16(blk, op->m_src[0], -128, &f16))
                return false;
            if (!_emit_bc(blk, _woort_OpCode_CALLS(f16)))
                return false;
        }

        if (op->m_dst != NULL)
        {
            const int16_t w16 = _get_store_s16(op->m_dst, -128);
            if (op->m_call_argument_count != 0
                && op->m_call_argument_count <= WOORT_UINT8_MAX_VAL)
            {
                if (!_emit_bc(blk, _woort_OpCode_RESULT(op->m_call_argument_count, w16)))
                    return false;
            }
            else
            {
                /*
                 * 没有实参要弹，或超出 RESULT 的 8 位计数：只取结果（RESULTNP）；
                 * 后者再用 POPR 弹出实参。
                 */
                assert(op->m_call_argument_count <= WOORT_UINT24_MAX_VAL);
                if (!_emit_bc(blk, _woort_OpCode_RESULTNP(w16)))
                    return false;
                if (op->m_call_argument_count != 0
                    && !_emit_bc(blk, _woort_OpCode_POPR(op->m_call_argument_count)))
                    return false;
            }
            return _apply_store(blk, op->m_dst, w16);
        }
        else
        {
            assert(op->m_call_argument_count <= WOORT_UINT24_MAX_VAL);
            return op->m_call_argument_count == 0 ||
                _emit_bc(blk, _woort_OpCode_POPR(op->m_call_argument_count));
        }
    }

    /* ============ MKCLOSURE ============ */
    case WOORT_IROP_KIND_MKCLOSURE:
    {
        (void)c;
        assert(op->m_dst != NULL);
        assert(op->m_argument_count <= WOORT_UINT10_MAX_VAL);

        const int16_t w16 = _get_store_s16(op->m_dst, -128);
        const uint32_t target = op->m_calln_target;

        if (!_emit_bc_ex32(blk,
            _woort_OpCode_MKCLOSURE(op->m_argument_count, w16), target))
            return false;
        return _apply_store(blk, op->m_dst, w16);
    }

    /* ============ MKVEC ============ */
    case WOORT_IROP_KIND_MKVEC:
    {
        (void)c;
        assert(op->m_dst != NULL);
        const int16_t w16 = _get_store_s16(op->m_dst, -128);
        if (op->m_count <= WOORT_UINT8_MAX_VAL)
        {
            if (!_emit_bc(blk, _woort_OpCode_MKVEC(op->m_count, w16)))
                return false;
        }
        else
        {
            if (!_emit_bc_ex32(blk, _woort_OpCode_MKVECEXT(w16), op->m_count))
                return false;
        }
        return _apply_store(blk, op->m_dst, w16);
    }

    /* ============ MKMAP ============ */
    case WOORT_IROP_KIND_MKMAP:
    {
        (void)c;
        assert(op->m_dst != NULL);
        const int16_t w16 = _get_store_s16(op->m_dst, -128);
        if (op->m_count <= WOORT_UINT8_MAX_VAL)
        {
            if (!_emit_bc(blk, _woort_OpCode_MKMAP(op->m_count, w16)))
                return false;
        }
        else
        {
            if (!_emit_bc_ex32(blk, _woort_OpCode_MKMAPEXT(w16), op->m_count))
                return false;
        }
        return _apply_store(blk, op->m_dst, w16);
    }

    /* ============ MKSTRUCT ============ */
    case WOORT_IROP_KIND_MKSTRUCT:
    {
        (void)c;
        assert(op->m_dst != NULL);
        const int16_t w16 = _get_store_s16(op->m_dst, -128);
        if (op->m_count <= WOORT_UINT8_MAX_VAL)
        {
            if (!_emit_bc(blk, _woort_OpCode_MKSTRUCT(op->m_count, w16)))
                return false;
        }
        else
        {
            if (!_emit_bc_ex32(blk, _woort_OpCode_MKSTRUCTEXT(w16), op->m_count))
                return false;
        }
        return _apply_store(blk, op->m_dst, w16);
    }

    /* ============ MK*NP：不弹栈的构造，元素在操作数窗口的槽里（IRv2 lowering 使用） ============ */
    case WOORT_IROP_KIND_MKVECNP:
    case WOORT_IROP_KIND_MKMAPNP:
    case WOORT_IROP_KIND_MKSTRUCTNP:
    {
        (void)c;
        assert(op->m_dst != NULL);
        assert(op->m_count <= WOORT_UINT8_MAX_VAL);

        const int16_t w16 = _get_store_s16(op->m_dst, -128);
        const woort_Bytecode bc =
            op->m_op == WOORT_IROP_KIND_MKVECNP
                ? _woort_OpCode_MKVECNP((uint8_t)op->m_count, w16)
            : op->m_op == WOORT_IROP_KIND_MKMAPNP
                ? _woort_OpCode_MKMAPNP((uint8_t)op->m_count, w16)
                : _woort_OpCode_MKSTRUCTNP((uint8_t)op->m_count, w16);

        if (!_emit_bc(blk, bc))
            return false;
        return _apply_store(blk, op->m_dst, w16);
    }

    case WOORT_IROP_KIND_MKCLOSURENP:
    {
        (void)c;
        assert(op->m_dst != NULL);
        assert(op->m_argument_count <= WOORT_UINT8_MAX_VAL);

        const int16_t w16 = _get_store_s16(op->m_dst, -128);
        if (!_emit_bc_ex32(
                blk,
                _woort_OpCode_MKCLOSURENP((uint8_t)op->m_argument_count, w16),
                op->m_calln_target))
            return false;
        return _apply_store(blk, op->m_dst, w16);
    }

    /* ============ MKUNION ============ */
    case WOORT_IROP_KIND_MKUNION:
    {
        (void)c;
        assert(op->m_dst != NULL);
        assert(op->m_src[0] != NULL);

        int8_t r;
        if (!_load_to_s8(blk, op->m_src[0], -128, &r))
            return false;

        if (op->m_index <= WOORT_UINT8_MAX_VAL)
        {
            const int8_t w = _get_store_s8(op->m_dst, -127);
            if (!_emit_bc(blk, _woort_OpCode_MKUNION(op->m_index, r, w)))
                return false;
            return _apply_store(blk, op->m_dst, w);
        }
        else
        {
            const int16_t w16 = _get_store_s16(op->m_dst, -127);
            if (!_emit_bc_ex32(blk, _woort_OpCode_MKUNIONEXT(r, w16), op->m_index))
                return false;
            return _apply_store(blk, op->m_dst, w16);
        }
    }

    /* ============ 动态类型 ============ */
    case WOORT_IROP_KIND_BOXDYN:
    {
        (void)c;
        int8_t r;
        if (!_load_to_s8(blk, op->m_src[0], -128, &r))
            return false;
        const int8_t w = _get_store_s8(op->m_dst, -127);
        if (!_emit_bc(blk, _woort_OpCode_BOXDYN(op->m_type, r, w)))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }
    case WOORT_IROP_KIND_UNBOXDYN:
    {
        (void)c;
        int8_t r;
        if (!_load_to_s8(blk, op->m_src[0], -128, &r))
            return false;
        const int8_t w = _get_store_s8(op->m_dst, -127);
        if (!_emit_bc(blk, _woort_OpCode_UNBOXDYN(op->m_type, r, w)))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }
    case WOORT_IROP_KIND_CHECKDYN:
    {
        (void)c;
        int8_t r;
        if (!_load_to_s8(blk, op->m_src[0], -128, &r))
            return false;
        const int8_t w = _get_store_s8(op->m_dst, -127);
        if (!_emit_bc(blk, _woort_OpCode_CHECKDYN(op->m_type, r, w)))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }
    case WOORT_IROP_KIND_PUSHBOXDYN:
    {
        (void)c;
        int16_t r;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        return _emit_bc(blk, _woort_OpCode_PUSHBOXDYN(op->m_type, r));
    }

    /* ============ 字符串/BOXED 转换 ============ */
    case WOORT_IROP_KIND_CASTSTO:
    {
        (void)c;
        int8_t r;
        if (!_load_to_s8(blk, op->m_src[0], -128, &r))
            return false;
        const int8_t w = _get_store_s8(op->m_dst, -127);
        if (!_emit_bc(blk, _woort_OpCode_CASTSTO(op->m_type, r, w)))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }
    case WOORT_IROP_KIND_CASTSFROM:
    {
        (void)c;
        int8_t r;
        if (!_load_to_s8(blk, op->m_src[0], -128, &r))
            return false;
        const int8_t w = _get_store_s8(op->m_dst, -127);
        if (!_emit_bc(blk, _woort_OpCode_CASTSFROM(op->m_type, r, w)))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }
    case WOORT_IROP_KIND_CASTDYN:
    {
        (void)c;
        int8_t r;
        if (!_load_to_s8(blk, op->m_src[0], -128, &r))
            return false;
        const int8_t w = _get_store_s8(op->m_dst, -127);
        if (!_emit_bc(blk, _woort_OpCode_CASTDYN(op->m_type, r, w)))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }
    case WOORT_IROP_KIND_ASSERTDYN:
    {
        (void)c;
        int16_t r;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        return _emit_bc(blk, _woort_OpCode_ASSERTDYN(op->m_type, r));
    }

    /* ============ 整数算术 ============ */
    case WOORT_IROP_KIND_ADDI:
        _EMIT_BINOP_COMMUTATIVE(blk, op, c, _woort_OpCode_ADDI, _woort_OpCode_CADDI);

    case WOORT_IROP_KIND_SUBI:
        _EMIT_BINOP_NON_COMMUTATIVE(blk, op, c, _woort_OpCode_SUBI, _woort_OpCode_CSUBI);

    case WOORT_IROP_KIND_MULI:
        _EMIT_BINOP_COMMUTATIVE(blk, op, c, _woort_OpCode_MULI, _woort_OpCode_CMULI);

    case WOORT_IROP_KIND_DIVI:
        _EMIT_BINOP_NON_COMMUTATIVE(blk, op, c, _woort_OpCode_DIVI, _woort_OpCode_CDIVI);

    case WOORT_IROP_KIND_MODI:
        _EMIT_BINOP_NON_COMMUTATIVE(blk, op, c, _woort_OpCode_MODI, _woort_OpCode_CMODI);

    case WOORT_IROP_KIND_NEGI:
    {
        (void)c;
        int8_t r;
        if (!_load_to_s8(blk, op->m_src[0], -128, &r))
            return false;
        const int16_t w = _get_store_s16(op->m_dst, -127);
        if (!_emit_bc(blk, _woort_OpCode_NEGI(r, w)))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }

    /* ============ 整除检查 ============ */
    case WOORT_IROP_KIND_CHKDIVIL:
    {
        (void)c;
        int16_t r;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        return _emit_bc(blk, _woort_OpCode_CHKDIVIL(r));
    }
    case WOORT_IROP_KIND_CHKDIVIR:
    {
        (void)c;
        int16_t r;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        return _emit_bc(blk, _woort_OpCode_CHKDIVIR(r));
    }
    case WOORT_IROP_KIND_CHKDIVIRZ:
    {
        (void)c;
        int16_t r;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        return _emit_bc(blk, _woort_OpCode_CHKDIVIRZ(r));
    }
    case WOORT_IROP_KIND_CHKDIVILR:
    {
        (void)c;
        int8_t r1;
        if (!_load_to_s8(blk, op->m_src[0], -128, &r1))
            return false;
        int16_t r2;
        if (!_load_to_s16(blk, op->m_src[1], -127, &r2))
            return false;
        return _emit_bc(blk, _woort_OpCode_CHKDIVILR(r1, r2));
    }

    /* ============ 整数比较 ============ */
    case WOORT_IROP_KIND_LTI:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LTI);

    case WOORT_IROP_KIND_GTI:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_GTI);

    case WOORT_IROP_KIND_LEI:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LEI);

    case WOORT_IROP_KIND_GEI:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_GEI);

    case WOORT_IROP_KIND_EQI:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_EQI);

    case WOORT_IROP_KIND_NEI:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_NEI);

        /* ============ 实数算术 ============ */
    case WOORT_IROP_KIND_ADDR:
        _EMIT_BINOP_COMMUTATIVE(blk, op, c, _woort_OpCode_ADDR, _woort_OpCode_CADDR);

    case WOORT_IROP_KIND_SUBR:
        _EMIT_BINOP_NON_COMMUTATIVE(blk, op, c, _woort_OpCode_SUBR, _woort_OpCode_CSUBR);

    case WOORT_IROP_KIND_MULR:
        _EMIT_BINOP_COMMUTATIVE(blk, op, c, _woort_OpCode_MULR, _woort_OpCode_CMULR);

    case WOORT_IROP_KIND_DIVR:
        _EMIT_BINOP_NON_COMMUTATIVE(blk, op, c, _woort_OpCode_DIVR, _woort_OpCode_CDIVR);

    case WOORT_IROP_KIND_MODR:
        _EMIT_BINOP_NON_COMMUTATIVE(blk, op, c, _woort_OpCode_MODR, _woort_OpCode_CMODR);

    case WOORT_IROP_KIND_NEGR:
    {
        (void)c;
        int8_t r;
        if (!_load_to_s8(blk, op->m_src[0], -128, &r))
            return false;
        const int16_t w = _get_store_s16(op->m_dst, -127);
        if (!_emit_bc(blk, _woort_OpCode_NEGR(r, w)))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }

    /* ============ 实数比较 ============ */
    case WOORT_IROP_KIND_LTR:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LTR);
    case WOORT_IROP_KIND_GTR:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_GTR);
    case WOORT_IROP_KIND_LER:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LER);
    case WOORT_IROP_KIND_GER:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_GER);
    case WOORT_IROP_KIND_EQR:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_EQR);
    case WOORT_IROP_KIND_NER:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_NER);

        /* ============ 字符串 ============ */
    case WOORT_IROP_KIND_ADDS:
    {
        /*
         * ADDS: 字符串连接  dst = src[0] + src[1]
         * CADDS(a8, bc16):  [bc16] = concat([bc16], [a8])  bc16为前缀
         *   可用条件: dst == src[0]
         * CVADDS(a8, bc16): [bc16] = concat([a8], [bc16])  a8为前缀
         *   可用条件: dst == src[1]
         */
        (void)c;
        const int32_t wf = _woort_IR_fact_offset(op->m_dst->m_assigned_stack_offset);
        if (wf >= INT16_MIN && wf <= INT16_MAX)
        {
            if (op->m_dst->m_assigned_stack_offset == op->m_src[0]->m_assigned_stack_offset)
            {
                int8_t r;
                if (!_load_to_s8(blk, op->m_src[1], -128, &r))
                    return false;
                return _emit_bc(blk, _woort_OpCode_CADDS(r, (int16_t)wf));
            }
            else if (op->m_dst->m_assigned_stack_offset == op->m_src[1]->m_assigned_stack_offset)
            {
                int8_t r;
                if (!_load_to_s8(blk, op->m_src[0], -128, &r))
                    return false;
                return _emit_bc(blk, _woort_OpCode_CVADDS(r, (int16_t)wf));
            }
        }
        int8_t r1, r2;
        if (!_load_to_s8(blk, op->m_src[0], -128, &r1))
            return false;
        if (!_load_to_s8(blk, op->m_src[1], -127, &r2))
            return false;
        const int8_t w = _get_store_s8(op->m_dst, -126);
        if (!_emit_bc(blk, _woort_OpCode_ADDS(r1, r2, w)))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }

    case WOORT_IROP_KIND_LTS:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LTS);
    case WOORT_IROP_KIND_GTS:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_GTS);
    case WOORT_IROP_KIND_LES:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LES);
    case WOORT_IROP_KIND_GES:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_GES);
    case WOORT_IROP_KIND_EQS:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_EQS);
    case WOORT_IROP_KIND_NES:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_NES);

        /* ============ 逻辑运算 ============ */
    case WOORT_IROP_KIND_LAND:
        _EMIT_BINOP_COMMUTATIVE(blk, op, c, _woort_OpCode_LAND, _woort_OpCode_CLAND);

    case WOORT_IROP_KIND_LOR:
        _EMIT_BINOP_COMMUTATIVE(blk, op, c, _woort_OpCode_LOR, _woort_OpCode_CLOR);

    case WOORT_IROP_KIND_LNOT:
    {
        (void)c;
        const int32_t wf = _woort_IR_fact_offset(op->m_dst->m_assigned_stack_offset);
        if (wf >= INT16_MIN && wf <= INT16_MAX &&
            op->m_dst->m_assigned_stack_offset == op->m_src[0]->m_assigned_stack_offset)
        {
            return _emit_bc(blk, _woort_OpCode_CLNOT((int16_t)wf));
        }
        int8_t r;
        if (!_load_to_s8(blk, op->m_src[0], -128, &r))
            return false;
        const int16_t w = _get_store_s16(op->m_dst, -127);
        if (!_emit_bc(blk, _woort_OpCode_LNOT(r, w)))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }

    /* ============ 索引加载 ============ */
    case WOORT_IROP_KIND_LDIDVEC:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LDIDVEC);

    case WOORT_IROP_KIND_LDIDVECX:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LDIDVECX);

    case WOORT_IROP_KIND_LDIDSTRUCT:
    {
        (void)c;
        if (op->m_index <= WOORT_UINT8_MAX_VAL)
        {
            int8_t r;
            if (!_load_to_s8(blk, op->m_src[0], -128, &r))
                return false;
            const int8_t w = _get_store_s8(op->m_dst, -127);
            if (!_emit_bc(blk, _woort_OpCode_LDIDSTRUCT((uint8_t)op->m_index, r, w)))
                return false;
            return _apply_store(blk, op->m_dst, w);
        }

        assert(op->m_index <= WOORT_UINT24_MAX_VAL);
        int16_t r;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        const int16_t w = _get_store_s16(op->m_dst, -127);
        const uint32_t slots = ((uint32_t)(uint16_t)r << 16) | (uint16_t)w;
        if (!_emit_bc_ex32(blk, _woort_OpCode_LDIDSTRUCTEXT(op->m_index), slots))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }

    case WOORT_IROP_KIND_LDIDSTBOXI:
    {
        /* LDIDSTBOXI n8, b8, c8: box_int([SB+b8].n8) -> [SB+c8] */
        (void)c;
        int8_t r;
        if (!_load_to_s8(blk, op->m_src[0], -128, &r))
            return false;
        const int8_t w = _get_store_s8(op->m_dst, -127);
        assert(op->m_index <= WOORT_UINT8_MAX_VAL);
        if (!_emit_bc(blk, _woort_OpCode_LDIDSTBOXI((uint8_t)op->m_index, r, w)))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }
    case WOORT_IROP_KIND_LDIDSTBOXR:
    {
        /* LDIDSTBOXR n8, b8, c8: box_real([SB+b8].n8) -> [SB+c8] */
        (void)c;
        int8_t r;
        if (!_load_to_s8(blk, op->m_src[0], -128, &r))
            return false;
        const int8_t w = _get_store_s8(op->m_dst, -127);
        assert(op->m_index <= WOORT_UINT8_MAX_VAL);
        if (!_emit_bc(blk, _woort_OpCode_LDIDSTBOXR((uint8_t)op->m_index, r, w)))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }
    case WOORT_IROP_KIND_LDIDSTBOXB:
    {
        /* LDIDSTBOXB n8, b8, c8: box_bool([SB+b8].n8) -> [SB+c8] */
        (void)c;
        int8_t r;
        if (!_load_to_s8(blk, op->m_src[0], -128, &r))
            return false;
        const int8_t w = _get_store_s8(op->m_dst, -127);
        assert(op->m_index <= WOORT_UINT8_MAX_VAL);
        if (!_emit_bc(blk, _woort_OpCode_LDIDSTBOXB((uint8_t)op->m_index, r, w)))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }

        /* ============ 超级指令：长度与判空 ============ */
    case WOORT_IROP_KIND_VECLEN:
        _EMIT_SUPER_UNARY(blk, op, _woort_OpCode_SUPER_VECLEN);
    case WOORT_IROP_KIND_MAPLEN:
        _EMIT_SUPER_UNARY(blk, op, _woort_OpCode_SUPER_MAPLEN);
    case WOORT_IROP_KIND_STRLEN:
        _EMIT_SUPER_UNARY(blk, op, _woort_OpCode_SUPER_STRLEN);
    case WOORT_IROP_KIND_VECEMPTY:
        _EMIT_SUPER_UNARY(blk, op, _woort_OpCode_SUPER_VECEMPTY);
    case WOORT_IROP_KIND_MAPEMPTY:
        _EMIT_SUPER_UNARY(blk, op, _woort_OpCode_SUPER_MAPEMPTY);

        /* ============ 超级指令：LDEX 族（读 G） ============ */
    case WOORT_IROP_KIND_LDEXVECLEN:
        _EMIT_SUPER_LDEX(blk, op, _woort_OpCode_SUPER_LDEXVECLEN);
    case WOORT_IROP_KIND_LDEXMAPLEN:
        _EMIT_SUPER_LDEX(blk, op, _woort_OpCode_SUPER_LDEXMAPLEN);
    case WOORT_IROP_KIND_LDEXSTRLEN:
        _EMIT_SUPER_LDEX(blk, op, _woort_OpCode_SUPER_LDEXSTRLEN);
    case WOORT_IROP_KIND_LDEXVECEMPTY:
        _EMIT_SUPER_LDEX(blk, op, _woort_OpCode_SUPER_LDEXVECEMPTY);
    case WOORT_IROP_KIND_LDEXMAPEMPTY:
        _EMIT_SUPER_LDEX(blk, op, _woort_OpCode_SUPER_LDEXMAPEMPTY);

        /* ============ 超级指令：LDIDSTEX 族（结构体字段参与运算） ============ */
    case WOORT_IROP_KIND_LDIDSTEXADDI:
        _EMIT_SUPER_LDIDSTEX(blk, op, _woort_OpCode_SUPER_LDIDSTEXADDI);
    case WOORT_IROP_KIND_LDIDSTEXSUBI:
        _EMIT_SUPER_LDIDSTEX(blk, op, _woort_OpCode_SUPER_LDIDSTEXSUBI);
    case WOORT_IROP_KIND_LDIDSTEXMULI:
        _EMIT_SUPER_LDIDSTEX(blk, op, _woort_OpCode_SUPER_LDIDSTEXMULI);
    case WOORT_IROP_KIND_LDIDSTEXADDR:
        _EMIT_SUPER_LDIDSTEX(blk, op, _woort_OpCode_SUPER_LDIDSTEXADDR);
    case WOORT_IROP_KIND_LDIDSTEXSUBR:
        _EMIT_SUPER_LDIDSTEX(blk, op, _woort_OpCode_SUPER_LDIDSTEXSUBR);
    case WOORT_IROP_KIND_LDIDSTEXMULR:
        _EMIT_SUPER_LDIDSTEX(blk, op, _woort_OpCode_SUPER_LDIDSTEXMULR);

        /* ============ 超级指令：位运算 ============ */
    case WOORT_IROP_KIND_BITOR:
        _EMIT_SUPER_BIT(blk, op, _woort_OpCode_SUPER_BITOR);
    case WOORT_IROP_KIND_BITAND:
        _EMIT_SUPER_BIT(blk, op, _woort_OpCode_SUPER_BITAND);
    case WOORT_IROP_KIND_BITXOR:
        _EMIT_SUPER_BIT(blk, op, _woort_OpCode_SUPER_BITXOR);
    case WOORT_IROP_KIND_BITNOT:
        _EMIT_SUPER_UNARY(blk, op, _woort_OpCode_SUPER_BITNOT);
    case WOORT_IROP_KIND_BITSHL:
        _EMIT_SUPER_BIT(blk, op, _woort_OpCode_SUPER_BITSHL);
    case WOORT_IROP_KIND_BITSHR:
        _EMIT_SUPER_BIT(blk, op, _woort_OpCode_SUPER_BITSHR);
    case WOORT_IROP_KIND_BITASHR:
        _EMIT_SUPER_BIT(blk, op, _woort_OpCode_SUPER_BITASHR);

    case WOORT_IROP_KIND_LDIDSTRING:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LDIDSTRING);

    case WOORT_IROP_KIND_LDIDDICTI:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LDIDDICTI);
    case WOORT_IROP_KIND_LDIDDICTR:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LDIDDICTR);
    case WOORT_IROP_KIND_LDIDDICTB:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LDIDDICTB);
    case WOORT_IROP_KIND_LDIDDICTX:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LDIDDICTX);
    case WOORT_IROP_KIND_LDIDDICTIX:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LDIDDICTIX);
    case WOORT_IROP_KIND_LDIDDICTRX:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LDIDDICTRX);
    case WOORT_IROP_KIND_LDIDDICTBX:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LDIDDICTBX);
    case WOORT_IROP_KIND_LDIDDICTXX:
        _EMIT_BINOP_NO_COMPOUND(blk, op, c, _woort_OpCode_LDIDDICTXX);

        /* ============ 索引存储 - vec ============ */
    case WOORT_IROP_KIND_SDIDVECI:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDVEC_I);
    case WOORT_IROP_KIND_SDIDVECR:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDVEC_R);
    case WOORT_IROP_KIND_SDIDVECB:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDVEC_B);
    case WOORT_IROP_KIND_SDIDVECX:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDVEC_X);

        /* ============ 索引存储 - dict (int key) ============ */
    case WOORT_IROP_KIND_SDIDDICTII:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDDICTII);
    case WOORT_IROP_KIND_SDIDDICTIR:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDDICTIR);
    case WOORT_IROP_KIND_SDIDDICTIB:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDDICTIB);
    case WOORT_IROP_KIND_SDIDDICTIX:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDDICTIX);

        /* ============ 索引存储 - dict (real key) ============ */
    case WOORT_IROP_KIND_SDIDDICTRI:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDDICTRI);
    case WOORT_IROP_KIND_SDIDDICTRR:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDDICTRR);
    case WOORT_IROP_KIND_SDIDDICTRB:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDDICTRB);
    case WOORT_IROP_KIND_SDIDDICTRX:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDDICTRX);

        /* ============ 索引存储 - dict (bool key) ============ */
    case WOORT_IROP_KIND_SDIDDICTBI:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDDICTBI);
    case WOORT_IROP_KIND_SDIDDICTBR:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDDICTBR);
    case WOORT_IROP_KIND_SDIDDICTBB:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDDICTBB);
    case WOORT_IROP_KIND_SDIDDICTBX:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDDICTBX);

        /* ============ 索引存储 - dict (dynamic key) ============ */
    case WOORT_IROP_KIND_SDIDDICTXI:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDDICTXI);
    case WOORT_IROP_KIND_SDIDDICTXR:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDDICTXR);
    case WOORT_IROP_KIND_SDIDDICTXB:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDDICTXB);
    case WOORT_IROP_KIND_SDIDDICTXX:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDDICTXX);

        /* ============ 索引存储 - map (int key) ============ */
    case WOORT_IROP_KIND_SDIDMAPII:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDMAPII);
    case WOORT_IROP_KIND_SDIDMAPIR:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDMAPIR);
    case WOORT_IROP_KIND_SDIDMAPIB:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDMAPIB);
    case WOORT_IROP_KIND_SDIDMAPIX:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDMAPIX);

        /* ============ 索引存储 - map (real key) ============ */
    case WOORT_IROP_KIND_SDIDMAPRI:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDMAPRI);
    case WOORT_IROP_KIND_SDIDMAPRR:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDMAPRR);
    case WOORT_IROP_KIND_SDIDMAPRB:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDMAPRB);
    case WOORT_IROP_KIND_SDIDMAPRX:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDMAPRX);

        /* ============ 索引存储 - map (bool key) ============ */
    case WOORT_IROP_KIND_SDIDMAPBI:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDMAPBI);
    case WOORT_IROP_KIND_SDIDMAPBR:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDMAPBR);
    case WOORT_IROP_KIND_SDIDMAPBB:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDMAPBB);
    case WOORT_IROP_KIND_SDIDMAPBX:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDMAPBX);

        /* ============ 索引存储 - map (dynamic key) ============ */
    case WOORT_IROP_KIND_SDIDMAPXI:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDMAPXI);
    case WOORT_IROP_KIND_SDIDMAPXR:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDMAPXR);
    case WOORT_IROP_KIND_SDIDMAPXB:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDMAPXB);
    case WOORT_IROP_KIND_SDIDMAPXX:
        _EMIT_STORE_ID_3SRC_VM(blk, op, c, _woort_OpCode_STIDMAPXX);

        /* ============ 索引存储 - struct ============ */
    case WOORT_IROP_KIND_SDIDSTRUCT:
    {
        (void)c;
        if (op->m_index <= WOORT_UINT10_MAX_VAL)
        {
            int8_t r1, r2;
            if (!_load_to_s8(blk, op->m_src[0], -128, &r1) ||
                !_load_to_s8(blk, op->m_src[1], -127, &r2))
                return false;
            return _emit_bc(blk, _woort_OpCode_STIDSTRUCT((uint16_t)op->m_index, r1, r2));
        }

        assert(op->m_index <= WOORT_UINT24_MAX_VAL);
        int16_t r1, r2;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r1) ||
            !_load_to_s16(blk, op->m_src[1], -127, &r2))
            return false;
        const uint32_t slots = ((uint32_t)(uint16_t)r1 << 16) | (uint16_t)r2;
        return _emit_bc_ex32(blk, _woort_OpCode_STIDSTRUCTEXT(op->m_index), slots);
    }

    /* ============ 解包 ============ */
    case WOORT_IROP_KIND_UNPACKVEC:
    {
        (void)c;
        assert(op->m_src[0] != NULL);
        int16_t r;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        return _emit_bc(blk, _woort_OpCode_UNPACKVEC((uint8_t)op->m_count, r));
    }

    case WOORT_IROP_KIND_UNPACKVECX:
    {
        (void)c;
        assert(op->m_src[0] != NULL);
        int16_t r;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        return _emit_bc(blk, _woort_OpCode_UNPACKVECX((uint8_t)op->m_count, r));
    }

    case WOORT_IROP_KIND_UNPACKVECALL:
    {
        (void)c;
        assert(op->m_src[0] != NULL);
        assert(op->m_dst != NULL);
        int8_t vec_r;
        if (!_load_to_s8(blk, op->m_src[0], -128, &vec_r))
            return false;
        const int8_t dst_r = _get_store_s8(op->m_dst, -127);
        if (!_emit_bc(blk, _woort_OpCode_UNPACKVECALL((uint8_t)op->m_count, vec_r, dst_r)))
            return false;
        return _apply_store(blk, op->m_dst, dst_r);
    }

    case WOORT_IROP_KIND_UNPACKVECXALL:
    {
        (void)c;
        assert(op->m_src[0] != NULL);
        assert(op->m_dst != NULL);
        int8_t vec_r;
        if (!_load_to_s8(blk, op->m_src[0], -128, &vec_r))
            return false;
        const int8_t dst_r = _get_store_s8(op->m_dst, -127);
        if (!_emit_bc(blk, _woort_OpCode_UNPACKVECXALL((uint8_t)op->m_count, vec_r, dst_r)))
            return false;
        return _apply_store(blk, op->m_dst, dst_r);
    }

    /* ============ 结构体字段推栈 ============ */
    case WOORT_IROP_KIND_PUSHIDSTRUCT:
    {
        (void)c;
        int16_t r;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        assert(op->m_index <= WOORT_UINT8_MAX_VAL);
        return _emit_bc(blk, _woort_OpCode_PUSHIDSTRUCT((uint8_t)op->m_index, r));
    }

    case WOORT_IROP_KIND_PUSHIDSTBOXI:
    {
        (void)c;
        int16_t r;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        assert(op->m_index <= WOORT_UINT8_MAX_VAL);
        return _emit_bc(blk, _woort_OpCode_PUSHIDSTBOXI((uint8_t)op->m_index, r));
    }
    case WOORT_IROP_KIND_PUSHIDSTBOXR:
    {
        (void)c;
        int16_t r;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        assert(op->m_index <= WOORT_UINT8_MAX_VAL);
        return _emit_bc(blk, _woort_OpCode_PUSHIDSTBOXR((uint8_t)op->m_index, r));
    }
    case WOORT_IROP_KIND_PUSHIDSTBOXB:
    {
        (void)c;
        int16_t r;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        assert(op->m_index <= WOORT_UINT8_MAX_VAL);
        return _emit_bc(blk, _woort_OpCode_PUSHIDSTBOXB((uint8_t)op->m_index, r));
    }

    /* ============ 返回 ============ */
    case WOORT_IROP_KIND_RET:
    {
        (void)c;
        assert(op->m_src[0] != NULL);

        int16_t r;

        /* 常量直连优化：直接发 RETVC，跳过 LOAD + RETVS */
        if (op->m_src[0]->m_is_const_direct)
        {
            uint32_t cidx = op->m_src[0]->m_const_idx;
            if (cidx <= WOORT_UINT24_MAX_VAL)
                return _emit_bc(blk, _woort_OpCode_RETVC(cidx));

            /*
             * 超出 24-bit 范围，回退到 RETVS。
             * 注意：Phase 3b 对 RET 类指令做了 cidx <= U24 的门控，
             * 正常不会走到此处，保留作为防御性回退。
             */
            if (!_emit_bc_ex32(blk, _woort_OpCode_LOADEX(-128), cidx))
                return false;

            r = -128;
        }
        else if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        return _emit_bc(blk, _woort_OpCode_RETVS(r));
    }

    case WOORT_IROP_KIND_RET_VOID:
    {
        (void)c;
        return _emit_bc(blk, _woort_OpCode_RET());
    }

    /* ============ 原子操作 ============ */
    case WOORT_IROP_KIND_ASTORE:
    {
        assert(op->m_src[0] != NULL);
        const uint32_t storage = op->m_static_index + c->m_constant_alloc_count;

        int16_t r;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        return _emit_bc_ex32(blk, _woort_OpCode_ASTORE(r), storage);
    }

    case WOORT_IROP_KIND_ALOAD:
    {
        assert(op->m_dst != NULL);
        const uint32_t storage = op->m_static_index + c->m_constant_alloc_count;

        const int16_t w = _get_store_s16(op->m_dst, -128);
        if (!_emit_bc_ex32(blk, _woort_OpCode_ALOAD(w), storage))
            return false;
        return _apply_store(blk, op->m_dst, w);
    }

    case WOORT_IROP_KIND_CAS:
    {
        assert(op->m_src[0] != NULL && op->m_dst != NULL);
        const uint32_t storage = op->m_static_index + c->m_constant_alloc_count;

        /*
         * VM: desired = SB[A8] (read), expected = SB[BC16] (read+write)
         * IR: m_src[0] = desired, m_dst = expected
         */
        int8_t desired;
        if (!_load_to_s8(blk, op->m_src[0], -128, &desired))
            return false;
        int16_t expected;
        if (!_load_to_s16(blk, op->m_dst, -127, &expected))
            return false;
        if (!_emit_bc_ex32(blk, _woort_OpCode_CAS(desired, expected), storage))
            return false;
        return _apply_store(blk, op->m_dst, expected);
    }

    /* ============ PACKARG ============ */
    case WOORT_IROP_KIND_PACKARG:
    {
        assert(op->m_dst != NULL);
        const int16_t w16 = _get_store_s16(op->m_dst, -128);
        if (!_emit_bc(blk, _woort_OpCode_PACKARG((uint16_t)op->m_packarg_count, (uint16_t)w16)))
            return false;
        return _apply_store(blk, op->m_dst, w16);
    }

    /* ============ 跳转指令：发射占位符 + 记录 patch ============ */
    case WOORT_IROP_KIND_JMP:
    {
        _woort_JumpPatch_t patch;
        patch.m_block_idx = block_idx;
        patch.m_bc_idx = (uint32_t)_woort_vector_size(&blk->m_bytecodes);
        patch.m_target = op->m_jump_target;
        patch.m_kind = WOORT_IROP_KIND_JMP;
        patch.m_src0_off = 0;
        patch.m_src1_off = 0;

        if (!_emit_bc(blk, _woort_OpCode_JFWD(0)))
            return false;
        return _woort_vector_push_back(jump_patches, 1, &patch);
    }

    case WOORT_IROP_KIND_JCC:
    {
        assert(op->m_src[0] != NULL);
        int8_t cond;
        if (!_load_to_s8(blk, op->m_src[0], -126, &cond))
            return false;

        _woort_JumpPatch_t patch;
        patch.m_block_idx = block_idx;
        patch.m_bc_idx = (uint32_t)_woort_vector_size(&blk->m_bytecodes);
        patch.m_target = op->m_jump_target;
        patch.m_kind = WOORT_IROP_KIND_JCC;
        patch.m_src0_off = cond;
        patch.m_src1_off = 0;

        if (!_emit_bc(blk, _woort_OpCode_JFWDNZ(cond, 0)))
            return false;
        return _woort_vector_push_back(jump_patches, 1, &patch);
    }

    case WOORT_IROP_KIND_JCCZ:
    {
        assert(op->m_src[0] != NULL);
        int8_t cond;
        if (!_load_to_s8(blk, op->m_src[0], -126, &cond))
            return false;

        _woort_JumpPatch_t patch;
        patch.m_block_idx = block_idx;
        patch.m_bc_idx = (uint32_t)_woort_vector_size(&blk->m_bytecodes);
        patch.m_target = op->m_jump_target;
        patch.m_kind = WOORT_IROP_KIND_JCCZ;
        patch.m_src0_off = cond;
        patch.m_src1_off = 0;

        if (!_emit_bc(blk, _woort_OpCode_JFWDZ(cond, 0)))
            return false;
        return _woort_vector_push_back(jump_patches, 1, &patch);
    }

    case WOORT_IROP_KIND_JCC_LT:
    case WOORT_IROP_KIND_JCC_LE:
    case WOORT_IROP_KIND_JCC_EQ:
    case WOORT_IROP_KIND_JCC_GT:
    case WOORT_IROP_KIND_JCC_GE:
    case WOORT_IROP_KIND_JCC_NE:
    {
        assert(op->m_src[0] != NULL && op->m_src[1] != NULL);

        int8_t a, b_val;
        woort_IROpKind_t emit_kind = op->m_op;

        /*
         * GT 和 GE 通过交换操作数转换为 LT 和 LE
         */
        if (op->m_op == WOORT_IROP_KIND_JCC_GT)
        {
            if (!_load_to_s8(blk, op->m_src[1], -126, &a))
                return false;
            if (!_load_to_s8(blk, op->m_src[0], -127, &b_val))
                return false;
            emit_kind = WOORT_IROP_KIND_JCC_LT;
        }
        else if (op->m_op == WOORT_IROP_KIND_JCC_GE)
        {
            if (!_load_to_s8(blk, op->m_src[1], -126, &a))
                return false;
            if (!_load_to_s8(blk, op->m_src[0], -127, &b_val))
                return false;
            emit_kind = WOORT_IROP_KIND_JCC_LE;
        }
        else
        {
            if (!_load_to_s8(blk, op->m_src[0], -126, &a))
                return false;
            if (!_load_to_s8(blk, op->m_src[1], -127, &b_val))
                return false;
        }

        _woort_JumpPatch_t patch;
        patch.m_block_idx = block_idx;
        patch.m_bc_idx = (uint32_t)_woort_vector_size(&blk->m_bytecodes);
        patch.m_target = op->m_jump_target;
        patch.m_kind = emit_kind;
        patch.m_src0_off = a;
        patch.m_src1_off = b_val;

        woort_Bytecode placeholder;
        switch (emit_kind)
        {
        case WOORT_IROP_KIND_JCC_LT:
            placeholder = _woort_OpCode_JFWDLT(a, b_val, 0);
            break;
        case WOORT_IROP_KIND_JCC_LE:
            placeholder = _woort_OpCode_JFWDEL(a, b_val, 0);
            break;
        case WOORT_IROP_KIND_JCC_EQ:
            placeholder = _woort_OpCode_JFWDEQ(a, b_val, 0);
            break;
        case WOORT_IROP_KIND_JCC_NE:
            placeholder = _woort_OpCode_JFWDNEQ(a, b_val, 0);
            break;
        default:
            assert(false && "Unreachable");
            placeholder = 0;
            break;
        }

        if (!_emit_bc(blk, placeholder))
            return false;
        return _woort_vector_push_back(jump_patches, 1, &patch);
    }

    /* ============ JIFINITED (一次性初始化守卫) ============ */
    case WOORT_IROP_KIND_JIFINITED:
    {
        _woort_JumpPatch_t patch;
        patch.m_block_idx = block_idx;
        patch.m_bc_idx = (uint32_t)_woort_vector_size(&blk->m_bytecodes);
        patch.m_target = op->m_jump_target;
        patch.m_kind = WOORT_IROP_KIND_JIFINITED;
        patch.m_src0_off = 0;
        patch.m_src1_off = 0;

        const uint32_t storage = op->m_jifinited_static + c->m_constant_alloc_count;

        if (!_emit_bc_ex32(blk, _woort_OpCode_JIFINITED(0), storage))
            return false;
        return _woort_vector_push_back(jump_patches, 1, &patch);
    }

    /* ============ 陷阱/Panic ============ */
    case WOORT_IROP_KIND_DEBUGTRAP:
    {
        (void)c;
        return _emit_bc(blk, _woort_OpCode_DEBUGTRAP());
    }

    case WOORT_IROP_KIND_PANIC:
    {
        assert(op->m_src[0] != NULL);

        if (op->m_src[0]->m_is_const_direct)
        {
            uint32_t cidx = op->m_src[0]->m_const_idx;
            if (cidx <= WOORT_UINT24_MAX_VAL)
                return _emit_bc(blk, _woort_OpCode_PANICC(cidx));

            /*
             * Phase 3b 对 PANIC 类指令做了 cidx <= U24 的门控，
             * const_direct 且超范围的情况不会出现；若防御性地走到
             * 此处，则落入下方常规 PANICS 路径。
             */
        }

        int16_t r;
        if (!_load_to_s16(blk, op->m_src[0], -128, &r))
            return false;
        return _emit_bc(blk, _woort_OpCode_PANICS(r));
    }

    default:
        assert(false && "Unknown or unhandled IROp kind");
        return false;
    }
}

/* ========================================================================
 * 单个函数的字节码发射
 * ======================================================================== */

/*
 * debug_offsets 非空时（函数要出变量位置表）记下每条 LIR 指令发射之前的字节码偏移（相对第一个 block，
 * 与这里记的源码映射偏移同一坐标系），指令表末尾再多一格：函数结束的位置。不发字节码的指令
 * （LABEL、EMPTY）等于下一条指令的偏移。
 */
WOORT_NODISCARD static bool _emit_function(
    woort_IRFunction* f,
    const woort_IRCompiler* c,
    size_t stack_space,
    woort_Vector_t* jump_patches,
    woort_Vector_t* source_map_entries,
    /* OPTIONAL */ uint32_t* debug_offsets)
{
    const uint32_t block_count = (uint32_t)_woort_vector_size(&f->m_blocks);
    woort_IROp_t* instructions = (woort_IROp_t*)f->m_instructions.m_data;

    /* 上一条 IR 指令的 srcloc_index，用于检测边界变化 */
    uint32_t last_srcloc_index = WOORT_SRCLOC_INVALID_INDEX;

    /* 累积偏移：之前所有 block 的字节码总数。
     * 用于 O(1) 计算当前指令的全局字节码偏移，避免每条指令重新求和。 */
    uint32_t prev_blocks_offset = 0;

    for (uint32_t bi = 0; bi < block_count; ++bi)
    {
        woort_IRBlock_t* blk = (woort_IRBlock_t*)_woort_vector_at(&f->m_blocks, bi);

        /*
         * 发射 block 的常量加载（m_const_loads）
         */
        if (_woort_vector_size(&blk->m_const_loads) > 0)
        {
            const size_t load_count = _woort_vector_size(&blk->m_const_loads);
            for (size_t li = 0; li < load_count; ++li)
            {
                const woort_ConstLoadInfo_t* info =
                    (const woort_ConstLoadInfo_t*)_woort_vector_at(
                        &blk->m_const_loads, li);

                if (!_emit_const_load(blk, info->m_stack_offset, info->m_const_index))
                    return false;
            }
        }

        /*
         * 发射 block 的指令 [m_begin, m_end)
         */
        for (uint32_t ii = blk->m_begin; ii < blk->m_end; ++ii)
        {
            woort_IROp_t* op = &instructions[ii];

            if (debug_offsets != NULL)
                debug_offsets[ii] = prev_blocks_offset + (uint32_t)_woort_vector_size(&blk->m_bytecodes);

            /* 跳过 LABEL 伪指令 */
            if (op->m_op == WOORT_IROP_KIND_LABEL)
            {
                continue;
            }

            /*
             * 源码映射边界检测：当 srcloc_index 发生变化时，
             * 记录当前字节码偏移作为新源码位置的起始点。
             */
            if (op->m_srcloc_index != last_srcloc_index &&
                op->m_srcloc_index != WOORT_SRCLOC_INVALID_INDEX)
            {
                /* 当前全局字节码偏移：
                 * = 之前所有 block 的字节码数(prev_blocks_offset)
                 *   + 当前 block 已发射的字节码数 */
                const uint32_t current_offset =
                    prev_blocks_offset + (uint32_t)_woort_vector_size(&blk->m_bytecodes);

                const woort_SourceLocation* loc =
                    (const woort_SourceLocation*)_woort_vector_at(
                        &f->m_source_locations, op->m_srcloc_index);

                woort_SourceMapEntry_t entry;
                entry.m_bytecode_offset = current_offset;
                entry.m_location = *loc;

                /* 忽略 push_back 失败 —— 映射表丢失不影响正确性 */
                (void)_woort_vector_push_back(source_map_entries, 1, &entry);
            }
            last_srcloc_index = op->m_srcloc_index;

            if (!_emit_op(blk, op, c, jump_patches, bi))
                return false;
        }

        prev_blocks_offset += (uint32_t)_woort_vector_size(&blk->m_bytecodes);
    }

    /* 函数结束的位置 */
    if (debug_offsets != NULL)
        debug_offsets[_woort_vector_size(&f->m_instructions)] = prev_blocks_offset;

    return true;
}

/* ========================================================================
 * 跳转修正
 * ======================================================================== */

WOORT_NODISCARD static bool _patch_jumps(
    woort_IRFunction* f,
    woort_Vector_t* jump_patches,
    size_t stack_space,
    woort_Vector_t* insertions)
{
    const uint32_t block_count = (uint32_t)_woort_vector_size(&f->m_blocks);

    if (_woort_vector_size(jump_patches) == 0)
        return true;

    /*
     * 分配块起始偏移数组
     */
    uint32_t* block_starts = (uint32_t*)malloc(sizeof(uint32_t) * block_count);
    if (block_starts == NULL)
        return false;

    bool need_recalc = true;
    while (need_recalc)
    {
        need_recalc = false;

        /* 计算每个块的起始偏移 */

        /*
         * 偏移 1 为函数入口的 PUSHRCHK 占位（单指令编码，若存在），
         * 加上捕获区重定位序言的长度（若有）。序言与 PUSHRCHK 一样
         * 位于所有 block 之外，后向跳转不会落到它们之上。
         */
        uint32_t offset = (stack_space > 0 ? 1u : 0u) +
            _woort_captured_relocate_count(f->m_captured_count);

        for (uint32_t bi = 0; bi < block_count; ++bi)
        {
            block_starts[bi] = (uint32_t)f->m_code_offset + offset;

            woort_IRBlock_t* blk = (woort_IRBlock_t*)_woort_vector_at(&f->m_blocks, bi);
            offset += (uint32_t)_woort_vector_size(&blk->m_bytecodes);
        }

        /* 修正每条跳转指令 */
        for (size_t pi = 0; pi < _woort_vector_size(jump_patches); ++pi)
        {
            _woort_JumpPatch_t* patch = (_woort_JumpPatch_t*)_woort_vector_at(jump_patches, pi);
            woort_IRBlock_t* src_blk = (woort_IRBlock_t*)_woort_vector_at(&f->m_blocks, patch->m_block_idx);

            assert(patch->m_target->m_bound);
            const uint32_t target_block_idx = patch->m_target->m_block_index;
            const uint32_t target_addr = block_starts[target_block_idx];
            const uint32_t source_addr = block_starts[patch->m_block_idx] + patch->m_bc_idx;

            woort_Bytecode* bc_ptr =
                (woort_Bytecode*)_woort_vector_at(&src_blk->m_bytecodes, patch->m_bc_idx);

            if (patch->m_kind == WOORT_IROP_KIND_JMP)
            {
                /* 无条件跳转：绝对地址 */
                assert(target_addr <= WOORT_UINT26_MAX_VAL);
                if (target_addr <= source_addr)
                    *bc_ptr = _woort_OpCode_JBCK(target_addr);
                else
                    *bc_ptr = _woort_OpCode_JFWD(target_addr);
            }
            else if (patch->m_kind == WOORT_IROP_KIND_JIFINITED)
            {
                /* JIFINITED：绝对地址（2 字指令，bc_ptr 指向第一字） */
                assert(target_addr <= WOORT_UINT26_MAX_VAL);
                *bc_ptr = _woort_OpCode_JIFINITED(target_addr);
            }
            else if (patch->m_kind == WOORT_IROP_KIND_JCC ||
                patch->m_kind == WOORT_IROP_KIND_JCCZ)
            {
                /* 条件跳转 NZ/Z: 相对偏移 U16 */
                bool is_forward = (target_addr >= source_addr);
                uint32_t rel_offset = is_forward
                    ? (target_addr - source_addr)
                    : (source_addr - target_addr);

                if (rel_offset > UINT16_MAX)
                {
                    /*
                     * 偏移溢出：展开为反转条件跳过 + 无条件跳转
                     * 反转条件: NZ <-> Z
                     */
                    uint32_t inv_m2 = (patch->m_kind == WOORT_IROP_KIND_JCC) ? 1u : 0u;
                    *bc_ptr = _woort_OpcodeFormal_OP6_M2_A8_BC16_cons(
                        WOORT_OPCODE_JFWDCND, inv_m2, (uint8_t)(int8_t)patch->m_src0_off, 2);

                    /* 在 bc_idx + 1 处插入无条件跳转 */
                    woort_Bytecode uncond = _woort_OpCode_JFWD(0);
                    size_t insert_pos = patch->m_bc_idx + 1;

                    /* 扩容并后移 */
                    woort_Bytecode placeholder = 0;
                    if (!_woort_vector_push_back(&src_blk->m_bytecodes, 1, &placeholder))
                    {
                        free(block_starts);
                        return false;
                    }
                    woort_Bytecode* data = (woort_Bytecode*)src_blk->m_bytecodes.m_data;
                    size_t total = _woort_vector_size(&src_blk->m_bytecodes);
                    for (size_t j = total - 1; j > insert_pos; --j)
                        data[j] = data[j - 1];
                    data[insert_pos] = uncond;

                    /* 记录插入事件，用于后续修正 source_map 偏移 */
                    {
                        _woort_InsertionEvent_t ev;
                        ev.m_block_idx = patch->m_block_idx;
                        ev.m_insert_pos = (uint32_t)insert_pos;
                        (void)_woort_vector_push_back(insertions, 1, &ev);
                    }

                    /* 更新同 block 中后续 patch 的索引 */
                    for (size_t j = 0; j < _woort_vector_size(jump_patches); ++j)
                    {
                        _woort_JumpPatch_t* other = (_woort_JumpPatch_t*)_woort_vector_at(jump_patches, j);
                        if (other->m_block_idx == patch->m_block_idx &&
                            other->m_bc_idx > patch->m_bc_idx &&
                            other != patch)
                        {
                            other->m_bc_idx++;
                        }
                    }

                    patch->m_bc_idx = (uint32_t)insert_pos;
                    patch->m_kind = WOORT_IROP_KIND_JMP;
                    need_recalc = true;
                    break;
                }
                else
                {
                    if (is_forward)
                    {
                        if (patch->m_kind == WOORT_IROP_KIND_JCC)
                            *bc_ptr = _woort_OpCode_JFWDNZ((int8_t)patch->m_src0_off, (uint16_t)rel_offset);
                        else
                            *bc_ptr = _woort_OpCode_JFWDZ((int8_t)patch->m_src0_off, (uint16_t)rel_offset);
                    }
                    else
                    {
                        if (patch->m_kind == WOORT_IROP_KIND_JCC)
                            *bc_ptr = _woort_OpCode_JBCKNZ((int8_t)patch->m_src0_off, (uint16_t)rel_offset);
                        else
                            *bc_ptr = _woort_OpCode_JBCKZ((int8_t)patch->m_src0_off, (uint16_t)rel_offset);
                    }
                }
            }
            else
            {
                /*
                 * 比较跳转 LT/LE/EQ/NE: 相对偏移 U8
                 */
                bool is_forward = (target_addr >= source_addr);
                uint32_t rel_offset = is_forward
                    ? (target_addr - source_addr)
                    : (source_addr - target_addr);

                if (rel_offset > UINT8_MAX)
                {
                    /*
                     * 偏移溢出：反转条件 + 无条件跳转
                     * LT <-> GE, LE <-> GT, EQ <-> NE
                     */
                    woort_Bytecode inv_code;
                    int8_t a_s8 = (int8_t)patch->m_src0_off;
                    int8_t b_s8 = (int8_t)patch->m_src1_off;

                    switch (patch->m_kind)
                    {
                    case WOORT_IROP_KIND_JCC_LT:
                        inv_code = _woort_OpCode_JFWDEG(a_s8, b_s8, 2);
                        break;
                    case WOORT_IROP_KIND_JCC_LE:
                        inv_code = _woort_OpCode_JFWDGT(a_s8, b_s8, 2);
                        break;
                    case WOORT_IROP_KIND_JCC_EQ:
                        inv_code = _woort_OpCode_JFWDNEQ(a_s8, b_s8, 2);
                        break;
                    case WOORT_IROP_KIND_JCC_NE:
                        inv_code = _woort_OpCode_JFWDEQ(a_s8, b_s8, 2);
                        break;
                    default:
                        assert(false && "Unreachable comparison kind");
                        inv_code = 0;
                        break;
                    }

                    *bc_ptr = inv_code;

                    /* 插入无条件跳转 */
                    woort_Bytecode uncond = _woort_OpCode_JFWD(0);
                    size_t insert_pos = patch->m_bc_idx + 1;

                    woort_Bytecode placeholder = 0;
                    if (!_woort_vector_push_back(&src_blk->m_bytecodes, 1, &placeholder))
                    {
                        free(block_starts);
                        return false;
                    }
                    woort_Bytecode* data = (woort_Bytecode*)src_blk->m_bytecodes.m_data;
                    size_t total = _woort_vector_size(&src_blk->m_bytecodes);
                    for (size_t j = total - 1; j > insert_pos; --j)
                        data[j] = data[j - 1];
                    data[insert_pos] = uncond;

                    /* 记录插入事件，用于后续修正 source_map 偏移 */
                    {
                        _woort_InsertionEvent_t ev;
                        ev.m_block_idx = patch->m_block_idx;
                        ev.m_insert_pos = (uint32_t)insert_pos;
                        (void)_woort_vector_push_back(insertions, 1, &ev);
                    }

                    for (size_t j = 0; j < _woort_vector_size(jump_patches); ++j)
                    {
                        _woort_JumpPatch_t* other = (_woort_JumpPatch_t*)_woort_vector_at(jump_patches, j);
                        if (other->m_block_idx == patch->m_block_idx &&
                            other->m_bc_idx > patch->m_bc_idx &&
                            other != patch)
                        {
                            other->m_bc_idx++;
                        }
                    }

                    patch->m_bc_idx = (uint32_t)insert_pos;
                    patch->m_kind = WOORT_IROP_KIND_JMP;
                    need_recalc = true;
                    break;
                }
                else
                {
                    int8_t a_s8 = (int8_t)patch->m_src0_off;
                    int8_t b_s8 = (int8_t)patch->m_src1_off;
                    uint8_t off8 = (uint8_t)rel_offset;

                    if (is_forward)
                    {
                        switch (patch->m_kind)
                        {
                        case WOORT_IROP_KIND_JCC_LT:
                            *bc_ptr = _woort_OpCode_JFWDLT(a_s8, b_s8, off8);
                            break;
                        case WOORT_IROP_KIND_JCC_LE:
                            *bc_ptr = _woort_OpCode_JFWDEL(a_s8, b_s8, off8);
                            break;
                        case WOORT_IROP_KIND_JCC_EQ:
                            *bc_ptr = _woort_OpCode_JFWDEQ(a_s8, b_s8, off8);
                            break;
                        case WOORT_IROP_KIND_JCC_NE:
                            *bc_ptr = _woort_OpCode_JFWDNEQ(a_s8, b_s8, off8);
                            break;
                        default:
                            assert(false && "Unreachable");
                            break;
                        }
                    }
                    else
                    {
                        switch (patch->m_kind)
                        {
                        case WOORT_IROP_KIND_JCC_LT:
                            *bc_ptr = _woort_OpCode_JBCKLT(a_s8, b_s8, off8);
                            break;
                        case WOORT_IROP_KIND_JCC_LE:
                            *bc_ptr = _woort_OpCode_JBCKEL(a_s8, b_s8, off8);
                            break;
                        case WOORT_IROP_KIND_JCC_EQ:
                            *bc_ptr = _woort_OpCode_JBCKEQ(a_s8, b_s8, off8);
                            break;
                        case WOORT_IROP_KIND_JCC_NE:
                            *bc_ptr = _woort_OpCode_JBCKNEQ(a_s8, b_s8, off8);
                            break;
                        default:
                            assert(false && "Unreachable");
                            break;
                        }
                    }
                }
            }
        }
    }

    free(block_starts);
    return true;
}

/* ========================================================================
 * Source Map 偏移修正
 * ======================================================================== */

/*
 * 把 _emit_function 记下的旧偏移（相对第一个 block）换成跳转展开之后的偏移：加上跳转溢出展开插进来的字节码，
 * 再加上 PUSHRCHK 占位（若有）与捕获区重定位序言长度（若有），结果相对于函数起始位置（f->m_code_offset）。
 * 内存不足时返回 false，偏移保持原样。
 */
WOORT_NODISCARD static bool _fixup_bytecode_offsets(
    const woort_IRFunction* f,
    uint32_t* offsets,
    size_t count,
    const uint32_t* old_block_sizes,
    const woort_Vector_t* insertions,
    size_t stack_space)
{
    if (count == 0)
        return true;

    const uint32_t block_count = (uint32_t)_woort_vector_size(&f->m_blocks);
    const uint32_t prologue = (stack_space > 0 ? 1u : 0u) +
        _woort_captured_relocate_count(f->m_captured_count);

    if (block_count == 0)
    {
        for (size_t k = 0; k < count; ++k)
            offsets[k] = prologue;
        return true;
    }

    /* 各 block 旧大小的累积和：把旧偏移映射回 (block_index, local_offset)；新大小的累积和用来重新累加 */
    uint32_t* const cum_old = (uint32_t*)malloc(sizeof(uint32_t) * block_count * 2);
    if (cum_old == NULL)
        return false;

    uint32_t* const cum_new = cum_old + block_count;

    {
        uint32_t sum_old = 0;
        uint32_t sum_new = 0;
        for (uint32_t bi = 0; bi < block_count; ++bi)
        {
            const woort_IRBlock_t* const blk =
                (const woort_IRBlock_t*)_woort_vector_at(&f->m_blocks, bi);

            sum_old += old_block_sizes[bi];
            cum_old[bi] = sum_old;
            sum_new += (uint32_t)_woort_vector_size(&blk->m_bytecodes);
            cum_new[bi] = sum_new;
        }
    }

    for (size_t k = 0; k < count; ++k)
    {
        const uint32_t old_offset = offsets[k];

        /* 旧偏移所在的 block：累积和第一个大于它的块；函数末尾落在最后一块 */
        uint32_t lo = 0;
        uint32_t hi = block_count;
        while (lo < hi)
        {
            const uint32_t mid = lo + (hi - lo) / 2;
            if (old_offset < cum_old[mid])
                hi = mid;
            else
                lo = mid + 1;
        }

        const uint32_t bi = lo < block_count ? lo : block_count - 1;
        const uint32_t local_offset = old_offset - (bi != 0 ? cum_old[bi - 1] : 0);

        /*
         * 统计该 block 中在 local_offset 之前发生的插入次数。
         *
         * 插入事件按时间顺序记录，m_insert_pos 是当时坐标
         * （已包含先前插入的偏移）。转换回原始坐标：
         *   original_pos = m_insert_pos - prior_insertions_in_same_block
         *
         * 若 original_pos <= local_offset，则该插入在此条目之前，
         * 条目的局部偏移需要 +1。
         */
        uint32_t prior_in_block = 0;
        uint32_t shift = 0;
        for (size_t ii = 0; ii < _woort_vector_size(insertions); ++ii)
        {
            const _woort_InsertionEvent_t* ev =
                (_woort_InsertionEvent_t*)_woort_vector_at(insertions, ii);
            if (ev->m_block_idx == bi)
            {
                uint32_t original_pos = ev->m_insert_pos - prior_in_block;
                if (original_pos <= local_offset)
                    ++shift;
                ++prior_in_block;
            }
        }

        /* 新偏移 = 前面所有 block 的新大小之和 + 调整后的局部偏移 + PUSHRCHK 占位与序言 */
        offsets[k] = prologue + (bi != 0 ? cum_new[bi - 1] : 0) + local_offset + shift;
    }

    free(cum_old);
    return true;
}

 /*
  * _emit_function 在发射字节码时记录了 source_map_entries，
  * 但 _patch_jumps 可能插入额外字节码（跳转溢出展开），
  * 导致已记录的偏移量发生偏差。此函数根据插入事件修正偏移。
  *
  * 同时将 PUSHRCHK 的 1 槽偏移计入（若有），使条目偏移
  * 相对于函数起始位置（f->m_code_offset）而非第一个 block。
 */
static void _fixup_source_map_offsets(
    woort_IRFunction* f,
    woort_Vector_t* source_map_entries,
    const uint32_t* old_block_sizes,
    const woort_Vector_t* insertions,
    size_t stack_space)
{
    const size_t count = _woort_vector_size(source_map_entries);
    if (count == 0)
        return;

    /* 条目的偏移在结构体里不连续：取出来一起修正，再放回去 */
    uint32_t* offsets = (uint32_t*)malloc(sizeof(uint32_t) * count);
    if (offsets == NULL)
        return; /* OOM，偏移修正失败不影响正确性，仅映射精度下降 */

    for (size_t ei = 0; ei < count; ++ei)
    {
        const woort_SourceMapEntry_t* const entry =
            (const woort_SourceMapEntry_t*)_woort_vector_at(source_map_entries, ei);
        offsets[ei] = entry->m_bytecode_offset;
    }

    /* OOM 同上 */
    (void)_fixup_bytecode_offsets(f, offsets, count, old_block_sizes, insertions, stack_space);

    for (size_t ei = 0; ei < count; ++ei)
    {
        woort_SourceMapEntry_t* const entry =
            (woort_SourceMapEntry_t*)_woort_vector_at(source_map_entries, ei);
        entry->m_bytecode_offset = offsets[ei];
    }

    free(offsets);
}

/*
 * 变量位置表（woort_IRFunction::m_var_locations）的两端由 LIR 指令下标换成字节码偏移（相对函数起点），
 * 栈槽偏移换成运行期的实际偏移。分析是一个块一个块地出区间的，同一个变量在这里被切成好几段：
 * 接起来的同名同位置的段并成一条，不发字节码的指令（LABEL、EMPTY）夹在中间的也算接上。最后按名字排序。
 * 只有名字的条目（两头都是 0，整个函数里都没有它的位置）原样留着。
 * 拿不到偏移（内存不足）时位置表作废：偏移不可靠的区间会让人读错值，宁可不给。
 */
WOORT_NODISCARD static int _compare_var_locations(const void* a, const void* b)
{
    const woort_VarLocation_t* const lhs = (const woort_VarLocation_t*)a;
    const woort_VarLocation_t* const rhs = (const woort_VarLocation_t*)b;

    int order = strcmp(lhs->m_name, rhs->m_name);
    if (order != 0)
        return order;

    if (lhs->m_is_constant != rhs->m_is_constant)
        return lhs->m_is_constant ? -1 : 1;

    const uint32_t lhs_where = lhs->m_is_constant ? lhs->m_const_index : (uint32_t)lhs->m_stack_offset;
    const uint32_t rhs_where = rhs->m_is_constant ? rhs->m_const_index : (uint32_t)rhs->m_stack_offset;
    if (lhs_where != rhs_where)
        return lhs_where < rhs_where ? -1 : 1;

    if (lhs->m_begin != rhs->m_begin)
        return lhs->m_begin < rhs->m_begin ? -1 : 1;

    return 0;
}

WOORT_NODISCARD static bool _same_var_location(
    const woort_VarLocation_t* lhs,
    const woort_VarLocation_t* rhs)
{
    return lhs->m_name == rhs->m_name
        && lhs->m_is_constant == rhs->m_is_constant
        && lhs->m_const_index == rhs->m_const_index
        && lhs->m_stack_offset == rhs->m_stack_offset;
}

static void _resolve_var_locations(
    woort_IRFunction* f,
    const uint32_t* debug_offsets,
    const uint32_t* old_block_sizes,
    const woort_Vector_t* insertions,
    size_t stack_space)
{
    const size_t count = _woort_vector_size(&f->m_var_locations);
    if (count == 0)
        return;

    uint32_t* offsets = (uint32_t*)malloc(sizeof(uint32_t) * count * 2);
    if (offsets == NULL)
    {
        _woort_vector_clear(&f->m_var_locations);
        return;
    }

    for (size_t k = 0; k < count; ++k)
    {
        const woort_VarLocation_t* const location =
            (const woort_VarLocation_t*)_woort_vector_at(&f->m_var_locations, k);
        offsets[k * 2] = debug_offsets[location->m_begin];
        offsets[k * 2 + 1] = debug_offsets[location->m_end];
    }

    if (!_fixup_bytecode_offsets(f, offsets, count * 2, old_block_sizes, insertions, stack_space))
    {
        _woort_vector_clear(&f->m_var_locations);
        free(offsets);
        return;
    }

    size_t kept = 0;

    for (size_t k = 0; k < count; ++k)
    {
        const woort_VarLocation_t* const source =
            (const woort_VarLocation_t*)_woort_vector_at(&f->m_var_locations, k);

        /* 调用方填好的参数槽在序言执行之前就已经在了：这样的区间从函数的第一条指令（序言）起 */
        const uint32_t begin = source->m_from_entry ? 0 : offsets[k * 2];
        const uint32_t end = offsets[k * 2 + 1];

        /* 整条挪到前面：名字与位置也要跟着走，不能只写两端 */
        woort_VarLocation_t location = *source;

        if (!location.m_is_constant)
            location.m_stack_offset = _woort_IR_fact_offset(location.m_stack_offset);

        if (location.m_end == 0)
        {
            /* 只有名字的条目（整个函数里都没有它的位置）：两头都是 0，照原样留着 */
            location.m_begin = 0;
        }
        else
        {
            /* 这一段里没有可停的指令 */
            if (begin >= end)
                continue;

            location.m_begin = begin;
            location.m_end = end;
        }

        /* 标记只管到这里 */
        location.m_from_entry = false;

        *(woort_VarLocation_t*)_woort_vector_at(&f->m_var_locations, kept) = location;
        ++kept;
    }

    for (size_t k = _woort_vector_size(&f->m_var_locations); k > kept; --k)
        (void)_woort_vector_pop_back(&f->m_var_locations);

    free(offsets);

    /* 同名同位置、首尾相接的区间并成一条 */
    qsort(f->m_var_locations.m_data, kept, sizeof(woort_VarLocation_t), &_compare_var_locations);

    size_t merged = 0;

    for (size_t k = 0; k < kept; ++k)
    {
        const woort_VarLocation_t* const location =
            (const woort_VarLocation_t*)_woort_vector_at(&f->m_var_locations, k);

        if (merged != 0)
        {
            woort_VarLocation_t* const previous =
                (woort_VarLocation_t*)_woort_vector_at(&f->m_var_locations, merged - 1);

            if (_same_var_location(previous, location) && previous->m_end >= location->m_begin)
            {
                if (location->m_end > previous->m_end)
                    previous->m_end = location->m_end;
                continue;
            }
        }

        *(woort_VarLocation_t*)_woort_vector_at(&f->m_var_locations, merged) = *location;
        ++merged;
    }

    for (size_t k = _woort_vector_size(&f->m_var_locations); k > merged; --k)
        (void)_woort_vector_pop_back(&f->m_var_locations);
}

/* ========================================================================
 * 单个函数的完整编译流程
 * ======================================================================== */

WOORT_NODISCARD static bool _compile_function(
    woort_IRFunction* f,
    woort_IRCompiler* c,
    woort_Vector_t* source_map_entries)
{
    /* 第 0 步：记录当前函数的起始偏移位置 */
    f->m_code_offset = _woort_vector_size(&c->m_committed_codes);

    /* 第 1 步：分析 + 栈槽分配 */
    size_t stack_space;
    if (!_woort_IRFunction_analyze_and_allocate(f, &stack_space))
        return false;

    /* 函数要出变量位置表：发射时记下每条指令的字节码偏移。拿不到就丢掉位置表，不影响正确性 */
    uint32_t* debug_offsets = NULL;
    if (f->m_debug_track != NULL)
        debug_offsets = (uint32_t*)malloc(
            (_woort_vector_size(&f->m_instructions) + 1) * sizeof(uint32_t));

    if (f->m_debug_track != NULL && debug_offsets == NULL)
        _woort_vector_clear(&f->m_var_locations);

    /* 第 2 步：发射字节码 */
    woort_Vector_t jump_patches;
    _woort_vector_init(&jump_patches, sizeof(_woort_JumpPatch_t));

    if (!_emit_function(f, c, stack_space, &jump_patches, source_map_entries, debug_offsets))
    {
        _woort_vector_deinit(&jump_patches);
        free(debug_offsets);
        return false;
    }

    /*
     * 保存 _patch_jumps 之前的各 block 字节码大小，
     * 用于后续将 source_map_entries 的旧偏移映射回 (block, local_offset)。
     */
    const uint32_t block_count = (uint32_t)_woort_vector_size(&f->m_blocks);
    uint32_t* old_block_sizes = (uint32_t*)malloc(sizeof(uint32_t) * block_count);
    if (old_block_sizes == NULL)
    {
        _woort_vector_deinit(&jump_patches);
        free(debug_offsets);
        return false;
    }
    for (uint32_t bi = 0; bi < block_count; ++bi)
    {
        woort_IRBlock_t* blk = (woort_IRBlock_t*)_woort_vector_at(&f->m_blocks, bi);
        old_block_sizes[bi] = (uint32_t)_woort_vector_size(&blk->m_bytecodes);
    }

    /* 第 3 步：跳转修正 */
    woort_Vector_t insertions;
    _woort_vector_init(&insertions, sizeof(_woort_InsertionEvent_t));

    if (!_patch_jumps(f, &jump_patches, stack_space, &insertions))
    {
        _woort_vector_deinit(&insertions);
        free(old_block_sizes);
        free(debug_offsets);
        _woort_vector_deinit(&jump_patches);
        return false;
    }

    _woort_vector_deinit(&jump_patches);

    /*
     * 第 3.5 步：修正 source_map_entries 的偏移量。
     * _patch_jumps 可能插入了额外字节码（跳转溢出展开），
     * 导致 _emit_function 阶段记录的偏移发生偏差。
     * _fixup_source_map_offsets 根据插入事件和 PUSHRCHK 占位修正偏移，
     * 修正后的偏移相对于函数起始位置（f->m_code_offset）。
     */
    _fixup_source_map_offsets(f, source_map_entries, old_block_sizes, &insertions, stack_space);

    /* 变量位置表的两端由 LIR 指令下标换成字节码偏移，同样算上跳转展开与 PUSHRCHK */
    if (debug_offsets != NULL)
        _resolve_var_locations(f, debug_offsets, old_block_sizes, &insertions, stack_space);

    free(debug_offsets);
    _woort_vector_deinit(&insertions);
    free(old_block_sizes);

    /* 第 4 步：将 block 字节码拼接到 compiler 的 m_committed_codes */

    /*
     * PUSHRCHK 预留在函数入口处单独发射，不放在任何 block 内，
     * 以避免后向跳转（如循环）错误地跳到 PUSHRCHK 指令上。
     * 将其放在所有 block 字节码之前，这样 block_starts[0] 指向
     * 第一个实际 IR 指令，后向跳转会跳过 PUSHRCHK。
     */
    if (stack_space > 0)
    {
        /*
         * stack_space 已含全部临时槽相关余量（统一由分析阶段
         * _phase3_stack_allocation 计入，此处直接使用，不再重复判断）：
         * - captured_count + max_slots 越过 -126 边界时 +3（深槽经
         *   _woort_IR_fact_offset 平移后的落位余量）；
         * - captured_count >= 127 时捕获区重定位尾接区（reserve >= 3，
         *   见下方序言发射）；
         * - param_count >= 126 时 a8 临时槽窗口 -126..-128 的帧底预留。
         */
        assert(stack_space <= WOORT_UINT24_MAX_VAL);

        woort_Bytecode bc = _woort_OpCode_PUSHRCHK((uint32_t)stack_space);
        if (!_woort_vector_push_back(&c->m_committed_codes, 1, &bc))
            return false;

        /*
         * PUSHRCHK 位于函数入口偏移 0，为其补充 source_map 条目。
         * 使用函数首条 IR 指令的源码位置作为 PUSHRCHK 的位置信息。
         */
        if (_woort_vector_size(source_map_entries) > 0)
        {
            const woort_SourceMapEntry_t* first =
                (const woort_SourceMapEntry_t*)_woort_vector_at(source_map_entries, 0);

            woort_SourceMapEntry_t entry;
            entry.m_bytecode_offset = 0;
            entry.m_location = first->m_location;

            /* 忽略失败 —— 映射表丢失不影响正确性 */
            (void)_woort_vector_insert(source_map_entries, 0, &entry);
        }
    }

    /*
     * 捕获区重定位序言（captured_count > 126 时）：
     * 解包后的捕获值会覆盖 a8 临时槽窗口（fact -126/-127/-128），
     * 把落在窗口内的捕获值搬运到窗口下方的尾接区域（分析阶段
     * _remap_captured_window 已把引用这些值的 IRValue 重映射到新位置）。
     *
     * 与 PUSHRCHK 一致放在所有 block 之前：后向跳转（含跳回 block 0）
     * 不会重新执行 —— 重执行会搬运已被临时槽污染的数据。
     * captured_count >= 127 时 stack_space >= 3，PUSHRCHK 必已发射，
     * 尾接槽位于其预留区内。
     */
    {
        const uint32_t relocate_count =
            _woort_captured_relocate_count(f->m_captured_count);

        if (relocate_count > 0)
        {
            const int32_t tail_base =
                _woort_captured_relocate_tail_base(f->m_captured_count);

            for (uint32_t j = 0; j < relocate_count; ++j)
            {
                /* [SB + bc16(尾接槽)] = [SB + a8(窗口槽)] */
                const woort_Bytecode mv = _woort_OpCode_MOVST(
                    (int8_t)(-(126 + (int32_t)j)),
                    (int16_t)(tail_base - (int32_t)j));

                if (!_woort_vector_push_back(&c->m_committed_codes, 1, &mv))
                    return false;
            }
        }
    }

    for (uint32_t bi = 0; bi < block_count; ++bi)
    {
        woort_IRBlock_t* blk = (woort_IRBlock_t*)_woort_vector_at(&f->m_blocks, bi);
        if (_woort_vector_size(&blk->m_bytecodes) > 0)
        {
            if (!_woort_vector_push_back(
                &c->m_committed_codes,
                _woort_vector_size(&blk->m_bytecodes),
                blk->m_bytecodes.m_data))
                return false;
        }
    }

    f->m_code_length = _woort_vector_size(&c->m_committed_codes) - f->m_code_offset;
    return true;
}

/* ========================================================================
 * 公共 API
 * ======================================================================== */

void _woort_IRCompiler_init(woort_IRCompiler* c)
{
    _woort_linklist_init(&c->m_ir_functions, sizeof(woort_IRFunction));
    c->m_constant_alloc_count = 0;
    c->m_static_storage_alloc_count = 0;
    _woort_vector_init(&c->m_committed_codes, sizeof(woort_Bytecode));
    _woort_StringPool_init(&c->m_string_pool);
    _woort_vector_init(&c->m_static_var_records, sizeof(_woort_StaticVarRecord_t));
}

void _woort_IRCompiler_deinit(woort_IRCompiler* c)
{
    for (woort_IRFunction* f = _woort_linklist_iter(&c->m_ir_functions);
        f != NULL;
        f = _woort_linklist_next(f))
    {
        _woort_IRFunction_deinit(f);
    }
    _woort_linklist_deinit(&c->m_ir_functions);
    _woort_vector_deinit(&c->m_committed_codes);
    _woort_StringPool_deinit(&c->m_string_pool);
    _woort_vector_deinit(&c->m_static_var_records);
}

WOORT_NODISCARD bool woort_IRCompiler_add_function(
    woort_IRCompiler* c, uint32_t param_count, uint32_t captured_count, woort_IRFunction** out_f)
{
    void* storage;
    if (!_woort_linklist_emplace_back(&c->m_ir_functions, &storage))
        return false;

    woort_IRFunction* f = (woort_IRFunction*)storage;
    _woort_IRFunction_init(f, c, param_count, captured_count);
    *out_f = f;
    return true;
}

void woort_IRFunction_set_name(
    woort_IRFunction* f,
    const char* name)
{
    assert(f != NULL && name != NULL);
    f->m_name = name;
}

void woort_IRFunction_record_local_var(
    woort_IRFunction* f,
    const char* name,
    woort_IRValue* v)
{
    assert(f != NULL);
    assert(name != NULL);
    assert(v != NULL);

    v->m_is_debug_variable = true;

    woort_LocalVarRecord_t record;
    record.m_name = name;
    record.m_ir_value = v;

    (void)_woort_vector_push_back(&f->m_local_var_records, 1, &record);
}

WOORT_NODISCARD woort_IRConstantIndex woort_IRCompiler_add_constant(woort_IRCompiler* c)
{
    return c->m_constant_alloc_count++;
}

WOORT_NODISCARD woort_IRStaticIndex woort_IRCompiler_add_static(woort_IRCompiler* c)
{
    return c->m_static_storage_alloc_count++;
}

void woort_IRCompiler_record_static_var(
    woort_IRCompiler* c,
    const char* name,
    woort_IRStaticIndex idx)
{
    assert(c != NULL);
    assert(name != NULL);

    _woort_StaticVarRecord_t record;
    record.m_name = name;
    record.m_static_idx = idx;

    (void)_woort_vector_push_back(&c->m_static_var_records, 1, &record);
}

WOORT_NODISCARD bool woort_IRCompiler_finish(woort_IRCompiler* c, woort_CodeEnv** out_cenv)
{
    /*
     * 收集所有函数的源码映射条目。
     * 使用一个临时 vector 收集每个函数的映射条目，
     * 编译完成后统一转移到 CodeEnv。
     */

     /* 为每个函数分配临时的映射条目收集器 */
    woort_Vector_t /* woort_FunctionSourceMap_t */ function_source_map;
    _woort_vector_init(&function_source_map, sizeof(woort_FunctionSourceMap_t));

    /* 对每个函数执行完整的编译流程 */
    {
        for (woort_IRFunction* f = _woort_linklist_iter(&c->m_ir_functions);
            f != NULL;
            f = _woort_linklist_next(f))
        {
            woort_FunctionSourceMap_t fsm;
            fsm.m_ir_function = f;
            _woort_vector_init(&fsm.m_entries, sizeof(woort_SourceMapEntry_t));

            if (!_compile_function(f, c, &fsm.m_entries))
            {
                /* 清理已收集的临时数据 */
                for (size_t j = 0; j < _woort_vector_size(&function_source_map); ++j)
                {
                    woort_FunctionSourceMap_t* prev =
                        (woort_FunctionSourceMap_t*)_woort_vector_at(
                            &function_source_map, j);
                    _woort_vector_deinit(&prev->m_entries);
                }
                _woort_vector_deinit(&fsm.m_entries);
                _woort_vector_deinit(&function_source_map);
                return false;
            }

            /*
             * 没有源码信息的函数 m_entries 为空，照样进 function_source_map：
             * 函数边界表也由它构建，JIT 按边界表枚举函数。
             */

            /*
             * _compile_function 完成后，该函数的 m_code_offset 已确定。
             * 映射条目中的偏移量已包含 PUSHRCHK 占位（若有），
             * 是相对于函数起始位置的偏移，需要加上全局偏移。
             */
            for (size_t ei = 0; ei < _woort_vector_size(&fsm.m_entries); ++ei)
            {
                woort_SourceMapEntry_t* entry =
                    (woort_SourceMapEntry_t*)_woort_vector_at(
                        &fsm.m_entries, ei);
                entry->m_bytecode_offset += (uint32_t)f->m_code_offset;
            }

            /* 追加到 function_source_map */
            if (!_woort_vector_push_back(&function_source_map, 1, &fsm))
            {
                _woort_vector_deinit(&fsm.m_entries);
                for (size_t j = 0; j < _woort_vector_size(&function_source_map); ++j)
                {
                    woort_FunctionSourceMap_t* prev =
                        (woort_FunctionSourceMap_t*)_woort_vector_at(
                            &function_source_map, j);
                    _woort_vector_deinit(&prev->m_entries);
                }
                _woort_vector_deinit(&function_source_map);
                return false;
            }
        }
    }

    /* 创建 CodeEnv */
    bool result = _woort_CodeEnv_create(
        (const woort_Bytecode*)c->m_committed_codes.m_data,
        _woort_vector_size(&c->m_committed_codes),
        (size_t)c->m_constant_alloc_count,
        (size_t)c->m_static_storage_alloc_count,
        out_cenv);

    if (result)
    {
        /*
         * 将源码映射数据转移到 CodeEnv。
         * CodeEnv 拥有映射数据的所有权，路径字符串会被复制。
         * OOM 时视为编译失败：释放已创建的 CodeEnv（由 GC 回收），
         * 清空输出参数，并跳过后续调试信息构建。
         */
        if (!_woort_CodeEnv_set_source_maps(*out_cenv, &function_source_map))
        {
            woort_CodeEnv_drop(*out_cenv);
            *out_cenv = NULL;
            result = false;
        }
    }

    if (result)
    {

        /*
         * 构建静态变量调试信息，连同各函数的局部变量记录
         * （经 function_source_map）一并转移到 CodeEnv。
         */

        woort_Vector_t /* woort_StaticVarDebugInfo_t */ static_debug;
        _woort_vector_init(&static_debug, sizeof(woort_StaticVarDebugInfo_t));

        for (size_t j = 0; j < _woort_vector_size(&c->m_static_var_records); ++j)
        {
            const _woort_StaticVarRecord_t* rec =
                (const _woort_StaticVarRecord_t*)_woort_vector_at(
                    &c->m_static_var_records, j);

            woort_StaticVarDebugInfo_t info;
            info.m_name = rec->m_name;
            info.m_static_idx = rec->m_static_idx;

            if (!_woort_vector_push_back(&static_debug, 1, &info))
            {
                /* OOM: 丢失部分调试信息，不影响正确性 */
            }
        }

        _woort_CodeEnv_set_debug_info(
            *out_cenv,
            &function_source_map,
            &static_debug);

        _woort_vector_deinit(&static_debug);
    }

    /* 清理临时数据 */
    for (size_t i = 0; i < _woort_vector_size(&function_source_map); ++i)
    {
        woort_FunctionSourceMap_t* fsm =
            (woort_FunctionSourceMap_t*)_woort_vector_at(
                &function_source_map, i);
        _woort_vector_deinit(&fsm->m_entries);
    }
    _woort_vector_deinit(&function_source_map);
    return result;
}

WOORT_NODISCARD /* OPTIONAL */ const char* woort_IRCompiler_intern_string(
    woort_IRCompiler* c,
    /* OPTIONAL */ const char* str)
{
    return _woort_StringPool_intern(&c->m_string_pool, str);
}
