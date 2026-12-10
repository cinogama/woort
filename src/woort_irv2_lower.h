#pragma once

/*
 * woort_irv2_lower.h
 *
 * IRv2 下降核心的内部接口：单个函数的 lowering 上下文，以及下降层各文件之间的分工
 * （层级见 doc/irv2.md 的「层级框架」）。
 *
 *   woort_irv2_lower.c   finish 流程、CFG、变量提升、块参数的活性、操作数窗口、常量池
 *   woort_irv2_emit.c    指令与终结指令到 LIR 的发射：只读插槽写下的注记
 *   woort_irv2_verify.c  Debug 构建下的校验（支配性等）
 *
 * 插槽（woort_irv2_pipeline.h）经这个文件使用上下文：读 IR 与分析结果，写注记。
 * 注记有：值上的 DIRECT / SUNK 标志、指令的发射状态 m_op_state 与标志 m_op_flags、
 * 融进终结指令的比较 m_fused、搬运提前的 m_hoisted* 与 m_cond。插槽关闭时它们是空的，
 * 发射按朴素路径走。
 */

#include "woort.h"
#include "woort_ir.h"

#include "woort_irv2_cfg.h"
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

    /* OPTIONAL: m_explicit_count == 0 */ const woort_IRv2Value* const* m_explicit;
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
    /* OPTIONAL: m_from_spread */ const woort_IRv2Value* m_value;

    /* 静态展开：被展开的容器、元素下标、是否装箱、字段类型 */
    /* OPTIONAL: !m_from_spread */ const woort_IRv2Value* m_container;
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

/*
 * 插槽写下的指令注记（按指令下标，与 m_op_state 一起清零）；发射只读。
 *   - _WOORT_IRV2_OP_BOXED_GET：这条字段读取融进了后面 cast 到 DYN 的指令，由那条指令一起发射（读取装箱融合）；
 *   - _WOORT_IRV2_OP_NO_DIV_CHECK：这条除法 / 取余不用检查除数（除法检查省略）。
 */
#define _WOORT_IRV2_OP_BOXED_GET 0x01u
#define _WOORT_IRV2_OP_NO_DIV_CHECK 0x02u

/* 出 SSA：一条边上的一条搬运，参数的寄存器 = 实参 */
typedef struct _woort_IRv2Copy
{
    const woort_IRv2Value* m_param;    /* 目标块的参数：搬运的目的地 */
    const woort_IRv2Value* m_src;      /* 边上的实参 */
    /* OPTIONAL: 常量还没有寄存器，直接 LOAD */ woort_IRValue* m_from;
    bool m_done;

} _woort_IRv2Copy;

/*
 * 一个条件跳转各条边上搬运的去向（搬运提前的规划）。L->m_copies 里先是真边上的搬运，
 * 再是假边上的。
 *   - 提前的搬运（m_hoist* 为真）放在跳转之前，两条路都会执行：真边的 m_hoisted_true 条从 0 起，
 *     假边的 m_hoisted_false 条从真边的总数起；
 *   - 没有提前的搬运（m_split* 为真）放进一个只为它单开的块，跳转直接跳进那个块，
 *     真边的 m_split_count_true 条、假边的 m_split_count_false 条。
 * 插槽关闭时都不提前：有搬运的边各开一个块。
 */
typedef struct _woort_IRv2CondPlan
{
    bool m_hoist_true;
    bool m_hoist_false;
    bool m_split_true;
    bool m_split_false;

    size_t m_true_count;              /* 两条边各要的搬运总数 */
    size_t m_false_count;
    size_t m_hoisted_true;
    size_t m_hoisted_false;
    size_t m_split_count_true;
    size_t m_split_count_false;

} _woort_IRv2CondPlan;

/* 变量位置表的注记，定义在后面 */
struct _woort_IRv2DebugInfo;

typedef struct _woort_IRv2LowerFunc
{
    woort_IRv2Compiler* m_compiler;
    woort_IRv2Function* m_f;
    woort_IRFunction* m_lir;

    _woort_IRv2BlockInfo* m_infos;   /* 按块的 m_index */
    uint32_t m_block_count;

    /*
     * CFG 分析：可达块、逆后序（m_order[名次] 是块的下标，名次 0 是入口块；m_rpo[块下标] 是名次）、
     * 支配树（m_idom[块] 是直接支配它的块，入口块指向自己，不可达的块为 -1）。
     * 下降一个函数期间有效：下降层的插槽不改块的结构，改了结构的插槽在模块层。
     */
    _woort_IRv2Cfg m_cfg;

    /* 变量提升用的函数级表（SSA 模式、有变量时才分配）：块数 × 变量数 */
    /* OPTIONAL */ const woort_IRv2Value** m_var_in_table;
    /* OPTIONAL */ const woort_IRv2Value** m_var_store_table;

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

    /* 正在发射的块，以及插槽给它的注记 */
    /* OPTIONAL */ woort_IRv2Block* m_block;
    /* OPTIONAL */ const woort_IRv2Op* m_fused;  /* 已经融进终结指令的比较，不再单独发射（分支融合） */

    /* 指令在当前块里的发射状态与注记（按指令下标） */
    /* OPTIONAL */ _woort_IRv2OpState* m_op_state;
    /* OPTIONAL */ uint8_t* m_op_flags;
    size_t m_op_capacity;

    /* 调试模式：本块里下一个要读出来的变量读取在 m_snapshots 里的位置 */
    size_t m_snapshot_next;

    /*
     * 调试模式：当前块的每条指令推迟发射时不能越过的位置（按指令下标，UINT32_MAX 表示不限）——
     * 它或者已经下沉进它的定义，操作数里有直接读变量寄存器的读取。
     */
    /* OPTIONAL */ uint32_t* m_op_limit;

    /*
     * 调试模式：当前块里对每个变量的第一次写的位置（按变量下标，UINT32_MAX 表示没有）。
     * 在别的块里创建的读取直接读寄存器，推迟使用时不能越过它（_woort_IRv2_read_limit）。
     */
    /* OPTIONAL */ uint32_t* m_first_store;

    /* 块参数的个数，以及活性位图（各块的 m_uses、m_live_out 与参数掩码）的存储 */
    uint32_t m_param_count;
    uint32_t m_param_words;
    /* OPTIONAL */ uint64_t* m_liveness;
    bool m_live_valid;               /* 活性位图与当前的 IR、参数编号一致 */

    /* 出 SSA 用的搬运列表 */
    woort_Vector /* _woort_IRv2Copy */ m_copies;

    /*
     * 最近一个条件跳转提前到分支之前的搬运（成对的参数、实参），以及那个块：两条路都会执行它们。
     * 紧跟着发射的块只有那一个前驱、没有参数时，这些搬运在它里面也已经做过（搬运提前的插槽挑出仍然有效的
     * 记在 m_hoisted 里），它的出边上同样的搬运不用再发。
     */
    woort_Vector /* const woort_IRv2Value* */ m_hoisted_pairs;
    /* OPTIONAL */ const woort_IRv2Block* m_hoisted_block;
    /* OPTIONAL */ const woort_IRv2Value* const* m_hoisted;   /* 成对 */
    size_t m_hoisted_count;

    /* 当前条件跳转各条边上的搬运的去向（见 _woort_IRv2CondPlan） */
    _woort_IRv2CondPlan m_cond;

    /* OPTIONAL: 最近发射完的块 */
    const woort_IRv2Block* m_emitted;

    /* LIR 当前的源码位置在 m_f->m_source_locations 里的下标；WOORT_SRCLOC_INVALID_INDEX 表示没有压栈 */
    uint32_t m_current_srcloc;

    uint32_t m_stamp;                /* 访问标记计数器 */

    /*
     * 插槽的运行状态（woort_irv2_pipeline.c）：打开的插槽，以及刚跑完的插槽有没有改动 IR——
     * 改动了就重新校验，块参数的活性随之作废。
     */
    uint32_t m_slots;
    bool m_changed;

    /* OPTIONAL: 这个函数要出变量位置表时的注记，见下面 _woort_IRv2DebugInfo */
    struct _woort_IRv2DebugInfo* m_debug;

} _woort_IRv2LowerFunc;

/* ========== 调试信息里的变量位置（woort_irv2_debugloc.c） ========== */

/*
 * lowering 留给变量位置表的注记。m_index 是 LIR 指令的下标：停在那条指令上（它还没执行）时注记已经生效。
 */
typedef enum _woort_IRv2DebugEventKind
{
    WOORT_IRV2_DEBUG_EVENT_STORE,   /* 从这里起变量 m_variable 的值是 m_value */
    WOORT_IRV2_DEBUG_EVENT_ALIAS,   /* COPY 的结果 m_result_value 与来源 m_value 共享内容 */
    /*
     * 这条指令读 m_value，读的时候没有经过它自己的寄存器。
     * m_result_value 不为 NULL 的是块尾省掉的边上搬运：m_value 是实参，m_result_value 是它填的块参数；
     * 块参数在它自己的块里不再被读到时，这条读不算数（最终代码里可能有指令被删掉了）
     */
    WOORT_IRV2_DEBUG_EVENT_USE,

} _woort_IRv2DebugEventKind;

typedef struct _woort_IRv2DebugEvent
{
    /* OPTIONAL: 不是 STORE */ const woort_IRv2Variable* m_variable;
    /* OPTIONAL: STORE、USE 的值，ALIAS 的来源 */ const woort_IRv2Value* m_value;
    /* OPTIONAL: ALIAS 的结果，块尾省掉的边上搬运所填的块参数 */ const woort_IRv2Value* m_result_value;
    uint32_t m_index;
    _woort_IRv2DebugEventKind m_kind;

} _woort_IRv2DebugEvent;

/*
 * 变量位置表的注记（见 doc/irv2.md 的「调试信息里的变量位置」）。
 * SSA 模式下函数里有具名的变量，或者有带调试名的块参数（直接自尾调用被消除之后的参数）时才建，
 * 发射的时候记。记的时候内存不足就置 m_failed，这个函数不出位置表：调试信息缺失不影响正确性。
 * 要留到 LIR 的 finish 里 Phase 5 之后：分析在最终代码上做，所以挂在 m_track 上等 LIR 来调；
 * 用完就没有用了，跟 IRv2 函数一起释放。
 *
 * 以上的函数都不改 L，只写 L->m_debug 指的注记。
 */
typedef struct _woort_IRv2DebugInfo
{
    bool m_failed;

    /* 注记所属的 IRv2 函数 */
    const woort_IRv2Function* m_function;

    /* 每条 LIR 指令定义的值，平行于 LIR 的指令表，没有定义的为 NULL；按需增长 */
    /* OPTIONAL */ const woort_IRv2Value** m_defs;
    size_t m_def_capacity;

    /* 每个块发射之前 LIR 的指令条数，按块的 m_index；没有发射的块（不可达）为 UINT32_MAX */
    /* OPTIONAL */ uint32_t* m_block_begin;

    /* 块入口处各具名变量的值：块数 × 具名变量数。以变量提升按需算出的格子为种子，其余由入边上的值补齐 */
    /* OPTIONAL */ const woort_IRv2Value** m_var_in;

    /* 被削减的块参数 -> 替代它的值（写变量指令的操作数不再被改写，会指到被削减的参数上） */
    woort_HashMap /* const woort_IRv2Value* -> const woort_IRv2Value* */ m_replaced;

    /* 具名变量在函数变量表里的下标 */
    woort_Vector /* uint32_t */ m_named_vars;

    /* 带调试名的块参数：在它所在的块入口取得名字上的值 */
    woort_Vector /* const woort_IRv2Value* */ m_named_params;

    /* 注记，按发射顺序，下标不减 */
    woort_Vector /* _woort_IRv2DebugEvent */ m_events;

    /* 块末尾的读：省掉的边上搬运的实参与它填的块参数，成对；块发射完记在最后一条指令上 */
    woort_Vector /* const woort_IRv2Value* */ m_edge_uses;

    /* 消费指令读的下沉值，消费指令发射完记在它上面 */
    woort_Vector /* const woort_IRv2Value* */ m_sunk_uses;

    /* 挂在 LIR 函数上 */
    _woort_IRDebugTrack m_track;

} _woort_IRv2DebugInfo;

/* 这个函数要不要出变量位置表：SSA 模式下有具名的变量，或者有带调试名的块参数 */
WOORT_NODISCARD bool _woort_IRv2_debug_wanted(const woort_IRv2Function* f);

/* 建 f 的注记；NULL 表示内存不足 */
WOORT_NODISCARD /* OPTIONAL */ _woort_IRv2DebugInfo* _woort_IRv2_debug_create(const woort_IRv2Function* f);

void _woort_IRv2_debug_destroy(_woort_IRv2DebugInfo* debug);

/*
 * 块入口处各具名变量的值与各块在 LIR 指令表里的起点，发射之前抄一份。
 * 变量提升只在有读取的地方按需算块入口的值，没算过的格子这里按各条入边上的值补：
 * 各条边带来的是同一个值就是它，否则这个块入口没有单一的值。返回 false 表示内存不足。
 */
WOORT_NODISCARD bool _woort_IRv2_debug_prepare(const _woort_IRv2LowerFunc* L);

/* 参数削减去掉了块参数 param：读它的地方改读 replacement（没有替代时为 NULL）。只记下来，不改指令 */
void _woort_IRv2_debug_replaced(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Value* param,
    /* OPTIONAL */ const woort_IRv2Value* replacement);

/* 块 b（可达）开始发射：记下此时 LIR 的指令条数 */
void _woort_IRv2_debug_block_begin(const _woort_IRv2LowerFunc* L, uint32_t block);

/*
 * 发射了一条指令（[begin, 现在的指令条数) 这一段）之后调用：结果由这段里的哪条 LIR 指令写进目的地
 * （最后一条写它的）。目的地是 into（下沉的槽、直接写时块参数的寄存器），没有给的时候是结果自己的寄存器。
 * 没有指令写它时，这条指令是 COPY 或者表示上免费的 CAST，结果与来源共享寄存器。op 没有结果时什么都不记。
 */
void _woort_IRv2_debug_def(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Op* op,
    /* OPTIONAL */ const woort_IRValue* into,
    size_t begin);

/* 写变量不产生代码：从下一条 LIR 指令起 variable 的值是 value */
void _woort_IRv2_debug_store(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Variable* variable,
    const woort_IRv2Value* value);

/* 刚发射的这条指令读 value，读的时候没有经过它自己的寄存器 */
void _woort_IRv2_debug_use(const _woort_IRv2LowerFunc* L, const woort_IRv2Value* value);

/*
 * 块末尾读 value：实参 value 已经在块参数 param 的寄存器里，边上那条「param := value」省掉了。
 * 这是不是真读，要看 param 在它自己的块里还会不会被读（发射的时候不知道，后面的优化还会删代码），
 * 分析的时候按 param 的活性决定这条读算不算数。块发射完时记在最后一条指令上。
 */
void _woort_IRv2_debug_edge_use(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Value* value,
    const woort_IRv2Value* param);

/* 块发射完：把块末尾的读记下来 */
void _woort_IRv2_debug_block_end(const _woort_IRv2LowerFunc* L);

/* 消费指令的值列表里有一个下沉的值：消费指令读它，消费指令发射完时记在消费指令上 */
void _woort_IRv2_debug_sunk_use(const _woort_IRv2LowerFunc* L, const woort_IRv2Value* value);

/*
 * 消费指令发射完：把它读的下沉值记下来。记的是 m_sunk_uses 里从 base 起的那一段
 * （base 是这个消费者发射之前的条数）；排在前面的属于外层的消费者，留给外层记在它的消费指令上。
 */
void _woort_IRv2_debug_consumer(const _woort_IRv2LowerFunc* L, size_t base);

/* LIR 在栈槽分配与 MOV 合并之后调用（经 _woort_IRDebugTrack）：算出位置区间，追加到 f->m_var_locations */
void _woort_IRv2_debugloc_analyze(void* context, woort_IRFunction* f);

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

/* 块 a 是否支配块 b（两者都可达）；支配树在下降开始时算好 */
WOORT_NODISCARD bool _woort_IRv2_dominates(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* a,
    const woort_IRv2Block* b);

/* 边上第 k 个参数的实参（声明的在前，变量提升追加的在后），已经是根 */
WOORT_NODISCARD const woort_IRv2Value* _woort_IRv2_edge_arg(
    const _woort_IRv2Edge* edge,
    uint32_t k);

/* 块声明的参数个数，也就是入边上显式实参的个数；变量提升追加的参数排在它们之后 */
WOORT_NODISCARD uint32_t _woort_IRv2_declared_count(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b);

/* 块的终结指令与各条出边上追加的实参读 value 的次数；返回 -1 表示 OOM */
WOORT_NODISCARD int _woort_IRv2_count_exit_reads(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b,
    const woort_IRv2Value* value,
    woort_Vector* operands);

/*
 * 出 SSA 的活性：param 的寄存器（连同共用它的块参数）在块 b 里是否活着——b 读它
 * （指令、终结指令、出边上的实参），或者块末它还活着（后继要读）。
 * 没有块参数时恒为 false。
 */
WOORT_NODISCARD bool _woort_IRv2_live_in(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b,
    const woort_IRv2Value* param);

/* 编号 bit 的参数在块里活着：块里读到它，或者块末它还活着；活性必须有效 */
WOORT_NODISCARD bool _woort_IRv2_live_in_block(
    const _woort_IRv2BlockInfo* info,
    uint32_t bit);

/*
 * 把块参数的活性算到最新（SSA 模式）：块参数登记寄存器之后第一次用到时分配位图并计算，
 * 插槽改了参数的编号之后重算。返回 false 表示 OOM。
 */
WOORT_NODISCARD bool _woort_IRv2_ensure_live(
    _woort_IRv2LowerFunc* L);

/* 位图：置位、测试 */
#define _BIT_SET(set, bit) ((set)[(bit) >> 6] |= UINT64_C(1) << ((bit) & 63))
#define _BIT_TEST(set, bit) ((((set)[(bit) >> 6] >> ((bit) & 63)) & 1u) != 0u)

/* 发射一个块（指令与终结指令）。变量提升与块的出边已经建好 */
WOORT_NODISCARD bool _woort_IRv2_emit_block(
    _woort_IRv2LowerFunc* L,
    woort_IRv2Block* b);

/* 值对应的 LIR 值（寄存器、参数或常量的加载）：指令的结果在这里第一次拿到寄存器；NULL 表示 OOM */
WOORT_NODISCARD /* OPTIONAL */ woort_IRValue* _woort_IRv2_lir(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Value* v);

/* 值是哪个常量（已经是根）：常量是它自己，不会被读到的值是 nil 常量；不是常量时返回 NULL */
WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* _woort_IRv2_as_constant(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Value* root);

/* 前驱提前的「param := src」在本块末仍然有效，边上不用再搬 */
WOORT_NODISCARD bool _woort_IRv2_hoisted(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Value* param,
    const woort_IRv2Value* src);

/* L->m_copies 里从 begin 起 count 条搬运中，有没有写寄存器 reg 的 */
WOORT_NODISCARD bool _woort_IRv2_copies_write(
    _woort_IRv2LowerFunc* L,
    size_t begin,
    size_t count,
    const woort_IRValue* reg);

/* 块的第 n 条终结边（COND_BR 的两条按真、假的顺序） */
WOORT_NODISCARD const _woort_IRv2Edge* _woort_IRv2_terminator_edge(
    const _woort_IRv2LowerFunc* L,
    uint32_t n);

/* 调试变量模式下 op 可以推迟到哪儿（见 woort_irv2_emit.c）；其中最小的写进 *until。返回 false 表示 OOM */
WOORT_NODISCARD bool _woort_IRv2_read_window(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Op* op,
    uint32_t* until,
    woort_Vector* operands);

/* 调试变量模式下，read 到哪条指令为止还是读取点的值；UINT32_MAX 表示不限（见 woort_irv2_emit.c） */
WOORT_NODISCARD uint32_t _woort_IRv2_read_limit(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Value* read);

/* 把消费指令 op 的值列表展开到 L->m_items（见 woort_irv2_emit.c）。UINT32_MAX 表示 OOM */
WOORT_NODISCARD uint32_t _woort_IRv2_expand_items(
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Op* op,
    uint32_t* out_static_before);

/* 展开后的值列表里第 pos 个 */
WOORT_NODISCARD const _woort_IRv2Item* _woort_IRv2_item(
    const _woort_IRv2LowerFunc* L,
    uint32_t pos);

/* 展开后的值列表里第 pos 个值的读序下标：运行期展开之后的值排在它让出的位置上 */
WOORT_NODISCARD uint32_t _woort_IRv2_read_index(
    woort_IRv2OpKind kind,
    uint32_t pos,
    uint32_t count);

/* 消费指令在窗口里占几个槽（变参函数的调用多一个计数槽） */
WOORT_NODISCARD uint32_t _woort_IRv2_consumer_count(
    const woort_IRv2Op* op);

/*
 * Debug 构建下校验 IR（终结指令、支配性、变量读取）；NDEBUG 下恒为 true。
 * 这里连同变量提升追加的边实参一起查，所以只在下降层用；IR 基础层的校验是 _woort_IRv2_verify（woort_irv2_cfg.h）。
 */
WOORT_NODISCARD bool _woort_IRv2_verify_lowered(
    const _woort_IRv2LowerFunc* L);
