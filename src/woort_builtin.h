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
    WOORT_BUILTIN_CALL_BIT_OR,           /* woostd_bit_or */
    WOORT_BUILTIN_CALL_BIT_AND,          /* woostd_bit_and */
    WOORT_BUILTIN_CALL_BIT_XOR,          /* woostd_bit_xor */
    WOORT_BUILTIN_CALL_BIT_NOT,          /* woostd_bit_not */
    WOORT_BUILTIN_CALL_BIT_SHL,          /* woostd_bit_shl */
    WOORT_BUILTIN_CALL_BIT_SHR,          /* woostd_bit_shr */
    WOORT_BUILTIN_CALL_BIT_ASHR,         /* woostd_bit_ashr */

    /* woostd_map_set_<key><value>: i, r, b and x are INT, REAL, BOOL and DYN, in that order */
    WOORT_BUILTIN_CALL_MAP_SET_II,       /* woostd_map_set_ii */
    WOORT_BUILTIN_CALL_MAP_SET_IR,       /* woostd_map_set_ir */
    WOORT_BUILTIN_CALL_MAP_SET_IB,       /* woostd_map_set_ib */
    WOORT_BUILTIN_CALL_MAP_SET_IX,       /* woostd_map_set_ix */
    WOORT_BUILTIN_CALL_MAP_SET_RI,       /* woostd_map_set_ri */
    WOORT_BUILTIN_CALL_MAP_SET_RR,       /* woostd_map_set_rr */
    WOORT_BUILTIN_CALL_MAP_SET_RB,       /* woostd_map_set_rb */
    WOORT_BUILTIN_CALL_MAP_SET_RX,       /* woostd_map_set_rx */
    WOORT_BUILTIN_CALL_MAP_SET_BI,       /* woostd_map_set_bi */
    WOORT_BUILTIN_CALL_MAP_SET_BR,       /* woostd_map_set_br */
    WOORT_BUILTIN_CALL_MAP_SET_BB,       /* woostd_map_set_bb */
    WOORT_BUILTIN_CALL_MAP_SET_BX,       /* woostd_map_set_bx */
    WOORT_BUILTIN_CALL_MAP_SET_XI,       /* woostd_map_set_xi */
    WOORT_BUILTIN_CALL_MAP_SET_XR,       /* woostd_map_set_xr */
    WOORT_BUILTIN_CALL_MAP_SET_XB,       /* woostd_map_set_xb */
    WOORT_BUILTIN_CALL_MAP_SET_XX,       /* woostd_map_set_xx */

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
