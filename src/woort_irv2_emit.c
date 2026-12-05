/*
 * woort_irv2_emit.c
 *
 * IRv2 的发射：把一个块里的指令与终结指令写成 LIR。
 *
 *   - 每个块先做一遍预处理：删掉没人用的结果，把比较融进条件跳转，
 *     决定哪些单用途的定义直接写进窗口槽（下沉）、哪些直接写进块参数的寄存器；
 *   - 调用与构造把值写进操作数窗口（见 doc/irv2.md），带运行期展开的走压栈路径；
 *   - 终结指令在各条边上把实参搬进目标块的参数寄存器。
 */

#include "woort.h"

#include "woort_irv2.h"
#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"

#include <stdlib.h>
#include <string.h>
#include <assert.h>

/* ========================================================================
 * 值、常量、源码位置、槽
 * ======================================================================== */

/*
 * 值对应的 LIR 值：指令的结果在这里第一次拿到寄存器。
 * 常量在整个编译器里共享，不能把寄存器记在值上（那是别的函数的）：
 * LIR 的 fetch_const 自己按函数去重。
 */
static /* OPTIONAL */ woort_IRValue* _lir(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Value* v)
{
    woort_IRv2Value* const root = (woort_IRv2Value*)_woort_IRv2_root(v);

    if (root->m_kind == WOORT_IRv2_VALUE_CONST)
    {
        assert(root->m_index != UINT32_MAX);
        return (woort_IRValue*)woort_IRFunction_fetch_const(L->m_lir, root->m_index);
    }

    if ((root->m_flags & WOORT_IRV2_VALUE_HAS_LIR) != 0)
        return root->m_lir;

    /* 下沉的结果只由消费它的那条指令写进窗口槽，不能当寄存器用 */
    assert((root->m_flags & WOORT_IRV2_VALUE_SUNK) == 0);

    woort_IRValue* lir = NULL;
    switch (root->m_kind)
    {
    case WOORT_IRv2_VALUE_PARAM:
        lir = woort_IRFunction_get_argument(L->m_lir, root->m_index + L->m_variadic_shift);
        break;

    case WOORT_IRv2_VALUE_CAPTURE:
        lir = woort_IRFunction_get_captured(L->m_lir, root->m_index);
        break;

    case WOORT_IRv2_VALUE_BLOCK_PARAM:
    case WOORT_IRv2_VALUE_RESULT:
        lir = woort_IRFunction_new_vreg(L->m_lir);
        break;

    case WOORT_IRv2_VALUE_VAR_REF:
    {
        /* 调试模式：直接读变量独占的寄存器（在读取点读出来的读取设有 SNAPSHOT，上面已经返回） */
        woort_IRv2Variable* const var = (woort_IRv2Variable*)root->m_extra;
        if (var->m_home == NULL)
            var->m_home = woort_IRFunction_new_vreg(L->m_lir);
        lir = var->m_home;
        break;
    }

    default:
        assert(false && "the value has no register");
        break;
    }

    if (lir == NULL)
        return NULL;

    root->m_flags |= WOORT_IRV2_VALUE_HAS_LIR;
    root->m_lir = lir;
    return lir;
}

/* INT / REAL 常量的寄存器：下标、计数、与零比较 */
static /* OPTIONAL */ woort_IRValue* _int_lir(
    const _woort_IRv2LowerFunc* L,
    woort_Int value)
{
    const woort_IRv2Value* const constant = woort_IRv2_const_int(L->m_compiler, value);
    return constant != NULL ? _lir(L, constant) : NULL;
}

static /* OPTIONAL */ woort_IRValue* _real_lir(
    const _woort_IRv2LowerFunc* L,
    woort_Real value)
{
    const woort_IRv2Value* const constant = woort_IRv2_const_real(L->m_compiler, value);
    return constant != NULL ? _lir(L, constant) : NULL;
}

/* 把 LIR 的源码位置切到 index；WOORT_SRCLOC_INVALID_INDEX 表示不带源码位置 */
static bool _set_srcloc(
    _woort_IRv2LowerFunc* L,
    uint32_t index)
{
    if (index == L->m_current_srcloc)
        return true;

    if (L->m_current_srcloc != WOORT_SRCLOC_INVALID_INDEX)
    {
        woort_IRFunction_pop_srcloc(L->m_lir);
        L->m_current_srcloc = WOORT_SRCLOC_INVALID_INDEX;
    }

    if (index == WOORT_SRCLOC_INVALID_INDEX)
        return true;

    const woort_SourceLocation* const location =
        (const woort_SourceLocation*)woort_vector_at(&L->m_f->m_source_locations, index);

    if (!woort_IRFunction_push_srcloc(L->m_lir, location->m_filepath,
            location->m_begin_line, location->m_begin_column,
            location->m_end_line, location->m_end_column))
    {
        return false;
    }

    L->m_current_srcloc = index;
    return true;
}

/* 窗口里读序为 index 的槽 */
static /* OPTIONAL */ woort_IRValue* _slot(
    _woort_IRv2LowerFunc* L,
    uint32_t index)
{
    return woort_IRFunction_new_slot(L->m_lir, index);
}

/* IRv2 类型在 VM 指令的 T8 里的编码（装箱、拆箱、字符串转换） */
static uint8_t _t8(woort_IRv2Type type)
{
    switch (type)
    {
    case WOORT_IRv2_TYPE_INT:
    case WOORT_IRv2_TYPE_HANDLE:
        return WOORT_BOX_VALUE_TYPE_INT;

    case WOORT_IRv2_TYPE_BOOL:
        return WOORT_BOX_VALUE_TYPE_BOOL;

    case WOORT_IRv2_TYPE_NIL:
        return WOORT_BOX_VALUE_TYPE_NIL;

    case WOORT_IRv2_TYPE_REAL:
        return WOORT_BOX_VALUE_TYPE_REAL;

    case WOORT_IRv2_TYPE_STRING:
        return WOORT_BOX_VALUE_TYPE_STRING;

    case WOORT_IRv2_TYPE_VEC:
        return WOORT_BOX_VALUE_TYPE_VEC;

    case WOORT_IRv2_TYPE_MAP:
        return WOORT_BOX_VALUE_TYPE_MAP;

    case WOORT_IRv2_TYPE_STRUCT:
        return WOORT_BOX_VALUE_TYPE_STRUCT;

    case WOORT_IRv2_TYPE_CLOSURE:
        return WOORT_BOX_VALUE_TYPE_CLOSURE;

    case WOORT_IRv2_TYPE_GCHANDLE:
        return WOORT_BOX_VALUE_TYPE_GCHANDLE;

    default:
        assert(false && "the type has no T8 encoding");
        return WOORT_BOX_VALUE_TYPE_INT;
    }
}

/* ========================================================================
 * 值列表的展开
 * ======================================================================== */

/* 展开缓冲区里当前消费者的第 pos 个值 */
static const _woort_IRv2Item* _item(
    const _woort_IRv2LowerFunc* L,
    uint32_t pos)
{
    return (_woort_IRv2Item*)L->m_items.m_data + L->m_item_base + pos;
}

static bool _reserve_items(
    _woort_IRv2LowerFunc* L,
    size_t count)
{
    return woort_vector_reserve(&L->m_items, count);
}

/*
 * 把消费指令的值列表展开到缓冲区里 m_item_next 起的位置，返回展开后的个数（UINT32_MAX 表示 OOM）：
 * 普通的值原样保留，静态展开拆成逐个的元素 / 字段，运行期展开留在原位
 * （L->m_rest 记下它在列表里的位置）。之后 m_item_base 指向这一段、m_item_next 越过它：
 * 嵌套在它里面发射的消费者用后面的位置，调用方用完把两个下标退回去。
 *
 * 静态展开的表示方式由调用方明确指定，不依赖消费者。
 *
 * 变参函数的调用在最前面留一个计数槽：全是静态实参时它是一个常量；
 * 带运行期展开时个数要到运行时才加得出来，由压栈路径补上。
 * *out_static_before 是运行期展开之前的静态值个数。
 */
static uint32_t _expand_items(
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Op* op,
    uint32_t* out_static_before)
{
    const bool variadic_call =
        op->m_kind == WOORT_IRV2_OP_CALL &&
        ((const woort_IRv2Function*)op->m_aux)->m_variadic;

    const bool count_slot = variadic_call && op->m_static_count != UINT32_MAX;

    /* 展开后的个数：静态展开按它的元素 / 字段个数算，运行期展开占一项 */
    uint32_t expanded = count_slot ? 1 : 0;
    for (uint32_t i = 0; i < op->m_argc; ++i)
    {
        const woort_IRv2Value* const a = op->m_args[i];
        expanded +=
            a->m_kind == WOORT_IRv2_VALUE_SPREAD || a->m_kind == WOORT_IRv2_VALUE_SPREAD_STRUCT
                ? a->m_index
                : 1;
    }

    const size_t base = L->m_item_next;
    if (!_reserve_items(L, base + expanded))
        return UINT32_MAX;

    uint32_t count = count_slot ? 1 : 0;
    uint32_t position = 0;
    *out_static_before = 0;

    for (uint32_t i = 0; i < op->m_argc; ++i)
    {
        const woort_IRv2Value* const a = op->m_args[i];
        _woort_IRv2Item* item = (_woort_IRv2Item*)L->m_items.m_data + base + count;

        switch (a->m_kind)
        {
        case WOORT_IRv2_VALUE_SPREAD:
            for (uint32_t j = 0; j < a->m_index; ++j, ++item)
            {
                item->m_from_spread = true;
                item->m_container = a->m_a;
                item->m_element = j;
                item->m_boxed = (a->m_flags & WOORT_IRV2_VALUE_SPREAD_BOXED) != 0;
                item->m_is_struct_field = false;
            }
            count += a->m_index;
            position += a->m_index;
            break;

        case WOORT_IRv2_VALUE_SPREAD_STRUCT:
        {
            const woort_IRv2SpreadFieldMode* const modes = (const woort_IRv2SpreadFieldMode*)a->m_extra;
            for (uint32_t j = 0; j < a->m_index; ++j, ++item)
            {
                item->m_from_spread = true;
                item->m_container = a->m_a;
                item->m_element = j;
                item->m_field_mode = modes[j];
                item->m_is_struct_field = true;
            }
            count += a->m_index;
            position += a->m_index;
            break;
        }

        case WOORT_IRv2_VALUE_SPREAD_REST:
            /* 运行期展开只能是最后一项 */
            assert(i + 1 == op->m_argc);

            L->m_rest.m_spread = a;
            L->m_rest.m_position = count;
            *out_static_before = position;

            item->m_from_spread = false;
            item->m_value = a;
            ++count;
            break;

        default:
            item->m_from_spread = false;
            item->m_value = a;
            ++count;
            ++position;
            break;
        }
    }

    if (count_slot)
    {
        const woort_IRv2Value* const constant = woort_IRv2_const_int(L->m_compiler, position);
        if (constant == NULL)
            return UINT32_MAX;

        _woort_IRv2Item* const first = (_woort_IRv2Item*)L->m_items.m_data + base;
        first->m_from_spread = false;
        first->m_value = constant;
    }

    L->m_item_base = base;
    L->m_item_next = base + count;
    return count;
}

/* 值列表里第 pos 个值落在哪个读序槽（0 最靠近 sp） */
static uint32_t _read_index(
    woort_IRv2OpKind kind,
    uint32_t pos,
    uint32_t count)
{
    switch (kind)
    {
    case WOORT_IRV2_OP_CALL:
    case WOORT_IRV2_OP_CALL_VALUE:
    case WOORT_IRV2_OP_CALL_NATIVE:
        return pos;

    case WOORT_IRV2_OP_MKMAP:
        /* 第 i 对：值在 2i，键在 2i + 1 */
        return (pos & 1) != 0 ? pos - 1 : pos + 1;

    default:
        /* mkvec / mkstruct / mkclosure：第一个值最靠近 sp */
        return count - 1 - pos;
    }
}

/* 读序槽 index 上是值列表里的第几个值（_read_index 的逆） */
static uint32_t _pos_of_index(
    woort_IRv2OpKind kind,
    uint32_t index,
    uint32_t count)
{
    switch (kind)
    {
    case WOORT_IRV2_OP_CALL:
    case WOORT_IRV2_OP_CALL_VALUE:
    case WOORT_IRV2_OP_CALL_NATIVE:
        return index;

    case WOORT_IRV2_OP_MKMAP:
        /* 键值互换是个对合：逆映射就是它自己 */
        return (index & 1) != 0 ? index - 1 : index + 1;

    default:
        return count - 1 - index;
    }
}

/* 消费指令展开后的值的个数，变参函数的调用含计数槽 */
static uint32_t _consumer_count(const woort_IRv2Op* op)
{
    uint32_t count = op->m_static_count;

    if (op->m_kind == WOORT_IRV2_OP_CALL &&
        ((const woort_IRv2Function*)op->m_aux)->m_variadic)
    {
        ++count;
    }

    return count;
}

/* ========================================================================
 * 指令的选择
 * ======================================================================== */

#define _CMP(lf, dst, a, b, pred, S)                                                  \
    ((pred) == WOORT_IRv2_PRED_LT ? woort_IR_LT##S(lf, dst, a, b) :                   \
     (pred) == WOORT_IRv2_PRED_LE ? woort_IR_LE##S(lf, dst, a, b) :                   \
     (pred) == WOORT_IRv2_PRED_GT ? woort_IR_GT##S(lf, dst, a, b) :                   \
     (pred) == WOORT_IRv2_PRED_GE ? woort_IR_GE##S(lf, dst, a, b) :                   \
     (pred) == WOORT_IRv2_PRED_EQ ? woort_IR_EQ##S(lf, dst, a, b) :                   \
                                   woort_IR_NE##S(lf, dst, a, b))

#define _ARITH(lf, dst, a, b, NAME)                                                   \
    (is_real ? woort_IR_##NAME##R(lf, dst, a, b) : woort_IR_##NAME##I(lf, dst, a, b))

/*
 * cast 到 DYN 的操作数是一个只在这里使用的结构体字段读取时，两者合成一条
 * LDIDSTBOX{I,R,B}。读取会移到 cast 的位置，不能跨过写入、调用或其它屏障。
 * 返回那条 get；没有这样的 get 时返回 NULL。
 */
static const woort_IRv2Op* _fused_field_box(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Op* cast)
{
    if (cast->m_type != WOORT_IRv2_TYPE_DYN)
        return NULL;

    const woort_IRv2Value* const field = _woort_IRv2_root(cast->m_a);
    if (field->m_kind != WOORT_IRv2_VALUE_RESULT ||
        field->m_use_count != 1 ||
        field->m_def_block != L->m_block ||
        !_woort_IRv2_type_needs_boxing(field->m_type))
    {
        return NULL;
    }

    const woort_IRv2Op* const get =
        (const woort_IRv2Op*)L->m_block->m_ops.m_data + field->m_def_op;

    if (get->m_kind != WOORT_IRV2_OP_GET ||
        get->m_a->m_type != WOORT_IRv2_TYPE_STRUCT ||
        get->m_immediate > UINT8_MAX)
    {
        return NULL;
    }

    /* GET 本身是屏障；若它不是 cast 前的最后一个屏障，就不能把读取推迟。 */
    if (cast->m_prev_effect != field->m_def_op)
        return NULL;

    /* 调试变量的寄存器可被 STORE_VAR 改写，而 STORE_VAR 不记作屏障。 */
    if (_woort_IRv2_root(get->m_a)->m_kind == WOORT_IRv2_VALUE_VAR_REF)
        return NULL;

    return get;
}

/* 整数除法与取余之前的检查：除数是 0 和 -1 以外的常量时不用检查 */
static bool _emit_div_check(
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Op* op,
    const woort_IRValue* divisor)
{
    const woort_IRv2Value* const root = _woort_IRv2_root(op->m_b);
    if (root->m_kind != WOORT_IRv2_VALUE_CONST)
        return woort_IR_CHKDIVILR(L->m_lir, _lir(L, op->m_a), divisor);

    const woort_Int value = _woort_IRv2_constant_at(L->m_compiler, root->m_index)->m_int;
    if (value != 0 && value != -1)
        return true;

    if (value == 0)
        return woort_IR_CHKDIVIR(L->m_lir, divisor);

    return woort_IR_CHKDIVIL(L->m_lir, _lir(L, op->m_a));
}

static bool _emit_get(
    const _woort_IRv2LowerFunc* L,
    woort_IRValue* dst,
    const woort_IRv2Op* op)
{
    woort_IRFunction* const lf = L->m_lir;
    const woort_IRv2Type container_type = op->m_a->m_type;
    const bool unbox = _woort_IRv2_type_needs_boxing(op->m_result->m_type);

    woort_IRValue* const container = _lir(L, op->m_a);
    if (container == NULL)
        return false;

    switch (container_type)
    {
    case WOORT_IRv2_TYPE_VEC:
    {
        woort_IRValue* const index = _lir(L, op->m_b);
        if (index == NULL)
            return false;

        return unbox
            ? woort_IR_LDIDVEC(lf, dst, container, index)
            : woort_IR_LDIDVECX(lf, dst, container, index);
    }

    case WOORT_IRv2_TYPE_MAP:
    {
        /* 字母按键类型选；末尾的 X 表示直接复制存储位，不拆箱。 */
        woort_IRValue* const key = _lir(L, op->m_b);
        if (key == NULL)
            return false;

        switch (op->m_b->m_type)
        {
        case WOORT_IRv2_TYPE_INT:
        case WOORT_IRv2_TYPE_HANDLE:
            return unbox ? woort_IR_LDIDDICTI(lf, dst, container, key)
                         : woort_IR_LDIDDICTIX(lf, dst, container, key);

        case WOORT_IRv2_TYPE_REAL:
            return unbox ? woort_IR_LDIDDICTR(lf, dst, container, key)
                         : woort_IR_LDIDDICTRX(lf, dst, container, key);

        case WOORT_IRv2_TYPE_BOOL:
            return unbox ? woort_IR_LDIDDICTB(lf, dst, container, key)
                         : woort_IR_LDIDDICTBX(lf, dst, container, key);

        default:
            return unbox ? woort_IR_LDIDDICTX(lf, dst, container, key)
                         : woort_IR_LDIDDICTXX(lf, dst, container, key);
        }
    }

    case WOORT_IRv2_TYPE_STRING:
    {
        woort_IRValue* const index = _lir(L, op->m_b);
        return index != NULL && woort_IR_LDIDSTRING(lf, dst, container, index);
    }

    default:
    {
        /* 结构体：字段按下标读，读出来就是存进去的样子 */
        assert(container_type == WOORT_IRv2_TYPE_STRUCT);

        return woort_IR_LDIDSTRUCT(lf, dst, container, op->m_immediate);
    }
    }
}

/* 值放进向量：按值的类型选 STIDVEC 的变体，整数族按整数装箱 */
static bool _stid_vec(
    woort_IRFunction* lf,
    const woort_IRValue* container,
    const woort_IRValue* index,
    const woort_IRValue* value,
    woort_IRv2Type type)
{
    switch (type)
    {
    case WOORT_IRv2_TYPE_INT:
    case WOORT_IRv2_TYPE_HANDLE:
        return woort_IR_STIDVECI(lf, container, index, value);

    case WOORT_IRv2_TYPE_REAL:
        return woort_IR_STIDVECR(lf, container, index, value);

    case WOORT_IRv2_TYPE_BOOL:
        return woort_IR_STIDVECB(lf, container, index, value);

    default:
        return woort_IR_STIDVECX(lf, container, index, value);
    }
}

/* 值放进 map：STIDDICT* 要求键已经存在，STIDMAP* 不存在时插入 */
static bool _stid_map(
    woort_IRFunction* lf,
    const woort_IRValue* container,
    const woort_IRValue* key,
    const woort_IRValue* value,
    woort_IRv2Type key_type,
    woort_IRv2Type type,
    bool insert)
{
#define _STID(K)                                                                      \
    (type == WOORT_IRv2_TYPE_REAL                                                     \
        ? woort_IR_STID##K##R(lf, container, key, value)                              \
        : type == WOORT_IRv2_TYPE_BOOL                                                 \
            ? woort_IR_STID##K##B(lf, container, key, value)                           \
            : _woort_IRv2_type_needs_boxing(type)                                      \
                ? woort_IR_STID##K##I(lf, container, key, value)                       \
                : woort_IR_STID##K##X(lf, container, key, value))

    if (!insert)
    {
        switch (key_type)
        {
        case WOORT_IRv2_TYPE_INT:
        case WOORT_IRv2_TYPE_HANDLE:
            return _STID(DICTI);

        case WOORT_IRv2_TYPE_REAL:
            return _STID(DICTR);

        case WOORT_IRv2_TYPE_BOOL:
            return _STID(DICTB);

        default:
            return _STID(DICTX);
        }
    }

    switch (key_type)
    {
    case WOORT_IRv2_TYPE_INT:
    case WOORT_IRv2_TYPE_HANDLE:
        return _STID(MAPI);

    case WOORT_IRv2_TYPE_REAL:
        return _STID(MAPR);

    case WOORT_IRv2_TYPE_BOOL:
        return _STID(MAPB);

    default:
        return _STID(MAPX);
    }

#undef _STID
}

static bool _emit_set(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Op* op,
    bool insert)
{
    woort_IRFunction* const lf = L->m_lir;

    woort_IRValue* const container = _lir(L, op->m_a);
    woort_IRValue* const index = _lir(L, op->m_b);
    woort_IRValue* const value = _lir(L, op->m_c);
    if (container == NULL || index == NULL || value == NULL)
        return false;

    switch (op->m_a->m_type)
    {
    case WOORT_IRv2_TYPE_VEC:
        return _stid_vec(lf, container, index, value, op->m_c->m_type);

    case WOORT_IRv2_TYPE_MAP:
        return _stid_map(lf, container, index, value,
            op->m_b->m_type, op->m_c->m_type, insert);

    default:
    {
        assert(op->m_a->m_type == WOORT_IRv2_TYPE_STRUCT);

        const woort_Int field =
            _woort_IRv2_constant_at(L->m_compiler, _woort_IRv2_root(op->m_b)->m_index)->m_int;
        return woort_IR_STIDSTRUCT(lf, container, (uint32_t)field, value);
    }
    }
}

static bool _emit_cast(
    const _woort_IRv2LowerFunc* L,
    woort_IRValue* dst,
    const woort_IRv2Op* op)
{
    woort_IRFunction* const lf = L->m_lir;

    /* 结构体字段读取加装箱，合成一条指令；装箱的种类看字段自己的类型 */
    const woort_IRv2Op* const get = _fused_field_box(L, op);
    if (get != NULL)
    {
        woort_IRValue* const structure = _lir(L, get->m_a);
        const uint32_t field = get->m_immediate;

        if (structure == NULL)
            return false;

        switch (op->m_a->m_type)
        {
        case WOORT_IRv2_TYPE_REAL:
            return woort_IR_LDIDSTBOXR(lf, dst, structure, field);

        case WOORT_IRv2_TYPE_BOOL:
            return woort_IR_LDIDSTBOXB(lf, dst, structure, field);

        default:
            return woort_IR_LDIDSTBOXI(lf, dst, structure, field);
        }
    }

    woort_IRValue* const src = _lir(L, op->m_a);
    if (src == NULL)
        return false;

    const woort_IRv2Type from = op->m_a->m_type;
    const woort_IRv2Type to = op->m_type;

    switch (to)
    {
    case WOORT_IRv2_TYPE_INT:
    case WOORT_IRv2_TYPE_HANDLE:
        if (from == WOORT_IRv2_TYPE_REAL)
            return woort_IR_RTOI(lf, dst, src);

        if (from == WOORT_IRv2_TYPE_STRING)
            return woort_IR_CASTSTO(lf, dst, _t8(WOORT_IRv2_TYPE_INT), src);

        return woort_IR_CASTDYN(lf, dst, _t8(WOORT_IRv2_TYPE_INT), src);

    case WOORT_IRv2_TYPE_BOOL:
        if (from == WOORT_IRv2_TYPE_REAL)
        {
            woort_IRValue* const zero = _real_lir(L, 0.0);
            return zero != NULL && woort_IR_NER(lf, dst, src, zero);
        }

        if (from == WOORT_IRv2_TYPE_STRING)
            return woort_IR_CASTSTO(lf, dst, _t8(WOORT_IRv2_TYPE_BOOL), src);

        if (from == WOORT_IRv2_TYPE_DYN)
            return woort_IR_CASTDYN(lf, dst, _t8(WOORT_IRv2_TYPE_BOOL), src);

        {
            woort_IRValue* const zero = _int_lir(L, 0);
            return zero != NULL && woort_IR_NEI(lf, dst, src, zero);
        }

    case WOORT_IRv2_TYPE_REAL:
        if (from == WOORT_IRv2_TYPE_STRING)
            return woort_IR_CASTSTO(lf, dst, _t8(WOORT_IRv2_TYPE_REAL), src);

        if (from == WOORT_IRv2_TYPE_DYN)
            return woort_IR_CASTDYN(lf, dst, _t8(WOORT_IRv2_TYPE_REAL), src);

        return woort_IR_ITOR(lf, dst, src);

    case WOORT_IRv2_TYPE_STRING:
        if (from == WOORT_IRv2_TYPE_DYN)
            return woort_IR_CASTDYN(lf, dst, _t8(WOORT_IRv2_TYPE_STRING), src);

        if (from == WOORT_IRv2_TYPE_INT || from == WOORT_IRv2_TYPE_HANDLE)
            return woort_IR_ITOS(lf, dst, src);

        if (from == WOORT_IRv2_TYPE_REAL)
            return woort_IR_RTOS(lf, dst, src);

        return woort_IR_CASTSFROM(lf, dst, _t8(from), src);

    case WOORT_IRv2_TYPE_DYN:
        /* 要装箱的只有整数族、REAL 和 BOOL，其余类型转 DYN 是自由的转换 */
        if (from == WOORT_IRv2_TYPE_REAL)
            return woort_IR_BOXDYN(lf, dst, _t8(WOORT_IRv2_TYPE_REAL), src);

        if (from == WOORT_IRv2_TYPE_BOOL)
            return woort_IR_BOXDYN(lf, dst, _t8(WOORT_IRv2_TYPE_BOOL), src);

        return woort_IR_BOXDYN(lf, dst, _t8(WOORT_IRv2_TYPE_INT), src);

    default:
        /* 从 DYN 里拆出 NIL、VEC、MAP、STRUCT、GCHANDLE、CLOSURE */
        return woort_IR_CASTDYN(lf, dst, _t8(to), src);
    }
}

/* ========================================================================
 * 消费者：调用与构造
 * ======================================================================== */

static bool _emit_def(
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Op* op,
    /* OPTIONAL */ woort_IRValue* into);

/* 展开出来的一个元素 / 字段直接读进 dst */
static bool _emit_spread_item(
    const _woort_IRv2LowerFunc* L,
    const _woort_IRv2Item* item,
    woort_IRValue* dst)
{
    woort_IRFunction* const lf = L->m_lir;

    woort_IRValue* const container = _lir(L, item->m_container);
    if (container == NULL)
        return false;

    if (!item->m_is_struct_field)
    {
        woort_IRValue* const index = _int_lir(L, (woort_Int)item->m_element);
        if (index == NULL)
            return false;

        return item->m_boxed
            ? woort_IR_LDIDVECX(lf, dst, container, index)
            : woort_IR_LDIDVEC(lf, dst, container, index);
    }

    switch (item->m_field_mode)
    {
    case WOORT_IRv2_SPREAD_FIELD_COPY:
        return woort_IR_LDIDSTRUCT(lf, dst, container, item->m_element);

    case WOORT_IRv2_SPREAD_FIELD_BOX_REAL:
        return woort_IR_LDIDSTBOXR(lf, dst, container, item->m_element);

    case WOORT_IRv2_SPREAD_FIELD_BOX_BOOL:
        return woort_IR_LDIDSTBOXB(lf, dst, container, item->m_element);

    case WOORT_IRv2_SPREAD_FIELD_BOX_INT:
        return woort_IR_LDIDSTBOXI(lf, dst, container, item->m_element);
    }

    assert(false);
    return false;
}

/* 向量和 map 里放的都是装箱：整数族与 REAL 的值要装箱；其它容器与调用原样 */
static bool _needs_boxing(
    const woort_IRv2Op* op,
    woort_IRv2Type type)
{
    return (op->m_kind == WOORT_IRV2_OP_MKVEC || op->m_kind == WOORT_IRV2_OP_MKMAP) &&
        _woort_IRv2_type_needs_boxing(type);
}

/*
 * 常量装箱后的样子：按值去重的装箱常量，lowering 期间补进常量池。
 * 装箱后就是它自己的类型（NIL、GC 引用、DYN）返回原值。返回 NULL 表示 OOM。
 */
static const woort_IRv2Value* _boxed_constant(
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Value* root,
    woort_IRv2Type type)
{
    if (!_woort_IRv2_type_needs_boxing(type))
        return root;

    const woort_IRv2Constant* const constant =
        _woort_IRv2_constant_at(L->m_compiler, root->m_index);

    switch (type)
    {
    case WOORT_IRv2_TYPE_REAL:
        return woort_IRv2_const_box(L->m_compiler,
            woort_IRv2_const_real(L->m_compiler, constant->m_real));

    case WOORT_IRv2_TYPE_BOOL:
        return woort_IRv2_const_box(L->m_compiler,
            woort_IRv2_const_bool(L->m_compiler, constant->m_int != 0));

    default:
        return woort_IRv2_const_box(L->m_compiler,
            woort_IRv2_const_int(L->m_compiler, constant->m_int));
    }
}

/*
 * 把展开后第 pos 个值写进它的读序槽 read_index（按值在列表里声明出来的类型决定要不要装箱）：
 * 常量直接加载（装箱的元素加载装箱后的常量），下沉的定义直接算进槽，
 * 寄存器里的值一条 MOV 或 BOXDYN 写进槽。
 */
static bool _write_item(
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Op* op,
    uint32_t pos,
    uint32_t read_index)
{
    const _woort_IRv2Item* const item = _item(L, pos);
    woort_IRFunction* const lf = L->m_lir;

    woort_IRValue* const slot = _slot(L, read_index);
    if (slot == NULL)
        return false;

    if (item->m_from_spread)
        return _emit_spread_item(L, item, slot);

    const woort_IRv2Value* const root = _woort_IRv2_root(item->m_value);
    const woort_IRv2Type type = item->m_value->m_type;
    const bool box = _needs_boxing(op, type);

    if (root->m_kind == WOORT_IRv2_VALUE_CONST)
    {
        const woort_IRv2Value* const constant = box ? _boxed_constant(L, root, type) : root;
        return constant != NULL && _woort_IR_LOADCONST(lf, slot, constant->m_index);
    }

    if ((root->m_flags & WOORT_IRV2_VALUE_SUNK) != 0)
    {
        /* 定义推迟到这里，直接算进槽；要装箱的再就地装箱 */
        const woort_IRv2Op* const def =
            (const woort_IRv2Op*)L->m_block->m_ops.m_data + root->m_def_op;

        if (!_emit_def(L, def, slot))
            return false;

        return !box || woort_IR_BOXDYN(lf, slot, _t8(type), slot);
    }

    const woort_IRValue* const src = _lir(L, root);
    if (src == NULL)
        return false;

    return box ? woort_IR_BOXDYN(lf, slot, _t8(type), src) : woort_IR_MOV(lf, slot, src);
}

/* 压栈路径：把展开后第 pos 个值压栈（带栈检查）；要装箱的元素先装进一个临时寄存器 */
static bool _push_item(
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Op* op,
    uint32_t pos)
{
    woort_IRFunction* const lf = L->m_lir;
    const _woort_IRv2Item* const item = _item(L, pos);

    if (item->m_from_spread)
    {
        woort_IRValue* const tmp = woort_IRFunction_new_vreg(lf);
        return tmp != NULL && _emit_spread_item(L, item, tmp) && woort_IR_PUSHCHK(lf, tmp);
    }

    const woort_IRv2Value* const root = _woort_IRv2_root(item->m_value);
    const woort_IRv2Type type = item->m_value->m_type;

    if (root->m_kind == WOORT_IRv2_VALUE_CONST)
    {
        const woort_IRv2Value* const constant =
            _needs_boxing(op, type) ? _boxed_constant(L, root, type) : root;

        woort_IRValue* const src = constant != NULL ? _lir(L, constant) : NULL;
        return src != NULL && woort_IR_PUSHCHK(lf, src);
    }

    woort_IRValue* const src = _lir(L, root);
    if (src == NULL)
        return false;

    if (!_needs_boxing(op, type))
        return woort_IR_PUSHCHK(lf, src);

    woort_IRValue* const boxed = woort_IRFunction_new_vreg(lf);
    return boxed != NULL && woort_IR_BOXDYN(lf, boxed, _t8(type), src) && woort_IR_PUSHCHK(lf, boxed);
}

/*
 * 压栈路径：窗口放不下的消费者——值太多，或者带运行期展开。
 * 每个值一条带栈检查的压栈，消费指令用会弹栈的形式，sp 自己回到窗口底。
 *
 * 带运行期展开的调用（展开值在列表的最后）：
 *   UNPACKVECALL / UNPACKVECXALL 按展开模式压入向量的全部元素，并写出元素个数；
 *   展开值之前的静态值逆序压栈，最后压计数；调用之后 POPRS 弹出元素，静态压入的部分由调用指令自己弹掉。
 *
 * 没有运行期展开时，值按读序从靠后的到靠前的压栈（第一项在栈顶），然后是 MK* 或者带 argc 的调用。
 * L->m_items 里当前这一段是展开后的列表。
 */
static bool _emit_push_path(
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Op* op,
    uint32_t count,
    uint32_t static_before,
    /* OPTIONAL */ woort_IRValue* dst)
{
    woort_IRFunction* const lf = L->m_lir;
    const woort_IRv2OpKind kind = op->m_kind;

    if (L->m_rest.m_position != UINT32_MAX)
    {
        const woort_IRv2Value* const spread = L->m_rest.m_spread;

        /* 元素个数的值由本条指令定义 */
        woort_IRv2Value* element_count = (woort_IRv2Value*)spread->m_extra;
        if (element_count == NULL)
        {
            element_count = _woort_IRv2_new_value(L->m_f, WOORT_IRv2_VALUE_RESULT, WOORT_IRv2_TYPE_INT);
            if (element_count == NULL)
                return false;

            ((woort_IRv2Value*)spread)->m_extra = element_count;
            element_count->m_def_block = L->m_block;
            element_count->m_def_op = (uint32_t)((const woort_IRv2Op*)op - (const woort_IRv2Op*)L->m_block->m_ops.m_data);
        }

        woort_IRValue* const count_lir = _lir(L, element_count);
        woort_IRValue* const vector = _lir(L, spread->m_a);
        if (count_lir == NULL || vector == NULL ||
            !((spread->m_flags & WOORT_IRV2_VALUE_SPREAD_BOXED) != 0
                ? woort_IR_UNPACKVECXALL(lf, count_lir, (uint8_t)spread->m_index, vector)
                : woort_IR_UNPACKVECALL(lf, count_lir, (uint8_t)spread->m_index, vector)))
        {
            return false;
        }

        for (uint32_t pos = static_before; pos-- > 0;)
        {
            if (!_push_item(L, op, pos))
                return false;
        }

        /* 计数槽：静态个数加上元素个数（没有静态实参时就是元素个数） */
        if (static_before != 0)
        {
            woort_IRValue* const total = woort_IRFunction_new_vreg(lf);
            woort_IRValue* const fixed_lir = _int_lir(L, (woort_Int)static_before);
            if (total == NULL || fixed_lir == NULL ||
                !woort_IR_ADDI(lf, total, count_lir, fixed_lir) ||
                !woort_IR_PUSHCHK(lf, total))
            {
                return false;
            }
        }
        else if (!woort_IR_PUSHCHK(lf, count_lir))
        {
            return false;
        }

        bool ok;
        switch (kind)
        {
        case WOORT_IRV2_OP_CALL:
        {
            const uint32_t target =
                _woort_IRv2_function_raw_const(L->m_compiler, (const woort_IRv2Function*)op->m_aux);
            ok = target != UINT32_MAX &&
                woort_IR_CALLNWO(lf, target, static_before + 1, dst);
            break;
        }

        case WOORT_IRV2_OP_CALL_VALUE:
        {
            woort_IRValue* const callee = _lir(L, op->m_a);
            ok = callee != NULL && woort_IR_CALL(lf, callee, static_before + 1, dst);
            break;
        }

        default:
            ok = woort_IR_CALLNFP(lf, ((const woort_IRv2Native*)op->m_aux)->m_pool_index,
                static_before + 1, dst);
            break;
        }

        return ok && woort_IR_POPRS(lf, count_lir);
    }

    for (uint32_t index = count; index-- > 0;)
    {
        if (!_push_item(L, op, _pos_of_index(kind, index, count)))
            return false;
    }

    switch (kind)
    {
    case WOORT_IRV2_OP_CALL:
    {
        const uint32_t target =
            _woort_IRv2_function_raw_const(L->m_compiler, (const woort_IRv2Function*)op->m_aux);
        return target != UINT32_MAX && woort_IR_CALLNWO(lf, target, count, dst);
    }

    case WOORT_IRV2_OP_CALL_VALUE:
    {
        woort_IRValue* const callee = _lir(L, op->m_a);
        return callee != NULL && woort_IR_CALL(lf, callee, count, dst);
    }

    case WOORT_IRV2_OP_CALL_NATIVE:
        return woort_IR_CALLNFP(lf, ((const woort_IRv2Native*)op->m_aux)->m_pool_index, count, dst);

    case WOORT_IRV2_OP_MKVEC:
        return woort_IR_MKVEC(lf, dst, count);

    case WOORT_IRV2_OP_MKMAP:
        return woort_IR_MKMAP(lf, dst, count / 2);

    case WOORT_IRV2_OP_MKSTRUCT:
        return woort_IR_MKSTRUCT(lf, dst, count);

    default:
    {
        const woort_IRv2Function* const function = (const woort_IRv2Function*)op->m_aux;
        return woort_IR_MKCLOSURE(lf, dst, count, function->m_closure_const);
    }
    }
}

/*
 * 调用或构造。值放得进操作数窗口、也没有运行期展开时，把它们写进窗口槽，再执行不弹栈的消费指令；
 * 否则走压栈路径。into 非空时结果直接写进它（下沉到窗口槽的内层调用）。
 */
static bool _emit_consumer(
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Op* op,
    /* OPTIONAL */ woort_IRValue* into)
{
    woort_IRFunction* const lf = L->m_lir;
    const woort_IRv2OpKind kind = op->m_kind;
    const size_t outer_base = L->m_item_base;
    const size_t outer_next = L->m_item_next;
    bool ok = false;

    do
    {
        uint32_t static_before;
        const uint32_t count = _expand_items(L, op, &static_before);
        if (count == UINT32_MAX)
            break;

        const bool is_container =
            kind == WOORT_IRV2_OP_MKVEC ||
            kind == WOORT_IRV2_OP_MKMAP ||
            kind == WOORT_IRV2_OP_MKSTRUCT ||
            kind == WOORT_IRV2_OP_MKCLOSURE;

        /* 构造的结果总是有人用（没人用的构造已经删掉）；调用的结果可能没人要 */
        woort_IRValue* dst = into;
        if (dst == NULL && (is_container || op->m_result->m_use_count != 0))
        {
            dst = _lir(L, op->m_result);
            if (dst == NULL)
                break;
        }

        if (count > L->m_window || L->m_rest.m_position != UINT32_MAX)
        {
            ok = _emit_push_path(L, op, count, static_before, dst);
            L->m_rest.m_position = UINT32_MAX;
            L->m_rest.m_spread = NULL;
            break;
        }

        /* 从读序靠后的槽写起：内层调用要占用读序靠前的槽（见 _mark_sinks）。
           内层调用嵌在这里发射，它会用缓冲区里排在这一段后面的位置。 */
        ok = true;
        for (uint32_t index = count; index-- > 0;)
        {
            if (!_write_item(L, op, _pos_of_index(kind, index, count), index))
            {
                ok = false;
                break;
            }
        }

        if (!ok)
            break;

        switch (kind)
        {
        case WOORT_IRV2_OP_CALL:
        {
            const uint32_t target =
                _woort_IRv2_function_raw_const(L->m_compiler, (const woort_IRv2Function*)op->m_aux);
            ok = target != UINT32_MAX && woort_IR_CALLNWO(lf, target, 0, dst);
            break;
        }

        case WOORT_IRV2_OP_CALL_VALUE:
        {
            woort_IRValue* const callee = _lir(L, op->m_a);
            ok = callee != NULL && woort_IR_CALL(lf, callee, 0, dst);
            break;
        }

        case WOORT_IRV2_OP_CALL_NATIVE:
            ok = woort_IR_CALLNFP(lf, ((const woort_IRv2Native*)op->m_aux)->m_pool_index, 0, dst);
            break;

        case WOORT_IRV2_OP_MKVEC:
            ok = woort_IR_MKVECNP(lf, dst, count);
            break;

        case WOORT_IRV2_OP_MKMAP:
            ok = woort_IR_MKMAPNP(lf, dst, count / 2);
            break;

        case WOORT_IRV2_OP_MKSTRUCT:
            ok = woort_IR_MKSTRUCTNP(lf, dst, count);
            break;

        default:
        {
            const woort_IRv2Function* const function = (const woort_IRv2Function*)op->m_aux;
            ok = woort_IR_MKCLOSURENP(lf, dst, count, function->m_closure_const);
            break;
        }
        }
    } while (0);

    /* 这一段值列表用完了；外层消费者还要用它自己的那一段 */
    L->m_item_base = outer_base;
    L->m_item_next = outer_next;
    return ok;
}

/* ========================================================================
 * 出 SSA：边上的搬运
 * ======================================================================== */

/*
 * 本块里已经做过「参数 := 实参」这条搬运（前驱的条件跳转提前到分支之前的，见 _emit_block）。
 * 按值比，不按寄存器比：另一个值即使算进了同一个寄存器，也是后来的事，提前的那条搬运搬的不是它。
 */
static bool _hoisted(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Value* param,
    const woort_IRv2Value* src)
{
    for (size_t i = 0; i < L->m_hoisted_count; i += 2)
    {
        if (L->m_hoisted[i] == param && L->m_hoisted[i + 1] == src)
            return true;
    }

    return false;
}

/*
 * 收集一条边上需要的搬运：目标块的每个参数（声明的在前，变量提升追加的在后）
 * 从边上对应的实参取值。没人读的参数不搬；实参已经在参数寄存器里的（共用寄存器的块参数、
 * 规划成直接写进参数寄存器的定义）不用搬，本块里已经搬过的也不搬。列表里只有真的要发的搬运。
 */
static bool _collect_edge(
    _woort_IRv2LowerFunc* L,
    const _woort_IRv2Edge* edge)
{
    const woort_IRv2Block* const target = edge->m_target;

    for (size_t k = 0; k < woort_vector_size(&target->m_params); ++k)
    {
        const woort_IRv2Value* const param =
            *(const woort_IRv2Value* const*)woort_vector_at(&target->m_params, k);

        if (param->m_use_count == 0)
            continue;

        const woort_IRv2Value* const src = _woort_IRv2_edge_arg(edge, (uint32_t)k);

        woort_IRValue* const dst = _lir(L, param);
        if (dst == NULL)
            return false;

        /* 规划成直接写进参数寄存器的定义一定已经发射：链上的块排在前面 */
        assert((src->m_flags & WOORT_IRV2_VALUE_DIRECT) == 0 ||
            (src->m_flags & WOORT_IRV2_VALUE_HAS_LIR) != 0);

        /* 已经在参数的寄存器里 */
        if (src->m_kind != WOORT_IRv2_VALUE_CONST &&
            (src->m_kind != WOORT_IRv2_VALUE_RESULT || (src->m_flags & WOORT_IRV2_VALUE_HAS_LIR) != 0) &&
            _lir(L, src) == dst)
        {
            continue;
        }

        /* 前驱提前到分支之前的搬运，本块里已经做过 */
        if (_hoisted(L, param, src))
            continue;

        const _woort_IRv2Copy copy = { param, src, NULL, false };
        if (!woort_vector_push_back(&L->m_copies, 1, &copy))
            return false;
    }

    return true;
}

/*
 * 发射 L->m_copies 里从 begin 起的 count 条搬运。
 *
 * 这些搬运是并行的：所有实参在边上同时可用。顺序发射时，一条搬运不能覆盖
 * 另一条还没发射的搬运要读的寄存器，所以每次挑一条这样的先发；
 * 全都互相等着（成环，例如两个参数互换）时，先把一个来源存进临时寄存器。
 */
static bool _emit_copies(
    const _woort_IRv2LowerFunc* L,
    size_t begin,
    size_t count)
{
    woort_IRFunction* const lf = L->m_lir;

    _woort_IRv2Copy* const copies = (_woort_IRv2Copy*)L->m_copies.m_data + begin;
    size_t remaining = 0;

    /* 常量没有寄存器，到轮到它时直接加载进参数的寄存器 */
    for (size_t i = 0; i < count; ++i)
    {
        _woort_IRv2Copy* const copy = &copies[i];
        copy->m_done = false;

        if (copy->m_src->m_kind == WOORT_IRv2_VALUE_CONST)
        {
            ++remaining;
            continue;
        }

        copy->m_from = _lir(L, copy->m_src);
        if (copy->m_from == NULL)
            return false;

        /* 已经在参数的寄存器里 */
        copy->m_done = copy->m_from == _lir(L, copy->m_param);
        if (copy->m_done)
            copy->m_from = NULL;
        else
            ++remaining;
    }

    while (remaining != 0)
    {
        size_t pick = count;

        /* 目的地不是任何一条待发搬运的来源 */
        for (size_t i = 0; i < count && pick == count; ++i)
        {
            if (copies[i].m_done)
                continue;

            woort_IRValue* const dst = _lir(L, copies[i].m_param);
            if (dst == NULL)
                return false;

            bool conflict = false;
            for (size_t j = 0; j < count && !conflict; ++j)
                conflict = j != i && !copies[j].m_done && copies[j].m_from == dst;

            if (!conflict)
                pick = i;
        }

        if (pick == count)
        {
            /*
             * 成环：先把一条的来源存进临时寄存器，读它的几条都改成读它。
             * 常量没有寄存器，不会在环里，挑一条有来源的。
             */
            for (pick = 0; copies[pick].m_done || copies[pick].m_from == NULL; ++pick)
            {
            }

            woort_IRValue* const tmp = woort_IRFunction_new_vreg(lf);
            if (tmp == NULL || !woort_IR_MOV(lf, tmp, copies[pick].m_from))
                return false;

            for (size_t j = 0; j < count; ++j)
            {
                if (!copies[j].m_done && copies[j].m_from == copies[pick].m_from)
                    copies[j].m_from = tmp;
            }

            /* 断开的这条现在读临时寄存器，回到上面重新挑 */
            continue;
        }

        const _woort_IRv2Copy* const copy = &copies[pick];

        bool ok;
        if (copy->m_from != NULL)
        {
            ok = woort_IR_MOV(lf, _lir(L, copy->m_param), copy->m_from);
        }
        else
        {
            assert(copy->m_src->m_kind == WOORT_IRv2_VALUE_CONST);
            ok = _woort_IR_LOADCONST(lf, _lir(L, copy->m_param), copy->m_src->m_index);
        }

        if (!ok)
            return false;

        copies[pick].m_done = true;
        --remaining;
    }

    return true;
}

/*
 * once：目标块的参数在跳转的这条路上搬好。
 *
 * 目标不支配本块、落下来的那条路也读不到这些寄存器时，搬运直接放在 JIFINITED 之前：
 * 那条路不经过目标。目标支配本块（once 在目标引领的循环里），或者本块里还要读这些寄存器
 * （共用寄存器的别的块参数）时，搬运放进单开的块：
 *
 *   JIFINITED flag → L_split
 *   JMP L_continue
 *   L_split:     搬运；JMP 目标
 *   L_continue:
 */
static bool _emit_once(
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Op* op)
{
    const uint32_t index =
        (uint32_t)((const woort_IRv2Op*)op - (const woort_IRv2Op*)L->m_block->m_ops.m_data);
    _woort_IRv2BlockInfo* const info = _woort_IRv2_info(L, L->m_block);
    woort_IRLabel* const label = _woort_IRv2_label(L, op->m_target);

    for (size_t k = 0; k < woort_vector_size(&info->m_edges); ++k)
    {
        const _woort_IRv2Edge* const edge =
            (const _woort_IRv2Edge*)woort_vector_at(&info->m_edges, k);

        if (edge->m_position != index)
            continue;

        woort_IRFunction* const lf = L->m_lir;
        const woort_IRStaticIndex flag = ((const woort_IRv2Global*)op->m_aux)->m_index;

        woort_vector_clear(&L->m_copies);
        if (label == NULL || !_collect_edge(L, edge))
            return false;

        /*
         * 目标不支配本块时搬运直接放在 JIFINITED 之前，落下来的那条路接着读本块：
         * 本块里还要读、或者块末还活着的寄存器不能在这里改写。
         */
        bool before = woort_vector_size(&L->m_copies) != 0 && !_woort_IRv2_dominates(L, op->m_target, L->m_block);
        for (size_t i = 0; before && i < woort_vector_size(&L->m_copies); ++i)
        {
            before = !_woort_IRv2_live_in(L, L->m_block,
                ((_woort_IRv2Copy*)L->m_copies.m_data)[i].m_param);
        }

        if (woort_vector_size(&L->m_copies) == 0 || before)
        {
            return _emit_copies(L, 0, woort_vector_size(&L->m_copies)) &&
                woort_IR_jifinited(lf, flag, label);
        }

        woort_IRLabel* const split = woort_IRFunction_new_label(lf);
        woort_IRLabel* const resume = woort_IRFunction_new_label(lf);

        return split != NULL && resume != NULL &&
            woort_IR_jifinited(lf, flag, split) &&
            woort_IR_jmp(lf, resume) &&
            woort_IR_bind(lf, split) &&
            _emit_copies(L, 0, woort_vector_size(&L->m_copies)) &&
            woort_IR_jmp(lf, label) &&
            woort_IR_bind(lf, resume);
    }

    assert(false && "once: the edge is missing");
    return false;
}

/* ========================================================================
 * 一条指令的发射
 * ======================================================================== */

static bool _emit_def(
    _woort_IRv2LowerFunc* L,
    const woort_IRv2Op* op,
    /* OPTIONAL */ woort_IRValue* into)
{
    woort_IRFunction* const lf = L->m_lir;

    if (!_set_srcloc(L, op->m_srcloc))
        return false;

    /*
     * 有结果的指令：目的地是指定的，或者是结果自己的寄存器（有人用时）。
     * 结果没人用的调用不需要目的地（不取返回值）；其余结果没人用却还留着的指令——会陷入的除法、
     * 索引读取、拆箱，删掉会丢掉 panic——算进一个没人读的寄存器。
     */
    if (op->m_result != NULL && into == NULL)
    {
        if (op->m_result->m_use_count != 0)
        {
            into = _lir(L, op->m_result);
            if (into == NULL)
                return false;
        }
        else if (!_woort_IRv2_is_consumer(op->m_kind))
        {
            into = woort_IRFunction_new_vreg(lf);
            if (into == NULL)
                return false;
        }
    }

    switch (op->m_kind)
    {
    case WOORT_IRV2_OP_NOP:
        return woort_IR_NOP(lf);

    case WOORT_IRV2_OP_DEBUGTRAP:
        return woort_IR_debugtrap(lf);

    case WOORT_IRV2_OP_LOAD:
        return woort_IR_LOAD(lf, into, ((const woort_IRv2Global*)op->m_aux)->m_index);

    case WOORT_IRV2_OP_ALOAD:
        return woort_IR_ALOAD(lf, into, ((const woort_IRv2Global*)op->m_aux)->m_index);

    case WOORT_IRV2_OP_STORE:
    {
        const woort_IRValue* const src = _lir(L, op->m_a);
        return src != NULL && woort_IR_STORE(lf, ((const woort_IRv2Global*)op->m_aux)->m_index, src);
    }

    case WOORT_IRV2_OP_ASTORE:
    {
        const woort_IRValue* const src = _lir(L, op->m_a);
        return src != NULL && woort_IR_ASTORE(lf, ((const woort_IRv2Global*)op->m_aux)->m_index, src);
    }

    case WOORT_IRV2_OP_CAS:
    {
        /*
         * LIR 的 CAS 把槽原来的值写回 expected 的寄存器，IRv2 的结果是一个新值。
         * 先写目的地、后读 desired：直接写进块参数的寄存器时 desired 不能也在这个寄存器里，
         * _param_read_after 不为这样的 CAS 规划直接写。
         */
        woort_IRValue* const expected =
            into != NULL ? into : woort_IRFunction_new_vreg(lf);
        const woort_IRValue* const src = _lir(L, op->m_a);
        const woort_IRValue* const desired = _lir(L, op->m_b);

        return expected != NULL && src != NULL && desired != NULL &&
            woort_IR_MOV(lf, expected, src) &&
            woort_IR_CAS(lf, ((const woort_IRv2Global*)op->m_aux)->m_index, expected, desired);
    }

    case WOORT_IRV2_OP_MKPVALUE:
    {
        const woort_IRValue* const src = _lir(L, op->m_a);
        return src != NULL && woort_IR_MKPVALUE(lf, into, src);
    }

    case WOORT_IRV2_OP_LOADPVALUE:
    {
        const woort_IRValue* const src = _lir(L, op->m_a);
        return src != NULL && woort_IR_LOADPVALUE(lf, into, src);
    }

    case WOORT_IRV2_OP_STOREPVALUE:
    {
        const woort_IRValue* const ptr = _lir(L, op->m_a);
        const woort_IRValue* const src = _lir(L, op->m_b);
        return ptr != NULL && src != NULL && woort_IR_STOREPVALUE(lf, ptr, src);
    }

    case WOORT_IRV2_OP_ADD:
    case WOORT_IRV2_OP_SUB:
    case WOORT_IRV2_OP_MUL:
    case WOORT_IRV2_OP_DIV:
    case WOORT_IRV2_OP_MOD:
    {
        const woort_IRv2Type type = op->m_a->m_type;

        const woort_IRValue* const a = _lir(L, op->m_a);
        const woort_IRValue* const b = _lir(L, op->m_b);
        if (a == NULL || b == NULL)
            return false;

        if (type == WOORT_IRv2_TYPE_STRING)
            return woort_IR_ADDS(lf, into, a, b);

        const bool is_real = type == WOORT_IRv2_TYPE_REAL;

        if (!is_real && (op->m_kind == WOORT_IRV2_OP_DIV || op->m_kind == WOORT_IRV2_OP_MOD) &&
            !_emit_div_check(L, op, b))
        {
            return false;
        }

        switch (op->m_kind)
        {
        case WOORT_IRV2_OP_ADD:
            return _ARITH(lf, into, a, b, ADD);

        case WOORT_IRV2_OP_SUB:
            return _ARITH(lf, into, a, b, SUB);

        case WOORT_IRV2_OP_MUL:
            return _ARITH(lf, into, a, b, MUL);

        case WOORT_IRV2_OP_DIV:
            return _ARITH(lf, into, a, b, DIV);

        default:
            return _ARITH(lf, into, a, b, MOD);
        }
    }

    case WOORT_IRV2_OP_NEG:
    {
        const woort_IRValue* const src = _lir(L, op->m_a);
        if (src == NULL)
            return false;

        return op->m_a->m_type == WOORT_IRv2_TYPE_REAL
            ? woort_IR_NEGR(lf, into, src)
            : woort_IR_NEGI(lf, into, src);
    }

    case WOORT_IRV2_OP_CMP:
    {
        const woort_IRv2Type type = op->m_a->m_type;

        const woort_IRValue* const a = _lir(L, op->m_a);
        const woort_IRValue* const b = _lir(L, op->m_b);
        if (a == NULL || b == NULL)
            return false;

        if (type == WOORT_IRv2_TYPE_REAL)
            return _CMP(lf, into, a, b, op->m_predicate, R);

        if (type == WOORT_IRv2_TYPE_STRING)
            return _CMP(lf, into, a, b, op->m_predicate, S);

        /* 其余类型只比较是否相同：比较栈槽本身 */
        return _CMP(lf, into, a, b, op->m_predicate, I);
    }

    case WOORT_IRV2_OP_AND:
    case WOORT_IRV2_OP_OR:
    {
        const woort_IRValue* const a = _lir(L, op->m_a);
        const woort_IRValue* const b = _lir(L, op->m_b);

        if (a == NULL || b == NULL)
            return false;

        return op->m_kind == WOORT_IRV2_OP_AND
            ? woort_IR_LAND(lf, into, a, b)
            : woort_IR_LOR(lf, into, a, b);
    }

    case WOORT_IRV2_OP_NOT:
    {
        const woort_IRValue* const src = _lir(L, op->m_a);
        return src != NULL && woort_IR_LNOT(lf, into, src);
    }

    case WOORT_IRV2_OP_CAST:
        return _emit_cast(L, into, op);

    case WOORT_IRV2_OP_UNBOX:
    {
        const woort_IRValue* const src = _lir(L, op->m_a);
        return src != NULL && woort_IR_UNBOXDYN(lf, into, _t8(op->m_type), src);
    }

    case WOORT_IRV2_OP_CHECK:
    {
        const woort_IRValue* const src = _lir(L, op->m_a);
        return src != NULL && woort_IR_CHECKDYN(lf, into, _t8(op->m_type), src);
    }

    case WOORT_IRV2_OP_ASSERT_TYPE:
    {
        const woort_IRValue* const src = _lir(L, op->m_a);
        return src != NULL && woort_IR_ASSERTDYN(lf, _t8(op->m_type), src);
    }

    case WOORT_IRV2_OP_GET:
        return _emit_get(L, into, op);

    case WOORT_IRV2_OP_SET:
        return _emit_set(L, op, false);

    case WOORT_IRV2_OP_SET_OR_INSERT:
        return _emit_set(L, op, true);

    case WOORT_IRV2_OP_MKUNION:
    {
        const woort_IRValue* const src = _lir(L, op->m_a);
        return src != NULL && woort_IR_MKUNION(lf, into, src, op->m_immediate);
    }

    case WOORT_IRV2_OP_CALL:
    case WOORT_IRV2_OP_CALL_VALUE:
    case WOORT_IRV2_OP_CALL_NATIVE:
    case WOORT_IRV2_OP_MKVEC:
    case WOORT_IRV2_OP_MKMAP:
    case WOORT_IRV2_OP_MKSTRUCT:
    case WOORT_IRV2_OP_MKCLOSURE:
        return _emit_consumer(L, op, into);

    case WOORT_IRV2_OP_PACKARGS:
        /* 变参函数多出来的实参从具名参数之后开始；计数槽不算在参数里 */
        return woort_IR_PACKARG(lf, (uint16_t)L->m_f->m_param_count, into);

    case WOORT_IRV2_OP_ONCE:
        return _emit_once(L, op);

    case WOORT_IRV2_OP_PANIC:
    {
        const woort_IRValue* const message = _lir(L, op->m_a);
        return message != NULL && woort_IR_panic(lf, message);
    }

    default:
    {
        /* 写变量：只有调试模式会留下这条指令，写进变量独占的寄存器 */
        assert(op->m_kind == WOORT_IRV2_OP_STORE_VAR);

        const woort_IRValue* const src = _lir(L, op->m_a);
        const woort_IRv2Variable* const var = (const woort_IRv2Variable*)op->m_aux;

        return src != NULL && var->m_home != NULL && woort_IR_MOV(lf, var->m_home, src);
    }
    }
}

/* ========================================================================
 * 块的预处理
 * ======================================================================== */

/* 结果没有人用时可以整条去掉的指令：不写内存、不会陷入 */
static bool _is_removable(woort_IRv2OpKind kind)
{
    switch (kind)
    {
    case WOORT_IRV2_OP_LOAD:
    case WOORT_IRV2_OP_MKPVALUE:
    case WOORT_IRV2_OP_ADD:
    case WOORT_IRV2_OP_SUB:
    case WOORT_IRV2_OP_MUL:
    case WOORT_IRV2_OP_NEG:
    case WOORT_IRV2_OP_CMP:
    case WOORT_IRV2_OP_AND:
    case WOORT_IRV2_OP_OR:
    case WOORT_IRV2_OP_NOT:
    case WOORT_IRV2_OP_CHECK:
    case WOORT_IRV2_OP_MKVEC:
    case WOORT_IRV2_OP_MKMAP:
    case WOORT_IRV2_OP_MKSTRUCT:
    case WOORT_IRV2_OP_MKUNION:
    case WOORT_IRV2_OP_MKCLOSURE:
        return true;

    default:
        return false;
    }
}

/* 纯粹且不会陷入的指令：结果可以推迟到使用它的地方再算 */
static bool _is_pure(woort_IRv2OpKind kind)
{
    switch (kind)
    {
    case WOORT_IRV2_OP_ADD:
    case WOORT_IRV2_OP_SUB:
    case WOORT_IRV2_OP_MUL:
    case WOORT_IRV2_OP_NEG:
    case WOORT_IRV2_OP_CMP:
    case WOORT_IRV2_OP_AND:
    case WOORT_IRV2_OP_OR:
    case WOORT_IRV2_OP_NOT:
    case WOORT_IRV2_OP_CHECK:
        return true;

    default:
        return false;
    }
}

/*
 * 从后往前删掉结果没人用的指令；它们用过的操作数随之少一次使用。
 * SSA 模式下写变量的指令不产生代码（读取已经解析成了别名的数据流），也不发射；
 * 它们对操作数的使用在出 SSA 的规划之前已经一起去掉了（_forget_stores）。
 */
static bool _remove_dead(
    _woort_IRv2LowerFunc* L,
    woort_Vector* operands)
{
    const woort_IRv2Block* const b = L->m_block;
    const bool debug_variables = L->m_compiler->m_debug_variables;

    for (size_t i = woort_vector_size(&b->m_ops); i-- > 0;)
    {
        const woort_IRv2Op* const op = (const woort_IRv2Op*)woort_vector_at(&b->m_ops, i);

        if (op->m_kind == WOORT_IRV2_OP_STORE_VAR && !debug_variables)
        {
            L->m_op_state[i] = WOORT_IRV2_OP_STATE_DEAD;
            continue;
        }

        if (op->m_result == NULL || op->m_result->m_use_count != 0 || !_is_removable(op->m_kind))
            continue;

        L->m_op_state[i] = WOORT_IRV2_OP_STATE_DEAD;

        woort_vector_clear(operands);
        if (!_woort_IRv2_operands(op, WOORT_IRv2_TERM_NONE, operands))
            return false;

        for (size_t k = 0; k < woort_vector_size(operands); ++k)
        {
            const woort_IRv2Value* const root = *(const woort_IRv2Value* const*)woort_vector_at(operands, k);
            assert(root->m_use_count != 0);
            --((woort_IRv2Value*)root)->m_use_count;
        }
    }

    return true;
}

/* 融进 cast 的字段读取不再单独发射 */
static void _mark_fused_gets(_woort_IRv2LowerFunc* L)
{
    const woort_IRv2Block* const b = L->m_block;
    const woort_IRv2Op* const ops = (const woort_IRv2Op*)b->m_ops.m_data;

    for (size_t i = 0; i < woort_vector_size(&b->m_ops); ++i)
    {
        if (ops[i].m_kind != WOORT_IRV2_OP_CAST || L->m_op_state[i] != WOORT_IRV2_OP_STATE_NORMAL)
            continue;

        const woort_IRv2Op* const get = _fused_field_box(L, &ops[i]);
        if (get != NULL)
            L->m_op_state[get - ops] = WOORT_IRV2_OP_STATE_DEAD;
    }
}

/*
 * 调试变量模式：当前块里对每个变量的第一次写的位置（m_first_store），没有写则 UINT32_MAX。
 */
static void _scan_first_stores(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Block* b)
{
    (void)memset(L->m_first_store, 0xFF, L->m_f->m_variable_count * sizeof(uint32_t));

    for (size_t k = 0; k < woort_vector_size(&b->m_ops); ++k)
    {
        const woort_IRv2Op* const op = (const woort_IRv2Op*)woort_vector_at(&b->m_ops, k);
        if (op->m_kind == WOORT_IRV2_OP_STORE_VAR)
        {
            uint32_t* const first =
                &L->m_first_store[((const woort_IRv2Variable*)op->m_aux)->m_index];
            if (*first == UINT32_MAX)
                *first = (uint32_t)k;
        }
    }
}

/*
 * 调试变量模式下，当前块里直接读变量寄存器的读取 read 到哪条指令为止还是读取点的值：
 * 在本块里创建的读取是读取点之后的第一次写（m_index，没有写则 UINT32_MAX）；
 * 在别的块里创建的读取是本块里的第一次写——用途在写之前时读取直接读寄存器，
 * 推迟到写之后就是另一个值了。
 */
static uint32_t _read_limit(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Value* read)
{
    if (read->m_def_block == L->m_block)
        return read->m_index;

    return L->m_first_store[((const woort_IRv2Variable*)read->m_extra)->m_index];
}

/*
 * 调试变量模式下 op 可以推迟到哪儿：操作数里直接读变量寄存器的读取，寄存器里到 _read_limit
 * 为止还是读取点的值。其中最小的写进 *until。
 */
static bool _read_window(
    const _woort_IRv2LowerFunc* L,
    const woort_IRv2Op* op,
    uint32_t* until,
    woort_Vector* operands)
{
    woort_vector_clear(operands);
    if (!_woort_IRv2_operands(op, WOORT_IRv2_TERM_NONE, operands))
        return false;

    for (size_t k = 0; k < woort_vector_size(operands); ++k)
    {
        const woort_IRv2Value* const root =
            *(const woort_IRv2Value* const*)woort_vector_at(operands, k);

        /* 在读取点读出来的读取（设有 SNAPSHOT）读的是自己的寄存器，不受限 */
        if (root->m_kind == WOORT_IRv2_VALUE_VAR_REF &&
            (root->m_flags & WOORT_IRV2_VALUE_SNAPSHOT) == 0)
        {
            const uint32_t limit = _read_limit(L, root);
            if (limit < *until)
                *until = limit;
        }
    }

    return true;
}

/*
 * 决定哪些单用途的定义直接写进消费它的那条调用 / 构造的窗口槽（下沉）。
 * 放不进窗口的消费者（值太多，或者带运行期展开）走压栈路径，它的值不下沉。
 *
 * 能下沉的定义必须与消费者在同一个块里，结果只在这里使用。此外：
 *
 *   - 纯粹且不会陷入的指令随时可以推迟；
 *   - 读内存（全局读）与内层的调用 / 构造不能跨过写内存或陷入的指令，
 *     所以它们必须是自己之后、消费者之前最后一条这样的指令；
 *   - 内层的调用 / 构造自己也要占用读序靠前的窗口槽 [0, m)，
 *     而外层是从读序靠后的槽写起的，所以要求已经写好的槽都不在这个范围里。
 *     内层的结果是读完这些槽之后才写进目的槽的（调用在返回之后，构造的 MK*NP
 *     先读完元素再写目的地，见 doc/opcodes.md 的容器创建一节），
 *     所以目的槽自己可以落在 [0, m) 里。
 *   - 调试变量模式下，操作数直接读变量寄存器的定义不能推迟到本块里下一次写这个变量之后：
 *     读取的值是读取点的值，寄存器里只在那之后到下一次写之间还是它。
 */
static bool _mark_sinks(_woort_IRv2LowerFunc* L, woort_Vector* operands)
{
    const woort_IRv2Block* const b = L->m_block;
    const woort_IRv2Op* const ops = (const woort_IRv2Op*)b->m_ops.m_data;
    const uint32_t window = L->m_window;
    const bool debug_variables = L->m_compiler->m_debug_variables;

    for (size_t i = 0; i < woort_vector_size(&b->m_ops); ++i)
    {
        const woort_IRv2Op* const op = &ops[i];

        if (L->m_op_state[i] != WOORT_IRV2_OP_STATE_NORMAL ||
            !_woort_IRv2_is_consumer(op->m_kind) ||
            op->m_static_count == UINT32_MAX)
        {
            continue;
        }

        const size_t outer_base = L->m_item_base;
        const size_t outer_next = L->m_item_next;
        uint32_t static_before;
        const uint32_t count = _expand_items(L, op, &static_before);

        /* 放不进窗口的不下沉 */
        if (count == UINT32_MAX || count > window)
        {
            L->m_item_base = outer_base;
            L->m_item_next = outer_next;
            if (count == UINT32_MAX)
                return false;

            continue;
        }

        for (uint32_t pos = count; pos-- > 0;)
        {
            const _woort_IRv2Item* const item = _item(L, pos);
            if (item->m_from_spread)
                continue;

            const woort_IRv2Value* const root = _woort_IRv2_root(item->m_value);
            if (root->m_kind != WOORT_IRv2_VALUE_RESULT ||
                root->m_use_count != 1 ||
                root->m_cond_use_count != 0 ||
                root->m_def_block != b)
            {
                continue;
            }

            const uint32_t def = root->m_def_op;
            if (L->m_op_state[def] != WOORT_IRV2_OP_STATE_NORMAL)
                continue;

            const woort_IRv2OpKind kind = ops[def].m_kind;
            bool sink;

            /* 融合字段读取的 CAST 留在原位；ALOAD 也留在原位，必须先于后续的内存访问。 */
            if (_is_pure(kind))
            {
                sink = true;
            }
            else if (kind == WOORT_IRV2_OP_LOAD || _woort_IRv2_is_consumer(kind))
            {
                /* 没有屏障时 m_prev_effect 是 UINT32_MAX；内层调用自己是屏障，下标不大于它即可。 */
                sink = op->m_prev_effect == UINT32_MAX || op->m_prev_effect <= def;

                if (sink && _woort_IRv2_is_consumer(kind))
                {
                    /*
                     * 外层按读序从靠后的槽写起：这个值之前已经写好的是读序更大的槽，
                     * 它们不能落在内层占用的 [0, inner) 里。内层自己的目的槽（读序 index）
                     * 是它读完之后才写的，可以是它用过的槽。
                     */
                    const uint32_t index = _read_index(op->m_kind, pos, count);
                    const uint32_t inner = _consumer_count(&ops[def]);
                    sink = ops[def].m_static_count != UINT32_MAX &&
                        (inner > window || inner <= index + 1);
                }
            }
            else
            {
                sink = false;
            }

            /*
             * 调试变量模式：推迟到消费者处不能越过操作数里直接读变量寄存器的读取的有效范围，
             * 已经下沉进这条定义里的指令带进来的范围（m_op_limit）也一样；下沉之后范围带给消费者。
             */
            if (sink && debug_variables)
            {
                uint32_t until = L->m_op_limit[def];
                if (!_read_window(L, &ops[def], &until, operands))
                    return false;

                sink = (uint32_t)i < until;
                if (sink && until < L->m_op_limit[i])
                    L->m_op_limit[i] = until;
            }

            if (sink)
            {
                L->m_op_state[def] = WOORT_IRV2_OP_STATE_SUNK;
                ((woort_IRv2Value*)root)->m_flags |= WOORT_IRV2_VALUE_SUNK;
            }
        }

        L->m_item_base = outer_base;
        L->m_item_next = outer_next;
    }

    L->m_rest.m_position = UINT32_MAX;
    L->m_rest.m_spread = NULL;
    return true;
}
/* 块的第 n 条终结边（COND_BR 的两条按真、假的顺序） */
static const _woort_IRv2Edge* _terminator_edge(
    const _woort_IRv2LowerFunc* L,
    uint32_t n)
{
    const _woort_IRv2BlockInfo* const info = _woort_IRv2_info(L, L->m_block);

    for (size_t k = 0; k < woort_vector_size(&info->m_edges); ++k)
    {
        const _woort_IRv2Edge* const edge =
            (const _woort_IRv2Edge*)woort_vector_at(&info->m_edges, k);

        if (!edge->m_terminator)
            continue;

        if (n == 0)
            return edge;

        --n;
    }

    assert(false && "the terminator edge is missing");
    return NULL;
}
/*
 * cond_br 的条件是一个没有其它用途的整数比较时，比较融进条件跳转，不再生成布尔值。
 * 比较的两个操作数不能是目标块的参数：它们可能是边上搬运的目的地，而搬运在跳转之前执行。
 * 调试变量模式下，操作数直接读变量寄存器时，块里读取点之后不能再写这个变量：比较是在块尾算的。
 */
static void _mark_fused_cond(_woort_IRv2LowerFunc* L)
{
    const woort_IRv2Block* const b = L->m_block;

    L->m_fused = NULL;

    if (b->m_terminator != WOORT_IRv2_TERM_COND_BR || b->m_term.m_if_true == b->m_term.m_if_false)
        return;

    const woort_IRv2Value* const cond = _woort_IRv2_root(b->m_term.m_a);
    if (cond->m_kind != WOORT_IRv2_VALUE_RESULT ||
        cond->m_use_count != 1 ||
        cond->m_cond_use_count != 1 ||
        cond->m_def_block != b ||
        L->m_op_state[cond->m_def_op] != WOORT_IRV2_OP_STATE_NORMAL)
    {
        return;
    }

    /* 条件不一定来自比较：一次调用、一个 and / not 的结果也只在这里用一次 */
    const woort_IRv2Op* const cmp =
        (const woort_IRv2Op*)b->m_ops.m_data + cond->m_def_op;
    if (cmp->m_kind != WOORT_IRV2_OP_CMP)
        return;

    const woort_IRv2Type type = cmp->m_a->m_type;
    if (type != WOORT_IRv2_TYPE_INT && type != WOORT_IRv2_TYPE_HANDLE)
        return;

    for (uint32_t j = 0; j < 2; ++j)
    {
        const woort_IRv2Value* const operand =
            _woort_IRv2_root(j == 0 ? cmp->m_a : cmp->m_b);

        if (operand->m_kind == WOORT_IRv2_VALUE_BLOCK_PARAM &&
            (operand->m_def_block == b->m_term.m_if_true ||
             operand->m_def_block == b->m_term.m_if_false))
        {
            return;
        }

        /* 调试变量模式：比较是在块尾算的，块里读取点之后不能再写这个变量（_read_limit） */
        if (operand->m_kind == WOORT_IRv2_VALUE_VAR_REF &&
            (operand->m_flags & WOORT_IRV2_VALUE_SNAPSHOT) == 0 &&
            _read_limit(L, operand) != UINT32_MAX)
        {
            return;
        }
    }

    L->m_op_state[cond->m_def_op] = WOORT_IRV2_OP_STATE_DEAD;
    L->m_fused = cmp;
}

/* ========================================================================
 * 终结指令
 * ======================================================================== */

/* 目标不是下一个块时发跳转 */
static bool _jump(
    _woort_IRv2LowerFunc* L,
    woort_IRv2Block* target)
{
    if (target == L->m_next_block)
        return true;

    woort_IRLabel* const label = _woort_IRv2_label(L, target);
    return label != NULL && woort_IR_jmp(L->m_lir, label);
}

/* 比较跳转：a predicate b 时跳到 label */
static bool _cond_jump(
    const _woort_IRv2LowerFunc* L,
    woort_IRv2Predicate predicate,
    const woort_IRValue* a,
    const woort_IRValue* b,
    woort_IRLabel* label)
{
    woort_IRFunction* const lf = L->m_lir;

    switch (predicate)
    {
    case WOORT_IRv2_PRED_LT:
        return woort_IR_jcc_lt(lf, a, b, label);

    case WOORT_IRv2_PRED_LE:
        return woort_IR_jcc_le(lf, a, b, label);

    case WOORT_IRv2_PRED_GT:
        return woort_IR_jcc_gt(lf, a, b, label);

    case WOORT_IRv2_PRED_GE:
        return woort_IR_jcc_ge(lf, a, b, label);

    case WOORT_IRv2_PRED_EQ:
        return woort_IR_jcc_eq(lf, a, b, label);

    default:
        return woort_IR_jcc_ne(lf, a, b, label);
    }
}

/* 条件取反：真分支是下一个块时，改成条件为假才跳走 */
static woort_IRv2Predicate _inverse(woort_IRv2Predicate predicate)
{
    switch (predicate)
    {
    case WOORT_IRv2_PRED_LT:
        return WOORT_IRv2_PRED_GE;

    case WOORT_IRv2_PRED_LE:
        return WOORT_IRv2_PRED_GT;

    case WOORT_IRv2_PRED_GT:
        return WOORT_IRv2_PRED_LE;

    case WOORT_IRv2_PRED_GE:
        return WOORT_IRv2_PRED_LT;

    case WOORT_IRv2_PRED_EQ:
        return WOORT_IRv2_PRED_NE;

    default:
        return WOORT_IRv2_PRED_EQ;
    }
}

/* L->m_copies 里从 begin 起 count 条搬运里，有没有写寄存器 reg 的 */
static bool _copies_write(
    _woort_IRv2LowerFunc* L,
    size_t begin,
    size_t count,
    const woort_IRValue* reg)
{
    const _woort_IRv2Copy* const copies = (_woort_IRv2Copy*)L->m_copies.m_data + begin;

    for (size_t i = 0; i < count; ++i)
    {
        if (_lir(L, copies[i].m_param) == reg)
            return true;
    }

    return false;
}

/*
 * 一组搬运里与另一组完全相同的（同一个寄存器、同一个来源）是多余的，去掉，返回剩下的条数。
 * 条件跳转的两条边指向同一个块时，同一个参数在两条边上的实参常常相同：提前到分支之前的那条
 * 两条路都会执行，落在分支之后的那条就不用再发了。两个目标块里共用寄存器的参数（出 SSA 让
 * 互不干扰的参数共用寄存器）也是同一个寄存器。
 */
static size_t _drop_redundant(
    _woort_IRv2LowerFunc* L,
    size_t begin,
    size_t count,
    size_t other_begin,
    size_t other_count)
{
    _woort_IRv2Copy* const copies = (_woort_IRv2Copy*)L->m_copies.m_data;
    size_t kept = 0;

    for (size_t i = 0; i < count; ++i)
    {
        const woort_IRValue* const dst = _lir(L, copies[begin + i].m_param);
        bool same = false;
        for (size_t j = 0; j < other_count && !same; ++j)
        {
            const _woort_IRv2Copy* const other = &copies[other_begin + j];
            if (_lir(L, other->m_param) != dst)
                continue;

            if (other->m_src->m_kind == WOORT_IRv2_VALUE_CONST)
                same = copies[begin + i].m_src == other->m_src;
            else
                same = _lir(L, copies[begin + i].m_src) == _lir(L, other->m_src);
        }

        if (!same)
            copies[begin + kept++] = copies[begin + i];
    }

    return kept;
}

/*
 * 把一条边上的一组搬运（L->m_copies 里从 begin 起 count 条）提前到分支之前，对另一条边 other 是否安全。
 * 提前的搬运两条路都会执行：
 * - other 的目标块有同一个寄存器的参数（它自己接管这个寄存器）时，它在这条边上的实参要么就是
 *   现在写进去的值，要么它的搬运到分支之后真的会发（实参不在寄存器里）；「已经在寄存器里」
 *   省掉的那条搬运就错了；
 * - other 上别的参数的实参若是这个寄存器里的另一个值，分支之后的那条搬运读到的就是新写进去的值；
 * - 目标块不接管这个寄存器时，它的后面不能再读它：共用寄存器的别的块参数（比如循环头的）不被
 *   任何一个目标支配，支配关系看不出来。
 */
static bool _hoist_group(
    _woort_IRv2LowerFunc* L,
    const _woort_IRv2Edge* other,
    size_t begin,
    size_t count)
{
    const _woort_IRv2Copy* const copies = (_woort_IRv2Copy*)L->m_copies.m_data + begin;
    const woort_IRv2Block* const target = other->m_target;

    for (size_t i = 0; i < count; ++i)
    {
        const uint32_t kind = copies[i].m_param->m_live;
        const woort_IRValue* const reg = _lir(L, copies[i].m_param);
        const woort_IRv2Value* const value = _woort_IRv2_root(copies[i].m_src);
        bool owned = false;

        for (size_t k = 0; k < woort_vector_size(&target->m_params); ++k)
        {
            const woort_IRv2Value* const param =
                *(const woort_IRv2Value* const*)woort_vector_at(&target->m_params, k);
            if (param->m_use_count == 0)
                continue;

            const woort_IRv2Value* const arg = _woort_IRv2_edge_arg(other, (uint32_t)k);
            owned = owned || param->m_live == kind;

            if (_woort_IRv2_root(arg) != value && arg->m_kind != WOORT_IRv2_VALUE_CONST &&
                _lir(L, arg) == reg)
            {
                return false;
            }
        }

        if (!owned && _woort_IRv2_live_in(L, target, copies[i].m_param))
            return false;
    }

    return true;
}

/*
 * 两组搬运都提前时它们先后执行，两条路都会执行后面那组：后面这组里的一条若写了前面那组的目标
 * 自己接管的寄存器，那个块在前面那条边上期待的值必须就是现在写进去的值。
 */
static bool _same_expectation(
    _woort_IRv2LowerFunc* L,
    const _woort_IRv2Edge* first,
    const _woort_IRv2Copy* copy)
{
    const woort_IRv2Block* const target = first->m_target;

    for (size_t k = 0; k < woort_vector_size(&target->m_params); ++k)
    {
        const woort_IRv2Value* const param =
            *(const woort_IRv2Value* const*)woort_vector_at(&target->m_params, k);

        if (param->m_use_count != 0 && param->m_live == copy->m_param->m_live &&
            _woort_IRv2_root(_woort_IRv2_edge_arg(first, (uint32_t)k)) != _woort_IRv2_root(copy->m_src))
        {
            return false;
        }
    }

    return true;
}

/*
 * 条件跳转。
 *
 * 一条边上的搬运放在跳转之前（两条路都会执行）要满足 _hoist_group 的条件，并且另一条边不是回边。
 * 不能提前的边，搬运放进一个只为它单开的块，跳转直接跳进那个块：
 *
 *   - 两边都能提前：搬完再发一条（必要时取反的）条件跳转；
 *   - 只有一边能提前：另一边的搬运落在分支之后；
 *   - 都不能提前：两边各开一个块。
 */
static bool _emit_cond_br(_woort_IRv2LowerFunc* L, const woort_IRv2Block* b)
{
    woort_IRFunction* const lf = L->m_lir;
    const woort_IRv2Op* const term = &b->m_term;

    const _woort_IRv2Edge* const true_edge = _terminator_edge(L, 0);
    const _woort_IRv2Edge* const false_edge = _terminator_edge(L, 1);

    woort_IRv2Block* const if_true = true_edge->m_target;
    woort_IRv2Block* const if_false = false_edge->m_target;

    /* 两条边各要的搬运：先是真边上的，再是假边上的 */
    woort_vector_clear(&L->m_copies);
    if (!_collect_edge(L, true_edge))
        return false;

    const size_t true_count = woort_vector_size(&L->m_copies);
    if (!_collect_edge(L, false_edge))
        return false;

    const size_t false_count = woort_vector_size(&L->m_copies) - true_count;

    const _woort_IRv2Copy* const copies = (_woort_IRv2Copy*)L->m_copies.m_data;

    /*
     * 提前的搬运两条路都会执行：对另一条边要安全（_hoist_group）。另一条边是回边（它的目标支配本块）
     * 时不提前：那组搬运每轮迭代都要执行一遍，而它只有出循环的那条路要。回边的那组反而要提前，
     * 出循环那条路上与它相同的搬运就不用再发。
     */
    bool hoist_true = true_count != 0 && !_woort_IRv2_dominates(L, if_false, b) &&
        _hoist_group(L, false_edge, 0, true_count);
    bool hoist_false = false_count != 0 && !_woort_IRv2_dominates(L, if_true, b) &&
        _hoist_group(L, true_edge, true_count, false_count);

    /*
     * 两组都提前时它们先后执行：后面一组写的寄存器若是前面那组的目标自己接管的，那个块期待的值
     * 必须就是写进去的值（_same_expectation）；后面一组的来源也不能是前面一组的目的地——回边带着
     * 循环变量的新值、另一条边带着它的旧值出循环时就是这样。不满足的那一组（假边）不提前，落在分支之后。
     */
    if (hoist_true && hoist_false)
    {
        for (size_t i = true_count; i < woort_vector_size(&L->m_copies); ++i)
        {
            if (!_same_expectation(L, true_edge, &copies[i]))
            {
                hoist_false = false;
                break;
            }

            if (copies[i].m_src->m_kind == WOORT_IRv2_VALUE_CONST)
                continue;

            const woort_IRValue* const from = _lir(L, copies[i].m_src);
            if (from == NULL)
                return false;

            if (_copies_write(L, 0, true_count, from))
            {
                hoist_false = false;
                break;
            }
        }
    }

    const bool split_true = true_count != 0 && !hoist_true;
    const bool split_false = false_count != 0 && !hoist_false;

    /* 只有一组提前时，另一组（整个落在分支之后）里与它相同的搬运是多余的 */
    size_t split_count_true = true_count;
    size_t split_count_false = false_count;
    if (hoist_true && split_false)
        split_count_false = _drop_redundant(L, true_count, false_count, 0, true_count);
    else if (hoist_false && split_true)
        split_count_true = _drop_redundant(L, 0, true_count, true_count, false_count);

    /* 放在跳转之前的搬运：真边的在前半段，假边的在后半段 */
    const size_t hoisted_true = hoist_true ? true_count : 0;

    /* 两组都提前时先后执行：后面那组里与前面那组写同一个寄存器、取同一个来源的是多余的 */
    const size_t hoisted_false = !hoist_false ? 0 :
        hoist_true ? _drop_redundant(L, true_count, false_count, 0, true_count) : false_count;

    /* 条件：融进来的比较，或者一个寄存器 */
    const woort_IRv2Op* cmp = L->m_fused;
    const woort_IRValue* cmp_a = NULL;
    const woort_IRValue* cmp_b = NULL;
    const woort_IRValue* cond = NULL;

    if (cmp != NULL)
    {
        cmp_a = _lir(L, cmp->m_a);
        cmp_b = _lir(L, cmp->m_b);
        if (cmp_a == NULL || cmp_b == NULL)
            return false;

        /* 比较的操作数会被提前的搬运改写：先把比较算进寄存器 */
        if (_copies_write(L, 0, hoisted_true, cmp_a) ||
            _copies_write(L, true_count, hoisted_false, cmp_a) ||
            _copies_write(L, 0, hoisted_true, cmp_b) ||
            _copies_write(L, true_count, hoisted_false, cmp_b))
        {
            if (!_emit_def(L, cmp, NULL))
                return false;

            cmp = NULL;
        }
    }

    if (cmp == NULL)
    {
        cond = _lir(L, term->m_a);
        if (cond == NULL)
            return false;

        /* 条件自己会被提前的搬运改写：先存一份 */
        if (_copies_write(L, 0, hoisted_true, cond) ||
            _copies_write(L, true_count, hoisted_false, cond))
        {
            woort_IRValue* const tmp = woort_IRFunction_new_vreg(lf);
            if (tmp == NULL || !woort_IR_MOV(lf, tmp, cond))
                return false;

            cond = tmp;
        }
    }

    if (!_emit_copies(L, 0, hoisted_true) || !_emit_copies(L, true_count, hoisted_false))
        return false;

    /* 记下提前的搬运：紧跟着的块里它们已经做过（_emit_block） */
    L->m_hoisted_block = hoisted_true + hoisted_false == 0 ? NULL : b;
    if (L->m_hoisted_block != NULL)
    {
        woort_vector_clear(&L->m_hoisted_pairs);
        bool recorded = true;

        for (size_t i = 0; i < hoisted_true + hoisted_false && recorded; ++i)
        {
            /* 真边的搬运在前半段，假边的从 true_count 起 */
            const _woort_IRv2Copy* const copy = &copies[i < hoisted_true ? i : true_count + i - hoisted_true];
            recorded = woort_vector_push_back(&L->m_hoisted_pairs, 1, &copy->m_param) &&
                woort_vector_push_back(&L->m_hoisted_pairs, 1, &copy->m_src);
        }

        if (!recorded)
            return false;
    }

    if (cmp != NULL && !_set_srcloc(L, cmp->m_srcloc))
        return false;

    if (!split_true && !split_false)
    {
        /* 两条边都直接去目标；真目标是下一个块时，改成条件为假才跳走 */
        woort_IRv2Block* const away = if_true == L->m_next_block ? if_false : if_true;
        woort_IRLabel* const label = _woort_IRv2_label(L, away);
        if (label == NULL)
            return false;

        bool ok;
        if (cmp != NULL)
        {
            ok = _cond_jump(L, away == if_false ? _inverse(cmp->m_predicate) : cmp->m_predicate,
                cmp_a, cmp_b, label);
        }
        else
        {
            ok = away == if_false ? woort_IR_jccz(lf, cond, label) : woort_IR_jcc(lf, cond, label);
        }

        return ok && _jump(L, away == if_false ? if_true : if_false);
    }

    /* 跳转进真边的块（真边不用单开时就是它的目标） */
    woort_IRLabel* const label_true =
        split_true ? woort_IRFunction_new_label(lf) : _woort_IRv2_label(L, if_true);
    if (label_true == NULL)
        return false;

    const bool taken = cmp != NULL
        ? _cond_jump(L, cmp->m_predicate, cmp_a, cmp_b, label_true)
        : woort_IR_jcc(lf, cond, label_true);

    /* 落下来的是假边：它的搬运就放在这里 */
    if (!taken || (split_false && !_emit_copies(L, true_count, split_count_false)))
        return false;

    if (!split_true)
        return _jump(L, if_false);

    /* 真边的块紧跟在后面，假边得显式跳走 */
    woort_IRLabel* const label_false = _woort_IRv2_label(L, if_false);
    if (label_false == NULL || !woort_IR_jmp(lf, label_false) || !woort_IR_bind(lf, label_true))
        return false;

    return _emit_copies(L, 0, split_count_true) && _jump(L, if_true);
}

static bool _emit_terminator(_woort_IRv2LowerFunc* L, const woort_IRv2Block* b)
{
    woort_IRFunction* const lf = L->m_lir;

    if (!_set_srcloc(L, b->m_term.m_srcloc))
        return false;

    switch (b->m_terminator)
    {
    case WOORT_IRv2_TERM_RET:
    {
        if (b->m_term.m_a == NULL)
            return woort_IR_ret_void(lf);

        const woort_IRValue* const value = _lir(L, b->m_term.m_a);
        return value != NULL && woort_IR_ret(lf, value);
    }

    case WOORT_IRv2_TERM_BR:
    {
        const _woort_IRv2Edge* const edge = _terminator_edge(L, 0);

        woort_vector_clear(&L->m_copies);
        return _collect_edge(L, edge) && _emit_copies(L, 0, woort_vector_size(&L->m_copies)) && _jump(L, edge->m_target);
    }

    default:
        assert(b->m_terminator == WOORT_IRv2_TERM_COND_BR);
        return _emit_cond_br(L, b);
    }
}

/* ========================================================================
 * 块的发射
 * ======================================================================== */

/*
 * 本块只从前驱 from 的终结指令进来，自己所有的出边也都在块末：
 * 进来之后、出去之前，路上没有别的边上的搬运。
 */
static bool _straight_after(
    const _woort_IRv2LowerFunc* L,
    const _woort_IRv2BlockInfo* info,
    const woort_IRv2Block* from)
{
    if (info->m_pred_count != 1)
        return false;

    const _woort_IRv2PredRef* const pred =
        (const _woort_IRv2PredRef*)woort_vector_at(&info->m_preds, 0);
    const _woort_IRv2BlockInfo* const pred_info = _woort_IRv2_info(L, from);
    const _woort_IRv2Edge* const in =
        (const _woort_IRv2Edge*)woort_vector_at(&pred_info->m_edges, pred->m_edge);

    if (pred->m_block != from->m_index || in->m_position != UINT32_MAX)
        return false;

    for (size_t k = 0; k < woort_vector_size(&info->m_edges); ++k)
    {
        if (((const _woort_IRv2Edge*)woort_vector_at(&info->m_edges, k))->m_position != UINT32_MAX)
            return false;
    }

    return true;
}

/*
 * 调试变量模式：读取位置在 position 之前的变量读取先从变量的寄存器里读出来（_plan_debug_reads）。
 * 它们的某个用途之前寄存器会被改写，不能等到使用时再读。
 */
static bool _emit_snapshots(
    _woort_IRv2LowerFunc* L,
    uint32_t position)
{
    const woort_Vector* const snapshots = &_woort_IRv2_info(L, L->m_block)->m_snapshots;

    for (; L->m_snapshot_next < woort_vector_size(snapshots); ++L->m_snapshot_next)
    {
        const woort_IRv2Value* const read =
            *(const woort_IRv2Value* const*)woort_vector_at(snapshots, L->m_snapshot_next);

        /* 读取位置在后面的，轮到它再读 */
        if (read->m_def_op > position)
            break;

        /* 用途都删掉了的读取不用读 */
        if (read->m_use_count != 0 &&
            !woort_IR_MOV(L->m_lir, read->m_lir, ((const woort_IRv2Variable*)read->m_extra)->m_home))
        {
            return false;
        }
    }

    return true;
}

/*
 * 发射一个块：先预处理，再按顺序发射指令（推迟的定义跳过），
 * 最后是终结指令与各条边上的搬运。
 */
WOORT_NODISCARD bool _woort_IRv2_emit_block(
    _woort_IRv2LowerFunc* L,
    woort_IRv2Block* b)
{
    const size_t count = woort_vector_size(&b->m_ops);
    const bool debug_variables = L->m_compiler->m_debug_variables;

    L->m_block = b;
    L->m_fused = NULL;
    L->m_snapshot_next = 0;

    /* 调试模式：本块里对每个变量的第一次写（_read_limit） */
    if (debug_variables && L->m_f->m_variable_count != 0)
        _scan_first_stores(L, b);

    /*
     * 上一个发射的块以条件跳转结尾、把一些搬运提前到了分支之前：两条路都做过它们。
     * 本块只从它进来、没有参数（进来时没有搬运）、出边也都在块末（中间没有搬运）时，
     * 这些搬运在本块里仍然有效。能改写参数寄存器的只有直接写进它的定义，而那样的定义
     * 是本块末尾这个变量的值，边上搬的就是它、不是原来那个实参了。
     */
    L->m_hoisted = NULL;
    L->m_hoisted_count = 0;

    if (L->m_hoisted_block != NULL && L->m_hoisted_block == L->m_emitted &&
        woort_vector_size(&b->m_params) == 0 && _straight_after(L, _woort_IRv2_info(L, b), L->m_hoisted_block))
    {
        L->m_hoisted = (const woort_IRv2Value* const*)L->m_hoisted_pairs.m_data;
        L->m_hoisted_count = woort_vector_size(&L->m_hoisted_pairs);
    }

    if (count > L->m_op_capacity)
    {
        _woort_IRv2OpState* const states =
            (_woort_IRv2OpState*)realloc(L->m_op_state, count * sizeof(_woort_IRv2OpState));
        if (states == NULL)
            return false;

        L->m_op_state = states;

        if (debug_variables)
        {
            uint32_t* const limits =
                (uint32_t*)realloc(L->m_op_limit, count * sizeof(uint32_t));
            if (limits == NULL)
                return false;

            L->m_op_limit = limits;
        }

        L->m_op_capacity = count;
    }

    woort_Vector operands;
    woort_vector_init(&operands, sizeof(const woort_IRv2Value*));

    bool ok = false;

    do
    {
        if (count != 0)
            memset(L->m_op_state, WOORT_IRV2_OP_STATE_NORMAL, count * sizeof(_woort_IRv2OpState));

        /* 调试变量模式：每条指令起初可以推迟到本块任何位置（UINT32_MAX） */
        if (debug_variables && count != 0)
            (void)memset(L->m_op_limit, 0xFF, count * sizeof(uint32_t));

        if (!_remove_dead(L, &operands))
            break;

        _mark_fused_gets(L);

        if (!_mark_sinks(L, &operands))
            break;

        _mark_fused_cond(L);

        if (b->m_lir_label != NULL && !woort_IR_bind(L->m_lir, b->m_lir_label))
            break;

        bool emitted = true;
        for (size_t i = 0; i < count && emitted; ++i)
        {
            /* 调试变量模式：读取位置在这条指令之前的变量读取先读出来 */
            emitted = _emit_snapshots(L, (uint32_t)i);

            if (!emitted || L->m_op_state[i] != WOORT_IRV2_OP_STATE_NORMAL)
                continue;

            const woort_IRv2Op* const op = (const woort_IRv2Op*)woort_vector_at(&b->m_ops, i);

            /* 规划成直接写进目标块参数寄存器的定义（_plan_direct）：目的地是那个参数的寄存器 */
            woort_IRValue* into = NULL;
            if (op->m_result != NULL && (op->m_result->m_flags & WOORT_IRV2_VALUE_DIRECT) != 0)
            {
                into = _lir(L, (const woort_IRv2Value*)op->m_result->m_extra);
                if (into == NULL)
                {
                    emitted = false;
                    break;
                }

                op->m_result->m_flags |= WOORT_IRV2_VALUE_HAS_LIR;
                op->m_result->m_lir = into;
            }

            emitted = _emit_def(L, op, into);
        }

        if (!emitted || !_emit_snapshots(L, (uint32_t)count) || !_emit_terminator(L, b))
            break;

        ok = _set_srcloc(L, WOORT_SRCLOC_INVALID_INDEX);
    } while (0);

    if (ok)
        L->m_emitted = b;

    woort_vector_deinit(&operands);
    return ok;
}
