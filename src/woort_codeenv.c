#include "woort.h"

#include "woort_codeenv.h"
#include "woort_dylib.h"
#include "woort_gc.h"
#include "woort_ir_function.h"
#include "woort_ir_srcloc.h"
#include "woort_opcode.h"
#include "woort_opcode_builder.h"
#include "woort_spin.h"
#include "woort_vector.h"
#include "woort_ordermap.h"
#include "woort_atomic.h"
#include "woort_log.h"
#include "woort_util.h"
#include "woort_gc_closure.h"
#include "woort_gc_string.h"
#include "woort_gc_struct.h"
#include "woort_value.h"
#include "woort_vfs.h"
#include "woort_jit.h"

#include "woort_mem.h"

#include <stdbool.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static struct _woort_CodeEnv_GlobalCtx
{
    woort_RWSpinlock    m_codeenvs_lock;
    woort_OrderMap/* const woort_Bytecode*, woort_CodeEnv* */
        * m_codeenvs;
    woort_GCUnitProxy   m_env_proxy;
    woort_GCUnitProxy   m_code_proxy;

} *g_codeenv_global_ctx = NULL;

typedef struct woort_CodeEnv_Code
{
    woort_GCUnit m_gc_unit;

    woort_CodeEnv* m_code_env;
    woort_Bytecode m_codes[0];

} woort_CodeEnv_Code;

static void _codeenv_dejit(woort_CodeEnv* cenv);

WOORT_NODISCARD static bool _extern_constants_free_key(
    const void* key,
    void* value,
    void* user_data)
{
    (void)value;
    (void)user_data;
    char* str = *(char**)key;
    free(str);
    return true;
}

WOORT_NODISCARD static int _compare_code_begin(const void* key1, const void* key2)
{
    const woort_Bytecode* a = *(const woort_Bytecode**)key1;
    const woort_Bytecode* b = *(const woort_Bytecode**)key2;
    if (a < b) return -1;
    if (a > b) return 1;
    return 0;
}

WOORT_NODISCARD static bool _codeenv_drop_callback(
    const void* key, void* value, void* user_data)
{
    (void)key;
    (void)user_data;
    woort_CodeEnv* const code_env = *(woort_CodeEnv**)value;

    woort_CodeEnv_drop(code_env);

    return true;
}

WOORT_NODISCARD static bool _codeenv_mark_callback(
    const void* key, void* value, void* user_data)
{
    (void)key;
    (void)user_data;
    woort_CodeEnv* const code_env = *(woort_CodeEnv**)value;

    if (code_env->m_hold)
        _woort_mem_mark_root_unit_head(code_env);

    return true;
}

WOORT_NODISCARD static bool _codeenv_unjit_callback(
    const void* key, void* value, void* user_data)
{
    (void)key;
    (void)user_data;
    woort_CodeEnv* const code_env = *(woort_CodeEnv**)value;

    _woort_CodeEnv_lock_state(code_env);
    {
        _codeenv_dejit(code_env);
    }
    _woort_CodeEnv_unlock_state(code_env);

    return true;
}

struct CodeEnv_Foreach_Ctx {
    woort_CodeEnv_ForeachCallback m_callback;
    void* m_user_data;
};

WOORT_NODISCARD static bool _codeenv_foreach_callback(
    const void* key, void* value, void* user_data)
{
    (void)key;
    struct CodeEnv_Foreach_Ctx* ctx =
        (struct CodeEnv_Foreach_Ctx*)user_data;
    woort_CodeEnv* const code_env = *(woort_CodeEnv**)value;
    return ctx->m_callback(code_env, ctx->m_user_data);
}

static void _codeenv_pdb_init(woort_CodeEnv_PDB* pdb)
{
    pdb->m_source_map.m_entries = NULL;
    pdb->m_source_map.m_entry_count = 0;
    _woort_StringPool_init(&pdb->m_srcloc_string_pool);

    _woort_hashmap_init(&pdb->m_local_var_debug_info,
        sizeof(const woort_FunctionBoundary*),
        sizeof(woort_Vector),
        &_woort_util_ptr_hash,
        &_woort_util_ptr_equal);
    _woort_vector_init(&pdb->m_static_var_debug_info,
        sizeof(woort_StaticVarDebugInfo));
}

WOORT_NODISCARD static bool _local_var_bucket_deinit_cb(
    const void* key, void* value, void* user_data)
{
    (void)key;
    (void)user_data;
    _woort_vector_deinit((woort_Vector*)value);
    return true;
}

static void _codeenv_pdb_deinit(woort_CodeEnv_PDB* pdb)
{
    free(pdb->m_source_map.m_entries);
    pdb->m_source_map.m_entries = NULL;
    pdb->m_source_map.m_entry_count = 0;
    _woort_StringPool_deinit(&pdb->m_srcloc_string_pool);

    (void)_woort_hashmap_foreach(
        &pdb->m_local_var_debug_info,
        &_local_var_bucket_deinit_cb,
        NULL);
    _woort_hashmap_deinit(&pdb->m_local_var_debug_info);
    _woort_vector_deinit(&pdb->m_static_var_debug_info);
}

static void _codeenv_gc_mark_code(const woort_GCUnit* unit)
{
    const woort_CodeEnv_Code* const code = (const woort_CodeEnv_Code*)unit;
    assert(code->m_gc_unit.m_proxy == &g_codeenv_global_ctx->m_code_proxy);

    _woort_mem_mark_unit_head(code->m_code_env);
}

static void _codeenv_gc_destroy_code(woort_GCUnit* unit)
{
    woort_CodeEnv_Code* const code = (woort_CodeEnv_Code*)unit;
    const woort_Bytecode* const code_begin = code->m_codes;
    assert(code->m_gc_unit.m_proxy == &g_codeenv_global_ctx->m_code_proxy);

    /*
     * 代码缓冲区与 CodeEnv 是两个 GC 单元，清扫释放它们的时刻不同，而这块内存一被释放
     * 就可以分配给别的 CodeEnv 当代码缓冲区。全局表按代码起始地址查找，所以表项要在这
     * 里就移除，不能等 CodeEnv 自己的析构——否则在两者之间，死 CodeEnv 的表项可能落在
     * 新 CodeEnv 的代码范围里，按地址查找会查到它。此时还没有别的 CodeEnv 能占用这个地
     * 址，按键移除即可。
     */
    _woort_rwspinlock_write_lock(
        &g_codeenv_global_ctx->m_codeenvs_lock);
    (void)_woort_ordermap_remove(
        g_codeenv_global_ctx->m_codeenvs,
        &code_begin);
    _woort_rwspinlock_write_unlock(
        &g_codeenv_global_ctx->m_codeenvs_lock);
}

static void _codeenv_gc_destroy(woort_GCUnit* unit)
{
    woort_CodeEnv* const code_env = (woort_CodeEnv*)unit;
    assert(code_env->m_gc_unit.m_proxy == &g_codeenv_global_ctx->m_env_proxy);

    /* 先从全局容器中移除该 CodeEnv */
    _woort_rwspinlock_write_lock(
        &g_codeenv_global_ctx->m_codeenvs_lock);

    woort_CodeEnv** stored_env;
    if (_woort_ordermap_find(
        g_codeenv_global_ctx->m_codeenvs,
        &code_env->m_code_begin,
        (void**)&stored_env))
    {
        if (*stored_env == code_env)
        {
            (void)_woort_ordermap_remove(
                g_codeenv_global_ctx->m_codeenvs,
                &code_env->m_code_begin);
        }
    }

    _woort_rwspinlock_write_unlock(
        &g_codeenv_global_ctx->m_codeenvs_lock);

    _woort_hashmap_deinit(&code_env->m_trap_records);

    (void)_woort_hashmap_foreach(
        &code_env->m_extern_constants,
        &_extern_constants_free_key,
        NULL);
    _woort_hashmap_deinit(&code_env->m_extern_constants);

    if (code_env->m_mutex != NULL)
        _woort_mutex_destroy(code_env->m_mutex);

    if (code_env->m_trap_mutex != NULL)
        _woort_mutex_destroy(code_env->m_trap_mutex);

    _codeenv_pdb_deinit(&code_env->m_pdb);

    _woort_vector_deinit(&code_env->m_function_boundaries);

    /* 释放常量记录数据 */
    for (size_t i = 0; i < _woort_vector_size(&code_env->m_const_records); ++i)
    {
        woort_ConstRecord* rec = (woort_ConstRecord*)_woort_vector_at(
            &code_env->m_const_records, i);
        free(rec->m_lib_name);
        free(rec->m_func_name);
    }
    _woort_vector_deinit(&code_env->m_const_records);

    /* 释放关联的外部库 */
    for (size_t i = 0; i < _woort_vector_size(&code_env->m_extern_libs); ++i)
    {
        woort_Dylib* lib = *(woort_Dylib**)_woort_vector_at(&code_env->m_extern_libs, i);
        woort_dylib_unload(lib, WOORT_DYLIB_UNREF);
    }
    _woort_vector_deinit(&code_env->m_extern_libs);

    if (code_env->m_jit_drop_code != NULL)
    {
        for (size_t i = 0; i < code_env->m_jit_function_count; ++i)
        {
            woort_CodeEnv_JITCompiledRecord* const rec =
                &code_env->m_jit_functions[i];
            code_env->m_jit_drop_code(&rec->m_jit_function);
        }
    }
    free(code_env->m_jit_functions);
}

WOORT_NODISCARD bool _woort_CodeEnv_bootup(void)
{
    assert(g_codeenv_global_ctx == NULL);

    g_codeenv_global_ctx =
        malloc(sizeof(struct _woort_CodeEnv_GlobalCtx));

    if (g_codeenv_global_ctx == NULL)
    {
        WOORT_DEBUG("Out of memory");
        return false;
    }

    _woort_rwspinlock_init(&g_codeenv_global_ctx->m_codeenvs_lock);

    /* 初始化存储 CodeEnv 指针的 OrderMap */
    if (!_woort_ordermap_create(
        sizeof(const woort_Bytecode*), sizeof(woort_CodeEnv*),
        &_compare_code_begin,
        &g_codeenv_global_ctx->m_codeenvs))
    {
        _woort_rwspinlock_deinit(&g_codeenv_global_ctx->m_codeenvs_lock);
        free(g_codeenv_global_ctx);
        g_codeenv_global_ctx = NULL;
        return false;
    }

    g_codeenv_global_ctx->m_env_proxy.m_marker = NULL;
    g_codeenv_global_ctx->m_env_proxy.m_destructor =
        &_codeenv_gc_destroy;

    g_codeenv_global_ctx->m_code_proxy.m_marker =
        &_codeenv_gc_mark_code;
    g_codeenv_global_ctx->m_code_proxy.m_destructor =
        &_codeenv_gc_destroy_code;

    return true;
}
void _woort_CodeEnv_shutdown(void)
{
    assert(g_codeenv_global_ctx != NULL);

    /* 清理存储 CodeEnv 指针的 OrderMap */
    _woort_ordermap_destroy(g_codeenv_global_ctx->m_codeenvs);

    _woort_rwspinlock_deinit(&g_codeenv_global_ctx->m_codeenvs_lock);

    free(g_codeenv_global_ctx);

    g_codeenv_global_ctx = NULL;
}

WOORT_NODISCARD bool _woort_CodeEnv_create(
    const woort_Bytecode* bytecodes,
    size_t bytecodes_count,
    size_t constant_storage_count,
    size_t static_storage_count,
    woort_CodeEnv** out_code_env)
{
    const size_t total_data_count = constant_storage_count + static_storage_count;

    _Static_assert(_Alignof(woort_CodeEnv) == _Alignof(woort_Value),
        "woort_CodeEnv and woort_Value must have the same align.");

    woort_CodeEnv_Code* codes;
    woort_CodeEnv* code_env_instance;

    codes = _woort_GCUnit_alloc_delay_init(
        sizeof(woort_CodeEnv_Code)
        + bytecodes_count * sizeof(woort_Bytecode));

    code_env_instance = _woort_GCUnit_alloc_delay_init(
        sizeof(woort_CodeEnv)
        + total_data_count * sizeof(woort_Value));

    assert(codes != NULL && code_env_instance != NULL);

    codes->m_gc_unit.m_proxy =
        &g_codeenv_global_ctx->m_code_proxy;
    codes->m_code_env = code_env_instance;

    memcpy(
        codes->m_codes,
        bytecodes,
        bytecodes_count * sizeof(woort_Bytecode));

    code_env_instance->m_gc_unit.m_proxy =
        &g_codeenv_global_ctx->m_env_proxy;

    code_env_instance->m_hold = true;
    code_env_instance->m_mutex = NULL;
    code_env_instance->m_trap_mutex = NULL;

    code_env_instance->m_code_begin = codes->m_codes;
    code_env_instance->m_code_end =
        code_env_instance->m_code_begin + bytecodes_count;

    _codeenv_pdb_init(&code_env_instance->m_pdb);

    _woort_vector_init(&code_env_instance->m_function_boundaries,
        sizeof(woort_FunctionBoundary));

    code_env_instance->m_data_count = total_data_count;

    _woort_hashmap_init(
        &code_env_instance->m_trap_records,
        sizeof(woort_Bytecode*),
        sizeof(woort_Bytecode),
        &_woort_util_ptr_hash,
        &_woort_util_ptr_equal);

    _woort_hashmap_init(
        &code_env_instance->m_extern_constants,
        sizeof(const char*),
        sizeof(woort_IRConstantIndex),
        &_woort_util_cstr_hash,
        &_woort_util_cstr_equal);

    _woort_vector_init(&code_env_instance->m_const_records, sizeof(woort_ConstRecord));

    bool succ = true;

    /* 预填充 m_const_records 为 NIL 类型 */
    {
        void* buffer;
        _Static_assert(WOORT_CONST_TYPE_NIL == 0, "WOORT_CONST_TYPE_NIL should be 0.");

        if (!_woort_vector_emplace_back(
            &code_env_instance->m_const_records,
            constant_storage_count,
            &buffer))
        {
            /*
             * OOM: 视为内存不足失败。
             * 后续 _woort_CodeEnv_set_const_record() 依赖 m_size 与 cidx 对齐，
             * 预填充失败会导致其断言中止，故不可继续运行。
             */
            WOORT_DEBUG("Out of memory filling const_records.");
            succ = false;
        }
        else
        {
            memset(buffer, 0, sizeof(woort_ConstRecord) * constant_storage_count);
        }
    }

    _woort_vector_init(&code_env_instance->m_extern_libs, sizeof(woort_Dylib*));

    code_env_instance->m_jit_linked = false;
    code_env_instance->m_jit_drop_code = NULL;
    code_env_instance->m_jit_functions = NULL;
    code_env_instance->m_jit_function_count = 0;

    /* Fill 0 for static storage: */
    memset(
        code_env_instance->m_data_begin,
        0,
        total_data_count * sizeof(woort_Value));

    if (succ)
        succ = _woort_mutex_create(&code_env_instance->m_mutex);

    if (succ)
        succ = _woort_mutex_create(&code_env_instance->m_trap_mutex);

    if (succ)
    {
        _woort_rwspinlock_write_lock(&g_codeenv_global_ctx->m_codeenvs_lock);

        woort_CodeEnv** env_storage;
        const woort_ordermap_Result register_result =
            _woort_ordermap_get_or_emplace(
                g_codeenv_global_ctx->m_codeenvs,
                &code_env_instance->m_code_begin,
                (void**)&env_storage);

        if (register_result != WOORT_ORDERMAP_RESULT_OUT_OF_MEMORY)
            *env_storage = code_env_instance;
        else
            succ = false;

        _woort_rwspinlock_write_unlock(
            &g_codeenv_global_ctx->m_codeenvs_lock);
    }

    /* MF：代码缓冲区被清扫时就从全局表移除这个 CodeEnv（见 _codeenv_gc_destroy_code） */
    _woort_GCUnit_init_delay_alloc(MF, codes);
    _woort_GCUnit_init_delay_alloc(AF, code_env_instance);

    if (!succ)
        return false;

    *out_code_env = code_env_instance;
    return true;
}

void _woort_CodeEnv_lock_state(woort_CodeEnv* code_env)
{
    assert(code_env != NULL);
    assert(code_env->m_mutex != NULL);
    _woort_mutex_lock(code_env->m_mutex);
}

void _woort_CodeEnv_unlock_state(woort_CodeEnv* code_env)
{
    assert(code_env != NULL);
    assert(code_env->m_mutex != NULL);
    _woort_mutex_unlock(code_env->m_mutex);
}

/*
 * 已废弃的 woort_CodeEnv_lock / unlock 转发到 GC 的标记同步锁（当前线程有 VM 在运行时它什么也不做，
 * 见 woort.h）。它只给外部的调用方提供写常量所需的作用域；woort 内部需要互斥的地方用的是上面的
 * _woort_CodeEnv_lock_state，只取 CodeEnv 自己的互斥锁，与 GC 无关。
 *
 * 锁可以嵌套：记下本线程经这对接口进入作用域的深度，以及这把锁是不是它取到的——
 * 取不到的线程（有 VM 在运行，或者已经直接持锁）在 unlock 时也不该放锁。
 */
static WOORT_THREAD_LOCAL uint32_t g_codeenv_scope_depth;
static WOORT_THREAD_LOCAL bool g_codeenv_scope_acquired;

void woort_CodeEnv_lock(const woort_CodeEnv* code_env)
{
    (void)code_env;

    if (woort_GC_sync_marking_lock())
        g_codeenv_scope_acquired = true;

    ++g_codeenv_scope_depth;
}

void woort_CodeEnv_unlock(const woort_CodeEnv* code_env)
{
    (void)code_env;

    assert(g_codeenv_scope_depth != 0);

    if (--g_codeenv_scope_depth == 0 && g_codeenv_scope_acquired)
    {
        g_codeenv_scope_acquired = false;
        woort_GC_sync_marking_unlock();
    }
}

void woort_CodeEnv_drop(
    woort_CodeEnv* code_env)
{
    code_env->m_hold = false;
}

void _woort_CodeEnv_drop_all(void)
{
    _woort_rwspinlock_read_lock(
        &g_codeenv_global_ctx->m_codeenvs_lock);

    (void)_woort_ordermap_foreach(
        g_codeenv_global_ctx->m_codeenvs,
        &_codeenv_drop_callback,
        NULL);

    _woort_rwspinlock_read_unlock(
        &g_codeenv_global_ctx->m_codeenvs_lock);
}

WOORT_NODISCARD bool woort_CodeEnv_query_function(
    const woort_CodeEnv* code_env,
    const woort_IRFunction* f,
    const woort_Bytecode** out_f_addr)
{
    assert(code_env != NULL);
    assert(f != NULL);
    assert(out_f_addr != NULL);

    const woort_Bytecode* func_addr =
        code_env->m_code_begin + f->m_code_offset;

    if (func_addr < code_env->m_code_begin || func_addr >= code_env->m_code_end)
        return false;

    *out_f_addr = func_addr;
    return true;
}

WOORT_NODISCARD bool _woort_CodeEnv_find(
    const woort_Bytecode* addr, woort_CodeEnv** out_code_env)
{
    /* 获取读锁，允许多线程并发查找 */
    _woort_rwspinlock_read_lock(
        &g_codeenv_global_ctx->m_codeenvs_lock);

    woort_CodeEnv** value_addr;

    bool found = false;
    if (_woort_ordermap_find_le(
        g_codeenv_global_ctx->m_codeenvs,
        &addr,
        NULL,
        (void**)&value_addr))
    {
        woort_CodeEnv* const code_env = *value_addr;
        if (addr < code_env->m_code_end)
        {
            *out_code_env = code_env;
            found = true;
        }
    }

    _woort_rwspinlock_read_unlock(
        &g_codeenv_global_ctx->m_codeenvs_lock);
    return found;
}

void _woort_CodeEnv_GC_mark_all_envs(void)
{
    _woort_rwspinlock_read_lock(
        &g_codeenv_global_ctx->m_codeenvs_lock);

    (void)_woort_ordermap_foreach(
        g_codeenv_global_ctx->m_codeenvs,
        &_codeenv_mark_callback,
        NULL);

    _woort_rwspinlock_read_unlock(
        &g_codeenv_global_ctx->m_codeenvs_lock);
}

void _woort_CodeEnv_JIT_unjit_all_envs(void)
{
    _woort_rwspinlock_read_lock(
        &g_codeenv_global_ctx->m_codeenvs_lock);

    (void)_woort_ordermap_foreach(
        g_codeenv_global_ctx->m_codeenvs,
        &_codeenv_unjit_callback,
        NULL);

    _woort_rwspinlock_read_unlock(
        &g_codeenv_global_ctx->m_codeenvs_lock);
}

/*
 * woort_CodeEnv_set_trap
 *
 * 将指定位置的字节码替换为 DEBUGTRAP 指令，同时将原始指令保存到
 * m_trap_records 哈希表中（key = 字节码地址, value = 原始指令值）。
 * 若该地址已被 trap，则不做任何操作并返回 false。
 */
WOORT_NODISCARD bool woort_CodeEnv_set_trap(
    woort_CodeEnv* env,
    woort_Bytecode* code)
{
    assert(code >= env->m_code_begin && code < env->m_code_end);

    if (*code == _woort_OpCode_DEBUGTRAP())
        return false;

    bool r = false;
    _woort_CodeEnv_lock_state(env);
    _woort_mutex_lock(env->m_trap_mutex);
    {
        /* 插入前 *code 仍为原始指令，hashmap 会按值拷贝保存 */
        if (WOORT_HASHMAP_RESULT_OK == _woort_hashmap_insert(&env->m_trap_records, &code, code))
        {
            *code = _woort_OpCode_DEBUGTRAP();
            r = true;
        }
    }
    _woort_mutex_unlock(env->m_trap_mutex);
    _woort_CodeEnv_unlock_state(env);
    return r;
}

/*
 * woort_CodeEnv_clear_trap
 *
 * 从 m_trap_records 中查找指定地址的 trap 记录，将原始指令写回
 * 字节码位置，然后移除该记录。若该地址未被 trap，返回 false。
 */
WOORT_NODISCARD bool woort_CodeEnv_clear_trap(
    woort_CodeEnv* env,
    woort_Bytecode* code)
{
    assert(code >= env->m_code_begin && code < env->m_code_end);

    if (*code != _woort_OpCode_DEBUGTRAP())
        return false;

    bool r = false;
    _woort_CodeEnv_lock_state(env);
    _woort_mutex_lock(env->m_trap_mutex);
    {
        woort_Bytecode* value_addr;
        if (_woort_hashmap_find(&env->m_trap_records, &code, (void**)&value_addr))
        {
            /* value_addr 指向哈希表中保存的原始指令值，将其写回 *code */
            *code = *value_addr;
            (void)_woort_hashmap_remove(&env->m_trap_records, &code);
            r = true;
        }
    }
    _woort_mutex_unlock(env->m_trap_mutex);
    _woort_CodeEnv_unlock_state(env);
    return r;
}

/*
 * woort_CodeEnv_raw_trap
 *
 * 读取指定位置的字节码指令，若该位置已被 trap（即当前指令为
 * DEBUGTRAP），则从 m_trap_records 查找并返回原始指令；否则直接
 * 返回 *code。适用于反汇编或检查可能存在断点的字节码。
 *
 * 无锁快速路径：若 *code 不是 DEBUGTRAP，直接返回，无需加锁。
 * 只拿断点记录自己的锁：JIT 编译与去 JIT 化在持有 CodeEnv 锁的时候经解码走到这里。
 */
WOORT_NODISCARD woort_Bytecode woort_CodeEnv_raw_trap(
    woort_CodeEnv* env,
    const woort_Bytecode* code)
{
    assert(code >= env->m_code_begin && code < env->m_code_end);

    /* 无锁快速路径：不是 DEBUGTRAP 说明没有 trap，直接返回 */
    if (*code != _woort_OpCode_DEBUGTRAP())
        return *code;

    woort_Bytecode r = _woort_OpCode_DEBUGTRAP();
    _woort_mutex_lock(env->m_trap_mutex);
    {
        /*
         * 若在无锁检查与加锁之间，另一个线程刚好清除了该 trap，
         * 则 *code 已被恢复为原始指令，此时应重新读取 *code。
         */
        if (*code != _woort_OpCode_DEBUGTRAP())
            r = *code;
        else
        {
            woort_Bytecode* value_addr;
            if (_woort_hashmap_find(&env->m_trap_records, &code, (void**)&value_addr))
            {
                /* 找到 trap 记录，取出保存的原始指令 */
                r = *value_addr;
            }
        }
    }
    _woort_mutex_unlock(env->m_trap_mutex);
    return r;
}

/* ========================================================================
 * 源码映射 API
 * ======================================================================== */

WOORT_NODISCARD bool _woort_CodeEnv_set_source_maps(
    woort_CodeEnv* env,
    const woort_Vector* function_source_map)
{
    const uint32_t func_count = (uint32_t)_woort_vector_size(function_source_map);

    /* 计算总条目数 */
    uint32_t total_entries = 0;
    for (uint32_t i = 0; i < func_count; ++i)
    {
        const woort_Function_SourceMap* fsm =
            (const woort_Function_SourceMap*)_woort_vector_at(
                (woort_Vector*)function_source_map, i);

        total_entries += (uint32_t)_woort_vector_size(&fsm->m_entries);
    }

    if (total_entries == 0)
    {
        /* 即使没有源码映射条目，仍然记录函数边界 */
        goto build_function_boundaries;
    }

    /* 分配合并的条目数组 */
    woort_SourceMap_Entry* entries = (woort_SourceMap_Entry*)malloc(
        sizeof(woort_SourceMap_Entry) * total_entries);

    if (entries == NULL)
        goto build_function_boundaries; /* OOM: 映射丢失不影响正确性 */

    /* 合并所有函数的条目 */
    uint32_t offset = 0;
    for (uint32_t i = 0; i < func_count; ++i)
    {
        const woort_Function_SourceMap* fsm =
            (const woort_Function_SourceMap*)_woort_vector_at(
                (woort_Vector*)function_source_map, i);
        const woort_Vector* vec = &fsm->m_entries;
        for (size_t j = 0; j < _woort_vector_size(vec); ++j)
        {
            const woort_SourceMap_Entry* src =
                (const woort_SourceMap_Entry*)_woort_vector_at(
                    (woort_Vector*)vec, j);

            entries[offset] = *src;

            /*
             * 将路径字符串复制到 CodeEnv 自己的字符串池中，
             * 确保 IRCompiler deinit 后路径仍然有效。
             */
            if (src->m_location.m_filepath != NULL)
            {
                const char* interned = _woort_StringPool_intern(
                    &env->m_pdb.m_srcloc_string_pool,
                    src->m_location.m_filepath);
                entries[offset].m_location.m_filepath = interned;
            }

            offset++;
        }
    }

    assert(offset == total_entries);

    env->m_pdb.m_source_map.m_entries = entries;
    env->m_pdb.m_source_map.m_entry_count = total_entries;

build_function_boundaries:

    /*
     * 构建函数边界表。
     * 即使没有源码映射条目，函数边界信息仍然有用。
     */
    if (func_count == 0)
        return true;

    for (uint32_t i = 0; i < func_count; ++i)
    {
        const woort_Function_SourceMap* fsm =
            (const woort_Function_SourceMap*)_woort_vector_at(
                (woort_Vector*)function_source_map, i);
        const woort_IRFunction* f = fsm->m_ir_function;

        woort_FunctionBoundary boundary;
        boundary.m_offset_begin = (uint32_t)f->m_code_offset;
        boundary.m_code_length = (uint32_t)f->m_code_length;

        if (f->m_name != NULL)
        {
            const char* interned = _woort_StringPool_intern(
                &env->m_pdb.m_srcloc_string_pool,
                f->m_name);
            boundary.m_name = interned;
        }
        else
        {
            boundary.m_name = NULL;
        }

        /*
         * push_back 失败视为 OOM。
         * 边界表缺失会使函数名查找静默失败，行为不可预期，故整体失败。
         */
        if (!_woort_vector_push_back(&env->m_function_boundaries, 1, &boundary))
        {
            WOORT_DEBUG("Out of memory building function_boundaries.");
            return false;
        }
    }

    return true;
}

void _woort_CodeEnv_set_debug_info(
    woort_CodeEnv* env,
    const woort_Vector* function_source_map,
    const woort_Vector* static_var_debug)
{
    const uint32_t func_count = (uint32_t)_woort_vector_size(function_source_map);
    const uint32_t static_count = (uint32_t)_woort_vector_size(static_var_debug);

    /*
     * 转移局部变量的位置区间。
     * 边界表由先行的 set_source_maps() 按同一 function_source_map 顺序
     * 构建，按下标平行遍历即得每个函数的 boundary，无需任何查找。
     */
    assert(_woort_vector_size(&env->m_function_boundaries) == _woort_vector_size(function_source_map));

    for (uint32_t i = 0; i < func_count; ++i)
    {
        const woort_Function_SourceMap* const fsm =
            (const woort_Function_SourceMap*)_woort_vector_at(
                (woort_Vector*)function_source_map, i);
        const woort_IRFunction* const f = fsm->m_ir_function;
        const woort_FunctionBoundary* const boundary =
            (const woort_FunctionBoundary*)_woort_vector_at(
                &env->m_function_boundaries, i);

        if (_woort_vector_size(&f->m_local_var_records) == 0 &&
            _woort_vector_size(&f->m_var_locations) == 0)
            continue;

        woort_Vector* bucket = NULL;
        const woort_hashmap_Result emplace_result =
            _woort_hashmap_get_or_emplace(
                &env->m_pdb.m_local_var_debug_info,
                &boundary,
                (void**)&bucket);

        /* 忽略 OOM —— 调试信息丢失不影响正确性 */
        if (emplace_result == WOORT_HASHMAP_RESULT_OUT_OF_MEMORY)
            continue;

        /* 新桶需初始化；已存在的桶直接返回其现有 vector */
        if (emplace_result == WOORT_HASHMAP_RESULT_OK)
            _woort_vector_init(bucket, sizeof(woort_VarLocation));

        /*
         * 调试变量模式下登记的变量各占一个寄存器，整个函数里都在；
         * 取了名的参数与捕获值也一样。一条记录是覆盖整个函数的一个区间。
         */
        for (size_t j = 0; j < _woort_vector_size(&f->m_local_var_records); ++j)
        {
            const woort_LocalVarRecord* const rec =
                (const woort_LocalVarRecord*)_woort_vector_at(
                    (woort_Vector*)&f->m_local_var_records, j);

            woort_VarLocation location;
            location.m_name = _woort_StringPool_intern(
                &env->m_pdb.m_srcloc_string_pool, rec->m_name);
            location.m_stack_offset = _woort_IR_fact_offset(rec->m_ir_value->m_assigned_stack_offset);
            location.m_const_index = 0;
            location.m_begin = 0;
            location.m_end = (uint32_t)f->m_code_length;
            location.m_is_constant = false;
            location.m_type = rec->m_type;
            location.m_from_entry = false;

            /*
             * 名称为 NULL（记录违约——intern(NULL) 原样返回 NULL）或 intern OOM：
             * 丢弃该条目，不归档无名条目。
             */
            if (location.m_name == NULL)
                continue;

            /* 忽略 push_back 失败 —— 调试信息丢失不影响正确性 */
            (void)_woort_vector_push_back(bucket, 1, &location);
        }

        /* 变量位置表：finish 里已经把区间换成了最终的字节码偏移 */
        for (size_t j = 0; j < _woort_vector_size(&f->m_var_locations); ++j)
        {
            const woort_VarLocation* const src =
                (const woort_VarLocation*)_woort_vector_at(
                    (woort_Vector*)&f->m_var_locations, j);

            woort_VarLocation location = *src;
            location.m_name = _woort_StringPool_intern(
                &env->m_pdb.m_srcloc_string_pool, src->m_name);

            if (location.m_name == NULL)
                continue;

            (void)_woort_vector_push_back(bucket, 1, &location);
        }
    }

    /*
     * 转移静态变量调试信息。
     * 将名称字符串 intern 到 CodeEnv 的字符串池中。
     */
    for (uint32_t i = 0; i < static_count; ++i)
    {
        const woort_StaticVarDebugInfo* src =
            (const woort_StaticVarDebugInfo*)_woort_vector_at(
                (woort_Vector*)static_var_debug, i);

        woort_StaticVarDebugInfo info = *src;
        info.m_name = _woort_StringPool_intern(
            &env->m_pdb.m_srcloc_string_pool,
            src->m_name);

        /* 名称为 NULL（来源违约）或 intern OOM：丢弃该条目，不归档无名条目。 */
        if (info.m_name == NULL)
            continue;

        /* 忽略 push_back 失败 —— 调试信息丢失不影响正确性 */
        (void)_woort_vector_push_back(&env->m_pdb.m_static_var_debug_info, 1, &info);
    }
}

WOORT_NODISCARD bool woort_CodeEnv_find_srcloc_by_offset(
    const woort_CodeEnv* env,
    uint32_t bytecode_offset,
    woort_SourceLocation* out_location)
{
    return _woort_SourceMap_find_by_offset(
        &env->m_pdb.m_source_map, bytecode_offset, out_location);
}

WOORT_NODISCARD
/* OPTIONAL */ const woort_FunctionBoundary* _woort_CodeEnv_find_function_boundary_by_offset(
    const woort_CodeEnv* env,
    uint32_t bytecode_offset)
{
    const woort_Vector* vec = &env->m_function_boundaries;
    const uint32_t count = (uint32_t)_woort_vector_size(vec);

    if (count == 0)
        return NULL;

    /*
     * 二分查找：找到最后一个 m_offset_begin <= bytecode_offset 的条目。
     * 由于条目按 m_offset_begin 升序排列且函数区间不重叠，
     * 该条目即为目标函数。
     */
    uint32_t lo = 0;
    uint32_t hi = count;

    while (lo < hi)
    {
        uint32_t mid = lo + (hi - lo) / 2;
        const woort_FunctionBoundary* mid_entry =
            (const woort_FunctionBoundary*)_woort_vector_at(
                (woort_Vector*)vec, mid);
        if (mid_entry->m_offset_begin <= bytecode_offset)
            lo = mid + 1;
        else
            hi = mid;
    }

    if (lo == 0)
        return NULL;

    const woort_FunctionBoundary* found =
        (const woort_FunctionBoundary*)_woort_vector_at(
            (woort_Vector*)vec, lo - 1);

    /* 验证偏移量在函数范围内 */
    if (bytecode_offset >= found->m_offset_begin + found->m_code_length)
        return NULL;

    return found;
}

WOORT_NODISCARD bool _woort_CodeEnv_find_local_vars_by_boundary(
    const woort_CodeEnv* env,
    const woort_FunctionBoundary* boundary,
    /* OPTIONAL */ const woort_Vector/* woort_VarLocation */** out_locals)
{
    woort_Vector* bucket = NULL;

    if (!_woort_hashmap_find(
        (woort_HashMap*)&env->m_pdb.m_local_var_debug_info,
        &boundary,
        (void**)&bucket))
        return false;

    if (out_locals != NULL)
        *out_locals = bucket;

    return true;
}

WOORT_NODISCARD /* OPTIONAL */ const char* woort_CodeEnv_find_function_name_by_offset(
    const woort_CodeEnv* env,
    uint32_t bytecode_offset)
{
    const woort_FunctionBoundary* const found_boundary =
        _woort_CodeEnv_find_function_boundary_by_offset(env, bytecode_offset);

    if (found_boundary == NULL)
        return NULL;

    return found_boundary->m_name;
}

WOORT_NODISCARD bool woort_CodeEnv_find_offset_by_srcloc(
    const woort_CodeEnv* env,
    const char* filepath,
    uint32_t line,
    uint32_t* out_bytecode_offset)
{
    /*
     * 先将外部 filepath 转换为 CodeEnv 字符串池中的 intern 指针。
     * 如果池中没有该路径，说明没有匹配的映射。
     *
     * 注意：这里不能用 _woort_StringPool_intern 因为它会修改池（插入新字符串）。
     * 改用 hashmap_find 做只读查找。
     */
    assert(filepath != NULL);

    const char* interned_path = NULL;
    void* value_addr;
    if (_woort_hashmap_find(
        &((woort_CodeEnv*)env)->m_pdb.m_srcloc_string_pool.m_map,
        &filepath, &value_addr))
    {
        interned_path = *(const char**)value_addr;
    }
    else
    {
        return false; /* 池中无此路径，不可能有匹配 */
    }

    return _woort_SourceMap_find_by_line(
        &env->m_pdb.m_source_map, interned_path, line, out_bytecode_offset);
}

WOORT_NODISCARD bool woort_CodeEnv_foreach_offset_by_srcloc(
    const woort_CodeEnv* env,
    const char* filepath,
    uint32_t line,
    woort_CodeEnv_OffsetCallback callback,
    void* user_data)
{
    /*
     * 与 woort_CodeEnv_find_offset_by_srcloc 相同：
     * 先将外部 filepath 转换为字符串池中的 intern 指针（只读查找，
     * 不使用 _woort_StringPool_intern 以免修改池），池中无此路径则无匹配。
     */
    assert(filepath != NULL);

    const char* interned_path = NULL;
    void* value_addr;
    if (_woort_hashmap_find(
        &((woort_CodeEnv*)env)->m_pdb.m_srcloc_string_pool.m_map,
        &filepath, &value_addr))
    {
        interned_path = *(const char**)value_addr;
    }
    else
    {
        return false; /* 池中无此路径，不可能有匹配 */
    }

    return _woort_SourceMap_foreach_by_line(
        &env->m_pdb.m_source_map, interned_path, line, callback, user_data);
}

WOORT_NODISCARD bool woort_CodeEnv_register_extern_constant(
    woort_CodeEnv* env,
    const char* name,
    woort_IRConstantIndex cidx)
{
    assert(env != NULL);
    assert(name != NULL);

    size_t name_len = strlen(name);
    char* name_copy = (char*)malloc(name_len + 1);
    if (name_copy == NULL)
        return false;

    memcpy(name_copy, name, name_len + 1);

    woort_hashmap_Result result = _woort_hashmap_insert(
        &env->m_extern_constants, &name_copy, &cidx);

    if (result == WOORT_HASHMAP_RESULT_ALREADY_EXIST
        || result == WOORT_HASHMAP_RESULT_OUT_OF_MEMORY)
    {
        free(name_copy);
        return false;
    }

    return true;
}

WOORT_NODISCARD bool woort_CodeEnv_find_extern_constant(
    const woort_CodeEnv* env,
    const char* name,
    woort_IRConstantIndex* out_cidx)
{
    assert(env != NULL);
    assert(name != NULL);
    assert(out_cidx != NULL);

    void* value_addr;
    if (!_woort_hashmap_find((woort_HashMap*)&env->m_extern_constants, &name, &value_addr))
        return false;

    *out_cidx = *(woort_IRConstantIndex*)value_addr;
    return true;
}

WOORT_NODISCARD bool woort_CodeEnv_add_extern_lib(
    woort_CodeEnv* env,
    woort_Dylib* lib)
{
    assert(env != NULL);
    assert(lib != NULL);

    if (!_woort_vector_push_back(&env->m_extern_libs, 1, &lib))
        return false;

    /* 增加库的引用计数，确保在 CodeEnv 生命期内库不被释放 */
    woort_dylib_keep(lib);

    return true;
}

WOORT_NODISCARD bool _woort_CodeEnv_set_const_record(
    woort_CodeEnv* env,
    woort_IRConstantIndex cidx,
    woort_ConstRecordType type,
    /* OPTIONAL */ const char* lib_name,
    /* OPTIONAL */ const char* func_name)
{
    assert(env != NULL);
    assert((size_t)cidx < _woort_vector_size(&env->m_const_records));

    woort_ConstRecord* rec = (woort_ConstRecord*)_woort_vector_at(
        &env->m_const_records, cidx);

    rec->m_type = type;

    /* 释放旧名称 */
    free(rec->m_lib_name);
    free(rec->m_func_name);
    rec->m_lib_name = NULL;
    rec->m_func_name = NULL;

    if (lib_name != NULL)
    {
        size_t len = strlen(lib_name);
        rec->m_lib_name = (char*)malloc(len + 1);
        if (rec->m_lib_name == NULL)
            return false;
        memcpy(rec->m_lib_name, lib_name, len + 1);
    }

    if (func_name != NULL)
    {
        size_t len = strlen(func_name);
        rec->m_func_name = (char*)malloc(len + 1);
        if (rec->m_func_name == NULL)
        {
            free(rec->m_lib_name);
            rec->m_lib_name = NULL;
            return false;
        }
        memcpy(rec->m_func_name, func_name, len + 1);
    }

    return true;
}

void _woort_CodeEnv_foreach(
    woort_CodeEnv_ForeachCallback callback,
    void* user_data)
{
    _woort_rwspinlock_read_lock(&g_codeenv_global_ctx->m_codeenvs_lock);

    struct CodeEnv_Foreach_Ctx ctx = { callback, user_data };
    (void)_woort_ordermap_foreach(
        g_codeenv_global_ctx->m_codeenvs,
        &_codeenv_foreach_callback,
        &ctx);

    _woort_rwspinlock_read_unlock(&g_codeenv_global_ctx->m_codeenvs_lock);
}

WOORT_NODISCARD woort_Opcode_Global _woort_CodeEnv_cidx_for_script_function(
    const woort_CodeEnv* cenv,
    const woort_Bytecode* script_function)
{
    const woort_ConstRecord* const env_constants =
        (const woort_ConstRecord*)cenv->m_const_records.m_data;

    for (size_t i = 0; i < _woort_vector_size(&cenv->m_const_records); ++i)
    {
        if (env_constants[i].m_type == WOORT_CONST_TYPE_SCRIPT_FUNC
            && cenv->m_data_begin[i].m_script_function == script_function)
        {
            return (woort_Opcode_Global)i;
        }
    }

    /* Unreachable */
    abort();
}

static void _codeenv_dejit(woort_CodeEnv* cenv)
{
    if (!cenv->m_jit_linked)
        return;

    const woort_ConstRecord* const env_constants =
        (const woort_ConstRecord*)cenv->m_const_records.m_data;

    /*
     * SCRIPT_FUNC slots are no longer touched during JIT, so nothing to restore
     * for them. Only clear the JIT pointer cached on closure objects.
     */
    for (size_t cidx = 0; cidx < _woort_vector_size(&cenv->m_const_records); ++cidx)
    {
        if (env_constants[cidx].m_type == WOORT_CONST_TYPE_SCRIPT_CLOSURE)
        {
            ((woort_GCClosure*)cenv->m_data_begin[cidx].m_closure)->m_jit_function = NULL;
        }
    }

    /*
     * Rollback CALLNJIT -> CALLNWO. The CALLNJIT operand is an index into
     * m_jit_functions; translate it back to the constant slot index (cidx)
     * expected by CALLNWO, via the record's m_script_function.
     */
    woort_Bytecode* current_opcode = (woort_Bytecode*)cenv->m_code_begin;
    const woort_Bytecode* const env_opcode_end = cenv->m_code_end;
    while (current_opcode < env_opcode_end)
    {
        if (WOORT_BYTECODE(OP6, *current_opcode) == WOORT_OPCODE_CALLNJIT)
        {
            const woort_Opcode_Global jit_index =
                WOORT_BYTECODE(MABC26, *current_opcode);
            const woort_Bytecode* const target_script_function =
                cenv->m_jit_functions[jit_index].m_script_function;

            const woort_Opcode_Global cidx =
                _woort_CodeEnv_cidx_for_script_function(cenv, target_script_function);

            *(woort_Bytecode*)current_opcode = _woort_OpcodeFormal_OP6_MABC26_cons(
                WOORT_OPCODE_CALLNWO, cidx);
        }

        current_opcode = (woort_Bytecode*)_woort_OpcodeDispatcher_decode(
            current_opcode, NULL, NULL);
    }

    cenv->m_jit_linked = false;
}

void woort_CodeEnv_jit(woort_CodeEnv* cenv)
{
    _woort_CodeEnv_lock_state(cenv);
    {
        _woort_JIT_compile_env(cenv);
    }
    _woort_CodeEnv_unlock_state(cenv);
}
