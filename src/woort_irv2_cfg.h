#pragma once

/*
 * woort_irv2_cfg.h
 *
 * IRv2 的 IR 基础层：分析。一个函数的 CFG 分析（可达块、逆后序、支配树）与模块的调用图。
 *
 * 一个函数的分析放在 woort_IRv2Cfg_t 里：缓冲区按需增长、换函数时复用，结果按需计算——
 * 改了 IR 而块数没有超过缓冲区的容量就 _woort_IRv2_cfg_invalidate，要用时 _woort_IRv2_cfg_ensure；
 * 加了块、块数可能超过容量的改动之后要重新 _woort_IRv2_cfg_reset。模块层的插槽用它；
 * 下降核心的上下文里也有一份（woort_irv2_lower.h），下降一个函数期间有效。
 */

#include "woort_irv2_core.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 分析的种类（掩码）；后面的依赖前面的 */
#define _WOORT_IRV2_ANALYSIS_REACH 0x01u   /* 可达块 */
#define _WOORT_IRV2_ANALYSIS_ORDER 0x02u   /* 可达块的逆后序 */
#define _WOORT_IRV2_ANALYSIS_DOM   0x04u   /* 支配树 */

#define _WOORT_IRV2_ANALYSIS_ALL \
    (_WOORT_IRV2_ANALYSIS_REACH | _WOORT_IRV2_ANALYSIS_ORDER | _WOORT_IRV2_ANALYSIS_DOM)

/*
 * 块 b 的第 n 条出边的目标（n 从 0 起）：先是各条 once 的边（按指令顺序），然后终结指令的边
 * （cond_br 先真后假）。没有第 n 条时返回 NULL。
 */
WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Block* _woort_IRv2_successor(
    const woort_IRv2Block* b,
    uint32_t n);

/*
 * 从入口出发标记可达的块（reach 按块的 m_index，这里先清零），返回可达块数。
 * scratch 是块数大小的缓冲区，当遍历栈用。块的下标必须有效。
 */
WOORT_NODISCARD uint32_t _woort_IRv2_reach(
    const woort_IRv2Function* f,
    bool* reach,
    const woort_IRv2Block** scratch);

/* 一个函数的 CFG 分析：缓冲区按需增长，换一个函数时复用 */
typedef struct woort_IRv2Cfg_t
{
    /* OPTIONAL */ const woort_IRv2Function* m_f;   /* 还没有指向函数时为 NULL */
    uint32_t m_capacity;         /* 下面几个数组的元素个数 */

    /* OPTIONAL */ bool* m_reach;                    /* 按块下标：从入口可达 */
    /* OPTIONAL */ uint32_t* m_order;                /* 名次 → 块下标 */
    /* OPTIONAL */ uint32_t* m_rpo;                  /* 块下标 → 名次 */
    /* OPTIONAL */ int32_t* m_idom;                  /* 直接支配者：入口块指向自己，不可达的块为 -1 */
    /* OPTIONAL */ const woort_IRv2Block** m_scratch;  /* 遍历栈 */

    uint32_t m_reachable_count;  /* 可达块数 */
    uint32_t m_valid;            /* _WOORT_IRV2_ANALYSIS_*：哪些分析还有效 */

} woort_IRv2Cfg_t;

void _woort_IRv2_cfg_init(woort_IRv2Cfg_t* cfg);
void _woort_IRv2_cfg_deinit(woort_IRv2Cfg_t* cfg);

/*
 * 指向另一个函数（块的下标必须有效），已有的分析全部失效；
 * 缓冲区放不下更大的函数时重新分配。返回 false 表示 OOM：容量没有更新，此后的 ensure 是误用
 * （Debug 构建下断言），调用方必须就此停下。
 */
WOORT_NODISCARD bool _woort_IRv2_cfg_reset(
    woort_IRv2Cfg_t* cfg,
    const woort_IRv2Function* f);

/*
 * 改了 IR：这些分析（连同依赖它们的后面的那些）不再有效。
 * 缓冲区不动，所以只用于块数没有超过容量的改动；加了块、块数可能超过容量时用 _woort_IRv2_cfg_reset
 */
void _woort_IRv2_cfg_invalidate(
    woort_IRv2Cfg_t* cfg,
    uint32_t analyses);

/*
 * 把缺的分析补上：必须已经用 _woort_IRv2_cfg_reset 指向一个函数，此后函数的块数没有超过缓冲区的容量，
 * 两条都是误用（Debug 构建下断言）。返回 false 表示 OOM
 */
WOORT_NODISCARD bool _woort_IRv2_cfg_ensure(
    woort_IRv2Cfg_t* cfg,
    uint32_t analyses);

/* 块 a 是否支配块 b（两者都可达）；支配树必须有效 */
WOORT_NODISCARD bool _woort_IRv2_cfg_dominates(
    const woort_IRv2Cfg_t* cfg,
    uint32_t a,
    uint32_t b);

/*
 * Debug 构建下校验函数（woort_irv2_verify.c）：可达块都有终结指令，入口块没有前驱，
 * 每个操作数都被它的定义支配。三种分析必须有效。Release 构建不校验（误用的结果未定义），恒为 true。
 */
WOORT_NODISCARD bool _woort_IRv2_verify(
    const woort_IRv2Cfg_t* cfg);

/* 模块的调用图 */
typedef struct woort_IRv2CallGraph_t
{
    uint32_t m_count;                          /* 函数个数 */

    /* 按函数下标 */
    /* OPTIONAL */ uint32_t* m_scc;            /* 强连通分量的下标：逆拓扑序，被调方的分量在前 */
    /* OPTIONAL */ uint32_t* m_call_sites;     /* 模块里指向它的调用点总数 */
    /* OPTIONAL */ bool* m_has_calls;          /* 可达块里有直接调用 */

    /* OPTIONAL */ uint32_t* m_order;          /* 函数的处理顺序：按分量的逆拓扑序，同一分量里按函数下标 */

} woort_IRv2CallGraph_t;

/*
 * 建调用图：每个函数可达块里的直接调用。*g 先清零。
 * 调用方的块下标由此有效。返回 false 表示 OOM。
 */
WOORT_NODISCARD bool _woort_IRv2_callgraph(
    woort_IRv2CallGraph_t* g,
    const woort_IRv2Compiler* c);

void _woort_IRv2_callgraph_deinit(
    woort_IRv2CallGraph_t* g);
