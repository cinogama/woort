/*
 * woort_irv2_pipeline.c
 *
 * IRv2 的管线层：模块层的骨架与下降层的运行器（层级见 doc/irv2.md 的「层级框架」）。
 *
 *   模块层（_woort_IRv2_run_module，lowering 之前）
 *     调用图层：建调用图，按分量的逆拓扑序逐个函数——内联，再化简；
 *     函数层：逐个函数——身份调用消除，长度调用替换，尾递归消除，再循环旋转；
 *     收尾：常量的使用次数按实际引用重算。
 *   下降层（_woort_IRv2_run_slots，下降核心按阶段调用）
 *     登记寄存器之前：削减平凡的块参数；
 *     出 SSA：块参数共用寄存器，直接写入；
 *     发射一个块：承接提前的搬运，删除没人用的结果，字段读取装箱融合，下沉，分支融合，除法检查省略；
 *     发射条件跳转：搬运提前的规划。
 *
 * 插槽按 _woort_setting_get_optimize_passes() 的掩码逐项开关，
 * 内联看 _woort_setting_get_optimize_inline_call() 的挡位。
 * 插槽改了 IR 就报告改动：模块层的插槽之后重编下标、重新指向函数（缓冲区按新的块数重配），Debug 构建下再校验一遍；
 * 下降层的插槽不改块的结构，改动的只是块参数与它们的编号，运行器让块参数的活性作废并校验。
 */

#include "woort.h"

#include "woort_irv2_cfg.h"
#include "woort_irv2_core.h"
#include "woort_irv2_edit.h"
#include "woort_irv2_pipeline.h"
#include "woort_setting.h"

/* ========================================================================
 * 下降层的运行器
 * ======================================================================== */

typedef bool (*_woort_IRv2LowerSlot)(woort_IRv2LowerFunc_t* L);

typedef struct _woort_IRv2Slot_t
{
    woort_IRv2Stage_t m_stage;
    woort_IRv2Pass_t m_pass;      /* 开关 */
    _woort_IRv2LowerSlot m_run;

} _woort_IRv2Slot_t;

/* 下降层的插槽表：同一个阶段里按表里的顺序运行 */
static const _woort_IRv2Slot_t WOORT_IRv2_SLOTS[] =
{
    { WOORT_IRV2_STAGE_PARAM_PRUNING, WOORT_IRV2_PASS_PARAM_PRUNING, _woort_IRv2_prune_params },
    { WOORT_IRV2_STAGE_OUT_OF_SSA, WOORT_IRV2_PASS_PARAM_COALESCING, _woort_IRv2_coalesce_params },
    { WOORT_IRV2_STAGE_OUT_OF_SSA, WOORT_IRV2_PASS_DIRECT_WRITE, _woort_IRv2_direct_write },
    { WOORT_IRV2_STAGE_BLOCK_PLAN, WOORT_IRV2_PASS_COPY_HOISTING, _woort_IRv2_hoist_begin },
    { WOORT_IRV2_STAGE_BLOCK_PLAN, WOORT_IRV2_PASS_DEAD_CODE, _woort_IRv2_dead_code },
    { WOORT_IRV2_STAGE_BLOCK_PLAN, WOORT_IRV2_PASS_LOAD_BOX_FUSION, _woort_IRv2_load_box_fusion },
    { WOORT_IRV2_STAGE_BLOCK_PLAN, WOORT_IRV2_PASS_SINKING, _woort_IRv2_sinking },
    { WOORT_IRV2_STAGE_BLOCK_PLAN, WOORT_IRV2_PASS_BRANCH_FUSION, _woort_IRv2_branch_fusion },
    { WOORT_IRV2_STAGE_BLOCK_PLAN, WOORT_IRV2_PASS_DIV_CHECK, _woort_IRv2_div_check },
    { WOORT_IRV2_STAGE_TERMINATOR, WOORT_IRV2_PASS_COPY_HOISTING, _woort_IRv2_hoist_plan },

};

WOORT_NODISCARD bool _woort_IRv2_run_slots(
    woort_IRv2LowerFunc_t* L,
    woort_IRv2Stage_t stage)
{
    for (size_t i = 0; i < sizeof(WOORT_IRv2_SLOTS) / sizeof(WOORT_IRv2_SLOTS[0]); ++i)
    {
        const _woort_IRv2Slot_t* const slot = &WOORT_IRv2_SLOTS[i];
        if (slot->m_stage != stage || (L->m_slots & WOORT_IRV2_PASS_BIT(slot->m_pass)) == 0)
            continue;

        L->m_changed = false;
        if (!slot->m_run(L))
            return false;

        /* 改动了 IR：块参数的活性是按改动之前的参数与编号算的，不能再用了 */
        if (L->m_changed)
        {
            L->m_live_valid = false;
            if (!_woort_IRv2_verify_lowered(L))
                return false;
        }
    }

    return true;
}

WOORT_NODISCARD uint32_t _woort_IRv2_lower_slots(
    const woort_IRv2Compiler* c)
{
    uint32_t slots = _woort_setting_get_optimize_passes();

    /* 调试变量模式保留变量独占的帧槽与调用栈帧的结构：出 SSA 的三个插槽不运行 */
    if (c->m_debug_variables)
    {
        slots &= ~(WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_PARAM_PRUNING) |
            WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_PARAM_COALESCING) |
            WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_DIRECT_WRITE));
    }

    return slots;
}

/* ========================================================================
 * 模块层
 * ======================================================================== */

typedef bool (*_woort_IRv2ModuleSlot)(woort_IRv2Function* f, woort_IRv2Cfg_t* cfg, bool* out_changed);

/* 跑模块层的一个插槽（开关关着时什么都不做）。返回 false 表示 OOM */
WOORT_NODISCARD static bool _run_pass(
    woort_IRv2Function* f,
    woort_IRv2Cfg_t* cfg,
    woort_IRv2Pass_t pass,
    _woort_IRv2ModuleSlot slot)
{
    if ((_woort_setting_get_optimize_passes() & WOORT_IRV2_PASS_BIT(pass)) == 0)
        return true;

    /* 指向这个函数，把分析补齐：新插入的块下标还是 0，先重编 */
    _woort_IRv2_reindex_blocks(f);
    if (!_woort_IRv2_cfg_reset(cfg, f) || !_woort_IRv2_cfg_ensure(cfg, _WOORT_IRV2_ANALYSIS_ALL))
        return false;

    bool changed = false;
    if (!slot(f, cfg, &changed))
        return false;

    if (changed)
    {
        /* 改动了 IR：下标重编，分析缓冲区按新的块数重配并作废；Debug 构建下补齐之后校验 */
        _woort_IRv2_reindex_blocks(f);
        if (!_woort_IRv2_cfg_reset(cfg, f) ||
            !_woort_IRv2_cfg_ensure(cfg, _WOORT_IRV2_ANALYSIS_ALL) || !_woort_IRv2_verify(cfg))
        {
            return false;
        }
    }

    return true;
}

WOORT_NODISCARD bool _woort_IRv2_run_module(
    woort_IRv2Compiler* c)
{
    woort_IRv2CallGraph_t graph;
    if (!_woort_IRv2_callgraph(&graph, c))
        return false;

    woort_IRv2Cfg_t cfg;
    _woort_IRv2_cfg_init(&cfg);

    woort_IRv2Inline_t in;
    bool ok = _woort_IRv2_inline_begin(&in, c, &graph);

    /* 调用图层：按分量的逆拓扑序逐个函数，先内联再化简——先被调方、后调用方 */
    for (uint32_t rank = 0; ok && rank < graph.m_count; ++rank)
    {
        const uint32_t index = graph.m_order[rank];
        woort_IRv2Function* const f =
            *(woort_IRv2Function* const*)_woort_vector_at(&c->m_functions, index);

        if (in.m_compiler != NULL && graph.m_has_calls[index])
            ok = _woort_IRv2_inline_caller(&in, f);

        /* 化简作用于每个函数：内联出来的接续块与常量在这里融掉，其余的函数折叠常量、剪枝 */
        if (ok)
            ok = _run_pass(f, &cfg, WOORT_IRV2_PASS_SIMPLIFY, _woort_IRv2_simplify);
    }

    /* 函数层：逐个函数。调试变量模式保留调用栈帧的结构，不消除尾递归 */
    for (uint32_t rank = 0; ok && rank < graph.m_count; ++rank)
    {
        woort_IRv2Function* const f = *(woort_IRv2Function* const*)
            _woort_vector_at(&c->m_functions, graph.m_order[rank]);

        ok = _run_pass(f, &cfg, WOORT_IRV2_PASS_IDENTITY_CALL, _woort_IRv2_identity_call) &&
            _run_pass(f, &cfg, WOORT_IRV2_PASS_BUILTIN_LENGTH, _woort_IRv2_builtin_length) &&
            (c->m_debug_variables ||
                _run_pass(f, &cfg, WOORT_IRV2_PASS_TAIL_RECURSION, _woort_IRv2_tailrec)) &&
            _run_pass(f, &cfg, WOORT_IRV2_PASS_LOOP_ROTATION, _woort_IRv2_rotate_loops);
    }

    _woort_IRv2_inline_end(&in);
    _woort_IRv2_cfg_deinit(&cfg);
    _woort_IRv2_callgraph_deinit(&graph);

    /* 收尾：常量在函数之间共用一份计数，插槽里改成指向常量的操作数让各函数的份额混在一起，统一重算 */
    return ok && _woort_IRv2_recount_constants(c);
}
