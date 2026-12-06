#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "woort_irv2_pass.h"

typedef enum _woort_HaltPanicVMMode
{
    WOORT_HALT_PANIC_VM_MODE_DONOT_HALT,
    WOORT_HALT_PANIC_VM_MODE_VM_ITSELF,
    WOORT_HALT_PANIC_VM_MODE_PROCESS,
    WOORT_HALT_PANIC_VM_MODE_SIGNAL,

} _woort_HaltPanicVMMode;

/*
 * Centralised runtime settings.  Grouping the individual knobs into one
 * struct makes _woort_setting_reset_to_default a single assignment and
 * prevents the "forgot to reset one field" class of bug.
 */
/*
 * IRv2 直接调用（woort_IRv2_call）的内联挡位：
 *   0  不内联；
 *   1  只内联标注为要内联的函数（woort_IRv2_function_set_inline）；
 *   2  在 1 的基础上，IRv2 自己判断哪些调用值得内联。
 * 标注为强制内联的函数不看这个挡位。
 */
#define WOORT_SETTING_INLINE_CALL_OFF      0
#define WOORT_SETTING_INLINE_CALL_MARKED   1
#define WOORT_SETTING_INLINE_CALL_HEURISTIC 2

/*
 * IRv2 其余的可选优化（woort_irv2_pass.h 的 _woort_IRv2Pass），一位一个：m_optimize_passes 里为 1 的运行。
 */
typedef struct woort_Settings
{
    bool                    m_enable_jit;
    bool                    m_hook_ctrl_c_bring_up_debugger;
    _woort_HaltPanicVMMode  m_halt_panic_vm_mode;
    size_t                  m_max_reserved_memory_in_mb;
    int                     m_optimize_inline_call;
    uint32_t                m_optimize_passes;
} woort_Settings;

extern woort_Settings g_woort_settings;

void _woort_setting_reset_to_default(void);
