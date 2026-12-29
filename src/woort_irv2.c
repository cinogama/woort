/*
 * woort_irv2.c
 *
 * IRv2 的构建 API：编译器、常量、函数、基本块、变量，以及两个构建文件共用的内部工具，
 * 另有各层都要用的指令操作数查询（_woort_IRv2_operands）。
 * 指令在 woort_irv2_ops.c；finish() 的流程在 woort_irv2_lower.c，层级见 doc/irv2.md 的「层级框架」。
 */

#include "woort.h"

#include "woort_irv2.h"
#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"

#include "woort_setting.h"

#include <stdlib.h>
#include <string.h>
#include <assert.h>

/* ========================================================================
 * 常量的去重
 * ======================================================================== */

/* FNV-1a：种类加上值的全部字节 */
WOORT_NODISCARD static uint64_t _hash_bytes(uint64_t h, /* OPTIONAL: size == 0 */ const void* data, size_t size)
{
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < size; ++i)
    {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* 名字的全部字节，连结尾的 0 一起；NULL 记一个 0 字节，与空串分得开 */
WOORT_NODISCARD static uint64_t _hash_name(uint64_t h, /* OPTIONAL */ const char* name)
{
    static const char none = 0;
    return name != NULL
        ? _hash_bytes(h, name, strlen(name) + 1)
        : _hash_bytes(h, &none, 1);
}

#define WOORT_IRV2_FNV_OFFSET 1469598103934665603ULL

WOORT_NODISCARD static uint64_t _hash_constant(const woort_IRv2Constant_t* e)
{
    uint64_t h = WOORT_IRV2_FNV_OFFSET;
    h = _hash_bytes(h, &e->m_kind, sizeof(e->m_kind));

    switch (e->m_kind)
    {
    case WOORT_IRV2_CONST_INT:
    case WOORT_IRV2_CONST_BOOL:
    case WOORT_IRV2_CONST_REAL:
    case WOORT_IRV2_CONST_BOX_INT:
    case WOORT_IRV2_CONST_BOX_REAL:
    case WOORT_IRV2_CONST_BOX_BOOL:
        /* 整数与实数都按 8 字节的位模式比较：0.0 与 -0.0 是两个常量 */
        return _hash_bytes(h, &e->m_int, sizeof(woort_Int));

    case WOORT_IRV2_CONST_STRING:
        h = _hash_bytes(h, &e->m_string.m_length, sizeof(size_t));
        return _hash_bytes(h, e->m_string.m_data, e->m_string.m_length);

    case WOORT_IRV2_CONST_STRUCT:
        h = _hash_bytes(h, &e->m_struct.m_count, sizeof(uint32_t));
        return _hash_bytes(
            h, e->m_struct.m_members,
            (size_t)e->m_struct.m_count * sizeof(uint32_t));

    case WOORT_IRV2_CONST_NATIVE:
    case WOORT_IRV2_CONST_NATIVE_CLOSURE:
        /* 函数指针加上库名与符号名 */
        h = _hash_bytes(h, &e->m_native.m_function, sizeof(e->m_native.m_function));
        h = _hash_name(h, e->m_native.m_library_name);
        return _hash_name(h, e->m_native.m_symbol_name);

    case WOORT_IRV2_CONST_CLOSURE_AT:
        return _hash_bytes(h, &e->m_address, sizeof(e->m_address));

    default:
        return h;
    }
}

WOORT_NODISCARD static bool _same_constant(const woort_IRv2Constant_t* a, const woort_IRv2Constant_t* b)
{
    if (a->m_kind != b->m_kind || a->m_hash != b->m_hash)
        return false;

    switch (a->m_kind)
    {
    case WOORT_IRV2_CONST_INT:
    case WOORT_IRV2_CONST_BOOL:
    case WOORT_IRV2_CONST_REAL:
    case WOORT_IRV2_CONST_BOX_INT:
    case WOORT_IRV2_CONST_BOX_REAL:
    case WOORT_IRV2_CONST_BOX_BOOL:
        return memcmp(&a->m_int, &b->m_int, sizeof(woort_Int)) == 0;

    case WOORT_IRV2_CONST_STRING:
        return a->m_string.m_length == b->m_string.m_length &&
            (a->m_string.m_length == 0 ||
                memcmp(a->m_string.m_data, b->m_string.m_data,
                    a->m_string.m_length) == 0);

    case WOORT_IRV2_CONST_STRUCT:
        return a->m_struct.m_count == b->m_struct.m_count &&
            (a->m_struct.m_count == 0 ||
                memcmp(a->m_struct.m_members, b->m_struct.m_members,
                    (size_t)a->m_struct.m_count * sizeof(uint32_t)) == 0);

    case WOORT_IRV2_CONST_NATIVE:
    case WOORT_IRV2_CONST_NATIVE_CLOSURE:
        /* 名字都在字符串池里，指针相同就是内容相同 */
        return a->m_native.m_function == b->m_native.m_function &&
            a->m_native.m_library_name == b->m_native.m_library_name &&
            a->m_native.m_symbol_name == b->m_native.m_symbol_name;

    case WOORT_IRV2_CONST_CLOSURE_AT:
        return a->m_address == b->m_address;

    default:
        return true;
    }
}

/* 去重表扩容并重填。表里只放参与去重的常量：函数、闭包常量各不相同，不需要查重 */
WOORT_NODISCARD static bool _grow_const_slots(woort_IRv2Compiler* c)
{
    const size_t capacity =
        _woort_vector_size(&c->m_const_slots) < 16 ? 16 : _woort_vector_size(&c->m_const_slots) * 2;

    _woort_vector_clear(&c->m_const_slots);
    if (!_woort_vector_resize(&c->m_const_slots, capacity))
        return false;
    memset(c->m_const_slots.m_data, 0, capacity * sizeof(uint32_t));

    for (size_t i = 0; i < _woort_vector_size(&c->m_constants); ++i)
    {
        const woort_IRv2Constant_t* const e =
            (const woort_IRv2Constant_t*)_woort_vector_at(&c->m_constants, i);

        if (e->m_kind == WOORT_IRV2_CONST_FUNCTION ||
            e->m_kind == WOORT_IRV2_CONST_CLOSURE)
            continue;

        size_t slot = (size_t)e->m_hash & (capacity - 1);

        while (*(const uint32_t*)_woort_vector_at(&c->m_const_slots, slot) != 0)
            slot = (slot + 1) & (capacity - 1);

        *(uint32_t*)_woort_vector_at(&c->m_const_slots, slot) = e->m_pool_index + 1;
    }
    return true;
}

/*
 * 把常量登记进编译器：内容相同的常量共用一个常量池槽。
 * *io_entry 带着种类与值进来；新建时填好 m_pool_index、m_hash、m_value 与 m_type。
 * 只有数据常量走这里；闭包常量（woort_IRv2_const_closure）与近调用的目标常量
 * （lowering 期间按需创建，排在最后）各占各的槽，不查重。
 * 返回常量的值，NULL 表示内存不足。
 */
WOORT_NODISCARD static /* OPTIONAL */ const woort_IRv2Value* _intern_constant(
    woort_IRv2Compiler* c,
    woort_IRv2Constant_t* io_entry)
{
    assert(io_entry->m_kind != WOORT_IRV2_CONST_FUNCTION);

    io_entry->m_hash = _hash_constant(io_entry);

    /* 装填因子不超过 1/2 */
    if ((size_t)c->m_interned_count + 1 > _woort_vector_size(&c->m_const_slots) / 2 &&
        !_grow_const_slots(c))
    {
        return NULL;
    }

    size_t slot = (size_t)io_entry->m_hash & (_woort_vector_size(&c->m_const_slots) - 1);
    for (;;)
    {
        const uint32_t stored =
            *(const uint32_t*)_woort_vector_at(&c->m_const_slots, slot);

        if (stored == 0)
            break;

        const woort_IRv2Constant_t* const existing =
            _woort_IRv2_constant_at(c, stored - 1);
        if (_same_constant(existing, io_entry))
            return existing->m_value;

        slot = (slot + 1) & (_woort_vector_size(&c->m_const_slots) - 1);
    }

    io_entry->m_pool_index = (uint32_t)_woort_vector_size(&c->m_constants);

    woort_IRv2Value* const value =
        (woort_IRv2Value*)calloc(1, sizeof(woort_IRv2Value));
    if (value == NULL)
        return NULL;

    value->m_kind = WOORT_IRv2_VALUE_CONST;
    value->m_type = io_entry->m_type;
    value->m_index = io_entry->m_pool_index;
    io_entry->m_value = value;

    if (!_woort_vector_push_back(&c->m_constants, 1, io_entry))
    {
        free(value);
        return NULL;
    }

    *(uint32_t*)_woort_vector_at(&c->m_const_slots, slot) = io_entry->m_pool_index + 1;
    ++c->m_interned_count;
    return value;
}

WOORT_NODISCARD const woort_IRv2Constant_t* _woort_IRv2_constant_at(
    const woort_IRv2Compiler* c,
    uint32_t index)
{
    assert(c != NULL);
    assert(index < _woort_vector_size(&c->m_constants));
    return (const woort_IRv2Constant_t*)_woort_vector_at(&c->m_constants, index);
}

WOORT_NODISCARD uint32_t _woort_IRv2_function_raw_const(
    woort_IRv2Compiler* c,
    const woort_IRv2Function* function)
{
    assert(c != NULL && function != NULL);
    assert(function->m_compiler == c);

    if (function->m_raw_const != UINT32_MAX)
        return function->m_raw_const;

    woort_IRv2Constant_t e;
    memset(&e, 0, sizeof(e));
    e.m_kind = WOORT_IRV2_CONST_FUNCTION;
    e.m_type = WOORT_IRv2_TYPE_CLOSURE;
    e.m_pool_index = (uint32_t)_woort_vector_size(&c->m_constants);
    e.m_function = function;

    if (!_woort_vector_push_back(&c->m_constants, 1, &e))
        return UINT32_MAX;

    ((woort_IRv2Function*)function)->m_raw_const = e.m_pool_index;
    return e.m_pool_index;
}

/* ========================================================================
 * 值
 * ======================================================================== */

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* _woort_IRv2_new_value(
    woort_IRv2Function* f,
    woort_IRv2ValueKind_t kind,
    woort_IRv2Type type)
{
    woort_IRv2Value* v;
    if (!_woort_linklist_emplace_back(&f->m_values, (void**)&v))
        return NULL;

    memset(v, 0, sizeof(*v));
    v->m_kind = kind;
    v->m_type = type;
    v->m_function = f;
    return v;
}

void _woort_IRv2_check_type(woort_IRv2Type type)
{
    (void)type;
    assert((int)type >= WOORT_IRv2_TYPE_INT && (int)type <= WOORT_IRv2_TYPE_PVALUE);
}

void _woort_IRv2_use(
    const woort_IRv2Function* f,
    const woort_IRv2Value* value)
{
    assert(f != NULL);
    assert(value != NULL);
    assert(value->m_function == NULL || value->m_function == f);

    /* 展开值、不返回值的调用的结果不是值，不能当操作数 */
    assert(value->m_kind != WOORT_IRv2_VALUE_SPREAD);
    assert(value->m_kind != WOORT_IRv2_VALUE_SPREAD_REST);
    assert(value->m_kind != WOORT_IRv2_VALUE_SPREAD_STRUCT);
    assert(value->m_kind != WOORT_IRv2_VALUE_NO_RESULT);

    _woort_IRv2_check_type(value->m_type);

    ++((woort_IRv2Value*)value)->m_use_count;
}

/* 把一个操作数追加到列表：展开值给被展开的容器 */
WOORT_NODISCARD static bool _push_operand(
    woort_Vector_t* out,
    const woort_IRv2Value* v)
{
    if (v->m_kind == WOORT_IRv2_VALUE_SPREAD ||
        v->m_kind == WOORT_IRv2_VALUE_SPREAD_REST ||
        v->m_kind == WOORT_IRv2_VALUE_SPREAD_STRUCT)
    {
        v = v->m_a;
    }

    return _woort_vector_push_back(out, 1, &v);
}

WOORT_NODISCARD static bool _push_operands(
    woort_Vector_t* out,
    /* OPTIONAL: count == 0 */ const woort_IRv2Value* const* values,
    uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i)
    {
        if (!_push_operand(out, values[i]))
            return false;
    }

    return true;
}

WOORT_NODISCARD bool _woort_IRv2_operands(
    const woort_IRv2Op_t* op,
    woort_IRv2Terminator_t terminator,
    woort_Vector_t* out)
{
    if (terminator != WOORT_IRv2_TERM_NONE)
    {
        switch (terminator)
        {
        case WOORT_IRv2_TERM_BR:
            return _push_operands(out, op->m_args, op->m_argc);

        case WOORT_IRv2_TERM_COND_BR:
            return _push_operand(out, op->m_a) &&
                _push_operands(out, op->m_args, op->m_argc) &&
                _push_operands(out, op->m_args2, op->m_argc2);

        case WOORT_IRv2_TERM_RET:
            return op->m_a == NULL || _push_operand(out, op->m_a);

        default:
            assert(false && "unknown terminator");
            return false;
        }
    }

    switch (op->m_kind)
    {
    case WOORT_IRV2_OP_STORE_VAR:
    case WOORT_IRV2_OP_STORE:
    case WOORT_IRV2_OP_MKPVALUE:
    case WOORT_IRV2_OP_LOADPVALUE:
    case WOORT_IRV2_OP_NEG:
    case WOORT_IRV2_OP_NOT:
    case WOORT_IRV2_OP_COPY:
    case WOORT_IRV2_OP_CAST:
    case WOORT_IRV2_OP_UNBOX:
    case WOORT_IRV2_OP_CHECK:
    case WOORT_IRV2_OP_ASSERT_TYPE:
    case WOORT_IRV2_OP_MKUNION:
    case WOORT_IRV2_OP_ASTORE:
    case WOORT_IRV2_OP_PANIC:
    case WOORT_IRV2_OP_LEN:
    case WOORT_IRV2_OP_EMPTY:
    case WOORT_IRV2_OP_BIT_NOT:
        return _push_operand(out, op->m_a);

    case WOORT_IRV2_OP_ADD:
    case WOORT_IRV2_OP_SUB:
    case WOORT_IRV2_OP_MUL:
    case WOORT_IRV2_OP_DIV:
    case WOORT_IRV2_OP_MOD:
    case WOORT_IRV2_OP_CMP:
    case WOORT_IRV2_OP_AND:
    case WOORT_IRV2_OP_OR:
    case WOORT_IRV2_OP_BIT_OR:
    case WOORT_IRV2_OP_BIT_AND:
    case WOORT_IRV2_OP_BIT_XOR:
    case WOORT_IRV2_OP_BIT_SHL:
    case WOORT_IRV2_OP_BIT_SHR:
    case WOORT_IRV2_OP_BIT_ASHR:
    case WOORT_IRV2_OP_STOREPVALUE:
    case WOORT_IRV2_OP_CAS:
        return _push_operand(out, op->m_a) && _push_operand(out, op->m_b);

    /* 结构体的字段号是立即数，没有下标值 */
    case WOORT_IRV2_OP_GET:
    case WOORT_IRV2_OP_SET:
    case WOORT_IRV2_OP_SET_OR_INSERT:
        return _push_operand(out, op->m_a) && (op->m_b == NULL || _push_operand(out, op->m_b)) &&
            (op->m_c == NULL || _push_operand(out, op->m_c));

    case WOORT_IRV2_OP_MKVEC:
    case WOORT_IRV2_OP_MKMAP:
    case WOORT_IRV2_OP_MKSTRUCT:
    case WOORT_IRV2_OP_MKCLOSURE:
    case WOORT_IRV2_OP_CALL:
    case WOORT_IRV2_OP_CALL_VALUE:
        /* CALL_VALUE 的被调方在 m_a 里 */
        return (op->m_kind != WOORT_IRV2_OP_CALL_VALUE || _push_operand(out, op->m_a)) &&
            _push_operands(out, op->m_args, op->m_argc);

    case WOORT_IRV2_OP_CALL_NATIVE:
        return _push_operands(out, op->m_args, op->m_argc);

    case WOORT_IRV2_OP_LOAD:
    case WOORT_IRV2_OP_ALOAD:
    case WOORT_IRV2_OP_PACKARGS:
    case WOORT_IRV2_OP_ONCE:
    case WOORT_IRV2_OP_DEBUGTRAP:
        return true;

    default:
        assert(false && "unknown instruction");
        return false;
    }
}

/* 一条指令读 value 的次数（操作数里出现几次）；返回 -1 表示 OOM */
WOORT_NODISCARD int _woort_IRv2_count_reads(
    const woort_IRv2Op_t* op,
    woort_IRv2Terminator_t terminator,
    const woort_IRv2Value* value,
    woort_Vector_t* operands)
{
    _woort_vector_clear(operands);
    if (!_woort_IRv2_operands(op, terminator, operands))
        return -1;

    int count = 0;
    for (size_t k = 0; k < _woort_vector_size(operands); ++k)
    {
        count += *(const woort_IRv2Value* const*)_woort_vector_at(operands, k) == value;
    }

    return count;
}

/* 块列表里第 i 个块（下标必须有效） */
WOORT_NODISCARD woort_IRv2Block* _woort_IRv2_block_at(
    const woort_IRv2Function* f,
    uint32_t i)
{
    return *(woort_IRv2Block* const*)_woort_vector_at(&f->m_blocks, i);
}

/* 块里第 i 条指令 */
WOORT_NODISCARD const woort_IRv2Op_t* _woort_IRv2_op_at(
    const woort_IRv2Block* b,
    size_t i)
{
    return (const woort_IRv2Op_t*)_woort_vector_at(&b->m_ops, i);
}

/* 块里第 i 条指令，可写的（改指令不改块） */
WOORT_NODISCARD woort_IRv2Op_t* _woort_IRv2_op_at_mutable(
    const woort_IRv2Block* b,
    size_t i)
{
    return (woort_IRv2Op_t*)_woort_vector_at(&b->m_ops, i);
}

/* ========================================================================
 * 源码位置
 * ======================================================================== */

/* 把 str 复制进编译器的字符串池，返回稳定指针；str 为 NULL 或 OOM 时返回 NULL */
WOORT_NODISCARD static /* OPTIONAL */ const char* _irv2_intern_string(
    woort_IRv2Compiler* c,
    /* OPTIONAL */ const char* str)
{
    return _woort_StringPool_intern(&c->m_strings, str);
}

WOORT_NODISCARD uint32_t _woort_IRv2_current_srcloc(woort_IRv2Function* f)
{
    const woort_SourceLocation* const top =
        _woort_SourceLocationStack_top(&f->m_srcloc_stack);
    if (top == NULL)
        return WOORT_SRCLOC_INVALID_INDEX;

    /* 绝大多数指令与上一条共享位置 */
    if (_woort_vector_size(&f->m_source_locations) != 0)
    {
        const woort_SourceLocation* const last =
            (const woort_SourceLocation*)_woort_vector_at(
                &f->m_source_locations, _woort_vector_size(&f->m_source_locations) - 1);
        if (_woort_SourceLocation_equal(top, last))
            return (uint32_t)(_woort_vector_size(&f->m_source_locations) - 1);
    }

    for (size_t i = 0; i + 1 < _woort_vector_size(&f->m_source_locations); ++i)
    {
        if (_woort_SourceLocation_equal(
                top, (const woort_SourceLocation*)_woort_vector_at(&f->m_source_locations, i)))
            return (uint32_t)i;
    }

    if (!_woort_vector_push_back(&f->m_source_locations, 1, top))
        return WOORT_SRCLOC_INVALID_INDEX; /* OOM：降级为无源码信息 */

    return (uint32_t)(_woort_vector_size(&f->m_source_locations) - 1);
}

/* ========================================================================
 * 编译器
 * ======================================================================== */

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Compiler* woort_IRv2_compiler(
    woort_IRv2DebugLevel debug_level)
{
    assert(debug_level == WOORT_IRv2_DEBUG_NONE || debug_level == WOORT_IRv2_DEBUG_FUNCTIONS ||
        debug_level == WOORT_IRv2_DEBUG_LOCATIONS || debug_level == WOORT_IRv2_DEBUG_FULL ||
        debug_level == WOORT_IRv2_DEBUG_DEFAULT);

    woort_IRv2Compiler* const c =
        (woort_IRv2Compiler*)calloc(1, sizeof(woort_IRv2Compiler));
    if (c == NULL)
        return NULL;

    /* 默认等级由运行期设置决定（命令行 --woort-debug-level），这里换成具体的等级 */
    c->m_debug_level = debug_level != WOORT_IRv2_DEBUG_DEFAULT
        ? debug_level
        : _woort_setting_get_default_debug_level();

    _woort_vector_init(&c->m_functions, sizeof(woort_IRv2Function*));
    _woort_vector_init(&c->m_globals, sizeof(woort_IRv2Global*));
    _woort_vector_init(&c->m_constants, sizeof(woort_IRv2Constant_t));
    _woort_vector_init(&c->m_natives, sizeof(woort_IRv2Native*));
    _woort_vector_init(&c->m_const_slots, sizeof(uint32_t));
    _woort_StringPool_init(&c->m_strings);

    return c;
}

static void _destroy_block(woort_IRv2Block* b)
{
    for (size_t i = 0; i < _woort_vector_size(&b->m_ops); ++i)
    {
        woort_IRv2Op_t* const op = (woort_IRv2Op_t*)_woort_vector_at(&b->m_ops, i);
        free((void*)op->m_args);
        free((void*)op->m_args2);
    }

    free((void*)b->m_term.m_args);
    free((void*)b->m_term.m_args2);
    _woort_vector_deinit(&b->m_params);
    _woort_vector_deinit(&b->m_ops);
}

static void _destroy_function(woort_IRv2Function* f)
{
    for (size_t i = 0; i < _woort_vector_size(&f->m_blocks); ++i)
        _destroy_block(*(woort_IRv2Block**)_woort_vector_at(&f->m_blocks, i));

    /* SPREAD_STRUCT 拥有字段展开方式数组 */
    for (woort_IRv2Value* v = (woort_IRv2Value*)_woort_linklist_iter(&f->m_values);
         v != NULL;
         v = (woort_IRv2Value*)_woort_linklist_next(v))
    {
        if (v->m_kind == WOORT_IRv2_VALUE_SPREAD_STRUCT)
            free((void*)v->m_extra);
    }

    _woort_vector_deinit(&f->m_blocks);
    _woort_linklist_deinit(&f->m_block_pool);
    _woort_linklist_deinit(&f->m_values);
    _woort_linklist_deinit(&f->m_variable_pool);
    _woort_SourceLocationStack_deinit(&f->m_srcloc_stack);
    _woort_vector_deinit(&f->m_source_locations);
    free(f->m_param_types);
    free(f->m_captured_types);
    free(f->m_param_values);
    free(f->m_capture_values);
    free((void*)f->m_closure_value);

    /* lowering 留给变量位置表的注记：LIR 的 finish 用完就没有用了 */
    if (f->m_debug != NULL)
        _woort_IRv2_debug_destroy(f->m_debug);

    free(f);
}

void woort_IRv2_close(
    woort_IRv2Compiler* c)
{
    assert(c != NULL);

    for (size_t i = 0; i < _woort_vector_size(&c->m_functions); ++i)
        _destroy_function(*(woort_IRv2Function**)_woort_vector_at(&c->m_functions, i));

    for (size_t i = 0; i < _woort_vector_size(&c->m_globals); ++i)
    {
        woort_IRv2Global* const g =
            *(woort_IRv2Global**)_woort_vector_at(&c->m_globals, i);
        free(g);
    }

    for (size_t i = 0; i < _woort_vector_size(&c->m_constants); ++i)
    {
        const woort_IRv2Constant_t* const e =
            (const woort_IRv2Constant_t*)_woort_vector_at(&c->m_constants, i);
        if (e->m_kind == WOORT_IRV2_CONST_STRING)
            free(e->m_string.m_data);
        else if (e->m_kind == WOORT_IRV2_CONST_STRUCT)
            free(e->m_struct.m_members);
        free((void*)e->m_value);
        free((void*)e->m_dyn_value);
    }

    for (size_t i = 0; i < _woort_vector_size(&c->m_natives); ++i)
        free(*(woort_IRv2Native**)_woort_vector_at(&c->m_natives, i));

    _woort_vector_deinit(&c->m_functions);
    _woort_vector_deinit(&c->m_globals);
    _woort_vector_deinit(&c->m_constants);
    _woort_vector_deinit(&c->m_natives);
    _woort_vector_deinit(&c->m_const_slots);
    _woort_StringPool_deinit(&c->m_strings);

    if (c->m_lir != NULL)
        woort_IRCompiler_close(c->m_lir);

    free(c);
}

void woort_IRv2_set_debug_variables(
    woort_IRv2Compiler* c,
    bool enabled)
{
    assert(c != NULL);
    assert(!c->m_finished);

    c->m_debug_variables = enabled;
}

WOORT_NODISCARD bool woort_IRv2_set_debug_name(
    woort_IRv2Function* f,
    const woort_IRv2Value* value,
    const char* name)
{
    assert(f != NULL && value != NULL && name != NULL);
    assert(!f->m_compiler->m_finished);
    assert(value->m_function == f);
    assert(value->m_kind == WOORT_IRv2_VALUE_PARAM || value->m_kind == WOORT_IRv2_VALUE_CAPTURE);

    const char* const interned = _irv2_intern_string(f->m_compiler, name);
    if (interned == NULL)
        return false;

    ((woort_IRv2Value*)value)->m_debug_name = interned;
    return true;
}

WOORT_NODISCARD bool woort_IRv2_set_entry(
    woort_IRv2Compiler* c,
    woort_IRv2Function* f)
{
    assert(c != NULL && f != NULL);
    assert(f->m_compiler == c);
    assert(!c->m_finished);

    if (f->m_captured_count != 0)
        return false;

    assert(c->m_entry == NULL);
    c->m_entry = f;
    return true;
}

WOORT_NODISCARD woort_IRv2Type woort_IRv2_type_of(
    const woort_IRv2Value* value)
{
    assert(value != NULL);
    return value->m_type;
}

/* ========================================================================
 * 常量
 * ======================================================================== */

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_int(
    woort_IRv2Compiler* c,
    woort_Int value)
{
    assert(c != NULL);

    woort_IRv2Constant_t e;
    memset(&e, 0, sizeof(e));
    e.m_kind = WOORT_IRV2_CONST_INT;
    e.m_type = WOORT_IRv2_TYPE_INT;
    e.m_int = value;
    return _intern_constant(c, &e);
}

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_real(
    woort_IRv2Compiler* c,
    woort_Real value)
{
    assert(c != NULL);

    woort_IRv2Constant_t e;
    memset(&e, 0, sizeof(e));
    e.m_kind = WOORT_IRV2_CONST_REAL;
    e.m_type = WOORT_IRv2_TYPE_REAL;
    e.m_real = value;
    return _intern_constant(c, &e);
}

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_bool(
    woort_IRv2Compiler* c,
    bool value)
{
    assert(c != NULL);

    woort_IRv2Constant_t e;
    memset(&e, 0, sizeof(e));
    e.m_kind = WOORT_IRV2_CONST_BOOL;
    e.m_type = WOORT_IRv2_TYPE_BOOL;
    e.m_int = value ? 1 : 0;
    return _intern_constant(c, &e);
}

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_nil(
    woort_IRv2Compiler* c)
{
    assert(c != NULL);

    woort_IRv2Constant_t e;
    memset(&e, 0, sizeof(e));
    e.m_kind = WOORT_IRV2_CONST_NIL;
    e.m_type = WOORT_IRv2_TYPE_NIL;
    return _intern_constant(c, &e);
}

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_string(
    woort_IRv2Compiler* c,
    /* OPTIONAL: byte_length == 0 */ const void* utf8,
    size_t byte_length)
{
    assert(c != NULL);
    assert(utf8 != NULL || byte_length == 0);

    void* data = NULL;
    if (byte_length != 0)
    {
        data = malloc(byte_length);
        if (data == NULL)
            return NULL;
        memcpy(data, utf8, byte_length);
    }

    woort_IRv2Constant_t e;
    memset(&e, 0, sizeof(e));
    e.m_kind = WOORT_IRV2_CONST_STRING;
    e.m_type = WOORT_IRv2_TYPE_STRING;
    e.m_string.m_data = data;
    e.m_string.m_length = byte_length;

    const woort_IRv2Value* const value = _intern_constant(c, &e);

    /* 没有登记成新常量（命中已有的，或者 OOM）时这份拷贝就没人要了 */
    if (e.m_value == NULL)
        free(data);

    return value;
}

/*
 * 自己就是装箱的常量的 DYN 视图：同一个常量池槽，值的类型是 DYN。挂在常量条目上，按需创建。
 * 返回 NULL 表示 OOM。
 */
WOORT_NODISCARD static /* OPTIONAL */ const woort_IRv2Value* _dyn_view(
    woort_IRv2Compiler* c,
    uint32_t index)
{
    woort_IRv2Constant_t* const e = (woort_IRv2Constant_t*)_woort_vector_at(&c->m_constants, index);

    if (e->m_dyn_value == NULL)
    {
        woort_IRv2Value* const value = (woort_IRv2Value*)calloc(1, sizeof(woort_IRv2Value));
        if (value == NULL)
            return NULL;

        value->m_kind = WOORT_IRv2_VALUE_CONST;
        value->m_type = WOORT_IRv2_TYPE_DYN;
        value->m_index = index;
        e->m_dyn_value = value;
    }

    return e->m_dyn_value;
}

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_box(
    woort_IRv2Compiler* c,
    const woort_IRv2Value* value)
{
    assert(c != NULL && value != NULL);
    assert(value->m_kind == WOORT_IRv2_VALUE_CONST);

    woort_IRv2Constant_t e;
    memset(&e, 0, sizeof(e));
    e.m_type = WOORT_IRv2_TYPE_DYN;

    switch (value->m_type)
    {
    case WOORT_IRv2_TYPE_INT:
        e.m_kind = WOORT_IRV2_CONST_BOX_INT;
        e.m_int = _woort_IRv2_constant_at(c, value->m_index)->m_int;
        break;
    case WOORT_IRv2_TYPE_REAL:
        e.m_kind = WOORT_IRV2_CONST_BOX_REAL;
        e.m_real = _woort_IRv2_constant_at(c, value->m_index)->m_real;
        break;
    case WOORT_IRv2_TYPE_BOOL:
        e.m_kind = WOORT_IRV2_CONST_BOX_BOOL;
        e.m_int = _woort_IRv2_constant_at(c, value->m_index)->m_int;
        break;
    case WOORT_IRv2_TYPE_NIL:
    case WOORT_IRv2_TYPE_STRING:
    case WOORT_IRv2_TYPE_STRUCT:
    case WOORT_IRv2_TYPE_CLOSURE:
        /* 本身就是装箱：装箱后的常量就是原件，只是值的类型换成 DYN（同一个常量池槽） */
        return _dyn_view(c, value->m_index);

    default:
        assert(false && "const_box: not an unboxed constant");
        return NULL;
    }

    return _intern_constant(c, &e);
}

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_struct(
    woort_IRv2Compiler* c,
    /* OPTIONAL: field_count == 0 */ const woort_IRv2Value* const* fields,
    uint32_t field_count)
{
    assert(c != NULL);
    assert(fields != NULL || field_count == 0);

    uint32_t* const members =
        field_count != 0 ? (uint32_t*)malloc((size_t)field_count * sizeof(uint32_t)) : NULL;
    if (field_count != 0 && members == NULL)
        return NULL;

    for (uint32_t i = 0; i < field_count; ++i)
    {
        assert(fields[i]->m_kind == WOORT_IRv2_VALUE_CONST);
        members[i] = fields[i]->m_index;
    }

    woort_IRv2Constant_t e;
    memset(&e, 0, sizeof(e));
    e.m_kind = WOORT_IRV2_CONST_STRUCT;
    e.m_type = WOORT_IRv2_TYPE_STRUCT;
    e.m_struct.m_count = field_count;
    e.m_struct.m_members = members;

    const woort_IRv2Value* const value = _intern_constant(c, &e);

    if (e.m_value == NULL)
        free(members);

    return value;
}

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_closure(
    woort_IRv2Compiler* c,
    const woort_IRv2Function* function)
{
    assert(c != NULL && function != NULL);
    assert(function->m_compiler == c);
    assert(function->m_captured_count == 0);

    if (function->m_closure_value != NULL)
        return function->m_closure_value;

    /*
     * 常量池槽在建值时就分配：结构常量（woort_IRv2_const_struct）记的是成员的下标，
     * 成员可以是闭包。数据常量之后还会继续入表，所以闭包不一定排在它们之后；
     * 只有近调用的目标常量一定在最后（lowering 期间才创建）。
     */
    woort_IRv2Constant_t e;
    memset(&e, 0, sizeof(e));
    e.m_kind = WOORT_IRV2_CONST_CLOSURE;
    e.m_type = WOORT_IRv2_TYPE_CLOSURE;
    e.m_pool_index = (uint32_t)_woort_vector_size(&c->m_constants);
    e.m_function = function;

    woort_IRv2Value* const value =
        (woort_IRv2Value*)calloc(1, sizeof(woort_IRv2Value));
    if (value == NULL)
        return NULL;

    value->m_kind = WOORT_IRv2_VALUE_CONST;
    value->m_type = WOORT_IRv2_TYPE_CLOSURE;
    value->m_index = e.m_pool_index;

    if (!_woort_vector_push_back(&c->m_constants, 1, &e))
    {
        free(value);
        return NULL;
    }

    ((woort_IRv2Function*)function)->m_closure_value = value;
    ((woort_IRv2Function*)function)->m_closure_const = e.m_pool_index;
    return value;
}

/*
 * 原生函数的常量：kind 是 NATIVE（近调用的目标，没有值）或 EXTERN_CLOSURE（作为值的闭包）。
 * 同一个函数带着同样的库名与符号名只占一个常量池槽；名字进字符串池。
 * 返回常量的值，NULL 表示内存不足。
 */
WOORT_NODISCARD static /* OPTIONAL */ const woort_IRv2Value* _native_constant(
    woort_IRv2Compiler* c,
    woort_IRv2ConstKind_t kind,
    woort_NativeFunction function,
    /* OPTIONAL */ const char* library_name,
    /* OPTIONAL */ const char* symbol_name)
{
    /* OPTIONAL */ const char* const library = _irv2_intern_string(c, library_name);
    /* OPTIONAL */ const char* const symbol = _irv2_intern_string(c, symbol_name);

    if ((library_name != NULL && library == NULL) ||
        (symbol_name != NULL && symbol == NULL))
        return NULL;

    woort_IRv2Constant_t e;
    memset(&e, 0, sizeof(e));
    e.m_kind = kind;

    /* 原生函数的常量不是值，没有类型 */
    if (kind == WOORT_IRV2_CONST_NATIVE_CLOSURE)
        e.m_type = WOORT_IRv2_TYPE_CLOSURE;

    e.m_native.m_function = function;
    e.m_native.m_library_name = library;
    e.m_native.m_symbol_name = symbol;

    return _intern_constant(c, &e);
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Native* woort_IRv2_native(
    woort_IRv2Compiler* c,
    woort_NativeFunction function,
    /* OPTIONAL */ const woort_IRv2Type* return_type,
    /* OPTIONAL */ const char* library_name,
    /* OPTIONAL */ const char* symbol_name)
{
    assert(c != NULL && function != NULL);
    if (return_type != NULL)
        _woort_IRv2_check_type(*return_type);

    /* 同一个原生函数只占一个常量池槽；返回类型是这次调用声明的，句柄各带各的 */
    const woort_IRv2Value* const constant =
        _native_constant(c, WOORT_IRV2_CONST_NATIVE, function, library_name, symbol_name);
    if (constant == NULL)
        return NULL;

    woort_IRv2Native* const n = (woort_IRv2Native*)calloc(1, sizeof(woort_IRv2Native));
    if (n == NULL)
        return NULL;

    n->m_compiler = c;
    n->m_returns_value = return_type != NULL;
    if (return_type != NULL)
        n->m_return_type = *return_type;
    n->m_pool_index = constant->m_index;

    if (!_woort_vector_push_back(&c->m_natives, 1, &n))
    {
        free(n);
        return NULL;
    }

    return n;
}

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_native_closure(
    woort_IRv2Compiler* c,
    woort_NativeFunction function,
    /* OPTIONAL */ const char* library_name,
    /* OPTIONAL */ const char* symbol_name)
{
    assert(c != NULL && function != NULL);
    return _native_constant(c, WOORT_IRV2_CONST_NATIVE_CLOSURE, function, library_name, symbol_name);
}

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_closure_at(
    woort_IRv2Compiler* c,
    const woort_Bytecode* address)
{
    assert(c != NULL && address != NULL);

    woort_IRv2Constant_t e;
    memset(&e, 0, sizeof(e));
    e.m_kind = WOORT_IRV2_CONST_CLOSURE_AT;
    e.m_type = WOORT_IRv2_TYPE_CLOSURE;
    e.m_address = address;
    return _intern_constant(c, &e);
}

/* ========================================================================
 * 静态存储槽
 * ======================================================================== */

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Global* woort_IRv2_global(
    woort_IRv2Compiler* c,
    woort_IRv2Type type,
    /* OPTIONAL */ const char* name)
{
    assert(c != NULL);
    _woort_IRv2_check_type(type);
    assert(!c->m_finished);

    woort_IRv2Global* const g = (woort_IRv2Global*)calloc(1, sizeof(woort_IRv2Global));
    if (g == NULL)
        return NULL;

    g->m_compiler = c;
    g->m_type = type;
    g->m_index = (uint32_t)_woort_vector_size(&c->m_globals);

    if (name != NULL)
    {
        g->m_name = _irv2_intern_string(c, name);
        if (g->m_name == NULL)
        {
            free(g);
            return NULL;
        }
    }

    if (!_woort_vector_push_back(&c->m_globals, 1, &g))
    {
        free(g);
        return NULL;
    }

    return g;
}

WOORT_NODISCARD woort_IRStaticIndex woort_IRv2_global_index(
    const woort_IRv2Global* g)
{
    assert(g != NULL);
    return g->m_index;
}

/* ========================================================================
 * 函数
 * ======================================================================== */

/* 把类型数组复制一份 */
WOORT_NODISCARD static /* OPTIONAL */ woort_IRv2Type* _copy_types(
    /* OPTIONAL: count == 0 */ const woort_IRv2Type* types,
    uint32_t count)
{
    if (count == 0)
        return NULL;

    woort_IRv2Type* const copy = (woort_IRv2Type*)malloc((size_t)count * sizeof(woort_IRv2Type));
    if (copy == NULL)
        return NULL;

    for (uint32_t i = 0; i < count; ++i)
        copy[i] = types[i];

    return copy;
}

/* 为函数入口可用的值（参数或捕获）建值 */
WOORT_NODISCARD static bool _new_inputs(
    woort_IRv2Function* f,
    woort_IRv2ValueKind_t kind,
    uint32_t count,
    /* OPTIONAL: count == 0 */ const woort_IRv2Type* types,
    woort_IRv2Value*** out_values)
{
    *out_values = NULL;
    if (count == 0)
        return true;

    woort_IRv2Value** const values =
        (woort_IRv2Value**)malloc((size_t)count * sizeof(woort_IRv2Value*));
    if (values == NULL)
        return false;

    for (uint32_t i = 0; i < count; ++i)
    {
        woort_IRv2Value* const v = _woort_IRv2_new_value(f, kind, types[i]);
        if (v == NULL)
        {
            free(values);
            return false;
        }
        v->m_index = i;
        values[i] = v;
    }

    *out_values = values;
    return true;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Function* woort_IRv2_function(
    woort_IRv2Compiler* c,
    /* OPTIONAL */ const char* name,
    /* OPTIONAL: param_count == 0 */ const woort_IRv2Type* param_types,
    uint32_t param_count,
    bool variadic,
    /* OPTIONAL: captured_count == 0 */ const woort_IRv2Type* captured_types,
    uint32_t captured_count,
    /* OPTIONAL */ const woort_IRv2Type* return_type,
    woort_IRv2Block** out_entry_block)
{
    assert(c != NULL && out_entry_block != NULL);
    assert(!c->m_finished);
    assert(param_types != NULL || param_count == 0);
    assert(captured_types != NULL || captured_count == 0);
    assert(captured_count <= 1023);

    for (uint32_t i = 0; i < param_count; ++i)
        _woort_IRv2_check_type(param_types[i]);
    for (uint32_t i = 0; i < captured_count; ++i)
        _woort_IRv2_check_type(captured_types[i]);
    if (return_type != NULL)
        _woort_IRv2_check_type(*return_type);

    woort_IRv2Function* const f = (woort_IRv2Function*)calloc(1, sizeof(woort_IRv2Function));
    if (f == NULL)
        return NULL;

    f->m_compiler = c;
    f->m_variadic = variadic;
    f->m_returns_value = return_type != NULL;
    if (return_type != NULL)
        f->m_return_type = *return_type;
    f->m_param_count = param_count;
    f->m_captured_count = captured_count;
    f->m_raw_const = UINT32_MAX;
    f->m_closure_const = UINT32_MAX;

    _woort_vector_init(&f->m_blocks, sizeof(woort_IRv2Block*));
    _woort_linklist_init(&f->m_values, sizeof(woort_IRv2Value));
    _woort_linklist_init(&f->m_block_pool, sizeof(woort_IRv2Block));
    _woort_linklist_init(&f->m_variable_pool, sizeof(woort_IRv2Variable));
    _woort_SourceLocationStack_init(&f->m_srcloc_stack);
    _woort_vector_init(&f->m_source_locations, sizeof(woort_SourceLocation));

    woort_IRv2Block* entry = NULL;

    do
    {
        if (name != NULL)
        {
            f->m_name = _irv2_intern_string(c, name);
            if (f->m_name == NULL)
                break;
        }

        f->m_param_types = _copy_types(param_types, param_count);
        f->m_captured_types = _copy_types(captured_types, captured_count);
        if ((param_count != 0 && f->m_param_types == NULL) ||
            (captured_count != 0 && f->m_captured_types == NULL))
            break;

        if (!_new_inputs(f, WOORT_IRv2_VALUE_PARAM, param_count, param_types, &f->m_param_values) ||
            !_new_inputs(f, WOORT_IRv2_VALUE_CAPTURE, captured_count, captured_types, &f->m_capture_values))
            break;

        entry = _woort_IRv2_new_block(f, param_types, 0);
        if (entry == NULL)
            break;

        if (!_woort_vector_push_back(&f->m_blocks, 1, &entry))
            break;

        if (!_woort_vector_push_back(&c->m_functions, 1, &f))
            break;

        f->m_index = (uint32_t)(_woort_vector_size(&c->m_functions) - 1);

        *out_entry_block = entry;
        return f;
    } while (0);

    /* OOM：入口块若已建好却没进 m_blocks，先把它的向量释放掉 */
    if (entry != NULL && _woort_vector_size(&f->m_blocks) == 0)
    {
        _woort_vector_deinit(&entry->m_params);
        _woort_vector_deinit(&entry->m_ops);
    }

    _destroy_function(f);
    return NULL;
}

WOORT_NODISCARD const woort_IRv2Value* woort_IRv2_param(
    const woort_IRv2Function* f,
    uint32_t index)
{
    assert(f != NULL);
    assert(index < f->m_param_count);
    return f->m_param_values[index];
}

WOORT_NODISCARD const woort_IRv2Value* woort_IRv2_capture(
    const woort_IRv2Function* f,
    uint32_t index)
{
    assert(f != NULL);
    assert(index < f->m_captured_count);
    return f->m_capture_values[index];
}

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_never_read_value(
    woort_IRv2Function* f,
    woort_IRv2Type type)
{
    assert(f != NULL);
    _woort_IRv2_check_type(type);

    /* 它就是自己这个类型的一个值，不挂在 NIL 常量上；内容到派发 LIR 时才是零字 */
    return _woort_IRv2_new_value(f, WOORT_IRv2_VALUE_NEVER_READ, type);
}

WOORT_NODISCARD bool woort_IRv2_function_export(
    woort_IRv2Function* f,
    const char* symbol)
{
    assert(f != NULL && symbol != NULL);
    assert(!f->m_compiler->m_finished);
    assert(!f->m_exported);

    if (f->m_captured_count != 0)
        return false;

    woort_IRv2Compiler* const c = f->m_compiler;

    /* 名字在编译器内唯一；入口函数用的 WOORT_DEFAULT_ENTRY 也不能撞上 */
    assert(strcmp(symbol, WOORT_DEFAULT_ENTRY) != 0);
    for (size_t i = 0; i < _woort_vector_size(&c->m_functions); ++i)
    {
        const woort_IRv2Function* const g =
            *(const woort_IRv2Function* const*)_woort_vector_at(&c->m_functions, i);
        assert(g->m_export_name == NULL || strcmp(g->m_export_name, symbol) != 0);
    }

    f->m_export_name = _irv2_intern_string(c, symbol);
    if (f->m_export_name == NULL)
        return false;

    f->m_exported = true;
    return true;
}

WOORT_NODISCARD const woort_Bytecode* woort_IRv2_function_address(
    const woort_IRv2Function* f)
{
    assert(f != NULL);
    assert(f->m_compiler->m_cenv != NULL);

    const woort_Bytecode* address = NULL;

    /* finish() 时每个函数都进了这个 CodeEnv：查不到是内部错误 */
    const bool found = woort_CodeEnv_query_function(f->m_compiler->m_cenv, f->m_lir, &address);
    assert(found);
    (void)found;
    return address;
}

void woort_IRv2_function_set_inline(
    woort_IRv2Function* f,
    woort_IRv2InlineMode mode)
{
    assert(f != NULL);
    assert(!f->m_compiler->m_finished);
    assert(mode == WOORT_IRv2_INLINE_DEFAULT || mode == WOORT_IRv2_INLINE_MARKED ||
        mode == WOORT_IRv2_INLINE_ALWAYS || mode == WOORT_IRv2_INLINE_NEVER);

    f->m_inline = mode;
}

/* ========================================================================
 * 基本块与终结指令
 * ======================================================================== */

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Block* _woort_IRv2_new_block(
    woort_IRv2Function* f,
    /* OPTIONAL: param_count == 0 */ const woort_IRv2Type* param_types,
    uint32_t param_count)
{
    assert(f != NULL);
    assert(param_types != NULL || param_count == 0);

    woort_IRv2Block* b;
    if (!_woort_linklist_emplace_back(&f->m_block_pool, (void**)&b))
        return NULL;

    memset(b, 0, sizeof(*b));
    b->m_function = f;
    b->m_terminator = WOORT_IRv2_TERM_NONE;
    b->m_last_consumer = UINT32_MAX;
    b->m_last_effect = UINT32_MAX;
    _woort_vector_init(&b->m_params, sizeof(woort_IRv2Value*));
    _woort_vector_init(&b->m_ops, sizeof(woort_IRv2Op_t));

    for (uint32_t i = 0; i < param_count; ++i)
    {
        _woort_IRv2_check_type(param_types[i]);

        woort_IRv2Value* const v =
            _woort_IRv2_new_value(f, WOORT_IRv2_VALUE_BLOCK_PARAM, param_types[i]);
        if (v == NULL)
            return NULL;

        v->m_index = i;
        v->m_def_block = b;

        if (!_woort_vector_push_back(&b->m_params, 1, &v))
            return NULL;
    }

    return b;
}

/* 把值列表复制一份留给指令自己持有 */
WOORT_NODISCARD bool _woort_IRv2_copy_args(
    /* OPTIONAL: count == 0 */ const woort_IRv2Value* const* args,
    uint32_t count,
    const woort_IRv2Value* const** out_copy)
{
    *out_copy = NULL;
    if (count == 0)
        return true;

    const woort_IRv2Value** const copy =
        (const woort_IRv2Value**)malloc((size_t)count * sizeof(woort_IRv2Value*));
    if (copy == NULL)
        return false;

    memcpy(copy, args, (size_t)count * sizeof(woort_IRv2Value*));
    *out_copy = copy;
    return true;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Block* woort_IRv2_block(
    woort_IRv2Function* f,
    /* OPTIONAL: param_count == 0 */ const woort_IRv2Type* param_types,
    uint32_t param_count,
    /* OPTIONAL */ woort_IRv2Block* insert_before)
{
    assert(f != NULL);
    assert(!f->m_compiler->m_finished);
    assert(param_types != NULL || param_count == 0);

    for (uint32_t i = 0; i < param_count; ++i)
        _woort_IRv2_check_type(param_types[i]);

    woort_IRv2Block* const b = _woort_IRv2_new_block(f, param_types, param_count);
    if (b == NULL)
        return NULL;

    bool placed;
    size_t place = _woort_vector_size(&f->m_blocks) - 1;
    if (insert_before == NULL)
    {
        placed = _woort_vector_push_back(&f->m_blocks, 1, &b);
    }
    else
    {
        assert(insert_before->m_function == f);

        size_t found = 0;
        while (found < _woort_vector_size(&f->m_blocks) &&
            *(woort_IRv2Block* const*)_woort_vector_at(&f->m_blocks, found) != insert_before)
            ++found;

        /* 入口块必须保持在最前 */
        assert(found > 0);
        place = found;
        placed = _woort_vector_insert(&f->m_blocks, place, &b);
    }

    if (!placed)
    {
        /* 块的存储随函数的块池释放，这里只需要放掉它的向量 */
        _woort_vector_deinit(&b->m_params);
        _woort_vector_deinit(&b->m_ops);
        return NULL;
    }

    /* 下标从插入点起都变了 */
    for (size_t i = place; i < _woort_vector_size(&f->m_blocks); ++i)
        (*(woort_IRv2Block**)_woort_vector_at(&f->m_blocks, i))->m_index = (uint32_t)i;

    return b;
}

WOORT_NODISCARD const woort_IRv2Value* woort_IRv2_block_param(
    const woort_IRv2Block* b,
    uint32_t index)
{
    assert(b != NULL);
    assert(index < _woort_vector_size(&b->m_params));
    return *(const woort_IRv2Value* const*)_woort_vector_at(&b->m_params, index);
}

/*
 * 终结指令的公共检查：块还没有终结；目标是同一个函数里非入口的块，
 * 实参的个数与类型和它的参数相符。返回目标块已声明的参数个数。
 */
WOORT_NODISCARD static uint32_t _check_branch(
    const woort_IRv2Block* b,
    const woort_IRv2Block* target,
    /* OPTIONAL: arg_count == 0 */ const woort_IRv2Value* const* args,
    uint32_t arg_count)
{
    assert(b != NULL && target != NULL);
    assert(b->m_terminator == WOORT_IRv2_TERM_NONE);
    assert(args != NULL || arg_count == 0);
    assert(target->m_function == b->m_function);
    assert(target != *(woort_IRv2Block* const*)_woort_vector_at(&b->m_function->m_blocks, 0));
    assert(arg_count == _woort_vector_size(&target->m_params));

    for (uint32_t i = 0; i < arg_count; ++i)
    {
        _woort_IRv2_use(b->m_function, args[i]);

        assert(woort_IRv2_type_of(args[i]) ==
            (*(const woort_IRv2Value* const*)_woort_vector_at(&target->m_params, i))->m_type);
    }

    return arg_count;
}

WOORT_NODISCARD bool woort_IRv2_br(
    woort_IRv2Block* b,
    woort_IRv2Block* target,
    /* OPTIONAL: arg_count == 0 */ const woort_IRv2Value* const* args,
    uint32_t arg_count)
{
    (void)_check_branch(b, target, args, arg_count);

    /* OPTIONAL */ const woort_IRv2Value* const* copy = NULL;
    if (!_woort_IRv2_copy_args(args, arg_count, &copy))
        return false;

    b->m_terminator = WOORT_IRv2_TERM_BR;
    b->m_term.m_srcloc = _woort_IRv2_current_srcloc(b->m_function);
    b->m_term.m_target = target;
    b->m_term.m_args = copy;
    b->m_term.m_argc = arg_count;
    return true;
}

WOORT_NODISCARD bool woort_IRv2_cond_br(
    woort_IRv2Block* b,
    const woort_IRv2Value* cond,
    woort_IRv2Block* if_true,
    /* OPTIONAL: true_arg_count == 0 */ const woort_IRv2Value* const* true_args,
    uint32_t true_arg_count,
    woort_IRv2Block* if_false,
    /* OPTIONAL: false_arg_count == 0 */ const woort_IRv2Value* const* false_args,
    uint32_t false_arg_count)
{
    assert(b != NULL && cond != NULL && if_true != NULL && if_false != NULL);
    assert(b->m_terminator == WOORT_IRv2_TERM_NONE);

    /* 条件是 BOOL 值：别的类型要先显式转成 BOOL */
    assert(woort_IRv2_type_of(cond) == WOORT_IRv2_TYPE_BOOL);

    /* 先拷贝两份实参，再把块标记为终结 */
    /* OPTIONAL */ const woort_IRv2Value* const* copy_true = NULL;
    /* OPTIONAL */ const woort_IRv2Value* const* copy_false = NULL;

    if (!_woort_IRv2_copy_args(true_args, true_arg_count, &copy_true))
        return false;

    if (!_woort_IRv2_copy_args(false_args, false_arg_count, &copy_false))
    {
        free((void*)copy_true);
        return false;
    }

    _woort_IRv2_use(b->m_function, cond);
    ++((woort_IRv2Value*)cond)->m_cond_use_count;

    (void)_check_branch(b, if_true, true_args, true_arg_count);
    (void)_check_branch(b, if_false, false_args, false_arg_count);

    b->m_terminator = WOORT_IRv2_TERM_COND_BR;
    b->m_term.m_srcloc = _woort_IRv2_current_srcloc(b->m_function);
    b->m_term.m_a = cond;
    b->m_term.m_if_true = if_true;
    b->m_term.m_args = copy_true;
    b->m_term.m_argc = true_arg_count;
    b->m_term.m_if_false = if_false;
    b->m_term.m_args2 = copy_false;
    b->m_term.m_argc2 = false_arg_count;
    return true;
}

WOORT_NODISCARD bool woort_IRv2_ret(
    woort_IRv2Block* b,
    /* OPTIONAL: 函数不返回值 */ const woort_IRv2Value* value)
{
    assert(b != NULL);
    assert(b->m_terminator == WOORT_IRv2_TERM_NONE);

    woort_IRv2Function* const f = b->m_function;

    /* 不返回值的函数没有值可返回 */
    if (!f->m_returns_value)
    {
        assert(value == NULL);
    }
    else
    {
        assert(value != NULL);
        _woort_IRv2_use(f, value);

        assert(woort_IRv2_type_of(value) == f->m_return_type);
    }

    b->m_terminator = WOORT_IRv2_TERM_RET;
    b->m_term.m_srcloc = _woort_IRv2_current_srcloc(b->m_function);
    b->m_term.m_a = value;
    return true;
}

/* ========================================================================
 * 变量
 * ======================================================================== */

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Variable* woort_IRv2_variable(
    woort_IRv2Function* f,
    woort_IRv2Type type,
    /* OPTIONAL */ const char* name)
{
    assert(f != NULL);
    _woort_IRv2_check_type(type);
    assert(!f->m_compiler->m_finished);

    woort_IRv2Variable* v;
    if (!_woort_linklist_emplace_back(&f->m_variable_pool, (void**)&v))
        return NULL;

    memset(v, 0, sizeof(*v));
    v->m_function = f;
    v->m_type = type;
    v->m_index = f->m_variable_count++;

    if (name != NULL)
    {
        v->m_name = _irv2_intern_string(f->m_compiler, name);
        if (v->m_name == NULL)
            return NULL;
    }

    return v;
}

WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Variable* _woort_IRv2_new_variable(
    woort_IRv2Function* f,
    woort_IRv2Type type)
{
    woort_IRv2Variable* v;
    if (!_woort_linklist_emplace_back(&f->m_variable_pool, (void**)&v))
        return NULL;

    memset(v, 0, sizeof(*v));
    v->m_function = f;
    v->m_type = type;
    v->m_index = f->m_variable_count++;
    return v;
}

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_load_var(
    woort_IRv2Block* b,
    const woort_IRv2Variable* v)
{
    assert(b != NULL && v != NULL);
    assert(v->m_function == b->m_function);
    assert(b->m_terminator == WOORT_IRv2_TERM_NONE);

    woort_IRv2Value* const ref =
        _woort_IRv2_new_value(b->m_function, WOORT_IRv2_VALUE_VAR_REF, v->m_type);
    if (ref == NULL)
        return NULL;

    ref->m_extra = v;
    ref->m_def_block = b;
    ref->m_def_op = (uint32_t)_woort_vector_size(&b->m_ops);
    return ref;
}

/* ========================================================================
 * 源码位置
 * ======================================================================== */

WOORT_NODISCARD bool woort_IRv2_push_srcloc(
    woort_IRv2Function* f,
    /* OPTIONAL */ const char* filepath,
    uint32_t begin_line,
    uint32_t begin_column,
    uint32_t end_line,
    uint32_t end_column)
{
    assert(f != NULL);

    woort_SourceLocation loc;
    loc.m_filepath = _irv2_intern_string(f->m_compiler, filepath);
    loc.m_begin_line = begin_line;
    loc.m_begin_column = begin_column;
    loc.m_end_line = end_line;
    loc.m_end_column = end_column;

    if (filepath != NULL && loc.m_filepath == NULL)
        return false;

    return _woort_SourceLocationStack_push(&f->m_srcloc_stack, &loc);
}

void woort_IRv2_pop_srcloc(
    woort_IRv2Function* f)
{
    assert(f != NULL);
    assert(!_woort_SourceLocationStack_empty(&f->m_srcloc_stack));

    _woort_SourceLocationStack_pop(&f->m_srcloc_stack);
}
