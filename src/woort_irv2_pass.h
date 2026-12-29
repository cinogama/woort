#pragma once

/*
 * woort_irv2_pass.h
 *
 * 可选优化（插槽）的编号：_woort_setting_get_optimize_passes() 的掩码里的一位，命令行开关
 * --woort-optimize-<名字> <0|1> 逐项开关（名字表在 src/woort.c）；总挡位 --woort-optimize <0|1|2|3>
 * 的预设见 src/woort_setting.c，新增插槽时在那里决定第 1 挡是否开启它。
 * 插槽大多在 IRv2 里，超指令合并在 LIR 的 finish 里（woort_ir_super.c）。
 * 内联不走位：它有挡位（_woort_setting_get_optimize_inline_call()）。
 * 这个文件只有编号，哪一层都可以包含。
 */

#include <stdint.h>

typedef enum woort_IRv2Pass_t
{
    WOORT_IRV2_PASS_SIMPLIFY = 0,        /* 化简：折叠常量、剪掉常量条件分支、削减平凡的块参数、合并直线块 */
    WOORT_IRV2_PASS_TAIL_RECURSION,      /* 尾递归消除：直接自尾调用换成回边 */
    WOORT_IRV2_PASS_LOOP_ROTATION,       /* 循环旋转 */
    WOORT_IRV2_PASS_PARAM_PRUNING,       /* 削减平凡的块参数 */
    WOORT_IRV2_PASS_PARAM_COALESCING,    /* 块参数共用寄存器 */
    WOORT_IRV2_PASS_DIRECT_WRITE,        /* 定义直接写进目标块参数的寄存器 */
    WOORT_IRV2_PASS_DEAD_CODE,           /* 删除没人用的结果 */
    WOORT_IRV2_PASS_LOAD_BOX_FUSION,     /* 字段读取装箱融合 */
    WOORT_IRV2_PASS_SINKING,             /* 下沉 */
    WOORT_IRV2_PASS_BRANCH_FUSION,       /* 分支融合 */
    WOORT_IRV2_PASS_COPY_HOISTING,       /* 搬运提前 */
    WOORT_IRV2_PASS_DIV_CHECK,           /* 除法检查省略 */
    WOORT_IRV2_PASS_IDENTITY_CALL,       /* 身份调用消除：woostd_return_it_self 的单实参调用留下实参本身 */
    WOORT_IRV2_PASS_BUILTIN_LENGTH,      /* 长度调用替换：内置长度与判空函数的单实参调用换成对应的指令 */
    WOORT_IRV2_PASS_SUPER_INSTRUCTION,   /* 超指令合并：LIR 把字段读取并进算术、把加载并进长度指令 */

    WOORT_IRV2_PASS_COUNT

} woort_IRv2Pass_t;

/* 插槽 pass 对应的位 */
#define WOORT_IRV2_PASS_BIT(pass) (UINT32_C(1) << (pass))

/* 全部插槽 */
#define WOORT_IRV2_PASS_ALL (WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_COUNT) - 1u)
