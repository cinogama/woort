#pragma once

/*
 * woort_irv2_lower.h
 *
 * IRv2 lowering 的内部接口：单个函数的 lowering 上下文，以及各文件之间的分工。
 *
 *   woort_irv2_lower.c   finish 流程、CFG、变量提升、操作数窗口、常量池
 *   woort_irv2_emit.c    指令与终结指令到 LIR 的发射
 *   woort_irv2_verify.c  Debug 构建下的校验（支配性等）
 */

#include "woort.h"

#include "woort_irv2_core.h"
#include "woort_ir_block.h"
#include "woort_ir_function.h"

#include "woort_vector.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 入口预留的操作数窗口的上限；值更多（或带运行期展开）的消费者走压栈路径 */
#define WOORT_IRV2_WINDOW_MAX 32u

/*
 * 一条出边：终结指令的两条之一（COND_BR 有两条），或者一条 ONCE。
 * 终结指令的边在块的末尾；ONCE 的边在块中间，位置是那条指令的下标。
 */
typedef struct _woort_IRv2Edge
{
    woort_IRv2Block* m_target;

    /* OPTIONAL if m_explicit_count == 0 */ const woort_IRv2Value* const* m_explicit;
    uint32_t m_explicit_count;   /* 声明的实参个数；ONCE 的边为 0 */

    uint32_t m_position;         /* 终结指令的边为 UINT32_MAX */
    bool m_terminator;
    bool m_if_true;              /* COND_BR：cond 为真时走的那条 */

    /* 变量提升：目标块追加出来的块参数在这条边上的实参，与追加的参数一一对应 */
    woort_Vector /* const woort_IRv2Value* */ m_promoted;

} _woort_IRv2Edge;

/* 一条入边的引用：哪个块的第几条出边 */
typedef struct _woort_IRv2PredRef
{
    uint32_t m_block;
    uint32_t m_edge;

} _woort_IRv2PredRef;

typedef struct _woort_IRv2BlockInfo
{
    bool m_reachable;

    woort_Vector /* _woort_IRv2Edge */ m_edges;
    woort_Vector /* _woort_IRv2PredRef */ m_preds;
    uint32_t m_pred_count;

    /*
     * 变量提升（SSA 模式）。两份表都以变量下标索引，是函数级表里的两行：
     * - m_var_in：块入口处各变量的值，NULL 表示尚未计算；
     * - m_var_store：块内最后一次写的值，NULL 表示块内没写过（m_store_scanned 之后才有意义）。
     */
    /* OPTIONAL */ const woort_IRv2Value** m_var_in;
    /* OPTIONAL */ const woort_IRv2Value** m_var_store;
    bool m_store_scanned;

    uint32_t m_visit_stamp;      /* 遍历用的访问标记，与 _woort_IRv2LowerFunc::m_stamp 比较 */

} _woort_IRv2BlockInfo;

/* 一个展开后的值：普通的值，或者静态展开里的一个元素 / 字段 */
typedef struct _woort_IRv2Item
{
    /* OPTIONAL if m_from_spread */ const woort_IRv2Value* m_value;

    /* 静态展开：被展开的容器、元素下标、是否装箱、字段类型 */
    /* OPTIONAL if !m_from_spread */ const woort_IRv2Value* m_container;
    uint32_t m_element;
    uint8_t m_field_type;
    bool m_from_spread;
    bool m_boxed;
    bool m_field_is_boxed;      /* SPREAD_STRUCT 的字段 */

} _woort_IRv2Item;

/* 指令在块内的发射状态 */
typedef enum _woort_IRv2OpState
{
    WOORT_IRV2_OP_STATE_NORMAL = 0,   /* 在主循环里按顺序发射 */
    WOORT_IRV2_OP_STATE_DEAD,         /* 结果没有人用，或者已经融进另一条指令：不发射 */
    WOORT_IRV2_OP_STATE_SUNK,         /* 推迟到消费它的调用 / 构造，直接写进它的窗口槽 */

} _woort_IRv2OpState;

/* 出 SSA：一条边上的一条搬运，参数的寄存器 = 实参 */
typedef struct _woort_IRv2Copy
{
    const woort_IRv2Value* m_param;    /* 目标块的参数：搬运的目的地 */
    const woort_IRv2Value* m_src;      /* 边上的实参 */
    /* OPTIONAL：常量还没有寄存器，直接 LOAD */ woort_IRValue* m_from;
    bool m_done;

} _woort_IRv2Copy;

/* 一条定义直接写进目标块参数的寄存器（见 doc/irv2.md 的「出 SSA」） */
typedef struct _woort_IRv2Direct
{
    const woort_IRv2Value* m_value;    /* 只在某条终结边上使用的结果 */
    const woort_IRv2Value* m_param;    /* 目标参数 */

} _woort_IRv2Direct;

typedef struct _woort_IRv2LowerFunc
{
    woort_IRv2Compiler* m_compiler;
    woort_IRv2Function* m_f;
    woort_IRFunction* m_lir;

    _woort_IRv2BlockInfo* m_infos;   /* 按块的 m_index */
    uint32_t m_block_count;

    /* 变量提升用的函数级表（SSA 模式、有变量时才分配）：块数 × 变量数 */
    /* OPTIONAL */ const woort_IRv2Value** m_var_in_table;
    /* OPTIONAL */ const woort_IRv2Value** m_var_store_table;

    /*
     * 可达块的逆后序：m_order[名次] 是块的下标，m_rpo[块下标] 是名次。
     * 名次从 0 到 m_reachable_count - 1；不可达的块没有名次。
     */
    /* OPTIONAL */ uint32_t* m_order;
    /* OPTIONAL */ uint32_t* m_rpo;
    uint32_t m_reachable_count;

    /* 支配树：m_idom[块] 是直接支配它的块，入口块指向自己，不可达的块为 -1 */
    /* OPTIONAL */ int32_t* m_idom;

    /* 变参函数的计数槽占 LIR 的第 0 个参数，IRv2 的参数整体后移一位 */
    uint32_t m_variadic_shift;

    /* 操作数窗口：入口预留的槽数 */
    uint32_t m_window;

    /* 排布顺序里紧跟着当前块的那个可达块 */
    /* OPTIONAL */ woort_IRv2Block* m_next_block;

    /*
     * 展开值列表用的缓冲区，像栈一样用：当前消费者的值列表从 m_item_base 起，
     * 嵌套在它里面发射的消费者（结果直接写进窗口槽的内层调用）从 m_item_next 起，
     * 用完由调用方把两个下标退回去。
     */
    /* OPTIONAL */ _woort_IRv2Item* m_items;
    size_t m_item_capacity;
    size_t m_item_base;
    size_t m_item_next;

    /* 正在发射的消费者里的运行期展开，没有则 m_position 为 UINT32_MAX */
    struct
    {
        /* OPTIONAL */ const woort_IRv2Value* m_spread;
        uint32_t m_position;
    } m_rest;

    /* 正在发射的块，以及它的预处理结果 */
    /* OPTIONAL */ woort_IRv2Block* m_block;
    /* OPTIONAL */ const woort_IRv2Op* m_fused;  /* 已经融进终结指令的比较，不再单独发射 */
    size_t m_op_capacity;

    /* 指令在当前块里的发射状态（按指令下标） */
    /* OPTIONAL */ uint8_t* m_op_state;

    /* 当前块的终结指令里，可以直接写进目标参数寄存器的定义 */
    /* OPTIONAL */ _woort_IRv2Direct* m_direct;
    size_t m_direct_count;
    size_t m_direct_capacity;

    /* 出 SSA 用的搬运列表 */
    woort_Vector /* _woort_IRv2Copy */ m_copies;

    /* LIR 当前的源码位置在 m_f->m_source_locations 里的下标；WOORT_SRCLOC_INVALID_INDEX 表示没有压栈 */
    uint32_t m_current_srcloc;

    uint32_t m_stamp;                /* 访问标记计数器 */

} _woort_IRv2LowerFunc;

/* 块对应的 lowering 信息 */
WOORT_NODISCARD _woort_IRv2BlockInfo* _woort_IRv2_info(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b);

/* 块在 LIR 里的标签（按需创建） */
WOORT_NODISCARD /* OPTIONAL */ woort_IRLabel* _woort_IRv2_label(
    _woort_IRv2LowerFunc* L,
    woort_IRv2Block* b);

/*
 * 装进容器时需要装箱的类型：整数族与 REAL 以外的类型本身就是装箱
 * （NIL 是零字，GC 引用与 DYN 就是它自己）。
 */
WOORT_NODISCARD bool _woort_IRv2_type_needs_boxing(uint8_t type);

/*
 * 可达块的逆后序：m_order[名次] 是块的下标（名次 0 是入口块），m_rpo[块下标] 是名次，
 * 可达块的个数记在 m_reachable_count 里；不可达的块没有名次。
 */
/*
 * 把一条指令（terminator 为 WOORT_IRv2_TERM_NONE 时是普通指令，否则是块的终结指令）
 * 的全部操作数的根追加到 out（元素为 const woort_IRv2Value*）：展开值给被展开的容器，
 * 别名跟到底。返回 false 表示 OOM。
 */
WOORT_NODISCARD bool _woort_IRv2_operands(
    const woort_IRv2Op* op,
    uint8_t terminator,
    woort_Vector* out);

WOORT_NODISCARD bool _woort_IRv2_order(
    _woort_IRv2LowerFunc* L);

/* 支配树（在 _woort_IRv2_order 之后、校验之前计算）；返回 false 表示 OOM */
WOORT_NODISCARD bool _woort_IRv2_dominators(
    _woort_IRv2LowerFunc* L);

/* 块 a 是否支配块 b（两者都可达） */
WOORT_NODISCARD bool _woort_IRv2_dominates(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* a,
    const woort_IRv2Block* b);

/* 发射一个块（指令与终结指令）。变量提升与块的出边已经建好 */
WOORT_NODISCARD bool _woort_IRv2_emit_block(
    _woort_IRv2LowerFunc* L,
    woort_IRv2Block* b);

/* Debug 构建下校验 IR（终结指令、支配性、变量读取）；NDEBUG 下恒为 true */
WOORT_NODISCARD bool _woort_IRv2_verify(
    const _woort_IRv2LowerFunc* L);
