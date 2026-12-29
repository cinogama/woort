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

/*
 * Whether function is the built-in woostd_return_it_self native.
 */
WOORT_NODISCARD bool _woort_builtin_is_return_it_self(woort_NativeFunction function);

/* The built-in natives that only look at a container's length. */
typedef enum woort_BuiltinLength_t
{
    WOORT_BUILTIN_LENGTH_VEC,         /* woostd_array_len */
    WOORT_BUILTIN_LENGTH_MAP,         /* woostd_map_len */
    WOORT_BUILTIN_LENGTH_STRING,      /* woostd_str_char_len */
    WOORT_BUILTIN_LENGTH_VEC_EMPTY,   /* woostd_array_empty */
    WOORT_BUILTIN_LENGTH_MAP_EMPTY,   /* woostd_map_empty */

} woort_BuiltinLength_t;

/*
 * Whether function is one of the built-in length natives (woort_BuiltinLength_t).
 * On success *out_length says which one.
 */
WOORT_NODISCARD bool _woort_builtin_length_kind(
    woort_NativeFunction function,
    woort_BuiltinLength_t* out_length);

#ifdef __cplusplus
}
#endif
