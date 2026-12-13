#pragma once

/*
woort_value_types.h
*/

#include "woort.h"

#include "woort_gc_units_types.h"
#ifndef __cplusplus
#   include "woort_atomic.h"
#endif

#include <stdint.h>
#include <stdbool.h>

typedef uint64_t woort_BoxedValue_t;
typedef uint64_t woort_BoxedFloat63_t;
typedef uint64_t woort_BoxedInt62_t;
typedef uint64_t woort_BoxedBool_t;

typedef struct woort_GCString_t woort_GCString_t;
typedef struct woort_GCMap_t woort_GCMap_t;
typedef struct woort_GCVec_t woort_GCVec_t;
typedef struct woort_GCStruct_t woort_GCStruct_t;
typedef struct woort_GCClosure_t woort_GCClosure_t;
typedef struct woort_GCHandle_t woort_GCHandle_t;

typedef union woort_DynBox_t
{
    woort_BoxedValue_t m_boxed;

}woort_DynBox_t;

/* woort_CallWay（WOORT_CALL_WAY_NEAR / FAR / FROM_NATIVE）定义于公开头文件 woort.h：
   调用栈 trace 会把各帧的调用方式报告给外部 */

typedef struct woort_RetBP_t
{
    woort_CallWay   m_way;
    uint32_t        m_bp_offset;

} woort_RetBP_t;

union woort_Value
{
    woort_Value*            m_pvalue;
    woort_GCUnit_t*           m_gcinstance;
    woort_Int               m_integer;
    woort_Real              m_real;
    const woort_GCString_t*   m_string;
    woort_GCVec_t*            m_vec;
    woort_GCMap_t*            m_map;
    woort_GCStruct_t*         m_struct;
    const woort_GCClosure_t*  m_closure;
    const woort_GCHandle_t*   m_gchandle;

    const woort_Bytecode*   m_script_function;
    woort_NativeFunction    m_native_function;
    woort_JitFunction       m_jit_function;

    woort_DynBox_t            m_dynamic;

    woort_RetBP_t             m_ret_bp;
    
    /* OPTIONAL, NULL if call from external */
    const void*             m_ret_addr;

#ifndef __cplusplus
    woort_AtomicInt64_t       m_atomic_i64;
#endif
};

#ifdef __cplusplus
static_assert
#else
_Static_assert(sizeof(woort_AtomicInt64_t) == sizeof(woort_Int),
    "_Atomic int64_t must be 8 bytes; otherwise the C union diverges from C++");
_Static_assert
#endif
(sizeof(woort_Value) == sizeof(uint64_t),
    "woort_Value must stay 8 bytes in both C and C++ (cross-TU ABI invariant)");

/* 扩展装箱类型：用于存储超出内联范围的整数或浮点数 */
typedef struct woort_BoxedExValue_t
{
    woort_GCUnit_t m_unit;
    bool m_is_int;
    union
    {
        woort_Real m_real;
        woort_Int m_int;
    };
} woort_BoxedExValue_t;
