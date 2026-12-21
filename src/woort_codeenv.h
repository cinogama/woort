#pragma once

/*
woort_codeenv.h
*/

#include "woort.h"
#include "woort_ir.h"

#include "woort_diagnosis.h"
#include "woort_opcode_formal.h"
#include "woort_value.h"
#include "woort_vector.h"
#include "woort_atomic.h"
#include "woort_gc_units.h"
#include "woort_hashmap.h"
#include "woort_ir_srcloc.h"
#include "woort_jit.h"
#include "woort_threads.h"

#include <stdbool.h>

/**
 * @brief Function boundary descriptor for mapping bytecode offsets to function names.
 *
 * Entries are sorted by m_offset_begin in ascending order.
 * A bytecode offset belongs to a function if offset >= m_offset_begin
 * and offset < m_offset_begin + m_code_length.
 */
typedef struct woort_FunctionBoundary_t
{
    uint32_t m_offset_begin;           /**< @brief Bytecode offset where the function starts. */
    uint32_t m_code_length;            /**< @brief Length of the function's bytecode in words. */
    /* OPTIONAL */ const char* m_name; /**< @brief Function name (may be NULL if not specified). */

} woort_FunctionBoundary_t;

/*
 * 局部变量的位置区间是 woort_VarLocation_t（woort_ir_srcloc.h），在 woort_IRCompiler_finish() 里
 * 从两处收来：调试变量模式登记的变量（woort_IRFunction_record_local_var，整个函数是一个区间）
 * 和变量位置表（woort_IRFunction::m_var_locations，按名字排序，同名相邻的区间已经合并）。函数不逐条存：
 * 条目归在 woort_CodeEnvPDB_t::m_local_var_debug_info 里以函数的 woort_FunctionBoundary_t 为键的那一桶里。
 *
 * m_name 不会是 NULL：名字为 NULL 的条目（违约）或者 intern 失败的条目直接丢弃，不归档。
 * 停点处一个变量可读，当且仅当桶里有同名、并且区间包含停点的条目（_woort_var_location_holds）。
 */

/**
 * @brief Debug information for a static variable, mapping name to static index.
 *
 * Resolved during woort_IRCompiler_finish() from the compile-time
 * woort_IRCompiler_record_static_var() records.
 *
 * m_name is never NULL: entries with a NULL name (contract violation) or
 * whose name fails to intern are dropped instead of being archived.
 */
typedef struct woort_StaticVarDebugInfo_t
{
    const char* m_name; /**< @brief Variable name (interned into CodeEnv string pool). Never NULL. */
    woort_IRStaticIndex m_static_idx; /**< @brief Index into the static data area. */

} woort_StaticVarDebugInfo_t;

/*
 * 程序调试数据库（Program Debug Database）。
 * 封装 CodeEnv 中所有调试/源码映射相关数据。
 * 在 woort_CodeEnv 中以成员 m_pdb 的形式存在。
 */
typedef struct woort_CodeEnvPDB_t
{
    /* === 源码映射 === */
    /*
     * 合并的源码映射表，覆盖所有函数。
     * 由 _woort_CodeEnv_set_source_maps() 设置。
     * CodeEnv 拥有映射数据的所有权（在 GC destroy 时释放）。
     * 如果无源码信息，m_source_map.m_entries 为 NULL 且 m_entry_count 为 0。
     */
    woort_SourceMap_t m_source_map;

    /*
     * 源码映射中路径字符串的存储池。
     * CodeEnv 拥有所有权，GC destroy 时释放。
     */
    woort_StringPool_t m_srcloc_string_pool;

    /*
     * 局部变量的位置区间（函数 -> 该函数里的条目）。
     * key: const woort_FunctionBoundary_t*，指向 m_function_boundaries 中的
     *      条目。边界表在 set_source_maps() 阶段先于本表填充完成，之后不再
     *      变动，因此 key 指针在 CodeEnv 生命周期内稳定。
     * value: woort_Vector_t（woort_VarLocation_t），该函数的条目：先是调试变量模式
     *      登记的变量，然后是变量位置表的区间。条目与函数的关联仅由 key 承载。
     * m_name 指针指向 m_srcloc_string_pool 中的字符串。
     * CodeEnv 拥有所有权（含各桶 vector），GC destroy 时释放。
     */
    woort_HashMap_t /* const woort_FunctionBoundary_t* -> woort_Vector_t(woort_VarLocation_t) */
        m_local_var_debug_info;

    /*
     * 静态变量调试信息（名称 -> 静态存储索引）。
     * m_name 指针指向 m_srcloc_string_pool 中的字符串。
     * CodeEnv 拥有所有权，GC destroy 时释放。
     */
    woort_Vector_t /* woort_StaticVarDebugInfo_t */ m_static_var_debug_info;

} woort_CodeEnvPDB_t;

/* ========================================================================
 * 常量池类型记录 —— 用于二进制序列化/反序列化
 * ======================================================================== */

/*
 * 常量池条目的类型标签。
 * 保存/恢复二进制时需要知道每个常量槽存的是什么类型的值，
 * 因为 woort_Value 是一个无标签联合体。
 */
typedef enum woort_ConstRecordType_t
{
    WOORT_CONST_TYPE_NIL = 0,             /* 未初始化（零值） */
    WOORT_CONST_TYPE_INT,                 /* m_integer */
    WOORT_CONST_TYPE_REAL,                /* m_real */
    WOORT_CONST_TYPE_STRING,              /* m_string */
    WOORT_CONST_TYPE_SCRIPT_FUNC,         /* m_script_function */
    WOORT_CONST_TYPE_EXTERN_FUNC,         /* m_native_function */
    WOORT_CONST_TYPE_SCRIPT_CLOSURE,      /* m_closure (指向脚本函数) */
    WOORT_CONST_TYPE_EXTERN_CLOSURE,      /* m_closure (指向原生函数) */
    WOORT_CONST_TYPE_BOX_INT,             /* m_dynamic (boxed int) */
    WOORT_CONST_TYPE_BOX_REAL,            /* m_dynamic (boxed real) */
    WOORT_CONST_TYPE_BOX_BOOL,            /* m_dynamic (boxed bool) */
    WOORT_CONST_TYPE_STRUCT,              /* m_struct */
} woort_ConstRecordType_t;

/*
 * 常量池条目的元数据。
 * 对于 extern 函数/闭包，还需要记录库名和函数名以便恢复时重新解析。
 */
typedef struct woort_ConstRecord_t
{
    woort_ConstRecordType_t m_type;

    /*
     * extern 函数/闭包专用字段。
     * 所有权属于 CodeEnv（GC destroy 时释放）。
     */
    /* OPTIONAL */ char* m_lib_name;      /* 库名（extern 函数/闭包才有） */
    /* OPTIONAL */ char* m_func_name;     /* 函数名（extern 函数/闭包才有） */

} woort_ConstRecord_t;

typedef struct woort_CodeEnvJITCompiledRecord_t
{
    woort_JitFunction       m_jit_function;
    const woort_Bytecode*   m_script_function;

} woort_CodeEnvJITCompiledRecord_t;

WOORT_NODISCARD bool _woort_CodeEnv_bootup(void);
void _woort_CodeEnv_shutdown(void);
void _woort_CodeEnv_drop_all(void);

struct woort_CodeEnv {
    woort_GCUnit_t m_gc_unit;

    bool m_hold;

    woort_Mutex_t* m_mutex;

    const woort_Bytecode* m_code_begin;
    const woort_Bytecode* m_code_end;

    woort_HashMap_t /* woort_Bytecode*, woort_Bytecode */
        m_trap_records;

    /*
     * 断点记录（m_trap_records 与对应的那个代码字）自己的锁。读断点记录的路径
     * （JIT 编译、去 JIT 化时解码指令）运行在持有 m_mutex 的时候，所以它不能再去拿 m_mutex；
     * 写断点时两把锁都拿，顺序是先 m_mutex 后 m_trap_mutex。
     */
    woort_Mutex_t* m_trap_mutex;

    /* === 外部常量注册表 === */
    /*
     * 名称字符串 -> woort_IRConstantIndex 的映射表。
     * key 是 malloc 分配的字符串副本（由 register 拥有，destroy 时释放）。
     * value 是 woort_IRConstantIndex（按值存储）。
     */
    woort_HashMap_t /* char* -> woort_IRConstantIndex */
        m_extern_constants;

    /*
     * 程序调试数据库（PDB）。
     * 封装所有调试和源码映射数据。
     * 由 _woort_CodeEnv_set_source_maps() 和 _woort_CodeEnv_set_debug_info() 设置。
     * CodeEnv 拥有所有权（GC destroy 时释放）。
     */
    woort_CodeEnvPDB_t m_pdb;

    /* === 函数边界表 === */
    /*
     * 字节码偏移 -> 函数名的映射表，也是函数起止范围的表。
     * 按 m_offset_begin 升序排列，使用二分查找查询。
     * 每个函数都有一条（m_name 可以是 NULL）；调试等级为 NONE 时也建，
     * JIT 按它枚举要编译的函数。
     * 由 _woort_CodeEnv_set_source_maps() 设置。
     * CodeEnv 拥有所有权（m_name 指针指向 m_srcloc_string_pool 中的字符串）。
     */
    woort_Vector_t /* woort_FunctionBoundary_t */ m_function_boundaries;

    /* === 外部库句柄跟踪 === */
    /*
     * 与 CodeEnv 关联的外部动态库句柄列表。
     * 当 CodeEnv 被 GC 销毁时，所有关联库会被解除引用。
     */
    woort_Vector_t /* woort_Dylib* */ m_extern_libs;

    bool                            m_jit_linked;
    /* OPTIONAL */ woort_JIT_Backend_DropCode
                                    m_jit_drop_code;
    /* OPTIONAL, NULL if not JIT-compiled yet. One-shot malloc'd during
       _woort_JIT_compile_env, freed in _codeenv_gc_destroy. */
    /* OPTIONAL */ woort_CodeEnvJITCompiledRecord_t* 
                                    m_jit_functions;
    size_t                          m_jit_function_count;

    /*
     * 常量池元数据（与 m_data_begin 并行）。
     * 每个条目记录该常量槽的类型和 extern 解析信息。
     * m_const_records.m_size 即常量数：m_data_begin 的前 m_size 个槽位
     * 为常量区，其余为静态存储区。
     * CodeEnv 拥有所有权，GC destroy 时释放。
     */
    woort_Vector_t /* woort_ConstRecord_t */ m_const_records;

    size_t m_data_count;
    woort_Value m_data_begin[];
};
_Static_assert(offsetof(woort_CodeEnv, m_gc_unit) == 0, 
    "woort_GCUnit_t must be head of woort_CodeEnv.");

WOORT_NODISCARD bool _woort_CodeEnv_create(
    const woort_Bytecode* bytecodes,
    size_t bytecodes_count,
    size_t constant_storage_count,
    size_t static_storage_count,
    woort_CodeEnv** out_code_env);

WOORT_NODISCARD bool _woort_CodeEnv_find(
    const woort_Bytecode* addr, woort_CodeEnv** out_code_env);

void _woort_CodeEnv_GC_mark_all_envs(void);
void _woort_CodeEnv_JIT_unjit_all_envs(void);

/*
 * CodeEnv 自身状态的互斥锁：JIT 编译与去 JIT 化、断点、二进制的保存与加载。
 * 常量与静态槽的写入不再靠它和 GC 同步——那些写屏障要求调用方处在 GC 作用域里，公开的
 * woort_CodeEnv_lock() 已废弃并转发到标记同步锁。
 */
void _woort_CodeEnv_lock_state(woort_CodeEnv* code_env);
void _woort_CodeEnv_unlock_state(woort_CodeEnv* code_env);

/*
 * 将编译器收集的源码映射数据转移到 CodeEnv。
 * CodeEnv 会复制所有映射条目和路径字符串，拥有完全的所有权。
 *
 * function_source_map: woort_Vector_t<woort_FunctionSourceMap_t>
 *   每个条目包含 IR 函数指针（含名称、偏移、长度）和源码映射条目。
 *
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD bool _woort_CodeEnv_set_source_maps(
    woort_CodeEnv* env,
    const woort_Vector_t* function_source_map);

/*
 * 将编译器收集的调试信息（局部变量 + 静态变量）转移到 CodeEnv。
 * CodeEnv 会复制所有名称字符串到其字符串池，拥有完全的所有权。
 *
 * function_source_map: 与 _woort_CodeEnv_set_source_maps() 相同的输入，
 *   且必须在其成功调用之后调用——边界表与该输入按下标一一对应，
 *   每个函数的局部变量直接归档到对应边界的桶里（无条目被丢弃）。
 * static_var_debug: woort_Vector_t<woort_StaticVarDebugInfo_t>
 */
void _woort_CodeEnv_set_debug_info(
    woort_CodeEnv* env,
    const woort_Vector_t* function_source_map,
    const woort_Vector_t* static_var_debug);

/*
 * 记录一个常量槽的类型信息。
 * 在 woort_CodeEnv_set_const_* 之后调用，用于二进制序列化。
 * 对于 extern 函数/闭包，同时记录库名和函数名。
 *
 * @param env        已锁定的 CodeEnv。
 * @param cidx       常量池索引。
 * @param type       常量类型。
 * @param lib_name   库名（extern 函数/闭包需要，否则传 NULL）。
 * @param func_name  函数名（extern 函数/闭包需要，否则传 NULL）。
 */
WOORT_NODISCARD bool _woort_CodeEnv_set_const_record(
    woort_CodeEnv* env,
    woort_IRConstantIndex cidx,
    woort_ConstRecordType_t type,
    /* OPTIONAL */ const char* lib_name,
    /* OPTIONAL */ const char* func_name);

/*
 * 将外部库句柄关联到 CodeEnv。
 * 当 CodeEnv 被 GC 销毁时，关联的库将自动被 woort_dylib_unload(WOORT_DYLIB_UNREF) 解除引用。
 * lib 的引用计数会被增加。
 *
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD bool woort_CodeEnv_add_extern_lib(
    woort_CodeEnv* env,
    woort_Dylib* lib);

typedef bool (*woort_CodeEnv_ForeachCallback)(woort_CodeEnv* cenv, void* user_data);

void _woort_CodeEnv_foreach(
    woort_CodeEnv_ForeachCallback callback,
    void* user_data);

WOORT_NODISCARD woort_OpcodeGlobal_t _woort_CodeEnv_cidx_for_script_function(
    const woort_CodeEnv* cenv,
    const woort_Bytecode* script_function);

WOORT_NODISCARD
/* OPTIONAL */ const woort_FunctionBoundary_t* _woort_CodeEnv_find_function_boundary_by_offset(
    const woort_CodeEnv* env,
    uint32_t bytecode_offset);

/*
 * 查询指定函数的局部变量位置区间。
 *
 * boundary 必须来自同一 CodeEnv 的 m_function_boundaries
 * （例如 _woort_CodeEnv_find_function_boundary_by_offset 的返回值）。
 *
 * @param out_locals 可选输出：指向该函数条目 vector（woort_VarLocation_t）的指针。
 *        PDB 拥有所有权，调用方只读。先是调试变量模式登记的变量，然后是变量位置表的区间
 *        （按名字排序）；停点处读变量要逐条看区间是否包含停点，不依赖条目的顺序。
 * @return 该函数在调试信息表中有桶（有条目）时返回 true。
 */
WOORT_NODISCARD bool _woort_CodeEnv_find_local_vars_by_boundary(
    const woort_CodeEnv* env,
    const woort_FunctionBoundary_t* boundary,
    /* OPTIONAL */ const woort_Vector_t/* woort_VarLocation_t */** out_locals);