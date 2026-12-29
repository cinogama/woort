/*
 * woort_irv2_emit.c
 *
 * IRv2 的发射（下降核心）：把一个块里的指令与终结指令写成 LIR。
 *
 *   - 每个块先把注记清好，跑这一块的插槽（删除没人用的结果、字段读取装箱融合、下沉、分支融合……，
 *     见 woort_irv2_pipeline.c），然后只读插槽写下的注记：指令的发射状态与标志、融进终结指令的比较、
 *     搬运提前的去向。插槽关闭时注记是空的，按朴素路径发射；
 *   - 调用与构造把值写进操作数窗口（见 doc/irv2.md），带运行期展开的走压栈路径；
 *   - 终结指令在各条边上把实参搬进目标块的参数寄存器；条件跳转的两条边各要的搬运先收好，
 *     放在跳转之前还是单开的块里由搬运提前的插槽决定。
 *
 * 发射核心只经 _woort_IRv2_run_slots 调用插槽，自己不判断哪条指令可以省、可以融合。
 */
#include "woort.h"

#include "woort_irv2.h"
#include "woort_irv2_core.h"
#include "woort_irv2_lower.h"
#include "woort_irv2_pipeline.h"

#include <stdlib.h>
#include <string.h>
#include <assert.h>

/* ========================================================================
 * 值、常量、源码位置、槽
 * ======================================================================== */

/*
 * 值 lowered 下来是哪个常量：常量是它自己；不会被读到的值是 nil 常量——它的内容是零字，
 * 这里是 lowering 里唯一利用「nil 存的是零」的地方。不是常量时返回 NULL。
 */
WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* _woort_IRv2_as_constant(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Value* root)
{
    if (root->m_kind == WOORT_IRv2_VALUE_CONST)
        return root;

    if (root->m_kind == WOORT_IRv2_VALUE_NEVER_READ)
        return woort_IRv2_const_nil(L->m_compiler);

    return NULL;
}

/*
 * 值对应的 LIR 值：指令的结果在这里第一次拿到寄存器。
 * 常量在整个编译器里共享，不能把寄存器记在值上（那是别的函数的）：
 * LIR 的 fetch_const 自己按函数去重。
 */
WOORT_NODISCARD /* OPTIONAL */ woort_IRValue* _woort_IRv2_lir(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Value* v)
{
    woort_IRv2Value* const val = (woort_IRv2Value*)v;

    const woort_IRv2Value* const constant = _woort_IRv2_as_constant(L, val);
    if (constant != NULL)
    {
        assert(constant->m_index != UINT32_MAX);
        return (woort_IRValue*)woort_IRFunction_fetch_const(L->m_lir, constant->m_index);
    }

    if ((val->m_flags & WOORT_IRV2_VALUE_HAS_LIR) != 0)
        return val->m_lir;

    /* 下沉的结果只由消费它的那条指令写进窗口槽，不能当寄存器用 */
    assert((val->m_flags & WOORT_IRV2_VALUE_SUNK) == 0);

    woort_IRValue* lir = NULL;
    switch (val->m_kind)
    {
    case WOORT_IRv2_VALUE_PARAM:
        lir = woort_IRFunction_get_argument(L->m_lir, val->m_index + L->m_variadic_shift);
        break;

    case WOORT_IRv2_VALUE_CAPTURE:
        lir = woort_IRFunction_get_captured(L->m_lir, val->m_index);
        break;

    case WOORT_IRv2_VALUE_BLOCK_PARAM:
    case WOORT_IRv2_VALUE_RESULT:
        lir = woort_IRFunction_new_vreg(L->m_lir);
        break;

    case WOORT_IRv2_VALUE_VAR_REF:
    {
        /* 调试模式：直接读变量独占的寄存器（在读取点读出来的读取设有 SNAPSHOT，上面已经返回） */
        woort_IRv2Variable* const var = (woort_IRv2Variable*)val->m_extra;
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

    val->m_flags |= WOORT_IRV2_VALUE_HAS_LIR;
    val->m_lir = lir;
    return lir;
}

/* INT / REAL 常量的寄存器：下标、计数、与零比较 */
WOORT_NODISCARD static /* OPTIONAL */ woort_IRValue* _int_lir(
    const woort_IRv2LowerFunc_t* L,
    woort_Int value)
{
    const woort_IRv2Value* const constant = woort_IRv2_const_int(L->m_compiler, value);
    return constant != NULL ? _woort_IRv2_lir(L, constant) : NULL;
}

WOORT_NODISCARD static /* OPTIONAL */ woort_IRValue* _real_lir(
    const woort_IRv2LowerFunc_t* L,
    woort_Real value)
{
    const woort_IRv2Value* const constant = woort_IRv2_const_real(L->m_compiler, value);
    return constant != NULL ? _woort_IRv2_lir(L, constant) : NULL;
}

/*
 * 把 LIR 的源码位置切到 index；WOORT_SRCLOC_INVALID_INDEX 表示不带源码位置。
 * 调试等级不到 LOCATIONS 时源码位置不进 CodeEnv：一律当作不带，IRv2 这边的指令照旧带着自己的位置。
 */
WOORT_NODISCARD static bool _set_srcloc(
    woort_IRv2LowerFunc_t* L,
    uint32_t index)
{
    if (L->m_compiler->m_debug_level < WOORT_IRv2_DEBUG_LOCATIONS)
        index = WOORT_SRCLOC_INVALID_INDEX;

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
        (const woort_SourceLocation*)_woort_vector_at(&L->m_f->m_source_locations, index);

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
WOORT_NODISCARD static /* OPTIONAL */ woort_IRValue* _slot(
    woort_IRv2LowerFunc_t* L,
    uint32_t index)
{
    return _woort_IRFunction_new_slot(L->m_lir, index);
}

/* IRv2 类型在 VM 指令的 T8 里的编码（装箱、拆箱、字符串转换） */
WOORT_NODISCARD static uint8_t _t8(woort_IRv2Type type)
{
    switch (type)
    {
    case WOORT_IRv2_TYPE_INT:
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
WOORT_NODISCARD const woort_IRv2Item_t* _woort_IRv2_item(
    const woort_IRv2LowerFunc_t* L,
    uint32_t pos)
{
    return (woort_IRv2Item_t*)L->m_items.m_data + L->m_item_base + pos;
}

WOORT_NODISCARD static bool _reserve_items(
    woort_IRv2LowerFunc_t* L,
    size_t count)
{
    return _woort_vector_reserve(&L->m_items, count);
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
WOORT_NODISCARD uint32_t _woort_IRv2_expand_items(
    woort_IRv2LowerFunc_t* L,
    const woort_IRv2Op_t* op,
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
        woort_IRv2Item_t* item = (woort_IRv2Item_t*)L->m_items.m_data + base + count;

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

        woort_IRv2Item_t* const first = (woort_IRv2Item_t*)L->m_items.m_data + base;
        first->m_from_spread = false;
        first->m_value = constant;
    }

    L->m_item_base = base;
    L->m_item_next = base + count;
    return count;
}

/* 值列表里第 pos 个值落在哪个读序槽（0 最靠近 sp） */
WOORT_NODISCARD uint32_t _woort_IRv2_read_index(
    woort_IRv2OpKind_t kind,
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
        /* mk_vec / mk_struct / mk_closure：第一个值最靠近 sp */
        return count - 1 - pos;
    }
}

/* 读序槽 index 上是值列表里的第几个值（_read_index 的逆） */
WOORT_NODISCARD static uint32_t _pos_of_index(
    woort_IRv2OpKind_t kind,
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
WOORT_NODISCARD uint32_t _woort_IRv2_consumer_count(const woort_IRv2Op_t* op)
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
 * 整数除法与取余之前的检查。除法检查省略的插槽认定这条指令的除数是 0 和 -1 以外的常量时
 * （_WOORT_IRV2_OP_NO_DIV_CHECK）不用检查；此外始终发出正确的形式：
 *   - 除数是常量 0：按立即数检查（CHKDIVIR）；
 *   - 除数是常量 -1：只查左操作数会不会溢出（CHKDIVIL）；
 *   - 其余：左操作数与除数都查（CHKDIVILR）。
 */
WOORT_NODISCARD static bool _emit_div_check(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Op_t* op,
    const woort_IRValue* divisor)
{
    const size_t index = (size_t)(op - (const woort_IRv2Op_t*)L->m_block->m_ops.m_data);
    if ((L->m_op_flags[index] & _WOORT_IRV2_OP_NO_DIV_CHECK) != 0)
        return true;

    const woort_IRv2Value* const constant = _woort_IRv2_as_constant(L, op->m_b);
    if (constant == NULL)
        return woort_IR_CHKDIVILR(L->m_lir, _woort_IRv2_lir(L, op->m_a), divisor);

    const woort_Int value = _woort_IRv2_constant_at(L->m_compiler, constant->m_index)->m_int;
    if (value == 0)
        return woort_IR_CHKDIVIR(L->m_lir, divisor);

    return woort_IR_CHKDIVIL(L->m_lir, _woort_IRv2_lir(L, op->m_a));
}

/* 容器的长度与判空（内部指令 LEN / EMPTY）：由内置调用替换插槽产生，按容器的类型选指令 */
WOORT_NODISCARD static bool _emit_len(
    const woort_IRv2LowerFunc_t* L,
    woort_IRValue* dst,
    const woort_IRv2Op_t* op)
{
    woort_IRFunction* const lf = L->m_lir;
    const bool empty = op->m_kind == WOORT_IRV2_OP_EMPTY;

    woort_IRValue* const src = _woort_IRv2_lir(L, op->m_a);
    if (src == NULL)
        return false;

    switch (op->m_a->m_type)
    {
    case WOORT_IRv2_TYPE_VEC:
        return empty ? woort_IR_VECEMPTY(lf, dst, src) : woort_IR_VECLEN(lf, dst, src);

    case WOORT_IRv2_TYPE_MAP:
        return empty ? woort_IR_MAPEMPTY(lf, dst, src) : woort_IR_MAPLEN(lf, dst, src);

    default:
        assert(!empty && op->m_a->m_type == WOORT_IRv2_TYPE_STRING);
        return woort_IR_STRLEN(lf, dst, src);
    }
}

WOORT_NODISCARD static bool _emit_get(
    const woort_IRv2LowerFunc_t* L,
    woort_IRValue* dst,
    const woort_IRv2Op_t* op)
{
    woort_IRFunction* const lf = L->m_lir;
    const woort_IRv2Type container_type = op->m_a->m_type;
    const bool unbox = _woort_IRv2_type_needs_boxing(op->m_result->m_type);

    woort_IRValue* const container = _woort_IRv2_lir(L, op->m_a);
    if (container == NULL)
        return false;

    switch (container_type)
    {
    case WOORT_IRv2_TYPE_VEC:
    {
        woort_IRValue* const index = _woort_IRv2_lir(L, op->m_b);
        if (index == NULL)
            return false;

        return unbox
            ? woort_IR_LDIDVEC(lf, dst, container, index)
            : woort_IR_LDIDVECX(lf, dst, container, index);
    }

    case WOORT_IRv2_TYPE_MAP:
    {
        /* 字母按键类型选；末尾的 X 表示直接复制存储位，不拆箱。 */
        woort_IRValue* const key = _woort_IRv2_lir(L, op->m_b);
        if (key == NULL)
            return false;

        switch (op->m_b->m_type)
        {
        case WOORT_IRv2_TYPE_INT:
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
        woort_IRValue* const index = _woort_IRv2_lir(L, op->m_b);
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

/* 值放进向量：按值的类型选 STIDVEC 的变体，INT、REAL、BOOL 各按自己的装箱写入 */
WOORT_NODISCARD static bool _stid_vec(
    woort_IRFunction* lf,
    const woort_IRValue* container,
    const woort_IRValue* index,
    const woort_IRValue* value,
    woort_IRv2Type type)
{
    switch (type)
    {
    case WOORT_IRv2_TYPE_INT:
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
WOORT_NODISCARD static bool _stid_map(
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

WOORT_NODISCARD static bool _emit_set(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Op_t* op,
    bool insert)
{
    woort_IRFunction* const lf = L->m_lir;

    woort_IRValue* const container = _woort_IRv2_lir(L, op->m_a);

    /* 结构体没有下标值：字段号是指令里的立即数 */
    /* OPTIONAL */ woort_IRValue* const index = op->m_b != NULL ? _woort_IRv2_lir(L, op->m_b) : NULL;
    woort_IRValue* const value = _woort_IRv2_lir(L, op->m_c);
    if (container == NULL || (op->m_b != NULL && index == NULL) || value == NULL)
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

        return woort_IR_STIDSTRUCT(lf, container, op->m_immediate, value);
    }
    }
}

WOORT_NODISCARD static bool _emit_def_inner(
    woort_IRv2LowerFunc_t* L,
    const woort_IRv2Op_t* op,
    /* OPTIONAL */ woort_IRValue* into);

/*
 * 发射一条产生结果的指令，返回它写的 LIR 值。
 * 这个函数要出变量位置表时，给表记一笔：刚发射的这一段里哪条指令写进了目的地（见 woort_irv2_debugloc.c）。
 */
WOORT_NODISCARD static bool _emit_def(
    woort_IRv2LowerFunc_t* L,
    const woort_IRv2Op_t* op,
    /* OPTIONAL */ woort_IRValue* into)
{
    if (L->m_debug == NULL)
        return _emit_def_inner(L, op, into);

    const size_t begin = _woort_vector_size(&L->m_lir->m_instructions);
    if (!_emit_def_inner(L, op, into))
        return false;

    _woort_IRv2_debug_def(L, op, into, begin);
    return true;
}

WOORT_NODISCARD static bool _can_reuse_lir(const woort_IRv2Value* v)
{
    if ((v->m_flags & WOORT_IRV2_VALUE_SUNK) != 0)
        return false;

    switch (v->m_kind)
    {
    case WOORT_IRv2_VALUE_CONST:
    case WOORT_IRv2_VALUE_PARAM:
    case WOORT_IRv2_VALUE_CAPTURE:
    case WOORT_IRv2_VALUE_NEVER_READ:
        return true;

    case WOORT_IRv2_VALUE_RESULT:
        return (v->m_flags & WOORT_IRV2_VALUE_DIRECT) == 0;

    case WOORT_IRv2_VALUE_VAR_REF:
        return (v->m_flags & WOORT_IRV2_VALUE_SNAPSHOT) != 0;

    default:
        return false;
    }
}

WOORT_NODISCARD static bool _emit_copy_into(
    woort_IRv2LowerFunc_t* L,
    woort_IRValue* dst,
    const woort_IRv2Value* src_val)
{
    woort_IRFunction* const lf = L->m_lir;

    const woort_IRv2Value* const constant = _woort_IRv2_as_constant(L, src_val);
    if (constant != NULL)
        return _woort_IR_LOADCONST(lf, dst, constant->m_index);

    if ((src_val->m_flags & WOORT_IRV2_VALUE_SUNK) != 0)
    {
        const woort_IRv2Op_t* const def =
            (const woort_IRv2Op_t*)L->m_block->m_ops.m_data + src_val->m_def_op;
        return _emit_def(L, def, dst);
    }

    const woort_IRValue* const src = _woort_IRv2_lir(L, src_val);
    if (src == NULL)
        return false;

    if (src == dst)
        return true;

    return woort_IR_MOV(lf, dst, src);
}

WOORT_NODISCARD static bool _emit_cast(
    woort_IRv2LowerFunc_t* L,
    woort_IRValue* dst,
    const woort_IRv2Op_t* op)
{
    woort_IRFunction* const lf = L->m_lir;

    /*
     * 结构体字段读取加装箱，合成一条指令：字段读取装箱融合的插槽给融进来的那条读取写了注记
     * （它不再单独发射）。装箱的种类看字段自己的类型。
     */
    const woort_IRv2Op_t* get = NULL;

    if (op->m_type == WOORT_IRv2_TYPE_DYN)
    {
        const woort_IRv2Value* const field = op->m_a;
        if (field->m_kind == WOORT_IRv2_VALUE_RESULT && field->m_def_block == L->m_block &&
            (L->m_op_flags[field->m_def_op] & _WOORT_IRV2_OP_BOXED_GET) != 0)
        {
            get = (const woort_IRv2Op_t*)_woort_vector_at(&L->m_block->m_ops, field->m_def_op);
        }
    }

    if (get != NULL)
    {
        woort_IRValue* const structure = _woort_IRv2_lir(L, get->m_a);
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

    if (_woort_IRv2_cast_is_free(op->m_a->m_type, op->m_type))
        return _emit_copy_into(L, dst, op->m_a);

    woort_IRValue* const src = _woort_IRv2_lir(L, op->m_a);
    if (src == NULL)
        return false;

    const woort_IRv2Type from = op->m_a->m_type;
    const woort_IRv2Type to = op->m_type;

    switch (to)
    {
    case WOORT_IRv2_TYPE_INT:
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

        if (from == WOORT_IRv2_TYPE_INT)
            return woort_IR_ITOS(lf, dst, src);

        if (from == WOORT_IRv2_TYPE_REAL)
            return woort_IR_RTOS(lf, dst, src);

        return woort_IR_CASTSFROM(lf, dst, _t8(from), src);

    case WOORT_IRv2_TYPE_DYN:
        /* 要装箱的只有 INT、BOOL 和 REAL，其余类型转 DYN 是自由的转换 */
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

/* 展开出来的一个元素 / 字段直接读进 dst */
WOORT_NODISCARD static bool _emit_spread_item(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Item_t* item,
    woort_IRValue* dst)
{
    woort_IRFunction* const lf = L->m_lir;

    woort_IRValue* const container = _woort_IRv2_lir(L, item->m_container);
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

    assert(false && "the spread field has no mode");
    return false;
}

/* 向量和 map 里放的都是装箱：INT、BOOL 与 REAL 的值要装箱；其它容器与调用原样 */
WOORT_NODISCARD static bool _needs_boxing(
    const woort_IRv2Op_t* op,
    woort_IRv2Type type)
{
    return (op->m_kind == WOORT_IRV2_OP_MKVEC || op->m_kind == WOORT_IRV2_OP_MKMAP) &&
        _woort_IRv2_type_needs_boxing(type);
}

/*
 * 把展开后第 pos 个值写进它的读序槽 read_index（按值在列表里声明出来的类型决定要不要装箱）：
 * 常量直接加载（装箱的元素加载按值自己的类型装箱后的常量），下沉的定义直接算进槽，
 * 寄存器里的值一条 MOV 或 BOXDYN 写进槽。
 */
WOORT_NODISCARD static bool _write_item(
    woort_IRv2LowerFunc_t* L,
    const woort_IRv2Op_t* op,
    uint32_t pos,
    uint32_t read_index)
{
    const woort_IRv2Item_t* const item = _woort_IRv2_item(L, pos);
    woort_IRFunction* const lf = L->m_lir;

    woort_IRValue* const slot = _slot(L, read_index);
    if (slot == NULL)
        return false;

    if (item->m_from_spread)
        return _emit_spread_item(L, item, slot);

    const woort_IRv2Value* const val = item->m_value;
    const woort_IRv2Type type = val->m_type;
    const bool box = _needs_boxing(op, type);

    if (val->m_kind == WOORT_IRv2_VALUE_CONST)
    {
        const woort_IRv2Value* const constant =
            box ? woort_IRv2_const_box(L->m_compiler, val) : val;
        return constant != NULL && _woort_IR_LOADCONST(lf, slot, constant->m_index);
    }

    if ((val->m_flags & WOORT_IRV2_VALUE_SUNK) != 0)
    {
        /* 定义推迟到这里，直接算进槽；要装箱的再就地装箱 */
        const woort_IRv2Op_t* const def =
            (const woort_IRv2Op_t*)L->m_block->m_ops.m_data + val->m_def_op;

        if (!_emit_def(L, def, slot))
            return false;

        if (!box)
        {
            /* 槽里的原值留给消费指令读 */
            _woort_IRv2_debug_sunk_use(L, val);
            return true;
        }

        if (!woort_IR_BOXDYN(lf, slot, _t8(type), slot))
            return false;

        /* 就地装箱之后槽里是装箱的值，原值到这条指令为止 */
        _woort_IRv2_debug_use(L, val);
        return true;
    }

    const woort_IRValue* const src = _woort_IRv2_lir(L, val);
    if (src == NULL)
        return false;

    return box ? woort_IR_BOXDYN(lf, slot, _t8(type), src) : woort_IR_MOV(lf, slot, src);
}

/* 压栈路径：把展开后第 pos 个值压栈（带栈检查）；要装箱的元素先装进一个临时寄存器 */
WOORT_NODISCARD static bool _push_item(
    woort_IRv2LowerFunc_t* L,
    const woort_IRv2Op_t* op,
    uint32_t pos)
{
    woort_IRFunction* const lf = L->m_lir;
    const woort_IRv2Item_t* const item = _woort_IRv2_item(L, pos);

    if (item->m_from_spread)
    {
        woort_IRValue* const tmp = woort_IRFunction_new_vreg(lf);
        return tmp != NULL && _emit_spread_item(L, item, tmp) && woort_IR_PUSHCHK(lf, tmp);
    }

    const woort_IRv2Value* const val = item->m_value;
    const woort_IRv2Type type = val->m_type;

    if (val->m_kind == WOORT_IRv2_VALUE_CONST)
    {
        const woort_IRv2Value* const constant =
            _needs_boxing(op, type) ? woort_IRv2_const_box(L->m_compiler, val) : val;

        woort_IRValue* const src = constant != NULL ? _woort_IRv2_lir(L, constant) : NULL;
        return src != NULL && woort_IR_PUSHCHK(lf, src);
    }

    woort_IRValue* const src = _woort_IRv2_lir(L, val);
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
WOORT_NODISCARD static bool _emit_push_path(
    woort_IRv2LowerFunc_t* L,
    const woort_IRv2Op_t* op,
    uint32_t count,
    uint32_t static_before,
    /* OPTIONAL */ woort_IRValue* dst)
{
    woort_IRFunction* const lf = L->m_lir;
    const woort_IRv2OpKind_t kind = op->m_kind;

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
            element_count->m_def_op = (uint32_t)((const woort_IRv2Op_t*)op - (const woort_IRv2Op_t*)L->m_block->m_ops.m_data);
        }

        woort_IRValue* const count_lir = _woort_IRv2_lir(L, element_count);
        woort_IRValue* const vector = _woort_IRv2_lir(L, spread->m_a);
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
            woort_IRValue* const callee = _woort_IRv2_lir(L, op->m_a);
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
        woort_IRValue* const callee = _woort_IRv2_lir(L, op->m_a);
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
WOORT_NODISCARD static bool _emit_consumer(
    woort_IRv2LowerFunc_t* L,
    const woort_IRv2Op_t* op,
    /* OPTIONAL */ woort_IRValue* into)
{
    woort_IRFunction* const lf = L->m_lir;
    const woort_IRv2OpKind_t kind = op->m_kind;
    const size_t outer_base = L->m_item_base;
    const size_t outer_next = L->m_item_next;
    const size_t sunk_base = L->m_debug != NULL ? _woort_vector_size(&L->m_debug->m_sunk_uses) : 0;
    bool ok = false;

    do
    {
        uint32_t static_before;
        const uint32_t count = _woort_IRv2_expand_items(L, op, &static_before);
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
            dst = _woort_IRv2_lir(L, op->m_result);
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
            woort_IRValue* const callee = _woort_IRv2_lir(L, op->m_a);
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

        /* 消费指令读了窗口槽里的下沉值 */
        if (ok)
            _woort_IRv2_debug_consumer(L, sunk_base);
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
 * 本块里已经做过「参数 := 实参」这条搬运（前驱的条件跳转提前到分支之前的，见搬运提前的插槽）。
 * 按值比，不按寄存器比：另一个值即使算进了同一个寄存器，也是后来的事，提前的那条搬运搬的不是它。
 */
WOORT_NODISCARD bool _woort_IRv2_hoisted(
    const woort_IRv2LowerFunc_t* L,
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
WOORT_NODISCARD static bool _collect_edge(
    woort_IRv2LowerFunc_t* L,
    const woort_IRv2Edge_t* edge)
{
    const woort_IRv2Block* const target = edge->m_target;

    for (size_t k = 0; k < _woort_vector_size(&target->m_params); ++k)
    {
        const woort_IRv2Value* const param =
            *(const woort_IRv2Value* const*)_woort_vector_at(&target->m_params, k);

        if (param->m_use_count == 0)
            continue;

        const woort_IRv2Value* const src = _woort_IRv2_edge_arg(edge, (uint32_t)k);

        woort_IRValue* const dst = _woort_IRv2_lir(L, param);
        if (dst == NULL)
            return false;

        /* 规划成直接写进参数寄存器的定义一定已经发射：链上的块排在前面 */
        assert((src->m_flags & WOORT_IRV2_VALUE_DIRECT) == 0 ||
            (src->m_flags & WOORT_IRV2_VALUE_HAS_LIR) != 0);

        /* 已经在参数的寄存器里：这条搬运省掉了，实参到块尾还会不会被读看块参数（_woort_IRv2_debug_edge_use） */
        if (src->m_kind != WOORT_IRv2_VALUE_CONST &&
            (src->m_kind != WOORT_IRv2_VALUE_RESULT || (src->m_flags & WOORT_IRV2_VALUE_HAS_LIR) != 0) &&
            _woort_IRv2_lir(L, src) == dst)
        {
            _woort_IRv2_debug_edge_use(L, src, param);
            continue;
        }

        /* 前驱提前到分支之前的搬运，本块里已经做过：那条 MOV 真读了实参，这里不用再记 */
        if (_woort_IRv2_hoisted(L, param, src))
            continue;

        const woort_IRv2Copy_t copy = { param, src, NULL, false };
        if (!_woort_vector_push_back(&L->m_copies, 1, &copy))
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
WOORT_NODISCARD static bool _emit_copies(
    const woort_IRv2LowerFunc_t* L,
    size_t begin,
    size_t count)
{
    woort_IRFunction* const lf = L->m_lir;

    woort_IRv2Copy_t* const copies = (woort_IRv2Copy_t*)L->m_copies.m_data + begin;
    size_t remaining = 0;

    /* 常量没有寄存器，到轮到它时直接加载进参数的寄存器 */
    for (size_t i = 0; i < count; ++i)
    {
        woort_IRv2Copy_t* const copy = &copies[i];
        copy->m_done = false;

        if (_woort_IRv2_as_constant(L, copy->m_src) != NULL)
        {
            ++remaining;
            continue;
        }

        copy->m_from = _woort_IRv2_lir(L, copy->m_src);
        if (copy->m_from == NULL)
            return false;

        /* 已经在参数的寄存器里 */
        copy->m_done = copy->m_from == _woort_IRv2_lir(L, copy->m_param);
        if (copy->m_done)
        {
            copy->m_from = NULL;
            _woort_IRv2_debug_edge_use(L, copy->m_src, copy->m_param);
        }
        else
        {
            ++remaining;
        }
    }

    while (remaining != 0)
    {
        size_t pick = count;

        /* 目的地不是任何一条待发搬运的来源 */
        for (size_t i = 0; i < count && pick == count; ++i)
        {
            if (copies[i].m_done)
                continue;

            woort_IRValue* const dst = _woort_IRv2_lir(L, copies[i].m_param);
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

        const woort_IRv2Copy_t* const copy = &copies[pick];

        bool ok;
        if (copy->m_from != NULL)
        {
            ok = woort_IR_MOV(lf, _woort_IRv2_lir(L, copy->m_param), copy->m_from);
        }
        else
        {
            const woort_IRv2Value* const constant = _woort_IRv2_as_constant(L, copy->m_src);
            assert(constant != NULL);
            ok = _woort_IR_LOADCONST(lf, _woort_IRv2_lir(L, copy->m_param), constant->m_index);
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
WOORT_NODISCARD static bool _emit_once(
    woort_IRv2LowerFunc_t* L,
    const woort_IRv2Op_t* op)
{
    const uint32_t index =
        (uint32_t)((const woort_IRv2Op_t*)op - (const woort_IRv2Op_t*)L->m_block->m_ops.m_data);
    woort_IRv2BlockInfo_t* const info = _woort_IRv2_info(L, L->m_block);
    woort_IRLabel* const label = _woort_IRv2_label(L, op->m_target);

    for (size_t k = 0; k < _woort_vector_size(&info->m_edges); ++k)
    {
        const woort_IRv2Edge_t* const edge =
            (const woort_IRv2Edge_t*)_woort_vector_at(&info->m_edges, k);

        if (edge->m_position != index)
            continue;

        woort_IRFunction* const lf = L->m_lir;
        const woort_IRStaticIndex flag = ((const woort_IRv2Global*)op->m_aux)->m_index;

        _woort_vector_clear(&L->m_copies);
        if (label == NULL || !_collect_edge(L, edge))
            return false;

        /*
         * 目标不支配本块时搬运直接放在 JIFINITED 之前，落下来的那条路接着读本块：
         * 本块里还要读、或者块末还活着的寄存器不能在这里改写。
         */
        bool before = _woort_vector_size(&L->m_copies) != 0 && !_woort_IRv2_dominates(L, op->m_target, L->m_block);
        for (size_t i = 0; before && i < _woort_vector_size(&L->m_copies); ++i)
        {
            before = !_woort_IRv2_live_in(L, L->m_block,
                ((woort_IRv2Copy_t*)L->m_copies.m_data)[i].m_param);
        }

        if (_woort_vector_size(&L->m_copies) == 0 || before)
        {
            return _emit_copies(L, 0, _woort_vector_size(&L->m_copies)) &&
                woort_IR_jifinited(lf, flag, label);
        }

        woort_IRLabel* const split = woort_IRFunction_new_label(lf);
        woort_IRLabel* const resume = woort_IRFunction_new_label(lf);

        return split != NULL && resume != NULL &&
            woort_IR_jifinited(lf, flag, split) &&
            woort_IR_jmp(lf, resume) &&
            woort_IR_bind(lf, split) &&
            _emit_copies(L, 0, _woort_vector_size(&L->m_copies)) &&
            woort_IR_jmp(lf, label) &&
            woort_IR_bind(lf, resume);
    }

    assert(false && "once: the edge is missing");
    return false;
}

/* ========================================================================
 * 一条指令的发射
 * ======================================================================== */

WOORT_NODISCARD static bool _emit_def_inner(
    woort_IRv2LowerFunc_t* L,
    const woort_IRv2Op_t* op,
    /* OPTIONAL */ woort_IRValue* into)
{
    woort_IRFunction* const lf = L->m_lir;

    if (!_set_srcloc(L, op->m_srcloc))
        return false;

    /*
     * COPY 与表示上免费的 CAST：在非直接写/非下沉路径上，只要源值的 LIR 值不可被覆写，
     * 直接让结果共享同一个 LIR 值，不分配寄存器、不发指令；否则回退到正常 MOV / 加载。
     */
    if (into == NULL &&
        (op->m_kind == WOORT_IRV2_OP_COPY ||
         (op->m_kind == WOORT_IRV2_OP_CAST && _woort_IRv2_cast_is_free(op->m_a->m_type, op->m_type))))
    {
        if (op->m_result->m_use_count == 0)
            return true;

        if (_can_reuse_lir(op->m_a))
        {
            woort_IRValue* const src = _woort_IRv2_lir(L, op->m_a);
            if (src == NULL)
                return false;

            op->m_result->m_flags |= WOORT_IRV2_VALUE_HAS_LIR;
            op->m_result->m_lir = src;
            return true;
        }
    }

    /*
     * 有结果的指令：目的地是指定的，或者是结果自己的寄存器（有人用时）。
     * 结果没人用的调用不需要目的地（不取返回值）；其余结果没人用却还留着的指令——会陷入的除法、
     * 索引读取、拆箱，删掉会丢掉 panic——算进一个没人读的寄存器。
     */
    if (op->m_result != NULL && into == NULL)
    {
        if (op->m_result->m_use_count != 0)
        {
            into = _woort_IRv2_lir(L, op->m_result);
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
    case WOORT_IRV2_OP_DEBUGTRAP:
        return woort_IR_debugtrap(lf);

    case WOORT_IRV2_OP_LOAD:
        return woort_IR_LOAD(lf, into, ((const woort_IRv2Global*)op->m_aux)->m_index);

    case WOORT_IRV2_OP_ALOAD:
        return woort_IR_ALOAD(lf, into, ((const woort_IRv2Global*)op->m_aux)->m_index);

    case WOORT_IRV2_OP_STORE:
    {
        const woort_IRValue* const src = _woort_IRv2_lir(L, op->m_a);
        return src != NULL && woort_IR_STORE(lf, ((const woort_IRv2Global*)op->m_aux)->m_index, src);
    }

    case WOORT_IRV2_OP_ASTORE:
    {
        const woort_IRValue* const src = _woort_IRv2_lir(L, op->m_a);
        return src != NULL && woort_IR_ASTORE(lf, ((const woort_IRv2Global*)op->m_aux)->m_index, src);
    }

    case WOORT_IRV2_OP_CAS:
    {
        /*
         * LIR 的 CAS 把槽原来的值写回 expected 的寄存器，IRv2 的结果是一个新值。
         * 先写目的地、后读 desired：直接写进块参数的寄存器时 desired 不能也在这个寄存器里，
         * _param_read_after 不为这样的 CAS 规划直接写。
         */
        const woort_IRValue* const src = _woort_IRv2_lir(L, op->m_a);
        const woort_IRValue* const desired = _woort_IRv2_lir(L, op->m_b);

        return src != NULL && desired != NULL &&
            woort_IR_MOV(lf, into, src) &&
            woort_IR_CAS(lf, ((const woort_IRv2Global*)op->m_aux)->m_index, into, desired);
    }

    case WOORT_IRV2_OP_MKPVALUE:
    {
        const woort_IRValue* const src = _woort_IRv2_lir(L, op->m_a);
        return src != NULL && woort_IR_MKPVALUE(lf, into, src);
    }

    case WOORT_IRV2_OP_LOADPVALUE:
    {
        const woort_IRValue* const src = _woort_IRv2_lir(L, op->m_a);
        return src != NULL && woort_IR_LOADPVALUE(lf, into, src);
    }

    case WOORT_IRV2_OP_STOREPVALUE:
    {
        const woort_IRValue* const ptr = _woort_IRv2_lir(L, op->m_a);
        const woort_IRValue* const src = _woort_IRv2_lir(L, op->m_b);
        return ptr != NULL && src != NULL && woort_IR_STOREPVALUE(lf, ptr, src);
    }

    case WOORT_IRV2_OP_ADD:
    case WOORT_IRV2_OP_SUB:
    case WOORT_IRV2_OP_MUL:
    case WOORT_IRV2_OP_DIV:
    case WOORT_IRV2_OP_MOD:
    {
        const woort_IRv2Type type = op->m_a->m_type;

        const woort_IRValue* const a = _woort_IRv2_lir(L, op->m_a);
        const woort_IRValue* const b = _woort_IRv2_lir(L, op->m_b);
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
        const woort_IRValue* const src = _woort_IRv2_lir(L, op->m_a);
        if (src == NULL)
            return false;

        return op->m_a->m_type == WOORT_IRv2_TYPE_REAL
            ? woort_IR_NEGR(lf, into, src)
            : woort_IR_NEGI(lf, into, src);
    }

    case WOORT_IRV2_OP_CMP:
    {
        const woort_IRv2Type type = op->m_a->m_type;

        const woort_IRValue* const a = _woort_IRv2_lir(L, op->m_a);
        const woort_IRValue* const b = _woort_IRv2_lir(L, op->m_b);
        if (a == NULL || b == NULL)
            return false;

        if (type == WOORT_IRv2_TYPE_REAL)
            return _CMP(lf, into, a, b, op->m_predicate, R);

        if (type == WOORT_IRv2_TYPE_STRING)
            return _CMP(lf, into, a, b, op->m_predicate, S);

        /* BOOL 只判等：比较栈槽本身（INT 走到这里也是整数比较） */
        return _CMP(lf, into, a, b, op->m_predicate, I);
    }

    case WOORT_IRV2_OP_AND:
    case WOORT_IRV2_OP_OR:
    {
        const woort_IRValue* const a = _woort_IRv2_lir(L, op->m_a);
        const woort_IRValue* const b = _woort_IRv2_lir(L, op->m_b);

        if (a == NULL || b == NULL)
            return false;

        return op->m_kind == WOORT_IRV2_OP_AND
            ? woort_IR_LAND(lf, into, a, b)
            : woort_IR_LOR(lf, into, a, b);
    }

    case WOORT_IRV2_OP_NOT:
    {
        const woort_IRValue* const src = _woort_IRv2_lir(L, op->m_a);
        return src != NULL && woort_IR_LNOT(lf, into, src);
    }

    case WOORT_IRV2_OP_COPY:
        return _emit_copy_into(L, into, op->m_a);

    case WOORT_IRV2_OP_CAST:
        return _emit_cast(L, into, op);

    case WOORT_IRV2_OP_UNBOX:
    {
        const woort_IRValue* const src = _woort_IRv2_lir(L, op->m_a);
        return src != NULL && woort_IR_UNBOXDYN(lf, into, _t8(op->m_type), src);
    }

    case WOORT_IRV2_OP_CHECK:
    {
        const woort_IRValue* const src = _woort_IRv2_lir(L, op->m_a);
        return src != NULL && woort_IR_CHECKDYN(lf, into, _t8(op->m_type), src);
    }

    case WOORT_IRV2_OP_ASSERT_TYPE:
    {
        const woort_IRValue* const src = _woort_IRv2_lir(L, op->m_a);
        return src != NULL && woort_IR_ASSERTDYN(lf, _t8(op->m_type), src);
    }

    case WOORT_IRV2_OP_GET:
        return _emit_get(L, into, op);

    case WOORT_IRV2_OP_LEN:
    case WOORT_IRV2_OP_EMPTY:
        return _emit_len(L, into, op);

    case WOORT_IRV2_OP_BIT_OR:
    case WOORT_IRV2_OP_BIT_AND:
    case WOORT_IRV2_OP_BIT_XOR:
    case WOORT_IRV2_OP_BIT_SHL:
    case WOORT_IRV2_OP_BIT_SHR:
    case WOORT_IRV2_OP_BIT_ASHR:
    {
        const woort_IRValue* const a = _woort_IRv2_lir(L, op->m_a);
        const woort_IRValue* const b = _woort_IRv2_lir(L, op->m_b);
        if (a == NULL || b == NULL)
            return false;

        switch (op->m_kind)
        {
        case WOORT_IRV2_OP_BIT_OR:
            return woort_IR_BITOR(lf, into, a, b);

        case WOORT_IRV2_OP_BIT_AND:
            return woort_IR_BITAND(lf, into, a, b);

        case WOORT_IRV2_OP_BIT_XOR:
            return woort_IR_BITXOR(lf, into, a, b);

        case WOORT_IRV2_OP_BIT_SHL:
            return woort_IR_BITSHL(lf, into, a, b);

        case WOORT_IRV2_OP_BIT_SHR:
            return woort_IR_BITSHR(lf, into, a, b);

        default:
            return woort_IR_BITASHR(lf, into, a, b);
        }
    }

    case WOORT_IRV2_OP_BIT_NOT:
    {
        const woort_IRValue* const src = _woort_IRv2_lir(L, op->m_a);
        return src != NULL && woort_IR_BITNOT(lf, into, src);
    }

    case WOORT_IRV2_OP_SET:
        return _emit_set(L, op, false);

    case WOORT_IRV2_OP_SET_OR_INSERT:
        return _emit_set(L, op, true);

    case WOORT_IRV2_OP_MKUNION:
    {
        const woort_IRValue* const src = _woort_IRv2_lir(L, op->m_a);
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
        const woort_IRValue* const message = _woort_IRv2_lir(L, op->m_a);
        return message != NULL && woort_IR_panic(lf, message);
    }

    default:
    {
        /* 写变量：只有调试模式会留下这条指令，写进变量独占的寄存器 */
        assert(op->m_kind == WOORT_IRV2_OP_STORE_VAR);

        const woort_IRValue* const src = _woort_IRv2_lir(L, op->m_a);
        const woort_IRv2Variable* const var = (const woort_IRv2Variable*)op->m_aux;

        return src != NULL && woort_IR_MOV(lf, var->m_home, src);
    }
    }
}

/* ========================================================================
 * 块的预处理
 * ======================================================================== */

/*
 * 调试变量模式：当前块里对每个变量的第一次写的位置（m_first_store），没有写则 UINT32_MAX。
 */
static void _scan_first_stores(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Block* b)
{
    (void)memset(L->m_first_store, 0xFF, L->m_f->m_variable_count * sizeof(uint32_t));

    for (size_t k = 0; k < _woort_vector_size(&b->m_ops); ++k)
    {
        const woort_IRv2Op_t* const op = (const woort_IRv2Op_t*)_woort_vector_at(&b->m_ops, k);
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
WOORT_NODISCARD uint32_t _woort_IRv2_read_limit(
    const woort_IRv2LowerFunc_t* L,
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
WOORT_NODISCARD bool _woort_IRv2_read_window(
    const woort_IRv2LowerFunc_t* L,
    const woort_IRv2Op_t* op,
    uint32_t* until,
    woort_Vector_t* operands)
{
    _woort_vector_clear(operands);
    if (!_woort_IRv2_operands(op, WOORT_IRv2_TERM_NONE, operands))
        return false;

    for (size_t k = 0; k < _woort_vector_size(operands); ++k)
    {
        const woort_IRv2Value* const root =
            *(const woort_IRv2Value* const*)_woort_vector_at(operands, k);

        /* 在读取点读出来的读取（设有 SNAPSHOT）读的是自己的寄存器，不受限 */
        if (root->m_kind == WOORT_IRv2_VALUE_VAR_REF &&
            (root->m_flags & WOORT_IRV2_VALUE_SNAPSHOT) == 0)
        {
            const uint32_t limit = _woort_IRv2_read_limit(L, root);
            if (limit < *until)
                *until = limit;
        }
    }

    return true;
}

/* 块的第 n 条终结边（COND_BR 的两条按真、假的顺序） */
WOORT_NODISCARD const woort_IRv2Edge_t* _woort_IRv2_terminator_edge(
    const woort_IRv2LowerFunc_t* L,
    uint32_t n)
{
    const woort_IRv2BlockInfo_t* const info = _woort_IRv2_info(L, L->m_block);

    for (size_t k = 0; k < _woort_vector_size(&info->m_edges); ++k)
    {
        const woort_IRv2Edge_t* const edge =
            (const woort_IRv2Edge_t*)_woort_vector_at(&info->m_edges, k);

        if (!edge->m_terminator)
            continue;

        if (n == 0)
            return edge;

        --n;
    }

    assert(false && "the terminator edge is missing");
    return NULL;
}
/* ========================================================================
 * 终结指令
 * ======================================================================== */

/* 目标不是下一个块时发跳转 */
WOORT_NODISCARD static bool _jump(
    woort_IRv2LowerFunc_t* L,
    woort_IRv2Block* target)
{
    if (target == L->m_next_block)
        return true;

    woort_IRLabel* const label = _woort_IRv2_label(L, target);
    return label != NULL && woort_IR_jmp(L->m_lir, label);
}

/* 比较跳转：a predicate b 时跳到 label */
WOORT_NODISCARD static bool _cond_jump(
    const woort_IRv2LowerFunc_t* L,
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
WOORT_NODISCARD static woort_IRv2Predicate _inverse(woort_IRv2Predicate predicate)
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
WOORT_NODISCARD bool _woort_IRv2_copies_write(
    woort_IRv2LowerFunc_t* L,
    size_t begin,
    size_t count,
    const woort_IRValue* reg)
{
    const woort_IRv2Copy_t* const copies = (woort_IRv2Copy_t*)L->m_copies.m_data + begin;

    for (size_t i = 0; i < count; ++i)
    {
        if (_woort_IRv2_lir(L, copies[i].m_param) == reg)
            return true;
    }

    return false;
}

/*
 * 条件跳转。
 *
 * 两条边各要的搬运收在 L->m_copies 里（先是真边上的，再是假边上的），去向在 L->m_cond 里
 * （搬运提前的插槽写的；插槽关闭时都不提前）：
 *
 *   - 提前的搬运放在跳转之前（两条路都会执行）；
 *   - 没有提前的边，搬运放进一个只为它单开的块，跳转直接跳进那个块。
 *
 * 所以：两边都能提前时，搬完再发一条（必要时取反的）条件跳转；只有一边能提前时，另一边的搬运
 * 落在分支之后；都不能提前时，两边各开一个块。
 */
WOORT_NODISCARD static bool _emit_cond_br(woort_IRv2LowerFunc_t* L, const woort_IRv2Block* b)
{
    woort_IRFunction* const lf = L->m_lir;
    const woort_IRv2Op_t* const term = &b->m_term;

    const woort_IRv2Edge_t* const true_edge = _woort_IRv2_terminator_edge(L, 0);
    const woort_IRv2Edge_t* const false_edge = _woort_IRv2_terminator_edge(L, 1);

    woort_IRv2Block* const if_true = true_edge->m_target;
    woort_IRv2Block* const if_false = false_edge->m_target;

    /* 两条边各要的搬运：先是真边上的，再是假边上的 */
    _woort_vector_clear(&L->m_copies);
    if (!_collect_edge(L, true_edge))
        return false;

    const size_t true_count = _woort_vector_size(&L->m_copies);
    if (!_collect_edge(L, false_edge))
        return false;

    const size_t false_count = _woort_vector_size(&L->m_copies) - true_count;

    const woort_IRv2Copy_t* const copies = (woort_IRv2Copy_t*)L->m_copies.m_data;

    /* 起初都不提前：有搬运的边各开一个块。搬运提前的插槽按需改写 */
    L->m_cond.m_true_count = true_count;
    L->m_cond.m_false_count = false_count;
    L->m_cond.m_hoist_true = false;
    L->m_cond.m_hoist_false = false;
    L->m_cond.m_split_true = true_count != 0;
    L->m_cond.m_split_false = false_count != 0;
    L->m_cond.m_hoisted_true = 0;
    L->m_cond.m_hoisted_false = 0;
    L->m_cond.m_split_count_true = true_count;
    L->m_cond.m_split_count_false = false_count;

    if (!_woort_IRv2_run_slots(L, WOORT_IRV2_STAGE_TERMINATOR))
        return false;

    const bool split_true = L->m_cond.m_split_true;
    const bool split_false = L->m_cond.m_split_false;

    /* 放在跳转之前的搬运：真边的在前半段，假边的在后半段 */
    const size_t hoisted_true = L->m_cond.m_hoisted_true;
    const size_t hoisted_false = L->m_cond.m_hoisted_false;

    const size_t split_count_true = L->m_cond.m_split_count_true;
    const size_t split_count_false = L->m_cond.m_split_count_false;

    /* 条件：融进来的比较，或者一个寄存器 */
    const woort_IRv2Op_t* cmp = L->m_fused;
    const woort_IRValue* cmp_a = NULL;
    const woort_IRValue* cmp_b = NULL;
    const woort_IRValue* cond = NULL;

    /* 融进来的 INT 转 BOOL 的 cast 不比较：操作数非零就是真，条件就是它的寄存器 */
    const woort_IRv2Value* cond_value = term->m_a;

    if (cmp != NULL && cmp->m_kind == WOORT_IRV2_OP_CAST)
    {
        cond_value = cmp->m_a;
        cmp = NULL;
    }

    if (cmp != NULL)
    {
        cmp_a = _woort_IRv2_lir(L, cmp->m_a);
        cmp_b = _woort_IRv2_lir(L, cmp->m_b);
        if (cmp_a == NULL || cmp_b == NULL)
            return false;

        /* 比较的操作数会被提前的搬运改写：先把比较算进寄存器 */
        if (_woort_IRv2_copies_write(L, 0, hoisted_true, cmp_a) ||
            _woort_IRv2_copies_write(L, true_count, hoisted_false, cmp_a) ||
            _woort_IRv2_copies_write(L, 0, hoisted_true, cmp_b) ||
            _woort_IRv2_copies_write(L, true_count, hoisted_false, cmp_b))
        {
            if (!_emit_def(L, cmp, NULL))
                return false;

            cmp = NULL;
        }
    }

    if (cmp == NULL)
    {
        cond = _woort_IRv2_lir(L, cond_value);
        if (cond == NULL)
            return false;

        /* 条件自己会被提前的搬运改写：先存一份 */
        if (_woort_IRv2_copies_write(L, 0, hoisted_true, cond) ||
            _woort_IRv2_copies_write(L, true_count, hoisted_false, cond))
        {
            woort_IRValue* const tmp = woort_IRFunction_new_vreg(lf);
            if (tmp == NULL || !woort_IR_MOV(lf, tmp, cond))
                return false;

            cond = tmp;
        }
    }

    if (!_emit_copies(L, 0, hoisted_true) || !_emit_copies(L, true_count, hoisted_false))
        return false;

    /* 记下提前的搬运：紧跟着的块里它们已经做过（搬运提前的插槽承接） */
    L->m_hoisted_block = hoisted_true + hoisted_false == 0 ? NULL : b;
    if (L->m_hoisted_block != NULL)
    {
        _woort_vector_clear(&L->m_hoisted_pairs);
        bool recorded = true;

        for (size_t i = 0; i < hoisted_true + hoisted_false && recorded; ++i)
        {
            /* 真边的搬运在前半段，假边的从 true_count 起 */
            const woort_IRv2Copy_t* const copy = &copies[i < hoisted_true ? i : true_count + i - hoisted_true];
            recorded = _woort_vector_push_back(&L->m_hoisted_pairs, 1, &copy->m_param) &&
                _woort_vector_push_back(&L->m_hoisted_pairs, 1, &copy->m_src);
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

WOORT_NODISCARD static bool _emit_terminator(woort_IRv2LowerFunc_t* L, const woort_IRv2Block* b)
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

        const woort_IRValue* const value = _woort_IRv2_lir(L, b->m_term.m_a);
        return value != NULL && woort_IR_ret(lf, value);
    }

    case WOORT_IRv2_TERM_BR:
    {
        const woort_IRv2Edge_t* const edge = _woort_IRv2_terminator_edge(L, 0);

        _woort_vector_clear(&L->m_copies);
        return _collect_edge(L, edge) && _emit_copies(L, 0, _woort_vector_size(&L->m_copies)) && _jump(L, edge->m_target);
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
 * 调试变量模式：读取位置在 position 之前的变量读取先从变量的寄存器里读出来（_plan_debug_reads）。
 * 它们的某个用途之前寄存器会被改写，不能等到使用时再读。
 */
WOORT_NODISCARD static bool _emit_snapshots(
    woort_IRv2LowerFunc_t* L,
    uint32_t position)
{
    const woort_Vector_t* const snapshots = &_woort_IRv2_info(L, L->m_block)->m_snapshots;

    for (; L->m_snapshot_next < _woort_vector_size(snapshots); ++L->m_snapshot_next)
    {
        const woort_IRv2Value* const read =
            *(const woort_IRv2Value* const*)_woort_vector_at(snapshots, L->m_snapshot_next);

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
 * 发射一个块：注记清好、跑过这一块的插槽之后，按顺序发射指令（推迟的定义跳过），
 * 最后是终结指令与各条边上的搬运。
 */
WOORT_NODISCARD bool _woort_IRv2_emit_block(
    woort_IRv2LowerFunc_t* L,
    woort_IRv2Block* b)
{
    const size_t count = _woort_vector_size(&b->m_ops);
    const bool debug_variables = L->m_compiler->m_debug_variables;

    L->m_block = b;
    L->m_fused = NULL;
    L->m_snapshot_next = 0;

    /* 调试模式：本块里对每个变量的第一次写（_woort_IRv2_read_limit） */
    if (debug_variables && L->m_f->m_variable_count != 0)
        _scan_first_stores(L, b);

    if (count > L->m_op_capacity)
    {
        woort_IRv2OpState_t* const states =
            (woort_IRv2OpState_t*)realloc(L->m_op_state, count * sizeof(woort_IRv2OpState_t));
        uint8_t* const flags = (uint8_t*)realloc(L->m_op_flags, count * sizeof(uint8_t));

        /* 推迟位置只在调试变量模式用 */
        uint32_t* const limits = debug_variables
            ? (uint32_t*)realloc(L->m_op_limit, count * sizeof(uint32_t))
            : L->m_op_limit;

        if (states != NULL)
            L->m_op_state = states;
        if (flags != NULL)
            L->m_op_flags = flags;
        if (debug_variables && limits != NULL)
            L->m_op_limit = limits;

        if (states == NULL || flags == NULL || (debug_variables && limits == NULL))
            return false;

        L->m_op_capacity = count;
    }

    bool ok = false;

    do
    {
        if (count != 0)
        {
            memset(L->m_op_state, WOORT_IRV2_OP_STATE_NORMAL, count * sizeof(woort_IRv2OpState_t));
            memset(L->m_op_flags, 0, count * sizeof(uint8_t));
        }

        /* 调试变量模式：每条指令起初可以推迟到本块任何位置（UINT32_MAX） */
        if (debug_variables && count != 0)
            (void)memset(L->m_op_limit, 0xFF, count * sizeof(uint32_t));

        /*
         * SSA 模式下写变量的指令不产生代码：读取已经解析成了别名的数据流，它们对操作数的使用
         * 在出 SSA 的规划之前已经一起去掉（_forget_stores）。
         */
        if (!debug_variables)
        {
            const woort_IRv2Op_t* const ops = (const woort_IRv2Op_t*)b->m_ops.m_data;
            for (size_t i = 0; i < count; ++i)
            {
                if (ops[i].m_kind == WOORT_IRV2_OP_STORE_VAR)
                    L->m_op_state[i] = WOORT_IRV2_OP_STATE_DEAD;
            }
        }

        if (!_woort_IRv2_run_slots(L, WOORT_IRV2_STAGE_BLOCK_PLAN))
            break;

        /*
         * 变量位置表：这个块在 LIR 指令表里从哪里起。要在绑定标签之前记：
         * 标签本身占一个 LIR 指令下标，LIR 的块从标签那条指令开始。
         */
        if (L->m_debug != NULL)
            _woort_IRv2_debug_block_begin(L, b->m_index);

        if (b->m_lir_label != NULL && !woort_IR_bind(L->m_lir, b->m_lir_label))
            break;

        bool emitted = true;
        for (size_t i = 0; i < count && emitted; ++i)
        {
            /* 调试变量模式：读取位置在这条指令之前的变量读取先读出来 */
            emitted = _emit_snapshots(L, (uint32_t)i);

            if (!emitted)
                continue;

            /* 写变量不产生代码：变量位置表要知道从这里起变量的值是多少（woort_irv2_debugloc.c） */
            if (L->m_debug != NULL && L->m_op_state[i] == WOORT_IRV2_OP_STATE_DEAD)
            {
                const woort_IRv2Op_t* const op = (const woort_IRv2Op_t*)_woort_vector_at(&b->m_ops, i);

                if (op->m_kind == WOORT_IRV2_OP_STORE_VAR)
                    _woort_IRv2_debug_store(L, (const woort_IRv2Variable*)op->m_aux, op->m_a);
            }

            if (L->m_op_state[i] != WOORT_IRV2_OP_STATE_NORMAL)
                continue;

            const woort_IRv2Op_t* const op = (const woort_IRv2Op_t*)_woort_vector_at(&b->m_ops, i);

            /* 规划成直接写进目标块参数寄存器的定义（直接写入的插槽）：目的地是那个参数的寄存器 */
            woort_IRValue* into = NULL;
            if (op->m_result != NULL && (op->m_result->m_flags & WOORT_IRV2_VALUE_DIRECT) != 0)
            {
                into = _woort_IRv2_lir(L, (const woort_IRv2Value*)op->m_result->m_extra);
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

        /* 变量位置表：省掉的边上搬运读的实参，记在这个块的最后一条指令上 */
        if (L->m_debug != NULL)
            _woort_IRv2_debug_block_end(L);

        ok = _set_srcloc(L, WOORT_SRCLOC_INVALID_INDEX);
    } while (0);

    if (ok)
        L->m_emitted = b;

    return ok;
}
