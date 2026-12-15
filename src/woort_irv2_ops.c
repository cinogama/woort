/*
 * woort_irv2_ops.c
 *
 * IRv2 的指令：往块里追加指令的公共 API，以及它们的类型检查。
 * 误用都是 assert，Release 构建不检查（见 include/woort_irv2.h）。
 */

#include "woort.h"

#include "woort_irv2.h"
#include "woort_irv2_core.h"

#include <stdlib.h>
#include <string.h>
#include <assert.h>

/* ========================================================================
 * 内部工具
 * ======================================================================== */

/* 调用与构造：从操作数窗口读值的指令。它们会复用同一批窗口槽 */
WOORT_NODISCARD bool _woort_IRv2_is_consumer(woort_IRv2OpKind_t kind)
{
    return kind == WOORT_IRV2_OP_MKVEC ||
        kind == WOORT_IRV2_OP_MKMAP ||
        kind == WOORT_IRV2_OP_MKSTRUCT ||
        kind == WOORT_IRV2_OP_MKCLOSURE ||
        kind == WOORT_IRV2_OP_CALL ||
        kind == WOORT_IRV2_OP_CALL_VALUE ||
        kind == WOORT_IRV2_OP_CALL_NATIVE;
}

WOORT_NODISCARD bool _woort_IRv2_is_spread(const woort_IRv2Value* value)
{
    return value->m_kind == WOORT_IRv2_VALUE_SPREAD ||
        value->m_kind == WOORT_IRv2_VALUE_SPREAD_REST ||
        value->m_kind == WOORT_IRv2_VALUE_SPREAD_STRUCT;
}

WOORT_NODISCARD bool _woort_IRv2_cast_is_free(
    woort_IRv2Type from,
    woort_IRv2Type to)
{
    if (from == to)
        return true;

    switch (to)
    {
    case WOORT_IRv2_TYPE_INT:
        /* BOOL 的 0 / 1 就是整数的 0 / 1 */
        return from == WOORT_IRv2_TYPE_BOOL;

    case WOORT_IRv2_TYPE_DYN:
        /* 零字就是装箱后的 nil；GC 引用本身就是它的装箱 */
        return from == WOORT_IRv2_TYPE_NIL || from == WOORT_IRv2_TYPE_STRING ||
            from == WOORT_IRv2_TYPE_VEC || from == WOORT_IRv2_TYPE_MAP ||
            from == WOORT_IRv2_TYPE_STRUCT || from == WOORT_IRv2_TYPE_GCHANDLE ||
            from == WOORT_IRv2_TYPE_CLOSURE;

    default:
        return false;
    }
}

WOORT_NODISCARD bool _woort_IRv2_is_barrier(const woort_IRv2Op_t* op)
{
    const woort_IRv2OpKind_t kind = op->m_kind;

    /*
     * 内存写与调用之外的几类：
     * - 非自由 CAST / UNBOX / GET / LOADPVALUE 可能陷入；
     * - DIV / MOD 的整数形式带除法检查（REAL 形式一并算上，保守无害）；
     * - ASSERT_TYPE / DEBUGTRAP 本身就是停下来的地方；
     * - ALOAD 是 acquire 读，不能让前面的读取或调用下沉越过它。
     */
    if (kind == WOORT_IRV2_OP_CAST)
        return !_woort_IRv2_cast_is_free(op->m_a->m_type, op->m_type);

    return kind == WOORT_IRV2_OP_STORE ||
        kind == WOORT_IRV2_OP_STOREPVALUE ||
        kind == WOORT_IRV2_OP_LOADPVALUE ||
        kind == WOORT_IRV2_OP_DIV ||
        kind == WOORT_IRV2_OP_MOD ||
        kind == WOORT_IRV2_OP_UNBOX ||
        kind == WOORT_IRV2_OP_ASSERT_TYPE ||
        kind == WOORT_IRV2_OP_GET ||
        kind == WOORT_IRV2_OP_SET ||
        kind == WOORT_IRV2_OP_SET_OR_INSERT ||
        kind == WOORT_IRV2_OP_CALL ||
        kind == WOORT_IRV2_OP_CALL_VALUE ||
        kind == WOORT_IRV2_OP_CALL_NATIVE ||
        kind == WOORT_IRV2_OP_ALOAD ||
        kind == WOORT_IRV2_OP_ASTORE ||
        kind == WOORT_IRV2_OP_CAS ||
        kind == WOORT_IRV2_OP_ONCE ||
        kind == WOORT_IRV2_OP_PANIC ||
        kind == WOORT_IRV2_OP_DEBUGTRAP;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Op_t* _woort_IRv2_emit(
    woort_IRv2Block* b,
    woort_IRv2OpKind_t kind)
{
    assert(b != NULL);
    assert(b->m_terminator == WOORT_IRv2_TERM_NONE);

    void* storage;
    if (!_woort_vector_emplace_back(&b->m_ops, 1, &storage))
        return NULL;

    woort_IRv2Op_t* const op = (woort_IRv2Op_t*)storage;
    memset(op, 0, sizeof(*op));
    op->m_kind = kind;
    op->m_srcloc = _woort_IRv2_current_srcloc(b->m_function);
    op->m_prev_consumer = b->m_last_consumer;
    op->m_prev_effect = b->m_last_effect;

    const uint32_t index = (uint32_t)(_woort_vector_size(&b->m_ops) - 1);
    if (_woort_IRv2_is_consumer(kind))
        b->m_last_consumer = index;
    /* OP_CAST 的操作数与目标类型尚未写入，在 _emit_typed 填完后再判断是否更新 m_last_effect */
    if (kind != WOORT_IRV2_OP_CAST && _woort_IRv2_is_barrier(op))
        b->m_last_effect = index;

    return op;
}

/*
 * 追加一条带结果的指令：结果值先于指令分配，分配失败时块里不会留下半条指令。
 * 调用方随后填写操作数。
 */
WOORT_NODISCARD static /* OPTIONAL */ woort_IRv2Op_t* _irv2_emit_result(
    woort_IRv2Block* b,
    woort_IRv2OpKind_t kind,
    woort_IRv2ValueKind_t result_kind,
    woort_IRv2Type result_type)
{
    woort_IRv2Value* const result =
        _woort_IRv2_new_value(b->m_function, result_kind, result_type);
    if (result == NULL)
        return NULL;

    woort_IRv2Op_t* const op = _woort_IRv2_emit(b, kind);
    if (op == NULL)
        return NULL;

    op->m_result = result;
    result->m_def_block = b;
    result->m_def_op = (uint32_t)(_woort_vector_size(&b->m_ops) - 1);
    return op;
}

/* 追加一条带类型参数的指令（CAST / UNBOX / CHECK） */
WOORT_NODISCARD static /* OPTIONAL */ woort_IRv2Value* _emit_typed(
    woort_IRv2Block* b,
    woort_IRv2OpKind_t kind,
    const woort_IRv2Value* a,
    woort_IRv2Type type,
    woort_IRv2Type result_type)
{
    _woort_IRv2_use(b->m_function, a);

    woort_IRv2Op_t* const op =
        _irv2_emit_result(b, kind, WOORT_IRv2_VALUE_RESULT, result_type);
    if (op == NULL)
        return NULL;

    op->m_a = a;
    op->m_type = type;
    if (kind == WOORT_IRV2_OP_CAST && _woort_IRv2_is_barrier(op))
        b->m_last_effect = (uint32_t)(_woort_vector_size(&b->m_ops) - 1);
    return op->m_result;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* _woort_IRv2_copy(
    woort_IRv2Block* b,
    const woort_IRv2Value* value,
    woort_IRv2Type type)
{
    assert(b != NULL && value != NULL);
    _woort_IRv2_check_type(type);
    _woort_IRv2_use(b->m_function, value);

    woort_IRv2Op_t* const op =
        _irv2_emit_result(b, WOORT_IRV2_OP_COPY, WOORT_IRv2_VALUE_RESULT, type);
    if (op == NULL)
        return NULL;

    op->m_a = value;
    op->m_type = type;
    return op->m_result;
}

/* 值的静态类型 */
WOORT_NODISCARD static woort_IRv2Type _type_of(const woort_IRv2Value* v)
{
    return v->m_type;
}

/* 检查槽属于 b 所在函数的编译器 */
static void _check_global(const woort_IRv2Block* b, const woort_IRv2Global* g)
{
    assert(b != NULL && g != NULL);
    assert(g->m_compiler == b->m_function->m_compiler);
}

/* ========================================================================
 * 静态存储与内存
 * ======================================================================== */

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_load(
    woort_IRv2Block* b,
    const woort_IRv2Global* g)
{
    _check_global(b, g);

    woort_IRv2Op_t* const op =
        _irv2_emit_result(b, WOORT_IRV2_OP_LOAD, WOORT_IRv2_VALUE_RESULT, g->m_type);
    if (op == NULL)
        return NULL;

    op->m_aux = g;
    return op->m_result;
}

WOORT_NODISCARD bool woort_IRv2_store(
    woort_IRv2Block* b,
    const woort_IRv2Global* g,
    const woort_IRv2Value* value)
{
    assert(value != NULL);
    _check_global(b, g);
    assert(_type_of(value) == g->m_type);

    _woort_IRv2_use(b->m_function, value);

    woort_IRv2Op_t* const op = _woort_IRv2_emit(b, WOORT_IRV2_OP_STORE);
    if (op == NULL)
        return false;

    op->m_aux = g;
    op->m_a = value;
    return true;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_mk_pvalue(
    woort_IRv2Block* b,
    const woort_IRv2Value* value)
{
    assert(b != NULL && value != NULL);
    _woort_IRv2_check_type(_type_of(value));

    _woort_IRv2_use(b->m_function, value);

    woort_IRv2Op_t* const op =
        _irv2_emit_result(b, WOORT_IRV2_OP_MKPVALUE, WOORT_IRv2_VALUE_RESULT,
            WOORT_IRv2_TYPE_PVALUE);
    if (op == NULL)
        return NULL;

    op->m_a = value;
    return op->m_result;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_load_pvalue(
    woort_IRv2Block* b,
    const woort_IRv2Value* ptr,
    woort_IRv2Type type)
{
    assert(b != NULL && ptr != NULL);
    assert(_type_of(ptr) == WOORT_IRv2_TYPE_PVALUE);
    _woort_IRv2_check_type(type);

    return _emit_typed(b, WOORT_IRV2_OP_LOADPVALUE, ptr, type, type);
}

WOORT_NODISCARD bool woort_IRv2_store_pvalue(
    woort_IRv2Block* b,
    const woort_IRv2Value* ptr,
    const woort_IRv2Value* value)
{
    assert(b != NULL && ptr != NULL && value != NULL);
    assert(_type_of(ptr) == WOORT_IRv2_TYPE_PVALUE);
    _woort_IRv2_check_type(_type_of(value));

    _woort_IRv2_use(b->m_function, ptr);
    _woort_IRv2_use(b->m_function, value);

    woort_IRv2Op_t* const op = _woort_IRv2_emit(b, WOORT_IRV2_OP_STOREPVALUE);
    if (op == NULL)
        return false;

    op->m_a = ptr;
    op->m_b = value;
    return true;
}

/* ========================================================================
 * 运算
 * ======================================================================== */

/* 算术指令的类型规则：两个操作数同类型，并且是该指令支持的类型 */
static void _check_arith(woort_IRv2OpKind_t kind, const woort_IRv2Value* a, const woort_IRv2Value* c)
{
    const woort_IRv2Type t = _type_of(a);
    assert(_type_of(c) == t);

    assert(t == WOORT_IRv2_TYPE_INT || t == WOORT_IRv2_TYPE_REAL ||
        (t == WOORT_IRv2_TYPE_STRING && kind == WOORT_IRV2_OP_ADD));
}

#define _DEFINE_BINARY(name, kind)                                                \
    WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* name(          \
        woort_IRv2Block* b, const woort_IRv2Value* lhs, const woort_IRv2Value* rhs)\
    {                                                                             \
        assert(b != NULL && lhs != NULL && rhs != NULL);                          \
        _check_arith(kind, lhs, rhs);                                             \
        _woort_IRv2_use(b->m_function, lhs);                                      \
        _woort_IRv2_use(b->m_function, rhs);                                      \
        woort_IRv2Op_t* const op =                                                  \
            _irv2_emit_result(b, kind, WOORT_IRv2_VALUE_RESULT,             \
                lhs->m_type);                                                     \
        if (op == NULL)                                                           \
            return NULL;                                                          \
        op->m_a = lhs;                                                            \
        op->m_b = rhs;                                                            \
        return op->m_result;                                                      \
    }

#define _DEFINE_UNARY(name, kind, check)                                          \
    WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* name(          \
        woort_IRv2Block* b, const woort_IRv2Value* value)                         \
    {                                                                             \
        assert(b != NULL && value != NULL);                                       \
        check;                                                                    \
        _woort_IRv2_use(b->m_function, value);                                    \
        woort_IRv2Op_t* const op =                                                  \
            _irv2_emit_result(b, kind, WOORT_IRv2_VALUE_RESULT,             \
                value->m_type);                                                   \
        if (op == NULL)                                                           \
            return NULL;                                                          \
        op->m_a = value;                                                          \
        return op->m_result;                                                      \
    }

#define _CHECK_NUMERIC(value)                                                     \
    assert(_type_of(value) == WOORT_IRv2_TYPE_INT || _type_of(value) == WOORT_IRv2_TYPE_REAL)

_DEFINE_BINARY(woort_IRv2_add, WOORT_IRV2_OP_ADD)
_DEFINE_BINARY(woort_IRv2_sub, WOORT_IRV2_OP_SUB)
_DEFINE_BINARY(woort_IRv2_mul, WOORT_IRV2_OP_MUL)
_DEFINE_BINARY(woort_IRv2_div, WOORT_IRV2_OP_DIV)
_DEFINE_BINARY(woort_IRv2_mod, WOORT_IRV2_OP_MOD)
_DEFINE_UNARY(woort_IRv2_neg, WOORT_IRV2_OP_NEG, _CHECK_NUMERIC(value))

/* ========================================================================
 * 比较与逻辑
 * ======================================================================== */

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_cmp(
    woort_IRv2Block* b,
    woort_IRv2Predicate predicate,
    const woort_IRv2Value* lhs,
    const woort_IRv2Value* rhs)
{
    assert(b != NULL && lhs != NULL && rhs != NULL);

    const woort_IRv2Type t = _type_of(lhs);
    assert(_type_of(rhs) == t);

    /* 只比较 INT、REAL、STRING 和 BOOL：前三个是有序的，六个谓词都有；BOOL 只判等 */
    assert(t == WOORT_IRv2_TYPE_INT || t == WOORT_IRv2_TYPE_REAL ||
        t == WOORT_IRv2_TYPE_STRING || t == WOORT_IRv2_TYPE_BOOL);

    if (t == WOORT_IRv2_TYPE_BOOL)
        assert(predicate == WOORT_IRv2_PRED_EQ || predicate == WOORT_IRv2_PRED_NE);

    _woort_IRv2_use(b->m_function, lhs);
    _woort_IRv2_use(b->m_function, rhs);

    woort_IRv2Op_t* const op =
        _irv2_emit_result(b, WOORT_IRV2_OP_CMP, WOORT_IRv2_VALUE_RESULT,
            WOORT_IRv2_TYPE_BOOL);
    if (op == NULL)
        return NULL;

    op->m_predicate = predicate;
    op->m_a = lhs;
    op->m_b = rhs;
    return op->m_result;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_and(
    woort_IRv2Block* b,
    const woort_IRv2Value* lhs,
    const woort_IRv2Value* rhs)
{
    assert(b != NULL && lhs != NULL && rhs != NULL);
    assert(_type_of(lhs) == WOORT_IRv2_TYPE_BOOL && _type_of(rhs) == WOORT_IRv2_TYPE_BOOL);

    _woort_IRv2_use(b->m_function, lhs);
    _woort_IRv2_use(b->m_function, rhs);

    woort_IRv2Op_t* const op =
        _irv2_emit_result(b, WOORT_IRV2_OP_AND, WOORT_IRv2_VALUE_RESULT,
            WOORT_IRv2_TYPE_BOOL);
    if (op == NULL)
        return NULL;

    op->m_a = lhs;
    op->m_b = rhs;
    return op->m_result;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_or(
    woort_IRv2Block* b,
    const woort_IRv2Value* lhs,
    const woort_IRv2Value* rhs)
{
    assert(b != NULL && lhs != NULL && rhs != NULL);
    assert(_type_of(lhs) == WOORT_IRv2_TYPE_BOOL && _type_of(rhs) == WOORT_IRv2_TYPE_BOOL);

    _woort_IRv2_use(b->m_function, lhs);
    _woort_IRv2_use(b->m_function, rhs);

    woort_IRv2Op_t* const op =
        _irv2_emit_result(b, WOORT_IRV2_OP_OR, WOORT_IRv2_VALUE_RESULT, WOORT_IRv2_TYPE_BOOL);
    if (op == NULL)
        return NULL;

    op->m_a = lhs;
    op->m_b = rhs;
    return op->m_result;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_not(
    woort_IRv2Block* b,
    const woort_IRv2Value* value)
{
    assert(b != NULL && value != NULL);
    assert(_type_of(value) == WOORT_IRv2_TYPE_BOOL);

    _woort_IRv2_use(b->m_function, value);

    woort_IRv2Op_t* const op =
        _irv2_emit_result(b, WOORT_IRV2_OP_NOT, WOORT_IRv2_VALUE_RESULT,
            WOORT_IRv2_TYPE_BOOL);
    if (op == NULL)
        return NULL;

    op->m_a = value;
    return op->m_result;
}

/* ========================================================================
 * 转换与动态类型
 * ======================================================================== */

/* VM 能做的转换（见 woort_IRv2_cast 的表），含不产生指令的 */
WOORT_NODISCARD static bool _cast_allowed(woort_IRv2Type from, woort_IRv2Type to)
{
    if (from == to)
        return true;

    if (from == WOORT_IRv2_TYPE_PVALUE || to == WOORT_IRv2_TYPE_PVALUE)
        return false;

    /* nil 不是数，也不是真假：它只能转成 STRING 和 DYN */
    switch (to)
    {
    case WOORT_IRv2_TYPE_INT:
    case WOORT_IRv2_TYPE_BOOL:
    case WOORT_IRv2_TYPE_REAL:
        return from == WOORT_IRv2_TYPE_INT || from == WOORT_IRv2_TYPE_BOOL ||
            from == WOORT_IRv2_TYPE_REAL || from == WOORT_IRv2_TYPE_STRING ||
            from == WOORT_IRv2_TYPE_DYN;

    case WOORT_IRv2_TYPE_STRING:
    case WOORT_IRv2_TYPE_DYN:
        return true;

    default:
        /* NIL、VEC、MAP、STRUCT、GCHANDLE、CLOSURE：只能从 DYN 拆箱得到 */
        return from == WOORT_IRv2_TYPE_DYN;
    }
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_cast(
    woort_IRv2Block* b,
    const woort_IRv2Value* value,
    woort_IRv2Type type)
{
    assert(b != NULL && value != NULL);

    const woort_IRv2Type from = _type_of(value);
    _woort_IRv2_check_type(from);
    _woort_IRv2_check_type(type);
    assert(_cast_allowed(from, type));

    return _emit_typed(b, WOORT_IRV2_OP_CAST, value, type, type);
}

/* 目标是 DYN 里装得下的类型：PVALUE 没有装箱标签，DYN 里装不下它 */
static void _check_dyn_type(const woort_IRv2Value* value, woort_IRv2Type type)
{
    assert(value != NULL);
    assert(_type_of(value) == WOORT_IRv2_TYPE_DYN);
    _woort_IRv2_check_type(type);
    assert(type != WOORT_IRv2_TYPE_DYN && type != WOORT_IRv2_TYPE_PVALUE);
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_unbox(
    woort_IRv2Block* b,
    const woort_IRv2Value* value,
    woort_IRv2Type type)
{
    assert(b != NULL);
    _check_dyn_type(value, type);
    return _emit_typed(b, WOORT_IRV2_OP_UNBOX, value, type, type);
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_check(
    woort_IRv2Block* b,
    const woort_IRv2Value* value,
    woort_IRv2Type type)
{
    assert(b != NULL);
    _check_dyn_type(value, type);
    return _emit_typed(b, WOORT_IRV2_OP_CHECK, value, type, WOORT_IRv2_TYPE_BOOL);
}

WOORT_NODISCARD bool woort_IRv2_assert_type(
    woort_IRv2Block* b,
    const woort_IRv2Value* value,
    woort_IRv2Type type)
{
    assert(b != NULL);
    _check_dyn_type(value, type);

    _woort_IRv2_use(b->m_function, value);

    woort_IRv2Op_t* const op = _woort_IRv2_emit(b, WOORT_IRV2_OP_ASSERT_TYPE);
    if (op == NULL)
        return false;

    op->m_a = value;
    op->m_type = type;
    return true;
}

/* ========================================================================
 * 索引
 * ======================================================================== */

/* 能放进向量或 map 的值 */
static void _check_element_type(woort_IRv2Type type)
{
    _woort_IRv2_check_type(type);
    assert(type != WOORT_IRv2_TYPE_PVALUE);
    (void)type;
}

static void _check_element(const woort_IRv2Value* v)
{
    _check_element_type(_type_of(v));
}

/* map 的键 */
static void _check_key(const woort_IRv2Value* v)
{
    _check_element(v);
}

#define WOORT_IRV2_STRUCT_FIELD_MAX ((1u << 23) - 1)

WOORT_NODISCARD static /* OPTIONAL */ woort_IRv2Value* _emit_get(
    woort_IRv2Block* b,
    const woort_IRv2Value* container,
    /* OPTIONAL: 读结构体的字段时 */ const woort_IRv2Value* index,
    uint32_t field,
    woort_IRv2Type type)
{
    woort_IRv2Op_t* const op =
        _irv2_emit_result(b, WOORT_IRV2_OP_GET, WOORT_IRv2_VALUE_RESULT, type);
    if (op == NULL)
        return NULL;

    _woort_IRv2_use(b->m_function, container);
    if (index != NULL)
        _woort_IRv2_use(b->m_function, index);

    op->m_a = container;
    op->m_b = index;
    op->m_immediate = field;
    return op->m_result;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_index_vec(
    woort_IRv2Block* b,
    const woort_IRv2Value* vec,
    const woort_IRv2Value* index,
    woort_IRv2Type value_type)
{
    assert(b != NULL && vec != NULL && index != NULL);
    assert(_type_of(vec) == WOORT_IRv2_TYPE_VEC && _type_of(index) == WOORT_IRv2_TYPE_INT);
    _check_element_type(value_type);
    return _emit_get(b, vec, index, 0, value_type);
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_index_map(
    woort_IRv2Block* b,
    const woort_IRv2Value* map,
    const woort_IRv2Value* key,
    woort_IRv2Type value_type)
{
    assert(b != NULL && map != NULL && key != NULL);
    assert(_type_of(map) == WOORT_IRv2_TYPE_MAP);
    _check_key(key);
    _check_element_type(value_type);
    return _emit_get(b, map, key, 0, value_type);
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_index_string(
    woort_IRv2Block* b,
    const woort_IRv2Value* string,
    const woort_IRv2Value* index)
{
    assert(b != NULL && string != NULL && index != NULL);
    assert(_type_of(string) == WOORT_IRv2_TYPE_STRING && _type_of(index) == WOORT_IRv2_TYPE_INT);
    return _emit_get(b, string, index, 0, WOORT_IRv2_TYPE_INT);
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_index_struct(
    woort_IRv2Block* b,
    const woort_IRv2Value* structure,
    uint32_t field,
    woort_IRv2Type type)
{
    assert(b != NULL && structure != NULL);
    assert(_type_of(structure) == WOORT_IRv2_TYPE_STRUCT);
    _woort_IRv2_check_type(type);
    assert(field <= WOORT_IRV2_STRUCT_FIELD_MAX);
    return _emit_get(b, structure, NULL, field, type);
}

/*
 * SET 与 SET_OR_INSERT 的公共部分，与 _emit_get 对称：向量与 map 有下标值；
 * 结构体没有下标值，字段号是立即数（index 为 NULL）。
 */
WOORT_NODISCARD static /* OPTIONAL */ woort_IRv2Op_t* _emit_set(
    woort_IRv2Block* b,
    woort_IRv2OpKind_t kind,
    const woort_IRv2Value* container,
    /* OPTIONAL: 写结构体的字段时 */ const woort_IRv2Value* index,
    uint32_t field,
    const woort_IRv2Value* value)
{
    _woort_IRv2_use(b->m_function, container);
    if (index != NULL)
        _woort_IRv2_use(b->m_function, index);
    _woort_IRv2_use(b->m_function, value);

    woort_IRv2Op_t* const op = _woort_IRv2_emit(b, kind);
    if (op == NULL)
        return NULL;

    op->m_a = container;
    op->m_b = index;
    op->m_immediate = field;
    op->m_c = value;
    return op;
}

/* map 的两种写法的公共部分：键与值都要能放进 map */
WOORT_NODISCARD static bool _emit_set_map(
    woort_IRv2Block* b,
    woort_IRv2OpKind_t kind,
    const woort_IRv2Value* map,
    const woort_IRv2Value* key,
    const woort_IRv2Value* value)
{
    assert(b != NULL && map != NULL && key != NULL && value != NULL);
    assert(_type_of(map) == WOORT_IRv2_TYPE_MAP);

    _check_key(key);
    _check_element(value);

    return _emit_set(b, kind, map, key, 0, value) != NULL;
}

WOORT_NODISCARD bool woort_IRv2_set_vec(
    woort_IRv2Block* b,
    const woort_IRv2Value* vec,
    const woort_IRv2Value* index,
    const woort_IRv2Value* value)
{
    assert(b != NULL && vec != NULL && index != NULL && value != NULL);
    assert(_type_of(vec) == WOORT_IRv2_TYPE_VEC && _type_of(index) == WOORT_IRv2_TYPE_INT);
    _check_element(value);

    return _emit_set(b, WOORT_IRV2_OP_SET, vec, index, 0, value) != NULL;
}

WOORT_NODISCARD bool woort_IRv2_set_map(
    woort_IRv2Block* b,
    const woort_IRv2Value* map,
    const woort_IRv2Value* key,
    const woort_IRv2Value* value)
{
    return _emit_set_map(b, WOORT_IRV2_OP_SET, map, key, value);
}

WOORT_NODISCARD bool woort_IRv2_set_or_insert_map(
    woort_IRv2Block* b,
    const woort_IRv2Value* map,
    const woort_IRv2Value* key,
    const woort_IRv2Value* value)
{
    return _emit_set_map(b, WOORT_IRV2_OP_SET_OR_INSERT, map, key, value);
}

WOORT_NODISCARD bool woort_IRv2_set_struct(
    woort_IRv2Block* b,
    const woort_IRv2Value* structure,
    uint32_t field,
    const woort_IRv2Value* value)
{
    assert(b != NULL && structure != NULL && value != NULL);
    assert(_type_of(structure) == WOORT_IRv2_TYPE_STRUCT);
    assert(field <= WOORT_IRV2_STRUCT_FIELD_MAX);
    _woort_IRv2_check_type(_type_of(value));

    return _emit_set(b, WOORT_IRV2_OP_SET, structure, NULL, field, value) != NULL;
}

/* ========================================================================
 * 调用与构造
 * ======================================================================== */

/* 可取地址的几个类型：_emit_consumer 的结果类型经指针给出 */
static const woort_IRv2Type WOORT_IRv2_CLOSURE_TYPE = WOORT_IRv2_TYPE_CLOSURE;
static const woort_IRv2Type WOORT_IRv2_VEC_TYPE = WOORT_IRv2_TYPE_VEC;
static const woort_IRv2Type WOORT_IRv2_MAP_TYPE = WOORT_IRv2_TYPE_MAP;
static const woort_IRv2Type WOORT_IRv2_STRUCT_TYPE = WOORT_IRv2_TYPE_STRUCT;

/*
 * 调用与构造的公共部分。
 *
 * element_list：值列表是容器的元素或闭包的捕获，运行期展开不允许出现。
 * 逐个登记实参的使用；展开值记下被展开的容器，运行期展开的元素个数由本条指令定义
 * （woort_IRv2_spread_count() 的值到这里才有了定义点）。m_static_count 是展开后的
 * 值的总个数，含运行期展开时未知。
 *
 * 各调用方的类型检查在此之前完成。返回的指令已带结果值，调用方再填写 m_aux。
 * result_type 为 NULL 的调用不返回值：它照样有一个结果值，但那不是值（NO_RESULT，没有类型），
 * 只是这条调用的身份（内联链的键），接口也不把它交出去。
 */
WOORT_NODISCARD static /* OPTIONAL */ woort_IRv2Op_t* _emit_consumer(
    woort_IRv2Block* b,
    woort_IRv2OpKind_t kind,
    bool element_list,
    /* OPTIONAL: argc == 0 */ const woort_IRv2Value* const* args,
    uint32_t argc,
    /* OPTIONAL */ const woort_IRv2Type* result_type)
{
    assert(args != NULL || argc == 0);

    woort_IRv2Function* const f = b->m_function;
    const uint32_t op_index = (uint32_t)_woort_vector_size(&b->m_ops);

    /* 先把分配做完再往块里追加：失败时块里不会留下半条指令 */
    /* OPTIONAL */ const woort_IRv2Value* const* copy = NULL;
    if (!_woort_IRv2_copy_args(args, argc, &copy))
        return NULL;

    woort_IRv2Op_t* const op = result_type != NULL
        ? _irv2_emit_result(b, kind, WOORT_IRv2_VALUE_RESULT, *result_type)
        : _irv2_emit_result(b, kind, WOORT_IRv2_VALUE_NO_RESULT, 0);
    if (op == NULL)
    {
        free((void*)copy);
        return NULL;
    }

    uint32_t static_count = 0;

    for (uint32_t i = 0; i < argc; ++i)
    {
        const woort_IRv2Value* const a = args[i];

        switch (a->m_kind)
        {
        case WOORT_IRv2_VALUE_SPREAD:
        case WOORT_IRv2_VALUE_SPREAD_STRUCT:
            _woort_IRv2_use(f, a->m_a);
            static_count += a->m_index;
            break;

        case WOORT_IRv2_VALUE_SPREAD_REST:
            /* 运行期展开只能有一个，并且是列表的最后一项 */
            assert(!element_list);
            assert(static_count != UINT32_MAX);
            assert(i + 1 == argc);

            _woort_IRv2_use(f, a->m_a);
            static_count = UINT32_MAX;

            /* 消费点记在展开值上：计数值可能在这次调用之后才由 spread_count() 创建 */
            ((woort_IRv2Value*)a)->m_def_block = b;
            ((woort_IRv2Value*)a)->m_def_op = op_index;

            if (a->m_extra != NULL)
            {
                woort_IRv2Value* const count = (woort_IRv2Value*)a->m_extra;
                count->m_def_block = b;
                count->m_def_op = op_index;
            }
            break;

        default:
            _woort_IRv2_use(f, a);
            if (static_count != UINT32_MAX)
                ++static_count;
            break;
        }
    }

    op->m_args = copy;
    op->m_argc = argc;
    op->m_static_count = static_count;
    return op;
}

/*
 * 按展开后的位置检查普通值：expected 给出前 prefix_count 个位置期望的类型，
 * 之后的值必须是 *extra_type（没有多余的位置时 extra_type 为 NULL）。静态展开只跳过自身占据的位置。
 * 返回是否见到了运行期展开；*out_static_count 是静态值的总个数（展开值按它代表的个数算，
 * 运行期展开之后的部分到运行时才知道，不计入）。
 */
WOORT_NODISCARD static bool _check_list(
    /* OPTIONAL: argc == 0 */ const woort_IRv2Value* const* args,
    uint32_t argc,
    uint32_t prefix_count,
    /* OPTIONAL: prefix_count == 0 */ const woort_IRv2Type* expected,
    /* OPTIONAL: 没有多余的位置时 */ const woort_IRv2Type* extra_type,
    uint32_t* out_static_count)
{
    uint32_t static_count = 0;
    bool has_rest = false;

    for (uint32_t i = 0; i < argc; ++i)
    {
        const woort_IRv2Value* const a = args[i];

        if (_woort_IRv2_is_spread(a))
        {
            if (a->m_kind == WOORT_IRv2_VALUE_SPREAD_REST)
            {
                has_rest = true;
                break;
            }

            static_count += a->m_index;
            continue;
        }

        const woort_IRv2Type t = _type_of(a);
        if (static_count < prefix_count)
            assert(t == expected[static_count]);
        else
            assert(extra_type != NULL && t == *extra_type);

        ++static_count;
    }

    *out_static_count = static_count;
    return has_rest;
}

/* 值列表本身：每一项都非空，并且属于本函数（或是常量） */
static void _check_args(
    const woort_IRv2Block* b,
    /* OPTIONAL: argc == 0 */ const woort_IRv2Value* const* args,
    uint32_t argc)
{
    assert(args != NULL || argc == 0);

    for (uint32_t i = 0; i < argc; ++i)
    {
        assert(args[i] != NULL);
        assert(args[i]->m_function == NULL || args[i]->m_function == b->m_function);
    }
}

WOORT_NODISCARD bool woort_IRv2_call(
    woort_IRv2Block* b,
    const woort_IRv2Function* callee,
    /* OPTIONAL: arg_count == 0 */ const woort_IRv2Value* const* args,
    uint32_t arg_count,
    /* OPTIONAL: 被调方不返回值 */ woort_IRv2Value** out_result)
{
    assert(b != NULL && callee != NULL);
    assert(callee->m_compiler == b->m_function->m_compiler);

    /* 出参只在被调方返回值时才有结果可交 */
    assert((out_result != NULL) == callee->m_returns_value);

    _check_args(b, args, arg_count);

    /* 多出来的实参是变参部分的值，都是 DYN；运行期展开只能传给变参函数 */
    const woort_IRv2Type extra = WOORT_IRv2_TYPE_DYN;
    uint32_t static_count = 0;
    const bool has_rest =
        _check_list(args, arg_count, callee->m_param_count, callee->m_param_types,
            &extra, &static_count);
    assert(!has_rest || callee->m_variadic);

    /* 实参个数按展开之后的个数算 */
    if (callee->m_variadic)
    {
        if (has_rest)
        {
            assert(args[arg_count - 1]->m_kind == WOORT_IRv2_VALUE_SPREAD_REST);
            assert(static_count + args[arg_count - 1]->m_index >= callee->m_param_count);
        }
        else
            assert(static_count >= callee->m_param_count);
    }
    else
        assert(!has_rest && static_count == callee->m_param_count);

    woort_IRv2Op_t* const op = _emit_consumer(b, WOORT_IRV2_OP_CALL, false, args, arg_count,
        callee->m_returns_value ? &callee->m_return_type : NULL);
    if (op == NULL)
        return false;

    op->m_aux = callee;

    if (out_result != NULL)
        *out_result = op->m_result;
    return true;
}

WOORT_NODISCARD bool woort_IRv2_call_value(
    woort_IRv2Block* b,
    const woort_IRv2Value* callee,
    /* OPTIONAL: 闭包不返回值 */ const woort_IRv2Type* result_type,
    /* OPTIONAL: arg_count == 0 */ const woort_IRv2Value* const* args,
    uint32_t arg_count,
    /* OPTIONAL: result_type == NULL */ woort_IRv2Value** out_result)
{
    assert(b != NULL && callee != NULL);
    assert(_type_of(callee) == WOORT_IRv2_TYPE_CLOSURE);

    /* 结果的类型由调用方声明；不声明就没有结果 */
    assert((result_type != NULL) == (out_result != NULL));
    if (result_type != NULL)
        _woort_IRv2_check_type(*result_type);

    _check_args(b, args, arg_count);

    _woort_IRv2_use(b->m_function, callee);

    woort_IRv2Op_t* const op =
        _emit_consumer(b, WOORT_IRV2_OP_CALL_VALUE, false, args, arg_count, result_type);
    if (op == NULL)
        return false;

    op->m_a = callee;

    if (out_result != NULL)
        *out_result = op->m_result;
    return true;
}

WOORT_NODISCARD bool woort_IRv2_call_native(
    woort_IRv2Block* b,
    const woort_IRv2Native* callee,
    /* OPTIONAL: arg_count == 0 */ const woort_IRv2Value* const* args,
    uint32_t arg_count,
    /* OPTIONAL: 被调方不返回值 */ woort_IRv2Value** out_result)
{
    assert(b != NULL && callee != NULL);
    assert(callee->m_compiler == b->m_function->m_compiler);

    /* 出参只在原生函数返回值时才有结果可交 */
    assert((out_result != NULL) == callee->m_returns_value);

    _check_args(b, args, arg_count);

    woort_IRv2Op_t* const op = _emit_consumer(b, WOORT_IRV2_OP_CALL_NATIVE, false, args, arg_count,
        callee->m_returns_value ? &callee->m_return_type : NULL);
    if (op == NULL)
        return false;

    op->m_aux = callee;

    if (out_result != NULL)
        *out_result = op->m_result;
    return true;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_mk_closure(
    woort_IRv2Block* b,
    const woort_IRv2Function* function,
    /* OPTIONAL: capture_count == 0 */ const woort_IRv2Value* const* captures,
    uint32_t capture_count)
{
    assert(b != NULL && function != NULL);
    assert(function->m_compiler == b->m_function->m_compiler);
    _check_args(b, captures, capture_count);

    /* 捕获不可能多出来，没有多余位置的类型；个数按展开之后的个数算 */
    uint32_t static_count = 0;
    const bool has_rest =
        _check_list(captures, capture_count, function->m_captured_count, function->m_captured_types,
            NULL, &static_count);
    assert(!has_rest && static_count == function->m_captured_count);

    woort_IRv2Op_t* const op =
        _emit_consumer(b, WOORT_IRV2_OP_MKCLOSURE, true, captures, capture_count,
            &WOORT_IRv2_CLOSURE_TYPE);
    if (op == NULL)
        return NULL;

    op->m_aux = function;

    /* finish 时要为模板分配闭包常量（模板函数自己未必作为值出现） */
    ((woort_IRv2Function*)function)->m_used_as_template = true;
    return op->m_result;
}

/* 元素列表里的每一项：能放进容器，运行期展开不允许 */
static void _check_elements(
    const woort_IRv2Block* b,
    /* OPTIONAL: count == 0 */ const woort_IRv2Value* const* elements,
    uint32_t count,
    bool stored_in_container)
{
    _check_args(b, elements, count);

    for (uint32_t i = 0; i < count; ++i)
    {
        if (_woort_IRv2_is_spread(elements[i]))
        {
            assert(elements[i]->m_kind != WOORT_IRv2_VALUE_SPREAD_REST);

            /* 容器里放的都是装箱：拆开内容的元素放不回去，类型也不知道 */
            if (elements[i]->m_kind == WOORT_IRv2_VALUE_SPREAD)
                assert((elements[i]->m_flags & WOORT_IRV2_VALUE_SPREAD_BOXED) != 0);
            continue;
        }

        if (stored_in_container)
            _check_element(elements[i]);
        else
            _woort_IRv2_check_type(_type_of(elements[i]));
    }
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_mk_vec(
    woort_IRv2Block* b,
    /* OPTIONAL: count == 0 */ const woort_IRv2Value* const* elements,
    uint32_t count)
{
    assert(b != NULL);
    _check_elements(b, elements, count, true);

    woort_IRv2Op_t* const op =
        _emit_consumer(b, WOORT_IRV2_OP_MKVEC, true, elements, count, &WOORT_IRv2_VEC_TYPE);
    return op != NULL ? op->m_result : NULL;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_mk_map(
    woort_IRv2Block* b,
    /* OPTIONAL: count == 0 */ const woort_IRv2Value* const* items,
    uint32_t count)
{
    assert(b != NULL);
    _check_elements(b, items, count, true);

    woort_IRv2Op_t* const op =
        _emit_consumer(b, WOORT_IRV2_OP_MKMAP, true, items, count, &WOORT_IRv2_MAP_TYPE);

    /* 键值成对：展开之后的总个数得是偶数 */
    assert(op == NULL || op->m_static_count == UINT32_MAX || (op->m_static_count & 1) == 0);
    return op != NULL ? op->m_result : NULL;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_mk_struct(
    woort_IRv2Block* b,
    /* OPTIONAL: count == 0 */ const woort_IRv2Value* const* fields,
    uint32_t count)
{
    assert(b != NULL);
    _check_elements(b, fields, count, false);

    woort_IRv2Op_t* const op =
        _emit_consumer(b, WOORT_IRV2_OP_MKSTRUCT, true, fields, count, &WOORT_IRv2_STRUCT_TYPE);
    return op != NULL ? op->m_result : NULL;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_mk_union(
    woort_IRv2Block* b,
    const woort_IRv2Value* payload,
    uint32_t tag)
{
    assert(b != NULL && payload != NULL);
    _woort_IRv2_check_type(_type_of(payload));

    _woort_IRv2_use(b->m_function, payload);

    woort_IRv2Op_t* const op =
        _irv2_emit_result(b, WOORT_IRV2_OP_MKUNION, WOORT_IRv2_VALUE_RESULT,
            WOORT_IRv2_TYPE_STRUCT);
    if (op == NULL)
        return NULL;

    op->m_a = payload;
    op->m_immediate = tag;
    return op->m_result;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_pack_args(
    woort_IRv2Block* b)
{
    assert(b != NULL);
    assert(b->m_function->m_variadic);

    woort_IRv2Op_t* const op =
        _irv2_emit_result(b, WOORT_IRV2_OP_PACKARGS, WOORT_IRv2_VALUE_RESULT,
            WOORT_IRv2_TYPE_VEC);
    return op != NULL ? op->m_result : NULL;
}

/* ========================================================================
 * 展开
 * ======================================================================== */

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_spread(
    woort_IRv2Block* b,
    const woort_IRv2Value* vector,
    uint32_t count,
    bool boxed)
{
    assert(b != NULL && vector != NULL);
    assert(_type_of(vector) == WOORT_IRv2_TYPE_VEC);
    assert(count <= 255);

    woort_IRv2Value* const v =
        _woort_IRv2_new_value(b->m_function, WOORT_IRv2_VALUE_SPREAD, 0);
    if (v == NULL)
        return NULL;

    v->m_a = vector;
    v->m_index = count;
    v->m_flags = boxed ? WOORT_IRV2_VALUE_SPREAD_BOXED : 0;
    return v;
}

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_spread_rest(
    woort_IRv2Block* b,
    const woort_IRv2Value* vector,
    uint32_t fixed_count,
    bool boxed)
{
    assert(b != NULL && vector != NULL);
    assert(_type_of(vector) == WOORT_IRv2_TYPE_VEC);
    assert(fixed_count <= 255);

    woort_IRv2Value* const v =
        _woort_IRv2_new_value(b->m_function, WOORT_IRv2_VALUE_SPREAD_REST, 0);
    if (v == NULL)
        return NULL;

    v->m_a = vector;
    v->m_index = fixed_count;
    v->m_flags = boxed ? WOORT_IRV2_VALUE_SPREAD_BOXED : 0;
    return v;
}

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_spread_struct(
    woort_IRv2Block* b,
    const woort_IRv2Value* structure,
    /* OPTIONAL: field_count == 0 */ const woort_IRv2SpreadFieldMode* field_modes,
    uint32_t field_count)
{
    assert(b != NULL && structure != NULL);
    assert(_type_of(structure) == WOORT_IRv2_TYPE_STRUCT);
    assert(field_modes != NULL || field_count == 0);
    assert(field_count <= 255);

    woort_IRv2SpreadFieldMode* const modes =
        field_count != 0 ? (woort_IRv2SpreadFieldMode*)malloc((size_t)field_count * sizeof(woort_IRv2SpreadFieldMode)) : NULL;
    if (field_count != 0 && modes == NULL)
        return NULL;

    for (uint32_t i = 0; i < field_count; ++i)
    {
        assert(field_modes[i] >= WOORT_IRv2_SPREAD_FIELD_COPY &&
            field_modes[i] <= WOORT_IRv2_SPREAD_FIELD_BOX_BOOL);
        modes[i] = field_modes[i];
    }

    woort_IRv2Value* const v =
        _woort_IRv2_new_value(b->m_function, WOORT_IRv2_VALUE_SPREAD_STRUCT, 0);
    if (v == NULL)
    {
        free(modes);
        return NULL;
    }

    v->m_a = structure;
    v->m_index = field_count;
    v->m_extra = modes;
    return v;
}

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_spread_count(
    woort_IRv2Block* b,
    const woort_IRv2Value* spread)
{
    assert(b != NULL && spread != NULL);
    assert(spread->m_kind == WOORT_IRv2_VALUE_SPREAD_REST);
    assert(spread->m_function == b->m_function);

    /* 元素个数的值按需创建；它的定义点是消费这个展开的那条指令（可能已经发射过了） */
    if (spread->m_extra == NULL)
    {
        woort_IRv2Value* const count =
            _woort_IRv2_new_value(b->m_function, WOORT_IRv2_VALUE_RESULT, WOORT_IRv2_TYPE_INT);
        if (count == NULL)
            return NULL;

        count->m_def_block = spread->m_def_block;
        count->m_def_op = spread->m_def_op;

        ((woort_IRv2Value*)spread)->m_extra = count;
    }

    return (const woort_IRv2Value*)spread->m_extra;
}

/* ========================================================================
 * 变量
 * ======================================================================== */

WOORT_NODISCARD bool woort_IRv2_store_var(
    woort_IRv2Block* b,
    const woort_IRv2Variable* v,
    const woort_IRv2Value* value)
{
    assert(b != NULL && v != NULL && value != NULL);
    assert(v->m_function == b->m_function);
    assert(_type_of(value) == v->m_type);

    _woort_IRv2_use(b->m_function, value);

    woort_IRv2Op_t* const op = _woort_IRv2_emit(b, WOORT_IRV2_OP_STORE_VAR);
    if (op == NULL)
        return false;

    op->m_a = value;
    op->m_aux = v;
    return true;
}

/* ========================================================================
 * 源码位置在 woort_irv2.c
 * ======================================================================== */

/* ========================================================================
 * 原子操作、一次性初始化、陷阱
 * ======================================================================== */

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_a_load(
    woort_IRv2Block* b,
    const woort_IRv2Global* g)
{
    _check_global(b, g);
    assert(g->m_type == WOORT_IRv2_TYPE_INT);

    woort_IRv2Op_t* const op =
        _irv2_emit_result(b, WOORT_IRV2_OP_ALOAD, WOORT_IRv2_VALUE_RESULT,
            WOORT_IRv2_TYPE_INT);
    if (op == NULL)
        return NULL;

    op->m_aux = g;
    return op->m_result;
}

WOORT_NODISCARD bool woort_IRv2_a_store(
    woort_IRv2Block* b,
    const woort_IRv2Global* g,
    const woort_IRv2Value* value)
{
    assert(value != NULL);
    _check_global(b, g);
    assert(g->m_type == WOORT_IRv2_TYPE_INT && _type_of(value) == WOORT_IRv2_TYPE_INT);

    _woort_IRv2_use(b->m_function, value);

    woort_IRv2Op_t* const op = _woort_IRv2_emit(b, WOORT_IRV2_OP_ASTORE);
    if (op == NULL)
        return false;

    op->m_aux = g;
    op->m_a = value;
    return true;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* woort_IRv2_cas(
    woort_IRv2Block* b,
    const woort_IRv2Global* g,
    const woort_IRv2Value* expected,
    const woort_IRv2Value* desired)
{
    assert(expected != NULL && desired != NULL);
    _check_global(b, g);
    assert(g->m_type == WOORT_IRv2_TYPE_INT);
    assert(_type_of(expected) == WOORT_IRv2_TYPE_INT && _type_of(desired) == WOORT_IRv2_TYPE_INT);

    _woort_IRv2_use(b->m_function, expected);
    _woort_IRv2_use(b->m_function, desired);

    woort_IRv2Op_t* const op =
        _irv2_emit_result(b, WOORT_IRV2_OP_CAS, WOORT_IRv2_VALUE_RESULT, WOORT_IRv2_TYPE_INT);
    if (op == NULL)
        return NULL;

    op->m_aux = g;
    op->m_a = expected;
    op->m_b = desired;
    return op->m_result;
}

WOORT_NODISCARD bool woort_IRv2_once(
    woort_IRv2Block* b,
    const woort_IRv2Global* flag,
    woort_IRv2Block* target)
{
    assert(b != NULL && target != NULL);
    _check_global(b, flag);
    assert(flag->m_type == WOORT_IRv2_TYPE_INT);
    assert(target->m_function == b->m_function);
    assert(target != *(woort_IRv2Block* const*)_woort_vector_at(&b->m_function->m_blocks, 0));
    assert(_woort_vector_size(&target->m_params) == 0);

    woort_IRv2Op_t* const op = _woort_IRv2_emit(b, WOORT_IRV2_OP_ONCE);
    if (op == NULL)
        return false;

    op->m_aux = flag;
    op->m_target = target;
    return true;
}

WOORT_NODISCARD bool woort_IRv2_panic(
    woort_IRv2Block* b,
    const woort_IRv2Value* message)
{
    assert(b != NULL && message != NULL);
    assert(_type_of(message) == WOORT_IRv2_TYPE_STRING);

    _woort_IRv2_use(b->m_function, message);

    woort_IRv2Op_t* const op = _woort_IRv2_emit(b, WOORT_IRV2_OP_PANIC);
    if (op == NULL)
        return false;

    op->m_a = message;
    return true;
}

WOORT_NODISCARD bool woort_IRv2_debug_trap(
    woort_IRv2Block* b)
{
    return _woort_IRv2_emit(b, WOORT_IRV2_OP_DEBUGTRAP) != NULL;
}

WOORT_NODISCARD bool woort_IRv2_nop(
    woort_IRv2Block* b)
{
    return _woort_IRv2_emit(b, WOORT_IRV2_OP_NOP) != NULL;
}
