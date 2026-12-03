#include "woort_setting.h"

#ifdef NDEBUG
#   define WOORT_SETTING_DEFAULT_ENABLE_JIT true
#   define WOORT_SETTING_DEFAULT_INLINE_CALL WOORT_SETTING_INLINE_CALL_HEURISTIC
#   define WOORT_SETTING_DEFAULT_TAIL_RECURSION true
#else
#   define WOORT_SETTING_DEFAULT_ENABLE_JIT false
#   define WOORT_SETTING_DEFAULT_INLINE_CALL WOORT_SETTING_INLINE_CALL_OFF
#   define WOORT_SETTING_DEFAULT_TAIL_RECURSION false
#endif

woort_Settings g_woort_settings = {
    .m_enable_jit                   = WOORT_SETTING_DEFAULT_ENABLE_JIT,
    .m_hook_ctrl_c_bring_up_debugger = true,
    .m_halt_panic_vm_mode           = WOORT_HALT_PANIC_VM_MODE_DONOT_HALT,
    .m_max_reserved_memory_in_mb    = 1024,
    .m_optimize_inline_call         = WOORT_SETTING_DEFAULT_INLINE_CALL,
    .m_optimize_tail_recursion      = WOORT_SETTING_DEFAULT_TAIL_RECURSION,
};

void _woort_setting_reset_to_default(void)
{
    g_woort_settings.m_hook_ctrl_c_bring_up_debugger = true;
    g_woort_settings.m_halt_panic_vm_mode = WOORT_HALT_PANIC_VM_MODE_DONOT_HALT;
    g_woort_settings.m_max_reserved_memory_in_mb = 1024;
    g_woort_settings.m_enable_jit = WOORT_SETTING_DEFAULT_ENABLE_JIT;
    g_woort_settings.m_optimize_inline_call = WOORT_SETTING_DEFAULT_INLINE_CALL;
    g_woort_settings.m_optimize_tail_recursion = WOORT_SETTING_DEFAULT_TAIL_RECURSION;
}
