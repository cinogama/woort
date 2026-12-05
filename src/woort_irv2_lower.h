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
#include "woort_ir.h"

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

    /*
     * 调试模式：本块里要在读取位置先从变量的寄存器里读出来的变量读取，按读取位置排好
     * （_plan_debug_reads，见 doc/irv2.md 的「调试模式」）。
     */
    woort_Vector /* const woort_IRv2Value* */ m_snapshots;

    uint32_t m_visit_stamp;      /* 遍历用的访问标记，与 _woort_IRv2LowerFunc::m_stamp 比较 */

    /*
     * 出 SSA：块参数的活性，以 m_live 为下标的位图（没有块参数时为 NULL）。
     * - m_uses：本块直接读到的块参数——指令、终结指令、各条出边上的实参；
     * - m_live_out：块末还活着的块参数——后继块要读，或者后继块末还活着且进后继块的那条边不改写它。
     */
    /* OPTIONAL */ uint64_t* m_uses;
    /* OPTIONAL */ uint64_t* m_live_out;

} _woort_IRv2BlockInfo;

/* 一个展开后的值：普通的值，或者静态展开里的一个元素 / 字段 */
typedef struct _woort_IRv2Item
{
    /* OPTIONAL if m_from_spread */ const woort_IRv2Value* m_value;

    /* 静态展开：被展开的容器、元素下标、是否装箱、字段类型 */
    /* OPTIONAL if !m_from_spread */ const woort_IRv2Value* m_container;
    uint32_t m_element;
    woort_IRv2SpreadFieldMode m_field_mode;
    bool m_from_spread;
    bool m_boxed;
    bool m_is_struct_field;      /* SPREAD_STRUCT 的字段 */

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
    woort_Vector /* _woort_IRv2Item */ m_items;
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
    /* OPTIONAL */ _woort_IRv2OpState* m_op_state;

    /* 调试模式：本块里下一个要读出来的变量读取在 m_snapshots 里的位置 */
    size_t m_snapshot_next;

    /*
     * 调试模式：当前块的每条指令推迟发射时不能越过的位置（按指令下标，UINT32_MAX 表示不限）——
     * 它或者已经下沉进它的定义，操作数里有直接读变量寄存器的读取。
     */
    /* OPTIONAL */ uint32_t* m_op_limit;

    /*
     * 调试模式：当前块里对每个变量的第一次写的位置（按变量下标，UINT32_MAX 表示没有）。
     * 在别的块里创建的读取直接读寄存器，推迟使用时不能越过它（_read_limit）。
     */
    /* OPTIONAL */ uint32_t* m_first_store;

    /* 块参数的个数，以及活性位图（各块的 m_uses、m_live_out 与参数掩码）的存储 */
    uint32_t m_param_count;
    uint32_t m_param_words;
    /* OPTIONAL */ uint64_t* m_liveness;

    /* 出 SSA 用的搬运列表 */
    woort_Vector /* _woort_IRv2Copy */ m_copies;

    /*
     * 最近一个条件跳转提前到分支之前的搬运（成对的参数、实参），以及那个块：两条路都会执行它们。
     * 紧跟着发射的块只有那一个前驱、没有参数时，这些搬运在它里面也已经做过（_emit_block 挑出仍然有效的
     * 记在 m_hoisted 里），它的出边上同样的搬运不用再发。
     */
    woort_Vector /* const woort_IRv2Value* */ m_hoisted_pairs;
    /* OPTIONAL */ const woort_IRv2Block* m_hoisted_block;
    /* OPTIONAL */ const woort_IRv2Value* const* m_hoisted;   /* 成对 */
    size_t m_hoisted_count;

    /* OPTIONAL：最近发射完的块 */
    const woort_IRv2Block* m_emitted;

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
 * 装进容器时需要装箱的类型：INT、BOOL 与 REAL 以外的类型本身就是装箱
 * （NIL 是零字，GC 引用与 DYN 就是它自己）。
 */
WOORT_NODISCARD bool _woort_IRv2_type_needs_boxing(woort_IRv2Type type);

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
    woort_IRv2Terminator terminator,
    woort_Vector* out);

/* 边上第 k 个参数的实参（声明的在前，变量提升追加的在后），已经是根 */
WOORT_NODISCARD const woort_IRv2Value* _woort_IRv2_edge_arg(
    const _woort_IRv2Edge* edge,
    uint32_t k);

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

/*
 * 出 SSA 的活性（规划直接写之后按寄存器算的）：param 的寄存器（连同共用它的块参数）在块 b 里
 * 是否活着——b 读它（指令、终结指令、出边上的实参），或者块末它还活着（后继要读）。
 * 没有块参数时恒为 false。
 */
WOORT_NODISCARD bool _woort_IRv2_live_in(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b,
    const woort_IRv2Value* param);

/* 发射一个块（指令与终结指令）。变量提升与块的出边已经建好 */
WOORT_NODISCARD bool _woort_IRv2_emit_block(
    _woort_IRv2LowerFunc* L,
    woort_IRv2Block* b);

/* Debug 构建下校验 IR（终结指令、支配性、变量读取）；NDEBUG 下恒为 true */
WOORT_NODISCARD bool _woort_IRv2_verify(
    const _woort_IRv2LowerFunc* L);
