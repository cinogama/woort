#pragma once

#include "woort.h"
#include "woort_irv2.h"
#include "woort_irv2_pass.h"

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef enum woort_HaltPanicVMMode_t
{
    WOORT_HALT_PANIC_VM_MODE_DONOT_HALT,
    WOORT_HALT_PANIC_VM_MODE_VM_ITSELF,
    WOORT_HALT_PANIC_VM_MODE_PROCESS,
    WOORT_HALT_PANIC_VM_MODE_SIGNAL,

} woort_HaltPanicVMMode_t;

/*
 * IRv2 直接调用（woort_IRv2_call）的内联挡位：
 *   0  不内联；
 *   1  只内联标注为要内联的函数（woort_IRv2_function_set_inline）；
 *   2  在 1 的基础上，IRv2 自己判断哪些调用值得内联。
 * 标注为强制内联的函数不看这个挡位。
 */
typedef enum woort_SettingInlineCall_t
{
    WOORT_SETTING_INLINE_CALL_OFF,
    WOORT_SETTING_INLINE_CALL_MARKED,
    WOORT_SETTING_INLINE_CALL_HEURISTIC,

} woort_SettingInlineCall_t;

/*
 * --woort-optimize <0|1|2|3> 的优化总挡位：同时预设插槽开关与内联挡位，
 * 同一命令行里写在后面的逐项开关可以覆盖对应的设置。
 *   0  全部插槽关闭，内联挡位 0；
 *   1  除尾递归消除、循环旋转外的全部插槽，内联挡位 0；
 *   2  全部插槽，内联挡位 1；
 *   3  全部插槽，内联挡位 2。
 */
typedef enum woort_SettingOptimizeLevel_t
{
    WOORT_SETTING_OPTIMIZE_LEVEL_0,
    WOORT_SETTING_OPTIMIZE_LEVEL_1,
    WOORT_SETTING_OPTIMIZE_LEVEL_2,
    WOORT_SETTING_OPTIMIZE_LEVEL_3,

} woort_SettingOptimizeLevel_t;

/*
 * 运行期设置。唯一的实例在 woort_setting.c 里，别处只经下面的函数读写：
 * 这些读取都不在热路径上，不值得为它们暴露全局变量。
 */
void _woort_setting_reset_to_default(void);

WOORT_NODISCARD bool _woort_setting_get_enable_jit(void);
void _woort_setting_set_enable_jit(bool enable);

WOORT_NODISCARD bool _woort_setting_get_hook_ctrl_c_bring_up_debugger(void);
void _woort_setting_set_hook_ctrl_c_bring_up_debugger(bool enable);

WOORT_NODISCARD woort_HaltPanicVMMode_t _woort_setting_get_halt_panic_vm_mode(void);
void _woort_setting_set_halt_panic_vm_mode(woort_HaltPanicVMMode_t mode);

WOORT_NODISCARD size_t _woort_setting_get_max_reserved_memory_in_mb(void);
void _woort_setting_set_max_reserved_memory_in_mb(size_t size_in_mb);

WOORT_NODISCARD woort_SettingInlineCall_t _woort_setting_get_optimize_inline_call(void);
void _woort_setting_set_optimize_inline_call(woort_SettingInlineCall_t level);

/*
 * IRv2 其余的可选优化（woort_irv2_pass.h 的 woort_IRv2Pass_t），一位一个：为 1 的运行。
 */
WOORT_NODISCARD uint32_t _woort_setting_get_optimize_passes(void);
void _woort_setting_set_optimize_passes(uint32_t passes);

/* 按总挡位同时设置插槽开关与内联挡位 */
void _woort_setting_set_optimize_level(woort_SettingOptimizeLevel_t level);

/*
 * IRv2 的调试等级：编译器以 WOORT_IRv2_DEBUG_DEFAULT 建立时用它（woort_IRv2_compiler），
 * 命令行 --woort-debug-level <0|1|2|3|4> 设置（取值就是枚举值，0 表示构建的默认值）。
 * 这里存的都是具体的等级，不会是 WOORT_IRv2_DEBUG_DEFAULT。
 */
WOORT_NODISCARD woort_IRv2DebugLevel _woort_setting_get_default_debug_level(void);
void _woort_setting_set_default_debug_level(woort_IRv2DebugLevel level);
