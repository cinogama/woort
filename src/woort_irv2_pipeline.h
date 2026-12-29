#pragma once

/*
 * woort_irv2_pipeline.h
 *
 * IRv2 的管线层的内部接口：模块层的骨架、下降层的运行器，以及各个插槽的入口
 * （层级与插槽表见 doc/irv2.md 的「层级框架」）。
 *
 *   - 模块层（本层自己跑）：建调用图，按分量的逆拓扑序逐个函数跑调用图层的插槽（内联、化简），
 *     再逐个函数跑函数层的插槽（身份调用消除、尾递归消除、循环旋转），收尾时重算常量的使用次数；
 *   - 下降层（下降核心经 _woort_IRv2_run_slots 调用）：按阶段跑打开的插槽。插槽只读 IR 与分析结果、
 *     写注记；改了 IR 就把 woort_IRv2LowerFunc_t::m_changed 置真，运行器据此让块参数的活性作废并校验。
 *
 * 插槽之间互不引用，共用的东西在 IR 基础层（woort_irv2_cfg.h / woort_irv2_edit.h）与下降上下文
 * （woort_irv2_lower.h）。
 */

#include "woort.h"

#include "woort_hashmap.h"
#include "woort_irv2_cfg.h"
#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"
#include "woort_irv2_pass.h"

#include <stdbool.h>

/* 下降层的插槽在 woort_IRv2LowerFunc_t 的哪一步运行 */
typedef enum woort_IRv2Stage_t
{
    WOORT_IRV2_STAGE_PARAM_PRUNING = 0,   /* 退掉写变量的使用之后、块参数登记寄存器之前 */
    WOORT_IRV2_STAGE_OUT_OF_SSA,          /* 块参数登记寄存器之后 */
    WOORT_IRV2_STAGE_BLOCK_PLAN,          /* 发射一个块：注记清好之后（承接提前的搬运、规划这一块） */
    WOORT_IRV2_STAGE_TERMINATOR,          /* 发射条件跳转：两条边上的搬运收好之后 */

    WOORT_IRV2_STAGE_COUNT

} woort_IRv2Stage_t;

/* 内联链的一节（woort_irv2_inline.c） */
typedef struct woort_IRv2Chain_t woort_IRv2Chain_t;

/*
 * 内联插槽的状态：管线建好的调用图，加上内联链——每条由内联带进来的调用指令各记一条，
 * 它所在的那段函数体是沿着哪些函数展开出来的（见 woort_irv2_inline.c）。
 * m_compiler 为 NULL 表示这个编译器不内联（调试变量模式，或者挡位 0 且没有强制内联的函数）。
 */
typedef struct woort_IRv2Inline_t
{
    /* OPTIONAL */ woort_IRv2Compiler* m_compiler;
    const woort_IRv2CallGraph_t* m_graph;

    woort_HashMap_t m_call_chains;                 /* 调用指令的结果值 → 链 */
    /* OPTIONAL */ woort_IRv2Chain_t* m_chains;   /* 所有节点，统一释放 */

    woort_IRv2Cfg_t m_caller;                     /* 调用方的分析 */
    woort_IRv2Cfg_t m_callee;                     /* 被调方的分析 */

} woort_IRv2Inline_t;

/*
 * 模块层：在 lowering 之前调用（woort_IRv2_finish）。按运行期设置（woort_setting.h）的挡位与开关跑插槽；
 * 调试变量模式不内联、不消除尾递归（化简与循环旋转照跑）。返回 false 表示 OOM。
 */
WOORT_NODISCARD bool _woort_IRv2_run_module(
    woort_IRv2Compiler* c);

/* 下降层用的插槽掩码：打开的插槽里，去掉调试变量模式下不运行的那几个 */
WOORT_NODISCARD uint32_t _woort_IRv2_lower_slots(
    const woort_IRv2Compiler* c);

/* 跑这个阶段上打开的插槽；下降核心只经它调用插槽。返回 false 表示 OOM */
WOORT_NODISCARD bool _woort_IRv2_run_slots(
    woort_IRv2LowerFunc_t* L,
    woort_IRv2Stage_t stage);

/* ========================================================================
 * 模块层的插槽
 * ======================================================================== */

/* 开始内联：state 清零，按挡位与模式决定这个编译器内不内联。返回 false 表示 OOM */
WOORT_NODISCARD bool _woort_IRv2_inline_begin(
    woort_IRv2Inline_t* state,
    woort_IRv2Compiler* c,
    const woort_IRv2CallGraph_t* graph);

/* 结束内联：放掉内联链与分析的缓冲区 */
void _woort_IRv2_inline_end(
    woort_IRv2Inline_t* state);

/* 调用方 f 里的直接调用点（见 woort_irv2_inline.c）。返回 false 表示 OOM */
WOORT_NODISCARD bool _woort_IRv2_inline_caller(
    woort_IRv2Inline_t* state,
    woort_IRv2Function* f);

/* 化简（woort_irv2_simplify.c）：折叠常量、剪掉常量条件分支、削减平凡的块参数、合并直线块，迭代到不动点 */
WOORT_NODISCARD bool _woort_IRv2_simplify(
    woort_IRv2Function* f,
    woort_IRv2Cfg_t* cfg,
    bool* out_changed);

/* 尾递归消除（woort_irv2_tail.c）：把满足条件的直接自尾调用换成回边 */
WOORT_NODISCARD bool _woort_IRv2_tailrec(
    woort_IRv2Function* f,
    woort_IRv2Cfg_t* cfg,
    bool* out_changed);

/* 身份调用消除（woort_irv2_identity_call.c）：woostd_return_it_self 的单实参调用改写成实参本身 */
WOORT_NODISCARD bool _woort_IRv2_identity_call(
    woort_IRv2Function* f,
    woort_IRv2Cfg_t* cfg,
    bool* out_changed);

/* 长度调用替换（woort_irv2_builtin_length.c）：内置长度与判空函数的单实参调用改写成内部指令 LEN / EMPTY */
WOORT_NODISCARD bool _woort_IRv2_builtin_length(
    woort_IRv2Function* f,
    woort_IRv2Cfg_t* cfg,
    bool* out_changed);

/* 循环旋转（woort_irv2_loop_rotation.c）：循环头只算条件时，回边直接跳到条件的两边，条件在循环尾重算一遍 */
WOORT_NODISCARD bool _woort_IRv2_rotate_loops(
    woort_IRv2Function* f,
    woort_IRv2Cfg_t* cfg,
    bool* out_changed);

/* ========================================================================
 * 下降层的插槽
 * ======================================================================== */

/* 削减平凡的块参数（woort_irv2_param_pruning.c） */
WOORT_NODISCARD bool _woort_IRv2_prune_params(
    woort_IRv2LowerFunc_t* L);

/* 块参数共用寄存器（woort_irv2_param_coalescing.c） */
WOORT_NODISCARD bool _woort_IRv2_coalesce_params(
    woort_IRv2LowerFunc_t* L);

/* 直接写入（woort_irv2_direct_write.c）：定下哪些定义直接写进目标块参数的寄存器 */
WOORT_NODISCARD bool _woort_IRv2_direct_write(
    woort_IRv2LowerFunc_t* L);

/* 搬运提前（woort_irv2_copy_hoisting.c）：承接上一个块提前到分支之前的搬运 */
WOORT_NODISCARD bool _woort_IRv2_hoist_begin(
    woort_IRv2LowerFunc_t* L);

/* 搬运提前：定下当前条件跳转各条边上的搬运放在跳转之前还是单开的块里 */
WOORT_NODISCARD bool _woort_IRv2_hoist_plan(
    woort_IRv2LowerFunc_t* L);

/* 删除没人用的结果（woort_irv2_dead_code.c） */
WOORT_NODISCARD bool _woort_IRv2_dead_code(
    woort_IRv2LowerFunc_t* L);

/* 字段读取装箱融合（woort_irv2_load_box_fusion.c） */
WOORT_NODISCARD bool _woort_IRv2_load_box_fusion(
    woort_IRv2LowerFunc_t* L);

/* 下沉（woort_irv2_sinking.c） */
WOORT_NODISCARD bool _woort_IRv2_sinking(
    woort_IRv2LowerFunc_t* L);

/* 分支融合（woort_irv2_branch_fusion.c） */
WOORT_NODISCARD bool _woort_IRv2_branch_fusion(
    woort_IRv2LowerFunc_t* L);

/* 除法检查省略（woort_irv2_div_check.c） */
WOORT_NODISCARD bool _woort_IRv2_div_check(
    woort_IRv2LowerFunc_t* L);
