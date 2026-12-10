#pragma once

/*
 * woort_ir_function.h
 *
 * IR 函数：持有虚拟寄存器、Label、指令列表。
 * finish 阶段：Label->Block 切分、活跃性分析、栈槽分配、常量加载放置。
 */

#include "woort_ir.h"
#include "woort_ir_block.h"
#include "woort_ir_value.h"
#include "woort_ir_op.h"
#include "woort_ir_srcloc.h"
#include "woort_linklist.h"
#include "woort_vector.h"
#include "woort_diagnosis.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct woort_IRFunction
{
    woort_IRCompiler* m_ircompiler;

    uint32_t m_param_count;
    uint32_t m_captured_count;

    /* 虚拟寄存器池（LinkList 持有 woort_IRValue） */
    woort_LinkList /* woort_IRValue */ m_ir_values;
    uint32_t m_next_vreg_id;

    /*
     * CONST vreg 侧表：按 const_idx 直接索引（编译器对 const_idx 稠密分配），
     * 元素为 vreg 池中的指针或 NULL（未创建）。
     * 避免 woort_IRFunction_fetch_const 每次线性遍历整个 vreg 链表。
     */
    woort_Vector /* woort_IRValue* */ m_const_vreg_table;

    /* Label 池（LinkList 持有 woort_IRLabel） */
    woort_LinkList /* woort_IRLabel */ m_ir_labels;
    uint32_t m_next_label_id;

    /* 线性指令列表 */
    woort_Vector /* woort_IROp */ m_instructions;

    /* finish 阶段生成的基本块 */
    woort_Vector /* woort_IRBlock */ m_blocks;

    /*
     * 操作数窗口：帧之下随入口 PUSHRCHK 一并预留的槽位数（IRv2 lowering 在
     * finish 之前设置，LIR 自身的发射保持为 0）。SOURCE_SLOT 的值落在这些槽里。
     */
    uint32_t m_operand_window;

    /* 函数名称（编译期设置，finish 阶段转移到 CodeEnv 的字符串池） */
    /* OPTIONAL */ const char* m_name;

    /* finish 阶段：函数字节码的起始偏移 (在 compiler 的总代码中) */
    size_t m_code_offset;
    size_t m_code_length;

    /* === 源码位置支持 === */

    /* 源码位置栈（编译期 push/pop 控制当前 IR 的源码信息） */
    woort_SourceLocationStack m_srcloc_stack;

    /* 去重的源码位置池，IR 指令的 m_srcloc_index 索引此数组 */
    woort_Vector /* woort_SourceLocation */ m_source_locations;

    /* 局部变量记录（编译期记录，finish 阶段转移到 CodeEnv） */
    woort_Vector /* woort_LocalVarRecord */ m_local_var_records;

    /*
     * 变量的位置区间（woort_VarLocation）：IRv2 的分析在栈槽分配与 MOV 合并之后填，
     * 两端起初是 LIR 指令下标，发射之后换成字节码偏移；finish 阶段连同局部变量记录转移到 CodeEnv。
     */
    woort_Vector /* woort_VarLocation */ m_var_locations;

    /* OPTIONAL: 函数里有具名的变量、要出位置表时由 IRv2 lowering 设置 */
    const _woort_IRDebugTrack* m_debug_track;
};

void _woort_IRFunction_init(
    woort_IRFunction* f, 
    woort_IRCompiler* c,
    uint32_t param_count,
    uint32_t captured_count);

void _woort_IRFunction_deinit(woort_IRFunction* f);

/* finish 阶段内部函数 */
WOORT_NODISCARD bool _woort_IRFunction_analyze_and_allocate(
    woort_IRFunction* f, size_t* out_stack_space);

/*
 * 捕获区与 a8 临时槽窗口（fact -126/-127/-128）冲突时的重定位参数。
 *
 * 捕获值在调用时解包到偏移 0..-(captured_count-1)。当 captured_count > 126
 * 时，captured_idx 126..128 会落在临时槽窗口内：
 *   - 这些值由函数序言（发射层在所有 block 之前生成）搬运到窗口下方的
 *     尾接区域，起点为 fact 偏移 _woort_captured_relocate_tail_base()；
 *   - 窗口之下的捕获值（idx >= 129）物理位置不变，仅偏移映射补偿平移。
 * 返回需要搬运的捕获值个数（0 表示无冲突）。
 */
WOORT_NODISCARD uint32_t _woort_captured_relocate_count(uint32_t captured_count);

/* 尾接区域第一个槽的 fact 偏移（负值）：临时槽窗口与捕获区两者更深者之下。 */
WOORT_NODISCARD int32_t _woort_captured_relocate_tail_base(uint32_t captured_count);

/*
 * LIR 值的栈槽偏移（m_assigned_stack_offset）换成运行期的实际偏移（SB 相对）：<= -126 的槽再往下 3 格，
 * 给字节码指令里放不下、要经临时槽 -126/-127/-128 中转的值让位。调试信息里记的是实际偏移。
 */
WOORT_NODISCARD int32_t _woort_IR_fact_offset(int32_t place);

/*
 * 获取当前栈顶源码位置对应的 m_source_locations 索引。
 * 如果栈为空，返回 WOORT_SRCLOC_INVALID_INDEX。
 * 内部使用：会在 m_source_locations 中去重查找或新增。
 */
WOORT_NODISCARD uint32_t _woort_IRFunction_current_srcloc_index(
    woort_IRFunction* f);

/*
 * 登记一个覆盖整个函数的调试信息里的变量：它的值一直在 v 的栈槽里（调用方填好的参数与捕获值、
 * 调试变量模式下独占寄存器的变量）。type 是值的类型标签（woort_IRv2Type 加一），0 表示没有类型信息；
 * 公开的 woort_IRFunction_record_local_var 登记的没有。
 */
void _woort_IRFunction_record_local_var(
    woort_IRFunction* f,
    const char* name,
    woort_IRValue* v,
    uint8_t type);

/*
 * 创建操作数窗口第 slot_index 个槽的值（SOURCE_SLOT）。slot_index 是槽的读序：
 * 0 最靠近 sp，取值 0 .. m_operand_window - 1。放不进窗口的消费者由 IRv2 lowering
 * 改走压栈路径，不用这些槽（见 doc/irv2.md 的「窗口的上限」）。
 * 同一函数内多次调用返回各自的 woort_IRValue，下标相同的偏移也相同。返回 NULL 表示 OOM。
 */
WOORT_NODISCARD /* OPTIONAL */ woort_IRValue* _woort_IRFunction_new_slot(
    woort_IRFunction* f,
    uint32_t slot_index);
