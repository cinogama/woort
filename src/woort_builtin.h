#pragma once

#include "woort.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Bootup/shutdown called from woort_init / woort_shutdown.
 * Registers the "woolang" fake library with built-in native functions.
 */
WOORT_NODISCARD bool _woort_builtin_bootup(int argc, /* OPTIONAL: argc == 0 */ char** argv);
void _woort_builtin_shutdown(void);

/*
 * Get the handle of the built-in "woolang" fake library.
 * Returns NULL if woort_init has not been called yet.
 */
WOORT_NODISCARD /* OPTIONAL */ woort_Dylib* woort_get_builtin_lib(void);

/* The built-in natives that stand for an instruction of their own. */
typedef enum woort_BuiltinCall_t
{
    WOORT_BUILTIN_CALL_RETURN_IT_SELF,   /* woostd_return_it_self */
    WOORT_BUILTIN_CALL_VEC_LEN,          /* woostd_array_len */
    WOORT_BUILTIN_CALL_MAP_LEN,          /* woostd_map_len */
    WOORT_BUILTIN_CALL_STR_LEN,          /* woostd_str_char_len */
    WOORT_BUILTIN_CALL_VEC_EMPTY,        /* woostd_array_empty */
    WOORT_BUILTIN_CALL_MAP_EMPTY,        /* woostd_map_empty */

} woort_BuiltinCall_t;

/*
 * Whether function is one of the built-in natives that IRv2 replaces with an instruction
 * (woort_BuiltinCall_t). On success *out_call says which one.
 */
WOORT_NODISCARD bool _woort_builtin_call_kind(
    woort_NativeFunction function,
    woort_BuiltinCall_t* out_call);

#ifdef __cplusplus
}
#endif
