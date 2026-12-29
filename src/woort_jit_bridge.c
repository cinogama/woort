#include "woort.h"

#include "woort_jit_bridge.h"
#include "woort_vm.h"
#include "woort_gc.h"
#include "woort_gc_string.h"
#include "woort_gc_vec.h"
#include "woort_gc_map.h"
#include "woort_gc_struct.h"
#include "woort_gc_closure.h"
#include "woort_gc_gchandle.h"
#include "woort_serialize.h"
#include "woort_opcode_dispatcher.h"
#include "woort_codeenv.h"

#include "woort_mem.h"

#include <string.h>

const int32_t WOORT_VM_OFFSETOF_JIT_CALL_DEPTH = (int32_t)offsetof(woort_VMRuntime, m_jit_call_depth);
const int32_t WOORT_VM_OFFSETOF_IP = (int32_t)offsetof(woort_VMRuntime, m_ip);
const int32_t WOORT_VM_OFFSETOF_SP = (int32_t)offsetof(woort_VMRuntime, m_sp);
const int32_t WOORT_VM_OFFSETOF_SB = (int32_t)offsetof(woort_VMRuntime, m_sb);
const int32_t WOORT_VM_OFFSETOF_ENV = (int32_t)offsetof(woort_VMRuntime, m_env);
const int32_t WOORT_VM_OFFSETOF_STACK = (int32_t)offsetof(woort_VMRuntime, m_stack);
const int32_t WOORT_VM_OFFSETOF_STACK_END = (int32_t)offsetof(woort_VMRuntime, m_stack_end);
const int32_t WOORT_VM_OFFSETOF_CHECK_REQUEST_MASK = (int32_t)offsetof(woort_VMRuntime, m_check_request_mask);

const int32_t WOORT_GCSTRUCT_OFFSETOF_DATAS =
    (int32_t)offsetof(woort_GCStruct_t, m_datas);
const int32_t WOORT_GCCLOSURE_OFFSETOF_SCRIPT_FUNCTION =
    (int32_t)offsetof(woort_GCClosure_t, m_script_function);
const int32_t WOORT_GCCLOSURE_OFFSETOF_JIT_FUNCTION =
    (int32_t)offsetof(woort_GCClosure_t, m_jit_function);
const int32_t WOORT_GCCLOSURE_OFFSETOF_SIZE =
    (int32_t)offsetof(woort_GCClosure_t, m_size);
const int32_t WOORT_GCCLOSURE_OFFSETOF_DATAS =
    (int32_t)offsetof(woort_GCClosure_t, m_datas);

void _woort_JIT_GC_mixed_write_barrier_value(
    woort_Value* modified_value, woort_Value src_value)
{
    _woort_GC_mixed_write_barrier_value(modified_value, src_value);
}

/*
 * make_vec / make_map：JIT 的 MKVEC* / MKMAP* 调用。元素全部读完之后结果才由
 * JIT 代码写进目的槽；构造期间实例只在本函数的局部变量里，所以容器用
 * _woort_GCVec_new_sized_for_vm / _woort_GCMap_new_reserved_for_vm 创建——分配失败
 * 让出 GC 作用域时实例尚未向 GC 注册。
 */
WOORT_NODISCARD woort_GCVec_t* _woort_JIT_make_vec(
    woort_Value* sp, size_t count)
{
    woort_GCVec_t* const gcvec = _woort_GCVec_new_sized_for_vm(count);

    for (size_t i = 1; i <= count; ++i)
        _woort_GC_init_write_barrier_dynbox(
            &gcvec->m_datas[count - i], sp[i].m_dynamic);

    return gcvec;
}

WOORT_NODISCARD woort_GCMap_t* _woort_JIT_make_map(
    woort_Value* sp, size_t count)
{
    woort_GCMap_t* const gcmap = _woort_GCMap_new_reserved_for_vm(count);

    for (size_t i = 0; i < count; ++i)
    {
        woort_DynBox_t val = sp[1 + i * 2].m_dynamic;
        woort_DynBox_t key = sp[2 + i * 2].m_dynamic;
        _woort_GCMap_set_or_insert(gcmap, key, val);
    }

    return gcmap;
}

WOORT_NODISCARD woort_GCStruct_t* _woort_JIT_make_struct(
    woort_Value* sp, size_t count)
{
    woort_GCStruct_t* const gcstruct = _woort_GCStruct_new(count);

    for (size_t i = 1; i <= count; ++i)
        _woort_GC_init_write_barrier_value(
            &gcstruct->m_datas[count - i], sp[i]);

    return gcstruct;
}

WOORT_NODISCARD woort_GCStruct_t* _woort_JIT_make_union(
    woort_Int idx, woort_Value src)
{
    woort_GCStruct_t* const gcstruct = _woort_GCStruct_new(2);

    gcstruct->m_datas[0].m_integer = idx;
    _woort_GC_init_write_barrier_value(&gcstruct->m_datas[1], src);

    return gcstruct;
}

WOORT_NODISCARD woort_GCClosure_t* _woort_JIT_make_closure(
    const woort_GCClosure_t* tmpl, woort_Value* sp, size_t count)
{
    woort_GCClosure_t* const gcclosure = _woort_GCClosure_new(tmpl, count);

    for (size_t i = 0; i < count; ++i)
        gcclosure->m_datas[i] = sp[1 + i];

    return gcclosure;
}

WOORT_NODISCARD woort_Value* _woort_JIT_make_pvalue(woort_Value src)
{
    woort_Value* const vp =
        _woort_GCUnit_alloc_delay_init(sizeof(woort_Value));

    _woort_GC_init_write_barrier_value(vp, src);
    _woort_GCUnit_init_delay_alloc(A, vp);

    return vp;
}

WOORT_NODISCARD woort_BoxedValue_t _woort_JIT_box_int_ex(woort_Int val)
{
    woort_BoxedExValue_t* const ex_box = _woort_GCUnit_alloc_delay_init(
        sizeof(woort_BoxedExValue_t));

    ex_box->m_unit.m_proxy = &WOORT_EX_BOX_PROXY;

    ex_box->m_is_int = true;
    ex_box->m_int = val;

    _woort_GCUnit_init_delay_alloc(O, ex_box);

    return _woort_gcunit_to_boxed((woort_GCUnit_t*)ex_box);
}

WOORT_NODISCARD woort_BoxedValue_t _woort_JIT_box_real_ex(woort_Real val)
{
    woort_BoxedExValue_t* const ex_box = _woort_GCUnit_alloc_delay_init(
        sizeof(woort_BoxedExValue_t));

    ex_box->m_unit.m_proxy = &WOORT_EX_BOX_PROXY;

    ex_box->m_is_int = false;
    ex_box->m_real = val;

    _woort_GCUnit_init_delay_alloc(O, ex_box);

    return _woort_gcunit_to_boxed((woort_GCUnit_t*)ex_box);
}

WOORT_NODISCARD bool _woort_JIT_unbox_int_ex(woort_BoxedValue_t val, woort_Int* out)
{
    if (val != 0
        && _woort_boxed_to_gcunit(val)->m_proxy == &WOORT_EX_BOX_PROXY
        && _woort_boxed_to_exvalue(val)->m_is_int)
    {
        *out = _woort_boxed_to_exvalue(val)->m_int;
        return true;
    }
    return false;
}

WOORT_NODISCARD bool _woort_JIT_unbox_real_ex(woort_BoxedValue_t val, woort_Real* out)
{
    if (val != 0
        && _woort_boxed_to_gcunit(val)->m_proxy == &WOORT_EX_BOX_PROXY
        && !_woort_boxed_to_exvalue(val)->m_is_int)
    {
        *out = _woort_boxed_to_exvalue(val)->m_real;
        return true;
    }
    return false;
}

WOORT_NODISCARD bool _woort_JIT_unbox_gc(
    woort_BoxedValue_t val, woort_BoxValueType type, woort_Value* out)
{
    if (type == WOORT_BOX_VALUE_TYPE_NIL)
    {
        if (val == 0)
        {
            out->m_gcinstance = NULL;
            return true;
        }
        return false;
    }

    if ((val & 0b0111) || val == 0)
        return false;

    const woort_GCUnit_t* const unit = _woort_boxed_to_gcunit(val);
    const woort_GCUnitProxy_t* const expected =
        type == WOORT_BOX_VALUE_TYPE_STRING   ? &WOORT_GCSTRING_UNIT_PROXY   :
        type == WOORT_BOX_VALUE_TYPE_VEC      ? &WOORT_GCVEC_UNIT_PROXY      :
        type == WOORT_BOX_VALUE_TYPE_MAP      ? &WOORT_GCMAP_UNIT_PROXY      :
        type == WOORT_BOX_VALUE_TYPE_STRUCT   ? &WOORT_GCSTRUCT_UNIT_PROXY   :
        type == WOORT_BOX_VALUE_TYPE_GCHANDLE ? &WOORT_GCHANDLE_UNIT_PROXY  :
                                                &WOORT_GCCLOSURE_UNIT_PROXY;

    if (unit->m_proxy == expected)
    {
        out->m_gcinstance = (woort_GCUnit_t*)unit;
        return true;
    }
    return false;
}

WOORT_NODISCARD woort_Value _woort_JIT_unbox_dyn_no_check(woort_DynBox_t val)
{
    woort_Value out;
    _woort_DynBox_unbox_no_check(val, &out);
    return out;
}

WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_JIT_map_get_int(const woort_GCMap_t* map, woort_Int key)
{
    return _woort_GCMap_get_bucket_val_by_int(map, key);
}

WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_JIT_map_get_real(woort_GCMap_t* map, woort_BoxedValue_t real_bits)
{
    woort_Real key;
    memcpy(&key, &real_bits, sizeof(woort_Real));
    return _woort_GCMap_get_bucket_val_by_real(map, key);
}

WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_JIT_map_get_bool(const woort_GCMap_t* map, woort_Int key)
{
    return _woort_GCMap_get_bucket_val_by_bool(map, key != 0);
}

WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_JIT_map_get_dyn(const woort_GCMap_t* map, woort_DynBox_t key)
{
    return _woort_GCMap_get_bucket_val_by_dynbox(map, key);
}

WOORT_NODISCARD bool _woort_JIT_ldidstring(
    const woort_GCString_t* str, woort_Int idx, woort_Value* out)
{
    char32_t ch;
    if (woort_u8stridx(str->m_content, str->m_length, (size_t)idx, &ch))
    {
        out->m_integer = (woort_Int)ch;
        return true;
    }
    return false;
}

WOORT_NODISCARD woort_Int _woort_JIT_string_char_len(const woort_GCString_t* str)
{
    return (woort_Int)woort_u8strnlen(str->m_content, str->m_length);
}

void _woort_JIT_vec_push(woort_GCVec_t* vec, woort_BoxedValue_t boxed_value)
{
    woort_DynBox_t boxed;
    boxed.m_boxed = boxed_value;
    _woort_GCVec_push_back(vec, boxed);
}

void _woort_JIT_store_dynbox_int(woort_DynBox_t* dst, woort_Int val)
{
    _woort_DynBox_box_int_with_barrier(dst, val);
}

void _woort_JIT_store_dynbox_real(woort_DynBox_t* dst, woort_BoxedValue_t real_bits)
{
    woort_Real val;
    memcpy(&val, &real_bits, sizeof(woort_Real));
    _woort_DynBox_box_real_with_barrier(dst, val);
}

void _woort_JIT_store_dynbox_bool(woort_DynBox_t* dst, woort_Int val)
{
    _woort_DynBox_box_bool_with_barrier(dst, val != 0);
}

void _woort_JIT_store_dynbox_dyn(woort_DynBox_t* dst, woort_DynBox_t val)
{
    _woort_GC_mixed_write_barrier_dynbox(dst, val);
}

WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_JIT_map_get_or_create_int(woort_GCMap_t* map, woort_Int key)
{
    return _woort_GCMap_get_or_create_bucket_val_by_int(map, key);
}

WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_JIT_map_get_or_create_real(woort_GCMap_t* map, woort_BoxedValue_t real_bits)
{
    woort_Real key;
    memcpy(&key, &real_bits, sizeof(woort_Real));
    return _woort_GCMap_get_or_create_bucket_val_by_real(map, key);
}

WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_JIT_map_get_or_create_bool(woort_GCMap_t* map, woort_Int key)
{
    return _woort_GCMap_get_or_create_bucket_val_by_bool(map, key != 0);
}

WOORT_NODISCARD /* OPTIONAL */ woort_DynBox_t* _woort_JIT_map_get_or_create_dyn(woort_GCMap_t* map, woort_DynBox_t key)
{
    return _woort_GCMap_get_or_create_bucket_val_by_dynbox(map, key);
}

WOORT_NODISCARD bool _woort_JIT_check_int_ex(woort_BoxedValue_t val)
{
    return val != 0
        && _woort_boxed_to_gcunit(val)->m_proxy == &WOORT_EX_BOX_PROXY
        && _woort_boxed_to_exvalue(val)->m_is_int;
}

WOORT_NODISCARD bool _woort_JIT_check_real_ex(woort_BoxedValue_t val)
{
    return val != 0
        && _woort_boxed_to_gcunit(val)->m_proxy == &WOORT_EX_BOX_PROXY
        && !_woort_boxed_to_exvalue(val)->m_is_int;
}

WOORT_NODISCARD bool _woort_JIT_check_gc(
    woort_BoxedValue_t val, woort_BoxValueType type)
{
    if (type == WOORT_BOX_VALUE_TYPE_NIL)
        return val == 0;

    if ((val & 0b0111) || val == 0)
        return false;

    const woort_GCUnit_t* const unit = _woort_boxed_to_gcunit(val);
    const woort_GCUnitProxy_t* const expected =
        type == WOORT_BOX_VALUE_TYPE_STRING   ? &WOORT_GCSTRING_UNIT_PROXY   :
        type == WOORT_BOX_VALUE_TYPE_VEC      ? &WOORT_GCVEC_UNIT_PROXY      :
        type == WOORT_BOX_VALUE_TYPE_MAP      ? &WOORT_GCMAP_UNIT_PROXY      :
        type == WOORT_BOX_VALUE_TYPE_STRUCT   ? &WOORT_GCSTRUCT_UNIT_PROXY   :
        type == WOORT_BOX_VALUE_TYPE_GCHANDLE ? &WOORT_GCHANDLE_UNIT_PROXY  :
                                                &WOORT_GCCLOSURE_UNIT_PROXY;

    return unit->m_proxy == expected;
}

WOORT_NODISCARD woort_Int _woort_JIT_GCString_to_bool(const woort_GCString_t* str)
{
    return (woort_Int)(0 == strcmp("true", str->m_content));
}

WOORT_NODISCARD const woort_GCString_t* _woort_JIT_GCString_from_bool(woort_Int value)
{
    return value
        ? _woort_GCString_make_string("true", 4)
        : _woort_GCString_make_string("false", 5);
}

WOORT_NODISCARD /* OPTIONAL */ const woort_GCString_t* _woort_JIT_serialize_vec(woort_GCVec_t* src)
{
    woort_Value tmp;
    tmp.m_vec = src;
    woort_Value out;
    if (!_woort_serialize_vec_impl(&out, &tmp, WOORT_SERIALIZE_FLAG_NONE))
        return NULL;
    return out.m_string;
}

WOORT_NODISCARD /* OPTIONAL */ const woort_GCString_t* _woort_JIT_serialize_map(woort_GCMap_t* src)
{
    woort_Value tmp;
    tmp.m_map = src;
    woort_Value out;
    if (!_woort_serialize_map_impl(&out, &tmp, WOORT_SERIALIZE_FLAG_NONE))
        return NULL;
    return out.m_string;
}

WOORT_NODISCARD const woort_Bytecode* _woort_JIT_CodeEnv_codes(const woort_CodeEnv* cenv)
{
    return cenv->m_code_begin;
}

WOORT_NODISCARD size_t _woort_JIT_CodeEnv_constant_count(const woort_CodeEnv* cenv)
{
    return _woort_vector_size(&cenv->m_const_records);
}

WOORT_NODISCARD const woort_Value* _woort_JIT_CodeEnv_static_data(const woort_CodeEnv* cenv)
{
    return cenv->m_data_begin;
}

WOORT_NODISCARD const void* _woort_JIT_CodeEnv_jit_function_slot(
    const woort_CodeEnv* cenv, size_t index)
{
    return &cenv->m_jit_functions[index].m_jit_function;
}

WOORT_NODISCARD const woort_Bytecode* _woort_JIT_next_bytecode(const woort_Bytecode* bc)
{
    return _woort_OpcodeDispatcher_decode(bc, NULL, NULL);
}
