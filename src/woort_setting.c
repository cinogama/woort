#include "woort_setting.h"

#include <assert.h>

#ifdef NDEBUG
#   define WOORT_SETTING_DEFAULT_ENABLE_JIT true
#   define WOORT_SETTING_DEFAULT_INLINE_CALL WOORT_SETTING_INLINE_CALL_HEURISTIC
#   define WOORT_SETTING_DEFAULT_OPTIMIZE_PASSES WOORT_IRV2_PASS_ALL
/* Release 构建留函数名与源码位置：调用栈里报得出是哪个函数的哪一行，不带变量 */
#   define WOORT_SETTING_DEFAULT_DEBUG_LEVEL WOORT_IRv2_DEBUG_LOCATIONS
#else
#   define WOORT_SETTING_DEFAULT_ENABLE_JIT false
#   define WOORT_SETTING_DEFAULT_INLINE_CALL WOORT_SETTING_INLINE_CALL_OFF
/* Debug 构建全部保留 */
#   define WOORT_SETTING_DEFAULT_DEBUG_LEVEL WOORT_IRv2_DEBUG_FULL
/* Debug 构建全部关闭：代码走朴素路径，便于调试 */
#   define WOORT_SETTING_DEFAULT_OPTIMIZE_PASSES 0u
#endif

/* 总挡位 1（--woort-optimize 1）：除尾递归消除、循环旋转之外的全部插槽 */
static const uint32_t WOORT_SETTING_OPTIMIZE_LEVEL_1_PASSES = WOORT_IRV2_PASS_ALL &
    ~(WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_TAIL_RECURSION) |
      WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_LOOP_ROTATION));

/*
 * 运行期设置。唯一的实例在下面，别处只经本文件的函数读写。
 * 各项集中在一个结构体里，恢复默认值（_woort_setting_reset_to_default）时不容易漏掉某一项。
 */
typedef struct _woort_Settings_t
{
    bool                        m_enable_jit;
    bool                        m_hook_ctrl_c_bring_up_debugger;
    woort_HaltPanicVMMode_t      m_halt_panic_vm_mode;
    size_t                      m_max_reserved_memory_in_mb;
    woort_SettingInlineCall_t    m_optimize_inline_call;
    uint32_t                    m_optimize_passes;
    woort_IRv2DebugLevel        m_default_debug_level;
} _woort_Settings_t;

static _woort_Settings_t s_settings = {
    .m_enable_jit                   = WOORT_SETTING_DEFAULT_ENABLE_JIT,
    .m_hook_ctrl_c_bring_up_debugger = true,
    .m_halt_panic_vm_mode           = WOORT_HALT_PANIC_VM_MODE_DONOT_HALT,
    .m_max_reserved_memory_in_mb    = 1024,
    .m_optimize_inline_call         = WOORT_SETTING_DEFAULT_INLINE_CALL,
    .m_optimize_passes              = WOORT_SETTING_DEFAULT_OPTIMIZE_PASSES,
    .m_default_debug_level          = WOORT_SETTING_DEFAULT_DEBUG_LEVEL,
};

void _woort_setting_reset_to_default(void)
{
    s_settings.m_hook_ctrl_c_bring_up_debugger = true;
    s_settings.m_halt_panic_vm_mode = WOORT_HALT_PANIC_VM_MODE_DONOT_HALT;
    s_settings.m_max_reserved_memory_in_mb = 1024;
    s_settings.m_enable_jit = WOORT_SETTING_DEFAULT_ENABLE_JIT;
    s_settings.m_optimize_inline_call = WOORT_SETTING_DEFAULT_INLINE_CALL;
    s_settings.m_optimize_passes = WOORT_SETTING_DEFAULT_OPTIMIZE_PASSES;
    s_settings.m_default_debug_level = WOORT_SETTING_DEFAULT_DEBUG_LEVEL;
}

WOORT_NODISCARD bool _woort_setting_get_enable_jit(void)
{
    return s_settings.m_enable_jit;
}

void _woort_setting_set_enable_jit(bool enable)
{
    s_settings.m_enable_jit = enable;
}

WOORT_NODISCARD bool _woort_setting_get_hook_ctrl_c_bring_up_debugger(void)
{
    return s_settings.m_hook_ctrl_c_bring_up_debugger;
}

void _woort_setting_set_hook_ctrl_c_bring_up_debugger(bool enable)
{
    s_settings.m_hook_ctrl_c_bring_up_debugger = enable;
}

WOORT_NODISCARD woort_HaltPanicVMMode_t _woort_setting_get_halt_panic_vm_mode(void)
{
    return s_settings.m_halt_panic_vm_mode;
}

void _woort_setting_set_halt_panic_vm_mode(woort_HaltPanicVMMode_t mode)
{
    s_settings.m_halt_panic_vm_mode = mode;
}

WOORT_NODISCARD size_t _woort_setting_get_max_reserved_memory_in_mb(void)
{
    return s_settings.m_max_reserved_memory_in_mb;
}

void _woort_setting_set_max_reserved_memory_in_mb(size_t size_in_mb)
{
    s_settings.m_max_reserved_memory_in_mb = size_in_mb;
}

WOORT_NODISCARD woort_SettingInlineCall_t _woort_setting_get_optimize_inline_call(void)
{
    return s_settings.m_optimize_inline_call;
}

void _woort_setting_set_optimize_inline_call(woort_SettingInlineCall_t level)
{
    s_settings.m_optimize_inline_call = level;
}

WOORT_NODISCARD uint32_t _woort_setting_get_optimize_passes(void)
{
    return s_settings.m_optimize_passes;
}

void _woort_setting_set_optimize_passes(uint32_t passes)
{
    s_settings.m_optimize_passes = passes;
}

void _woort_setting_set_optimize_level(woort_SettingOptimizeLevel_t level)
{
    switch (level)
    {
    case WOORT_SETTING_OPTIMIZE_LEVEL_0:
        s_settings.m_optimize_passes = 0;
        s_settings.m_optimize_inline_call = WOORT_SETTING_INLINE_CALL_OFF;
        break;
    case WOORT_SETTING_OPTIMIZE_LEVEL_1:
        s_settings.m_optimize_passes = WOORT_SETTING_OPTIMIZE_LEVEL_1_PASSES;
        s_settings.m_optimize_inline_call = WOORT_SETTING_INLINE_CALL_OFF;
        break;
    case WOORT_SETTING_OPTIMIZE_LEVEL_2:
        s_settings.m_optimize_passes = WOORT_IRV2_PASS_ALL;
        s_settings.m_optimize_inline_call = WOORT_SETTING_INLINE_CALL_MARKED;
        break;
    case WOORT_SETTING_OPTIMIZE_LEVEL_3:
        s_settings.m_optimize_passes = WOORT_IRV2_PASS_ALL;
        s_settings.m_optimize_inline_call = WOORT_SETTING_INLINE_CALL_HEURISTIC;
        break;
    default:
        assert(false && "Unknown optimize level.");
        break;
    }
}

WOORT_NODISCARD woort_IRv2DebugLevel _woort_setting_get_default_debug_level(void)
{
    return s_settings.m_default_debug_level;
}

void _woort_setting_set_default_debug_level(woort_IRv2DebugLevel level)
{
    /* 设置里只存具体的等级：WOORT_IRv2_DEBUG_DEFAULT 在这里换成构建的默认值 */
    s_settings.m_default_debug_level =
        level == WOORT_IRv2_DEBUG_DEFAULT ? WOORT_SETTING_DEFAULT_DEBUG_LEVEL : level;
}
