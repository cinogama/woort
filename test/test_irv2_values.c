/*
 * IRv2 黑盒测试（二）：值一侧的指令，只用公开接口建程序，在解释器与 JIT 下运行并核对结果。
 *
 *   1. containers —— 向量、map、结构体、union：构造、get / set / set_or_insert、常量容器、嵌套
 *   2. spreads    —— 展开：向量与结构体展开进调用与容器、装箱与不装箱、混在静态值里
 *   3. casts      —— 转换表：INT、BOOL、REAL、STRING、DYN 的装箱 / 拆箱 / 检查；别名的装箱跟着自己的类型
 *  3b. const box  —— 装箱常量：本身就是装箱的常量（NIL、STRING、STRUCT、闭包）放行，得到同一个常量的 DYN 视图
 *   4. memory     —— 全局槽、pvalue、原子操作、once
 *   5. misc       —— 逻辑运算、整数的加减与比较、取负、除法与取余、字符串的连接与比较、NIL、union、
 *                    nop / debug_trap、type_of
 *   6. never read —— panic 之后的返回：每个类型一个不会被读到的值
 *   7. srcloc     —— push_srcloc / pop_srcloc 与源码映射
 *   8. large      —— 超过 255 个值的向量、结构体、map、闭包：会弹栈的 MK* 与重新预留的窗口
 *   9. frontend   —— 前端直接用到的接口：原生函数与它们的闭包常量（native、const_native_closure）、
 *                    global_index 与 set / get_static_value
 *  10. panics     —— 各种运行时错误的原因码（只在解释器下）
 */

#include "test_irv2_common.h"

/* ========== 1. 容器 ========== */

static void _build_containers(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Type dyn = WOORT_IRv2_TYPE_DYN;

    /* v = [1, 2.5, true, nil, "hi"]，元素按类型装箱 */
    const woort_IRv2Value* const v_items[5] = {
        _int(c, 1), _real(c, 2.5), _bool(c, true), _nil(c), _string(c, "hi"),
    };
    woort_IRv2Value* const v = woort_IRv2_mk_vec(e, v_items, 5);

    (void)woort_IRv2_set_vec(e, v, _int(c, 0), _int(c, 41));
    (void)woort_IRv2_set_vec(e, v, _int(c, 2), _bool(c, false));

    /* The requested type selects the representation: scalar reads unbox, while
       references, STRING and NIL copy the stored bits without a DYN check.
       NIL is not comparable: a nil element is read as DYN and tested with check(). */
    woort_IRv2Value* const a0 = _add2(e, woort_IRv2_index_vec(e, v, _int(c, 0), WOORT_IRv2_TYPE_INT), _int(c, 1)); /* 42 */
    woort_IRv2Value* const a1 = _to_int(e, woort_IRv2_index_vec(e, v, _int(c, 1), WOORT_IRv2_TYPE_REAL)); /* 2 */
    woort_IRv2Value* const a2 = _to_int(e, woort_IRv2_index_vec(e, v, _int(c, 2), WOORT_IRv2_TYPE_BOOL)); /* 0 */

    /* A NIL-typed read gives the nil box: stored into a vector, it reads back as a DYN holding nil. */
    const woort_IRv2Value* const nil_items[1] = { woort_IRv2_index_vec(e, v, _int(c, 3), WOORT_IRv2_TYPE_NIL) };
    woort_IRv2Value* const nils = woort_IRv2_mk_vec(e, nil_items, 1);
    woort_IRv2Value* const a3 = _to_int(e, woort_IRv2_check(e,
        woort_IRv2_index_vec(e, nils, _int(c, 0), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_NIL)); /* 1 */

    const woort_IRv2Value* const text =
        woort_IRv2_index_vec(e, v, _int(c, 4), WOORT_IRv2_TYPE_STRING);
    woort_IRv2Value* const a4 = _to_int(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_EQ, text, _string(c, "hi")));    /* 1 */
    woort_IRv2Value* const a5 = woort_IRv2_index_string(e, text, _int(c, 0)); /* 'h' */
    woort_IRv2Value* const a6 = woort_IRv2_index_string(e, text, _int(c, 1)); /* 'i' */

    /* m = {1: 10, "k": 20, 2.5: 30} */
    const woort_IRv2Value* const m_items[6] = {
        _int(c, 1), _int(c, 10), _string(c, "k"), _int(c, 20), _real(c, 2.5), _int(c, 30),
    };
    woort_IRv2Value* const m = woort_IRv2_mk_map(e, m_items, 6);

    woort_IRv2Value* const b0 = woort_IRv2_index_map(e, m, _int(c, 1), WOORT_IRv2_TYPE_INT); /* 10 */
    woort_IRv2Value* const b1 = woort_IRv2_index_map(e, m, _string(c, "k"), WOORT_IRv2_TYPE_INT); /* 20 */
    woort_IRv2Value* const b2 = woort_IRv2_index_map(e, m, _real(c, 2.5), WOORT_IRv2_TYPE_INT); /* 30 */

    /* set 要求键已经存在；set_or_insert 不存在时插入 */
    (void)woort_IRv2_set_map(e, m, _int(c, 1), _int(c, 11));
    woort_IRv2Value* const b3 = woort_IRv2_index_map(e, m, _int(c, 1), WOORT_IRv2_TYPE_INT); /* 11 */
    (void)woort_IRv2_set_or_insert_map(e, m, _int(c, 2), _int(c, 22));
    woort_IRv2Value* const b4 = woort_IRv2_index_map(e, m, _int(c, 2), WOORT_IRv2_TYPE_INT); /* 22 */
    (void)woort_IRv2_set_or_insert_map(e, m, _int(c, 1), _int(c, 12));
    woort_IRv2Value* const b5 = woort_IRv2_index_map(e, m, _int(c, 1), WOORT_IRv2_TYPE_INT); /* 12 */

    /* 键与值是 DYN：同一个值既当键又当值 */
    const woort_IRv2Value* const dkey = woort_IRv2_cast(e, _int(c, 5), dyn);
    (void)woort_IRv2_set_or_insert_map(e, m, dkey, _int(c, 50));
    woort_IRv2Value* const b6 = woort_IRv2_index_map(e, m, dkey, WOORT_IRv2_TYPE_INT); /* 50 */
    (void)woort_IRv2_set_map(e, m, _int(c, 1), woort_IRv2_cast(e, _int(c, 60), dyn));
    const woort_IRv2Value* const b7_dyn = woort_IRv2_index_map(e, m, _int(c, 1), dyn);
    woort_IRv2Value* const b7 = woort_IRv2_unbox(e, b7_dyn, WOORT_IRv2_TYPE_INT); /* 60 */
    (void)woort_IRv2_set_or_insert_map(e, m, _bool(c, true), _int(c, 70));
    woort_IRv2Value* const b8 = woort_IRv2_index_map(e, m, _bool(c, true), WOORT_IRv2_TYPE_INT); /* 70 */

    /* Every map key representation selects its own lookup path. */
    const woort_IRv2Value* const typed_map_items[10] = {
        _int(c, 10), _string(c, "map-string"),
        _real(c, 2.5), v,
        _bool(c, true), _nil(c),
        _string(c, "map-int"), _int(c, 88),
        _int(c, 12), _int(c, 66),
    };
    woort_IRv2Value* const typed_map = woort_IRv2_mk_map(e, typed_map_items, 10);
    woort_IRv2Value* const tm0 = _to_int(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_EQ,
        woort_IRv2_index_map(e, typed_map, _int(c, 10), WOORT_IRv2_TYPE_STRING), _string(c, "map-string")));
    const woort_IRv2Value* const tm1_vec = woort_IRv2_index_map(e, typed_map, _real(c, 2.5), WOORT_IRv2_TYPE_VEC);
    woort_IRv2Value* const tm1 = woort_IRv2_index_vec(e, tm1_vec, _int(c, 0), WOORT_IRv2_TYPE_INT);
    woort_IRv2Value* const tm2 = _to_int(e, woort_IRv2_check(e,
        woort_IRv2_index_map(e, typed_map, _bool(c, true), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_NIL)); /* 1 */
    woort_IRv2Value* const tm3 = woort_IRv2_index_map(e, typed_map, _string(c, "map-int"), WOORT_IRv2_TYPE_INT);
    woort_IRv2Value* const tm4 = woort_IRv2_index_map(e, typed_map, _int(c, 12), WOORT_IRv2_TYPE_INT);

    /* s = (5, 6.5, true, v)：字段按给的样子存 */
    const woort_IRv2Value* const s_items[4] = { _int(c, 5), _real(c, 6.5), _bool(c, true), v };
    woort_IRv2Value* const s = woort_IRv2_mk_struct(e, s_items, 4);

    woort_IRv2Value* const c0 = woort_IRv2_index_struct(e, s, 0, WOORT_IRv2_TYPE_INT); /* 5 */
    (void)woort_IRv2_set_struct(e, s, 0, _int(c, 7));
    woort_IRv2Value* const c1 = woort_IRv2_index_struct(e, s, 0, WOORT_IRv2_TYPE_INT); /* 7 */
    woort_IRv2Value* const c2 = _to_int(e, woort_IRv2_index_struct(e, s, 1, WOORT_IRv2_TYPE_REAL)); /* 6 */
    woort_IRv2Value* const c3 = _to_int(e, woort_IRv2_index_struct(e, s, 2, WOORT_IRv2_TYPE_BOOL)); /* 1 */
    const woort_IRv2Value* const inner = woort_IRv2_index_struct(e, s, 3, WOORT_IRv2_TYPE_VEC);
    woort_IRv2Value* const c4 = woort_IRv2_index_vec(e, inner, _int(c, 0), WOORT_IRv2_TYPE_INT); /* 41 */

    /* union：两个字段，标签与负载；标签放不进 8 位时走扩展形式 */
    woort_IRv2Value* const u = woort_IRv2_mk_union(e, _int(c, 9), 3);
    woort_IRv2Value* const u0 = woort_IRv2_index_struct(e, u, 0, WOORT_IRv2_TYPE_INT); /* 3 */
    woort_IRv2Value* const u1 = woort_IRv2_index_struct(e, u, 1, WOORT_IRv2_TYPE_INT); /* 9 */

    woort_IRv2Value* const u2 = woort_IRv2_mk_union(e, _string(c, "x"), 300);
    woort_IRv2Value* const u2tag = woort_IRv2_index_struct(e, u2, 0, WOORT_IRv2_TYPE_INT); /* 300 */
    const woort_IRv2Value* const u2payload = woort_IRv2_index_struct(e, u2, 1, WOORT_IRv2_TYPE_STRING);
    woort_IRv2Value* const u2same = _to_int(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_EQ, u2payload, _string(c, "x")));

    /* 嵌套的容器 */
    const woort_IRv2Value* const nested_items[2] = { v, m };
    woort_IRv2Value* const nested = woort_IRv2_mk_vec(e, nested_items, 2);
    const woort_IRv2Value* const nested_v = woort_IRv2_index_vec(e, nested, _int(c, 0), WOORT_IRv2_TYPE_VEC);
    woort_IRv2Value* const n0 = woort_IRv2_index_vec(e, nested_v, _int(c, 0), WOORT_IRv2_TYPE_INT); /* 41 */

    /* A vector also exercises STRING, GC references, NIL and INT directly. */
    const woort_IRv2Value* const typed_items[4] = {
        _string(c, "typed-string"), v, _nil(c), _int(c, 77),
    };
    woort_IRv2Value* const typed = woort_IRv2_mk_vec(e, typed_items, 4);
    woort_IRv2Value* const tv0 = _to_int(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_EQ,
        woort_IRv2_index_vec(e, typed, _int(c, 0), WOORT_IRv2_TYPE_STRING), _string(c, "typed-string")));
    const woort_IRv2Value* const tv1_vec = woort_IRv2_index_vec(e, typed, _int(c, 1), WOORT_IRv2_TYPE_VEC);
    woort_IRv2Value* const tv1 = woort_IRv2_index_vec(e, tv1_vec, _int(c, 0), WOORT_IRv2_TYPE_INT);
    woort_IRv2Value* const tv2 = _to_int(e, woort_IRv2_check(e,
        woort_IRv2_index_vec(e, typed, _int(c, 2), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_NIL)); /* 1 */
    woort_IRv2Value* const tv3 = woort_IRv2_index_vec(e, typed, _int(c, 3), WOORT_IRv2_TYPE_INT); /* 77 */

    /* 常量：结构体、装箱的标量、字符串 */
    const woort_IRv2Value* const pair[2] = { _int(c, 1), _int(c, 2) };
    const woort_IRv2Value* const constant_struct = woort_IRv2_const_struct(c, pair, 2);
    _NOT_NULL(constant_struct);
    woort_IRv2Value* const k0 = woort_IRv2_index_struct(e, constant_struct, 1, WOORT_IRv2_TYPE_INT); /* 2 */

    const woort_IRv2Value* const boxed_items[2] = {
        woort_IRv2_const_box(c, _int(c, 7)), woort_IRv2_const_box(c, _bool(c, true)),
    };
    woort_IRv2Value* const boxed = woort_IRv2_mk_vec(e, boxed_items, 2);
    woort_IRv2Value* const k1 = woort_IRv2_unbox(e,
        woort_IRv2_index_vec(e, boxed, _int(c, 0), dyn), WOORT_IRv2_TYPE_INT); /* 7 */
    woort_IRv2Value* const k2 = _to_int(e, woort_IRv2_unbox(e,
        woort_IRv2_index_vec(e, boxed, _int(c, 1), dyn), WOORT_IRv2_TYPE_BOOL)); /* 1 */

    const woort_IRv2Value* const literal = _string(c, "abc");
    woort_IRv2Value* const k3 = woort_IRv2_index_string(e, literal, _int(c, 2)); /* 'c' */

    const woort_IRv2Value* const results[39] = {
        a0, a1, a2, a3, a4, a5, a6,
        b0, b1, b2, b3, b4, b5, b6, b7, b8,
        tm0, tm1, tm2, tm3, tm4,
        c0, c1, c2, c3, c4,
        u0, u1, u2tag, u2same,
        n0, tv0, tv1, tv2, tv3, k0, k1, k2, k3,
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 39));
}

static const long long WOORT_EXPECTED_CONTAINERS[39] = {
    42, 2, 0, 1, 1, 104, 105,
    10, 20, 30, 11, 22, 12, 50, 60, 70,
    1, 41, 1, 88, 66,
    5, 7, 6, 1, 41,
    3, 9, 300, 1,
    41, 1, 41, 1, 77, 2, 7, 1, 99,
};

/* ========== 2. 展开 ========== */

/* func mix(a: int, b: real, c: bool) -> int */
WOORT_NODISCARD static woort_IRv2Function* _make_mix(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[3] = {
        WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_REAL, WOORT_IRv2_TYPE_BOOL
    };

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = woort_IRv2_function(c, "mix", params, 3, false,
        NULL, 0, &WOORT_TYPE_INT, &entry);
    _NOT_NULL(f);

    if (f != NULL)
    {
        const woort_IRv2Value* const a = woort_IRv2_param(f, 0);
        const woort_IRv2Value* const b = woort_IRv2_param(f, 1);
        const woort_IRv2Value* const d = woort_IRv2_param(f, 2);
        (void)woort_IRv2_ret(entry,
            _add2(entry, _add2(entry, a, _to_int(entry, b)), _to_int(entry, d)));
    }

    return f;
}

static void _build_spreads(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const mix = _make_mix(c);
    woort_IRv2Function* const add = _binary(c, "add", &_add2);

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    static const woort_IRv2SpreadFieldMode copy_three[3] = {
        WOORT_IRv2_SPREAD_FIELD_COPY, WOORT_IRv2_SPREAD_FIELD_COPY, WOORT_IRv2_SPREAD_FIELD_COPY
    };
    static const woort_IRv2SpreadFieldMode boxed_three[3] = {
        WOORT_IRv2_SPREAD_FIELD_BOX_INT, WOORT_IRv2_SPREAD_FIELD_BOX_REAL,
        WOORT_IRv2_SPREAD_FIELD_BOX_BOOL
    };
    static const woort_IRv2SpreadFieldMode copy_two[2] = {
        WOORT_IRv2_SPREAD_FIELD_COPY, WOORT_IRv2_SPREAD_FIELD_COPY
    };

    const woort_IRv2Value* const v_items[3] = { _int(c, 1), _real(c, 2.75), _bool(c, true) };
    woort_IRv2Value* const v = woort_IRv2_mk_vec(e, v_items, 3);
    const woort_IRv2Value* const s_items[3] = { _int(c, 5), _real(c, 6.5), _bool(c, false) };
    woort_IRv2Value* const s = woort_IRv2_mk_struct(e, s_items, 3);

    /* 向量展开进调用：元素拆开，按位置对上参数 */
    const woort_IRv2Value* const unpacked[1] = { woort_IRv2_spread(e, v, 3, false) };
    woort_IRv2Value* const r1 = _call(e, mix, unpacked, 1);                                    /* 1 + 2 + 1 */

    /* COPY：结构体的裸字段原样传给对应类型的参数。 */
    const woort_IRv2Value* const fields[1] = { woort_IRv2_spread_struct(e, s, copy_three, 3) };
    woort_IRv2Value* const r2 = _call(e, mix, fields, 1);                                      /* 5 + 6 + 0 */

    /* 装箱的展开进向量，后面还跟着静态值 */
    const woort_IRv2Value* const w_items[2] = { woort_IRv2_spread(e, v, 3, true), _int(c, 7) };
    woort_IRv2Value* const w = woort_IRv2_mk_vec(e, w_items, 2);
    woort_IRv2Value* const w3 = woort_IRv2_index_vec(e, w, _int(c, 3), WOORT_IRv2_TYPE_INT); /* 7 */
    woort_IRv2Value* const w1 = _to_int(e, woort_IRv2_index_vec(e, w, _int(c, 1), WOORT_IRv2_TYPE_REAL)); /* 2 */
    woort_IRv2Value* const w2 = _to_int(e, woort_IRv2_index_vec(e, w, _int(c, 2), WOORT_IRv2_TYPE_BOOL)); /* 1 */

    /* 结构体展开进向量：裸的 INT、BOOL 与 REAL 字段读出来就装箱 */
    const woort_IRv2Value* const boxed_items[1] = { woort_IRv2_spread_struct(e, s, boxed_three, 3) };
    woort_IRv2Value* const boxed = woort_IRv2_mk_vec(e, boxed_items, 1);
    woort_IRv2Value* const x0 = woort_IRv2_index_vec(e, boxed, _int(c, 0), WOORT_IRv2_TYPE_INT); /* 5 */
    woort_IRv2Value* const x1 = _to_int(e, woort_IRv2_index_vec(e, boxed, _int(c, 1), WOORT_IRv2_TYPE_REAL)); /* 6 */
    woort_IRv2Value* const x2 = _to_int(e, woort_IRv2_index_vec(e, boxed, _int(c, 2), WOORT_IRv2_TYPE_BOOL)); /* 0 */

    /* 展开混在静态值之间 */
    const woort_IRv2Value* const pair_items[2] = { _int(c, 10), _int(c, 11) };
    woort_IRv2Value* const pair = woort_IRv2_mk_struct(e, pair_items, 2);
    const woort_IRv2Value* const pair_fields[1] = { woort_IRv2_spread_struct(e, pair, copy_two, 2) };
    woort_IRv2Value* const r3 = _call(e, add, pair_fields, 1);                                 /* 21 */

    const woort_IRv2Value* const middle = _real(c, 7.5);
    woort_IRv2Value* const middle_vec = woort_IRv2_mk_vec(e, &middle, 1);
    const woort_IRv2Value* const mixed[3] = {
        _int(c, 100), woort_IRv2_spread(e, middle_vec, 1, false), _bool(c, true),
    };
    woort_IRv2Value* const r4 = _call(e, mix, mixed, 3);                                       /* 100 + 7 + 1 */

    /* 装箱的展开当 map 的键值对 */
    const woort_IRv2Value* const kv_items[2] = { _int(c, 1), _int(c, 10) };
    woort_IRv2Value* const kv = woort_IRv2_mk_vec(e, kv_items, 2);
    const woort_IRv2Value* const pairs[1] = { woort_IRv2_spread(e, kv, 2, true) };
    woort_IRv2Value* const m = woort_IRv2_mk_map(e, pairs, 1);
    woort_IRv2Value* const m0 = woort_IRv2_index_map(e, m, _int(c, 1), WOORT_IRv2_TYPE_INT); /* 10 */

    /* 展开后的 34 个元素超过窗口上限；压栈路径也要按字段模式装箱。 */
    const woort_IRv2Value* ten_items[10];
    for (uint32_t k = 0; k < 10; ++k)
        ten_items[k] = _int(c, (woort_Int)k + 1);
    woort_IRv2Value* const ten = woort_IRv2_mk_vec(e, ten_items, 10);

    const woort_IRv2Value* const joined[5] = {
        woort_IRv2_spread(e, ten, 10, true),
        woort_IRv2_spread(e, ten, 10, true),
        woort_IRv2_spread(e, ten, 10, true),
        woort_IRv2_spread_struct(e, s, boxed_three, 3),
        _int(c, 99),
    };
    woort_IRv2Value* const joined_vector = woort_IRv2_mk_vec(e, joined, 5);
    const woort_IRv2Value* const j0 = woort_IRv2_index_vec(e, joined_vector, _int(c, 0), WOORT_IRv2_TYPE_INT);
    const woort_IRv2Value* const j29 = woort_IRv2_index_vec(e, joined_vector, _int(c, 29), WOORT_IRv2_TYPE_INT);
    const woort_IRv2Value* const j30 = woort_IRv2_index_vec(e, joined_vector, _int(c, 30), WOORT_IRv2_TYPE_INT);
    const woort_IRv2Value* const j31 = _to_int(e,
        woort_IRv2_index_vec(e, joined_vector, _int(c, 31), WOORT_IRv2_TYPE_REAL));
    const woort_IRv2Value* const j32 = _to_int(e,
        woort_IRv2_index_vec(e, joined_vector, _int(c, 32), WOORT_IRv2_TYPE_BOOL));
    const woort_IRv2Value* const j33 = woort_IRv2_index_vec(e, joined_vector, _int(c, 33), WOORT_IRv2_TYPE_INT);

    const woort_IRv2Value* const results[17] = {
        r1, r2, w3, w1, w2, x0, x1, x2, r3, r4, m0, j0, j29, j30, j31, j32, j33,
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 17));
}

static const long long WOORT_EXPECTED_SPREADS[17] = { 4, 11, 7, 2, 1, 5, 6, 0, 21, 108, 10, 1, 10, 5, 6, 0, 99 };

/* ========== 3. 转换 ========== */

static void _build_casts(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Type t_int = WOORT_IRv2_TYPE_INT;
    const woort_IRv2Type t_bool = WOORT_IRv2_TYPE_BOOL;
    const woort_IRv2Type t_real = WOORT_IRv2_TYPE_REAL;
    const woort_IRv2Type t_string = WOORT_IRv2_TYPE_STRING;
    const woort_IRv2Type t_dyn = WOORT_IRv2_TYPE_DYN;

#define _CAST(value, type) woort_IRv2_cast(e, (value), (type))
#define _EQ_TEXT(value, literal)                                                                   \
    _to_int(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_EQ, (value), _string(c, (literal))))

    /* INT -> REAL -> INT；REAL -> BOOL（-0.0 是假）；INT -> BOOL；NIL -> STRING */
    woort_IRv2Value* const k0 = _to_int(e, _CAST(_int(c, 7), t_real));                                  /* 7 */
    woort_IRv2Value* const k1 = _to_int(e, _CAST(_real(c, 2.75), t_bool));                              /* 1 */
    woort_IRv2Value* const k2 = _to_int(e, _CAST(_real(c, -0.0), t_bool));                              /* 0 */
    woort_IRv2Value* const k3 = _to_int(e, _CAST(_real(c, 0.0), t_bool));                               /* 0 */
    woort_IRv2Value* const k4 = _to_int(e, _CAST(_int(c, 0), t_bool));                                  /* 0 */
    woort_IRv2Value* const k5 = _to_int(e, _CAST(_int(c, 5), t_bool));                                  /* 1 */
    woort_IRv2Value* const k6 = _EQ_TEXT(_CAST(_nil(c), t_string), "nil");                              /* 1 */

    /* BOOL 转 INT 不产生指令（同一个 0 / 1 换类型），INT 转 BOOL 是「不等于 0」；
       NIL 只能转成 STRING 和 DYN，转不成 INT / BOOL */
    woort_IRv2Value* const k7 = _to_int(e, _CAST(_CAST(_int(c, 7), t_bool), t_int));    /* 1：7 -> true -> 1 */
    woort_IRv2Value* const k8 = _CAST(_bool(c, false), t_int);                           /* 0 */
    woort_IRv2Value* const k9 = _CAST(_bool(c, true), t_int);                            /* 1 */

    /* STRING -> 各类型 */
    woort_IRv2Value* const k10 = _CAST(_string(c, "123"), t_int);                                       /* 123 */
    woort_IRv2Value* const k11 = _to_int(e, _CAST(_string(c, "12.5"), t_real));                          /* 12 */
    woort_IRv2Value* const k12 = _to_int(e, _CAST(_string(c, "true"), t_bool));                          /* 1 */
    woort_IRv2Value* const k13 = _to_int(e, _CAST(_string(c, "false"), t_bool));                         /* 0 */
    woort_IRv2Value* const k14 = _to_int(e, _CAST(_string(c, "x"), t_bool));                            /* 0 */

    /* 各类型 -> STRING：只看内容是否对、首字符是什么 */
    const woort_IRv2Value* const text = _CAST(_int(c, 65), t_string);
    woort_IRv2Value* const k15 = _EQ_TEXT(text, "65");                                                  /* 1 */
    woort_IRv2Value* const k16 = woort_IRv2_index_string(e, text, _int(c, 0)); /* '6' */
    woort_IRv2Value* const k17 = _EQ_TEXT(_CAST(_int(c, 1), t_string), "1");                            /* 1 */
    woort_IRv2Value* const k18 = woort_IRv2_index_string(e, _CAST(_bool(c, true), t_string), _int(c, 0)); /* 't' */
    woort_IRv2Value* const k19 = woort_IRv2_index_string(e, _CAST(_bool(c, false), t_string), _int(c, 0)); /* 'f' */

#undef _CAST
#undef _EQ_TEXT

    /* DYN：装箱、拆箱、检查、断言 */
    const woort_IRv2Value* const boxed_int = woort_IRv2_cast(e, _int(c, 42), t_dyn);
    woort_IRv2Value* const k20 = woort_IRv2_unbox(e, boxed_int, t_int);                                 /* 42 */
    woort_IRv2Value* const k21 = woort_IRv2_cast(e, boxed_int, t_int);                                  /* 42 */
    woort_IRv2Value* const k22 = _to_int(e, woort_IRv2_check(e, boxed_int, t_int));                     /* 1 */
    woort_IRv2Value* const k23 = _to_int(e, woort_IRv2_check(e, boxed_int, t_real));                    /* 0 */
    (void)woort_IRv2_assert_type(e, boxed_int, t_int);

    const woort_IRv2Value* const boxed_real = woort_IRv2_cast(e, _real(c, 2.5), t_dyn);
    woort_IRv2Value* const k24 = _to_int(e, woort_IRv2_cast(e, boxed_real, t_real));                    /* 2 */
    woort_IRv2Value* const k25 = _to_int(e, woort_IRv2_check(e, boxed_real, t_real));                   /* 1 */
    woort_IRv2Value* const k26 = _to_int(e, woort_IRv2_cast(e, boxed_real, t_bool));                    /* 1 */
    (void)woort_IRv2_assert_type(e, boxed_real, t_real);

    /* GC 引用转 DYN 是自由的转换，转回来要拆箱 */
    const woort_IRv2Value* const boxed_text = woort_IRv2_cast(e, _string(c, "ab"), t_dyn);
    woort_IRv2Value* const k27 = _to_int(e, woort_IRv2_check(e, boxed_text, t_string));                 /* 1 */
    const woort_IRv2Value* const back_text = woort_IRv2_cast(e, boxed_text, t_string);
    woort_IRv2Value* const k28 = woort_IRv2_index_string(e, back_text, _int(c, 1)); /* 'b' */
    (void)woort_IRv2_assert_type(e, boxed_text, t_string);

    const woort_IRv2Value* const one[1] = { _int(c, 3) };
    woort_IRv2Value* const vector = woort_IRv2_mk_vec(e, one, 1);
    const woort_IRv2Value* const boxed_vector = woort_IRv2_cast(e, vector, t_dyn);
    woort_IRv2Value* const k29 = _to_int(e, woort_IRv2_check(e, boxed_vector, WOORT_IRv2_TYPE_VEC));     /* 1 */
    const woort_IRv2Value* const back_vector = woort_IRv2_cast(e, boxed_vector, WOORT_IRv2_TYPE_VEC);
    woort_IRv2Value* const k30 = woort_IRv2_index_vec(e, back_vector, _int(c, 0), t_int); /* 3 */
    (void)woort_IRv2_assert_type(e, boxed_vector, WOORT_IRv2_TYPE_VEC);

    /* NIL 转 DYN 是零字；装箱的常量 */
    woort_IRv2Value* const k31 = _to_int(e,
        woort_IRv2_check(e, woort_IRv2_cast(e, _nil(c), t_dyn), WOORT_IRv2_TYPE_NIL));                      /* 1 */

    const woort_IRv2Value* const boxed_true = woort_IRv2_const_box(c, _bool(c, true));
    _NOT_NULL(boxed_true);
    woort_IRv2Value* const k32 = _to_int(e, woort_IRv2_check(e, boxed_true, t_bool));                   /* 1 */
    woort_IRv2Value* const k33 = _to_int(e, woort_IRv2_cast(e, boxed_true, t_bool));                    /* 1 */

    /* 没写过的 DYN 槽里是 nil：装着 nil 的 DYN 只能转成 STRING */
    woort_IRv2Global* const nil_slot = woort_IRv2_global(c, t_dyn, NULL);
    _NOT_NULL(nil_slot);
    woort_IRv2Value* const k34 = _to_int(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_EQ,
        woort_IRv2_cast(e, woort_IRv2_load(e, nil_slot), t_string), _string(c, "nil")));               /* 1 */

    /* cast(true, INT) 是一条正常的 OP_CAST：再装箱跟着转换后的类型 INT 走，不跟原来的 BOOL */
    const woort_IRv2Value* const aliased = woort_IRv2_cast(e, woort_IRv2_cast(e, _bool(c, true), t_int), t_dyn);
    _NOT_NULL(aliased);
    woort_IRv2Value* const k35 = _to_int(e, woort_IRv2_check(e, aliased, t_int));                      /* 1 */
    woort_IRv2Value* const k36 = _to_int(e, woort_IRv2_check(e, aliased, t_bool));                     /* 0 */

    /* 向量的元素同理 */
    const woort_IRv2Value* const aliased_one[1] = { woort_IRv2_cast(e, _bool(c, true), t_int) };
    woort_IRv2Value* const k37 = _to_int(e, woort_IRv2_check(e,
        woort_IRv2_index_vec(e, woort_IRv2_mk_vec(e, aliased_one, 1), _int(c, 0), t_dyn), t_int));       /* 1 */

    const woort_IRv2Value* const results[38] = {
        k0, k1, k2, k3, k4, k5, k6, k7, k8, k9,
        k10, k11, k12, k13, k14, k15, k16, k17, k18, k19,
        k20, k21, k22, k23, k24, k25, k26, k27, k28, k29,
        k30, k31, k32, k33, k34, k35, k36, k37,
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 38));
}

static const long long WOORT_EXPECTED_CASTS[38] = {
    7, 1, 0, 0, 0, 1, 1, 1, 0, 1,
    123, 12, 1, 0, 0, 1, 54, 1, 116, 102,
    42, 42, 1, 0, 2, 1, 1, 1, 98, 1,
    3, 1, 1, 1, 1, 1, 0, 1,
};

/* ========== 3b. 装箱常量 ========== */

/*
 * 本身就是装箱的常量（NIL、STRING、STRUCT、闭包）：woort_IRv2_const_box 放行，得到类型为 DYN 的常量，
 * 同一个常量每次得到同一个值。结果都是 INT。
 */
static void _build_const_box(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Type t_int = WOORT_IRv2_TYPE_INT;
    const woort_IRv2Type t_string = WOORT_IRv2_TYPE_STRING;
    const woort_IRv2Type t_struct = WOORT_IRv2_TYPE_STRUCT;
    const woort_IRv2Type t_closure = WOORT_IRv2_TYPE_CLOSURE;

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const inc = _function(c, "inc", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &entry);
    (void)woort_IRv2_ret(entry, _add2(entry, woort_IRv2_param(inc, 0), _int(c, 1)));

    const woort_IRv2Value* const text = _string(c, "ab");
    const woort_IRv2Value* const fields[1] = { _int(c, 7) };
    const woort_IRv2Value* const boxed[4] = {
        woort_IRv2_const_box(c, text),
        woort_IRv2_const_box(c, _nil(c)),
        woort_IRv2_const_box(c, woort_IRv2_const_struct(c, fields, 1)),
        woort_IRv2_const_box(c, woort_IRv2_const_closure(c, inc)),
    };
    for (int i = 0; i < 4; ++i)
        _NOT_NULL(boxed[i]);

    /* 四个装进向量，读出来还是各自的类型 */
    const woort_IRv2Value* const vector = woort_IRv2_mk_vec(e, boxed, 4);

    const woort_IRv2Value* const results[14] = {
        _to_int(e, woort_IRv2_check(e, boxed[0], t_string)),                                           /* 1 */
        woort_IRv2_index_string(e, woort_IRv2_cast(e, boxed[0], t_string), _int(c, 0)),               /* 'a' */
        _to_int(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_EQ, woort_IRv2_cast(e, boxed[0], t_string), text)), /* 1 */
        _to_int(e, woort_IRv2_check(e, boxed[1], WOORT_IRv2_TYPE_NIL)),                                /* 1 */
        /* 装着 nil 的 DYN 只能转成 STRING */
        _to_int(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_EQ,
            woort_IRv2_cast(e, boxed[1], t_string), _string(c, "nil"))),                              /* 1 */
        _to_int(e, woort_IRv2_check(e, boxed[2], t_struct)),                                           /* 1 */
        woort_IRv2_index_struct(e, woort_IRv2_cast(e, boxed[2], t_struct), 0, t_int),                 /* 7 */
        _to_int(e, woort_IRv2_check(e, boxed[3], t_closure)),                                          /* 1 */
        /* call_value 要 CLOSURE 类型的被调方：从 DYN 拆回来 */
        _call_value(e, woort_IRv2_cast(e, boxed[3], t_closure), WOORT_IRv2_TYPE_INT, fields, 1),      /* 8 */
        _int(c, woort_IRv2_const_box(c, text) == boxed[0] ? 1 : 0),                                    /* 1 */
        _to_int(e, woort_IRv2_check(e,
            woort_IRv2_index_vec(e, vector, _int(c, 0), WOORT_IRv2_TYPE_DYN), t_string)),             /* 1 */
        _to_int(e, woort_IRv2_check(e,
            woort_IRv2_index_vec(e, vector, _int(c, 1), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_NIL)),   /* 1 */
        _to_int(e, woort_IRv2_check(e,
            woort_IRv2_index_vec(e, vector, _int(c, 2), WOORT_IRv2_TYPE_DYN), t_struct)),             /* 1 */
        _to_int(e, woort_IRv2_check(e,
            woort_IRv2_index_vec(e, vector, _int(c, 3), WOORT_IRv2_TYPE_DYN), t_closure)),            /* 1 */
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 14));
}

static const long long WOORT_EXPECTED_CONST_BOX[14] = {
    1, 97, 1, 1, 1, 1, 7, 1, 8, 1, 1, 1, 1, 1,
};

/* ========== 4. 全局槽、pvalue、原子操作、once ========== */

static void _build_memory(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Type t_int = WOORT_IRv2_TYPE_INT;

    woort_IRv2Global* const g = woort_IRv2_global(c, t_int, "g");
    woort_IRv2Global* const h = woort_IRv2_global(c, t_int, "h");
    woort_IRv2Global* const flag = woort_IRv2_global(c, t_int, "flag");
    woort_IRv2Global* const inited = woort_IRv2_global(c, t_int, "inited");
    _NOT_NULL(inited);

    /* 全局槽 */
    (void)woort_IRv2_store(e, g, _int(c, 5));
    woort_IRv2Value* const x1 = _add2(e, woort_IRv2_load(e, g), _int(c, 1));                            /* 6 */

    /* pvalue：一个装值的格子 */
    woort_IRv2Value* const cell = woort_IRv2_mk_pvalue(e, _int(c, 1));
    (void)woort_IRv2_store_pvalue(e, cell, _int(c, 5));
    woort_IRv2Value* const y1 = woort_IRv2_load_pvalue(e, cell, t_int);                                   /* 5 */
    (void)woort_IRv2_store_pvalue(e, cell, x1);
    woort_IRv2Value* const y2 = woort_IRv2_load_pvalue(e, cell, t_int);                                   /* 6 */

    /* 原子操作 */
    (void)woort_IRv2_a_store(e, h, _int(c, 10));
    woort_IRv2Value* const z1 = woort_IRv2_a_load(e, h);                                                  /* 10 */
    woort_IRv2Value* const z2 = woort_IRv2_cas(e, h, _int(c, 10), _int(c, 20));                          /* 10 */
    woort_IRv2Value* const z3 = woort_IRv2_a_load(e, h);                                                  /* 20 */
    woort_IRv2Value* const z4 = woort_IRv2_cas(e, h, _int(c, 10), _int(c, 30));                          /* 20 */
    woort_IRv2Value* const z5 = woort_IRv2_a_load(e, h);                                                  /* 20 */

    /* once：抢到初始化的线程接着执行，把 inited 置成 7、flag 置成 2，再去 after */
    woort_IRv2Block* const after = _block(main);
    (void)woort_IRv2_once(e, flag, after);

    (void)woort_IRv2_store(e, inited, _int(c, 7));
    (void)woort_IRv2_a_store(e, flag, _int(c, 2));
    (void)woort_IRv2_br(e, after, NULL, 0);

    const woort_IRv2Value* const results[9] = {
        x1, y1, y2, z1, z2, z3, z4, z5, woort_IRv2_load(after, inited),
    };
    (void)woort_IRv2_ret(after, woort_IRv2_mk_vec(after, results, 9));
}

static const long long WOORT_EXPECTED_MEMORY[9] = { 6, 5, 6, 10, 10, 20, 20, 20, 7 };

/*
 * 入口跑完后：静态区恰好 4 格（每个全局一格，与构建配置无关），各槽是入口留下的终值
 * （g 只被写过 5，h 是 CAS 之后的 20，flag 是 once 之后的 2，inited 是 7）。
 */
static void _after_memory(woort_CodeEnv* cenv)
{
    const size_t count = woort_CodeEnv_get_static_storage_count(cenv);
    if (count != 4)
    {
        _fail("static storage count %u, expected 4", (unsigned)count);
        return;
    }

    const long long expected[4] = { 5, 20, 2, 7 };
    for (woort_IRStaticIndex k = 0; k < 4; ++k)
    {
        woort_Value value;
        woort_CodeEnv_get_static_value(cenv, k, &value);

        char what[32];
        (void)snprintf(what, sizeof(what), "static %u", (unsigned)k);
        _check_int(what, (long long)value.m_integer, expected[k]);
    }
}

/* ========== 4b. 其余指令 ========== */

/* type_of 的结果 */
static void _check_type(const char* what, woort_IRv2Type got, woort_IRv2Type expected)
{
    if (got != expected)
        _fail("type_of(%s): %u, expected %u", what, (unsigned)got, (unsigned)expected);
}

/*
 * 逻辑运算、整数的加减与比较、取负、除法与取余、字符串的连接与比较、BOOL 的判等、NIL 常量、union、
 * nop / debug_trap、type_of。结果都是 INT。
 */
static void _build_misc(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Type t_int = WOORT_IRv2_TYPE_INT;
    const woort_IRv2Type t_dyn = WOORT_IRv2_TYPE_DYN;
    const woort_IRv2Value* results[25];

    /* 逻辑运算 */
    results[0] = woort_IRv2_cast(e, woort_IRv2_and(e, _bool(c, true), _bool(c, false)), t_int);  /* 0 */
    results[1] = woort_IRv2_cast(e, woort_IRv2_or(e, _bool(c, true), _bool(c, false)), t_int);   /* 1 */
    results[2] = woort_IRv2_cast(e, woort_IRv2_not(e, _bool(c, false)), t_int);                  /* 1 */

    /* 整数：加、减、比较 */
    const woort_IRv2Value* const seven = _int(c, 7);
    const woort_IRv2Value* const five = _int(c, 5);
    results[3] = woort_IRv2_cast(e, woort_IRv2_add(e, seven, seven), t_int);                   /* 14 */
    results[4] = woort_IRv2_cast(e, woort_IRv2_sub(e, seven, five), t_int);                    /* 2 */
    results[5] = woort_IRv2_cast(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_GE, seven, five), t_int); /* 1 */
    results[6] = woort_IRv2_cast(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_LT, seven, five), t_int); /* 0 */

    /* 取负 */
    results[7] = woort_IRv2_neg(e, _int(c, 5));                                                 /* -5 */
    results[8] = woort_IRv2_cast(e, woort_IRv2_neg(e, _real(c, 2.5)), t_int);                    /* -2 */

    /* 除法与取余：向零截断 */
    results[9] = woort_IRv2_div(e, _int(c, 7), _int(c, 2));                                      /* 3 */
    results[10] = woort_IRv2_mod(e, _int(c, 7), _int(c, 2));                                     /* 1 */
    results[11] = woort_IRv2_div(e, _int(c, -7), _int(c, 2));                                    /* -3 */
    results[12] = woort_IRv2_mod(e, _int(c, -7), _int(c, 2));                                    /* -1 */
    results[13] = woort_IRv2_cast(e, woort_IRv2_div(e, _real(c, 7), _real(c, 2)), t_int);        /* 3 */
    results[14] = woort_IRv2_cast(e, woort_IRv2_mod(e, _real(c, 7), _real(c, 2)), t_int);        /* 1 */

    /* 字符串：连接、按内容比较 */
    const woort_IRv2Value* const ab = _string(c, "ab");
    const woort_IRv2Value* const text = woort_IRv2_add(e, ab, _string(c, "cd"));
    results[15] = woort_IRv2_index_string(e, text, _int(c, 2)); /* 'c' = 99 */
    results[16] = woort_IRv2_cast(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_EQ, ab, _string(c, "ab")), t_int);
    results[17] = woort_IRv2_cast(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_NE, ab, text), t_int);    /* 1 */
    results[18] = woort_IRv2_cast(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_LT, ab, text), t_int);    /* 1 */

    /* BOOL 只判等；NIL 常量不可比较，装箱后能检查出类型 */
    const woort_IRv2Value* const nil = woort_IRv2_const_nil(c);
    const woort_IRv2Value* const yes = _bool(c, true);
    results[19] = woort_IRv2_cast(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_EQ, yes, yes), t_int);       /* 1 */
    results[20] = woort_IRv2_cast(e,
        woort_IRv2_check(e, woort_IRv2_cast(e, nil, t_dyn), WOORT_IRv2_TYPE_NIL), t_int);        /* 1 */
    results[24] = woort_IRv2_cast(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_NE, yes, yes), t_int);       /* 0 */

    /* union：字段 0 是标签，字段 1 是载荷 */
    woort_IRv2Value* const u = woort_IRv2_mk_union(e, _real(c, 1.5), 300);
    results[21] = woort_IRv2_index_struct(e, u, 0, t_int); /* 300 */
    results[22] = woort_IRv2_cast(e, woort_IRv2_index_struct(e, u, 1, WOORT_IRv2_TYPE_REAL), t_int);
    results[23] = _add2(e, _int(c, 1), _int(c, 2));                                              /* 3 */

    /* 什么都不做的两条指令 */
    (void)woort_IRv2_nop(e);
    (void)woort_IRv2_debug_trap(e);

    /* type_of */
    _check_type("const_int", woort_IRv2_type_of(_int(c, 1)), WOORT_IRv2_TYPE_INT);
    _check_type("const_bool", woort_IRv2_type_of(_bool(c, true)), WOORT_IRv2_TYPE_BOOL);
    _check_type("const_real", woort_IRv2_type_of(_real(c, 1)), WOORT_IRv2_TYPE_REAL);
    _check_type("const_nil", woort_IRv2_type_of(nil), WOORT_IRv2_TYPE_NIL);
    _check_type("const_string", woort_IRv2_type_of(ab), WOORT_IRv2_TYPE_STRING);
    _check_type("cmp", woort_IRv2_type_of(woort_IRv2_cmp(e, WOORT_IRv2_PRED_EQ, ab, ab)),
        WOORT_IRv2_TYPE_BOOL);
    _check_type("mk_vec", woort_IRv2_type_of(woort_IRv2_mk_vec(e, NULL, 0)), WOORT_IRv2_TYPE_VEC);
    _check_type("mk_union", woort_IRv2_type_of(u), WOORT_IRv2_TYPE_STRUCT);
    _check_type("mk_pvalue", woort_IRv2_type_of(woort_IRv2_mk_pvalue(e, nil)), WOORT_IRv2_TYPE_PVALUE);

    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 25));
}

static const long long WOORT_EXPECTED_MISC[25] = {
    0, 1, 1, 14, 2, 1, 0, -5, -2, 3, 1, -3, -1, 3, 1, 99, 1, 1, 1, 1, 1, 300, 1, 3, 0
};

/* ========== 4c. 不会被读到的值 ========== */

/*
 * panic 之后的返回：每个返回类型各有一个函数，panic 之后 ret never_read_value 的值。
 * 这些函数都不会被调到，但都会被 lower 和 JIT 编译。
 */
static void _build_never_read(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type types[] = {
        WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_BOOL, WOORT_IRv2_TYPE_NIL,
        WOORT_IRv2_TYPE_REAL, WOORT_IRv2_TYPE_STRING, WOORT_IRv2_TYPE_DYN, WOORT_IRv2_TYPE_VEC,
        WOORT_IRv2_TYPE_MAP, WOORT_IRv2_TYPE_STRUCT, WOORT_IRv2_TYPE_CLOSURE,
        WOORT_IRv2_TYPE_GCHANDLE, WOORT_IRv2_TYPE_PVALUE,
    };
    enum { k_count = (int)(sizeof(types) / sizeof(types[0])) };

    for (int i = 0; i < k_count; ++i)
    {
        woort_IRv2Block* b = NULL;
        woort_IRv2Function* const f = _function(c, NULL, NULL, 0, types[i], &b);
        _NOT_NULL(f);
        if (f == NULL)
            return;

        const woort_IRv2Value* const value = woort_IRv2_never_read_value(f, types[i]);
        _NOT_NULL(value);
        if (value == NULL)
            return;
        _check_type("never_read_value", woort_IRv2_type_of(value), types[i]);

        (void)woort_IRv2_panic(b, _string(c, "unreachable"));
        (void)woort_IRv2_ret(b, value);
    }

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e != NULL)
    {
        const woort_IRv2Value* const result[1] = { _int(c, k_count) };
        (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
    }
}

static const long long WOORT_EXPECTED_NEVER_READ[1] = { 12 };

/* ========== 4d. 源码位置 ========== */

/*
 * x 在第 7 行，y 在（嵌套一层的）第 20 行，pop 之后回到第 7 行。
 * x 读自全局槽：常量表达式会被化简在编译时算掉，这里要的是留在代码里的指令。
 */
static void _build_srcloc(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (e == NULL)
        return;

    woort_IRv2Global* const g = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "g");
    _NOT_NULL(g);
    if (g == NULL)
        return;

    (void)woort_IRv2_store(e, g, _int(c, 3));

    const woort_IRv2Value* results[2];

    (void)woort_IRv2_push_srcloc(main, "irv2.wo", 7, 0, 7, 9);
    const woort_IRv2Value* const x = woort_IRv2_load(e, g);                                       /* 3 */

    (void)woort_IRv2_push_srcloc(main, "irv2.wo", 20, 0, 20, 9);
    const woort_IRv2Value* const y = woort_IRv2_mul(e, x, _int(c, 3));                            /* 9 */
    woort_IRv2_pop_srcloc(main);

    results[0] = _sub2(e, y, x);                                                                 /* 6 */
    woort_IRv2_pop_srcloc(main);

    /* x、y 都用了两次，三条指令都留在原地、各带自己的位置 */
    results[1] = _add2(e, x, y);                                                                 /* 12 */

    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

static const long long WOORT_EXPECTED_SRCLOC[2] = { 6, 12 };

/* 入口跑完之后查源码映射：两行都找得到，位置对得上，别的文件找不到 */
static void _check_srcloc(woort_CodeEnv* cenv)
{
    uint32_t at7 = 0;
    uint32_t at20 = 0;
    uint32_t nowhere = 0;

    if (!woort_CodeEnv_find_offset_by_srcloc(cenv, "irv2.wo", 7, &at7))
        _fail("srcloc: no code recorded for line 7");

    if (!woort_CodeEnv_find_offset_by_srcloc(cenv, "irv2.wo", 20, &at20))
        _fail("srcloc: no code recorded for line 20");

    if (woort_CodeEnv_find_offset_by_srcloc(cenv, "nowhere.wo", 7, &nowhere))
        _fail("srcloc: code recorded for a file that was never pushed");

    woort_SourceLocation location;
    memset(&location, 0, sizeof(location));
    if (!woort_CodeEnv_find_srcloc_by_offset(cenv, at20, &location))
        _fail("srcloc: no location at the code of line 20");
    else if (location.m_begin_line != 20)
        _fail("srcloc: the code of line 20 is recorded on line %u", location.m_begin_line);
    else if (location.m_filepath == NULL || strcmp(location.m_filepath, "irv2.wo") != 0)
        _fail("srcloc: the code of line 20 is recorded in \"%s\"",
            location.m_filepath != NULL ? location.m_filepath : "(none)");
}

/* ========== 4e. 超过 255 个值的构造 ========== */

#define N300 300u

/* func many_caps(p: int; 捕获 300 个 INT) -> int { return 最后一个捕获; } */
WOORT_NODISCARD static woort_IRv2Function* _make_many_caps(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[1] = { WOORT_IRv2_TYPE_INT };

    woort_IRv2Type* const types = (woort_IRv2Type*)malloc(N300 * sizeof(woort_IRv2Type));
    if (types == NULL)
    {
        _fail("many_caps: out of memory");
        return NULL;
    }

    for (uint32_t k = 0; k < N300; ++k)
        types[k] = WOORT_IRv2_TYPE_INT;

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f =
        woort_IRv2_function(c, "many_caps", params, 1, false, types, N300, &WOORT_TYPE_INT, &entry);
    free(types);

    if (f != NULL)
        (void)woort_IRv2_ret(entry, woort_IRv2_capture(f, N300 - 1));
    return f;
}

/*
 * 向量、结构体、map、闭包各带 300 个值：不弹栈的构造指令计数只有 8 位，
 * 这里改用会弹栈的原指令，之后重新预留窗口。
 */
static void _build_large(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const many = _make_many_caps(c);

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL || many == NULL)
        return;

    const woort_IRv2Value* items[N300];
    const woort_IRv2Value* fields[N300];
    const woort_IRv2Value* pairs[2 * N300];
    const woort_IRv2Value* captures[N300];

    for (uint32_t k = 0; k < N300; ++k)
    {
        items[k] = woort_IRv2_const_box(c, _int(c, (woort_Int)k + 1));
        fields[k] = _int(c, (woort_Int)k + 1);
        pairs[2 * k] = woort_IRv2_const_box(c, _int(c, (woort_Int)k));
        pairs[2 * k + 1] = woort_IRv2_const_box(c, _int(c, (woort_Int)k + 1000));
        captures[k] = _int(c, (woort_Int)k + 1);
    }

    woort_IRv2Value* const v = woort_IRv2_mk_vec(e, items, N300);
    woort_IRv2Value* const s = woort_IRv2_mk_struct(e, fields, N300);
    woort_IRv2Value* const m = woort_IRv2_mk_map(e, pairs, 2 * N300);
    woort_IRv2Value* const closure = woort_IRv2_mk_closure(e, many, captures, N300);

    const woort_IRv2Value* const no_args[1] = { _int(c, 0) };
    const woort_IRv2Value* const results[5] = {
        woort_IRv2_index_vec(e, v, _int(c, (woort_Int)N300 - 1), WOORT_IRv2_TYPE_INT), /* 300 */
        woort_IRv2_index_vec(e, v, _int(c, 0), WOORT_IRv2_TYPE_INT), /* 1 */
        woort_IRv2_index_struct(e, s, 255, WOORT_IRv2_TYPE_INT), /* 256 */
        woort_IRv2_index_map(e, m, _int(c, (woort_Int)N300 - 1), WOORT_IRv2_TYPE_INT), /* 1299 */
        _call_value(e, closure, WOORT_IRv2_TYPE_INT, no_args, 1),                     /* 300 */
    };

    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 5));
}

static const long long WOORT_EXPECTED_LARGE[5] = { 300, 1, 256, 1299, 300 };

static void _build_wide_fields(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Type integer = WOORT_IRv2_TYPE_INT;
    const woort_IRv2Value* fields[1025];
    for (uint32_t i = 0; i < 1025; ++i)
        fields[i] = _int(c, i);

    const woort_IRv2Value* const s = woort_IRv2_mk_struct(e, fields, 1025);
    const woort_IRv2Value* const short_read = woort_IRv2_index_struct(e, s, 255, integer);
    const woort_IRv2Value* const wide_read = woort_IRv2_index_struct(e, s, 256, integer);
    /* 大字段读出立即装箱，不能融合成只支持 N8 的 LDIDSTBOXI。 */
    const woort_IRv2Value* const boxed = woort_IRv2_cast(e, wide_read, WOORT_IRv2_TYPE_DYN);
    (void)woort_IRv2_set_struct(e, s, 1023, _int(c, 17));
    (void)woort_IRv2_set_struct(e, s, 1024, _int(c, 29));

    const woort_IRv2Value* const results[] = {
        short_read,
        boxed,
        woort_IRv2_index_struct(e, s, 1023, integer),
        woort_IRv2_index_struct(e, s, 1024, integer),
        woort_IRv2_index_struct(e, s, 0, integer),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 5));
}

static const long long WOORT_EXPECTED_WIDE_FIELDS[5] = { 255, 256, 17, 29, 0 };

/* ========== 4f. 前端直接用到的接口 ========== */

/*
 * 原生函数与它们的闭包都是 IRv2 的常量，由 finish 填进常量池：native + call_native 调用原生函数，
 * const_native_closure 得到的闭包经 call_value 调用，放进常量元组也行。库名与符号名随常量记录下来
 * （after 里核对）。global_index 给出的下标与 woort_CodeEnv_set_static_value / get_static_value 配合，
 * 可以在运行之前从 C 这边给全局槽赋初值、运行之后再读回来；function_address 给出的地址交给另一个
 * 编译器的 const_closure_at 之后，那边就可以调用这个 CodeEnv 里的函数（下面的 address 用例）。
 *
 *   原生闭包（实参的 2 倍）直接调用，再从常量元组 (闭包, 7) 的字段 0 里取出来调用；字段 1 是 7
 *   real(7) -> real 3.5、vec() -> [1, 2, 3]、dyn(5) -> 装箱的 10、void(4)、void(5)（不返回值的原生函数）
 *   全局槽 r（real，初值 2.5）：r + 1.5；全局槽 i（int，初值 20）：i * 3
 *   公共的调用形态：返回 bool，结果经出参交出；被调方不返回值时没有结果可交，出参给 NULL
 */
static const char* const g_frontend_library = "test_irv2_values";

static woort_IRv2Global* s_frontend_real_global;
static woort_IRv2Global* s_frontend_int_global;

static long long s_void_sum;     /* 不返回值的原生函数收到的实参之和 */
static long long s_closure_hits; /* 原生闭包被调用的次数 */

/* 闭包：被调用一次记一次，返回实参的 2 倍 */
WOORT_NODISCARD static woort_Api _closure_native(void)
{
    ++s_closure_hits;
    return woort_ret_int(woort_int(0) * 2);
}

/* real(x: int) -> real：x / 2 */
WOORT_NODISCARD static woort_Api _real_native(void)
{
    return woort_ret_real((woort_Real)woort_int(0) / 2);
}

/* vec() -> vec：[1, 2, 3]，元素是装箱的整数 */
WOORT_NODISCARD static woort_Api _vec_native(void)
{
    woort_set_vec(WOORT_RETURN_SLOT);

    woort_StackValue element;
    (void)woort_push_reserve(1, &element);

    for (woort_Int k = 1; k <= 3; ++k)
    {
        woort_set_box_int(element, k);
        woort_vec_push(WOORT_RETURN_SLOT, element);
    }

    woort_pop(1);
    return woort_ret();
}

/* dyn(x: int) -> dyn：装箱的 2x */
WOORT_NODISCARD static woort_Api _dyn_native(void)
{
    return woort_ret_box_int(woort_int(0) * 2);
}

/* void(x: int)：把实参累加到 C 这边的计数器 */
WOORT_NODISCARD static woort_Api _void_native(void)
{
    s_void_sum += (long long)woort_int(0);
    return woort_ret_void();
}

static void _build_frontend(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    s_void_sum = 0;
    s_closure_hits = 0;

    /* 库名与符号名随常量记录下来，保存成二进制时按名字重新解析 */
    woort_IRv2Native* const real_fn = woort_IRv2_native(c, &_real_native, &WOORT_TYPE_REAL,
        g_frontend_library, "real_native");
    woort_IRv2Native* const vec_fn = woort_IRv2_native(c, &_vec_native, &WOORT_TYPE_VEC,
        g_frontend_library, "vec_native");
    woort_IRv2Native* const dyn_fn = woort_IRv2_native(c, &_dyn_native, &WOORT_TYPE_DYN,
        g_frontend_library, "dyn_native");
    woort_IRv2Native* const void_fn = woort_IRv2_native(c, &_void_native, NULL,
        g_frontend_library, "void_native");
    const woort_IRv2Value* const closure = woort_IRv2_const_native_closure(c, &_closure_native,
        g_frontend_library, "closure_native");
    _NOT_NULL(real_fn);
    _NOT_NULL(vec_fn);
    _NOT_NULL(dyn_fn);
    _NOT_NULL(void_fn);
    _NOT_NULL(closure);

    /* 同样的函数带着同样的名字是同一个常量：闭包是同一个值，原生函数共用常量池槽
       （after 里按记录的条数核对）；名字不同就是另一个常量 */
    const woort_IRv2Value* const closure_again = woort_IRv2_const_native_closure(c, &_closure_native,
        g_frontend_library, "closure_native");
    const woort_IRv2Value* const closure_anonymous =
        closure != NULL ? woort_IRv2_const_native_closure(c, &_closure_native, NULL, NULL) : NULL;
    woort_IRv2Native* const void_again =
        woort_IRv2_native(c, &_void_native, NULL, g_frontend_library, "void_native");
    _NOT_NULL(closure_again);
    _NOT_NULL(void_again);
    _check_int("const_native_closure: same constant", closure != NULL && closure == closure_again, 1);
    _check_int("const_native_closure: other names, other constant",
        closure != NULL && closure_anonymous != NULL && closure_anonymous != closure, 1);

    /* 下标是创建顺序 */
    s_frontend_real_global = woort_IRv2_global(c, WOORT_IRv2_TYPE_REAL, "r");
    s_frontend_int_global = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "i");
    _NOT_NULL(s_frontend_real_global);
    _NOT_NULL(s_frontend_int_global);

    if (s_frontend_real_global != NULL && s_frontend_int_global != NULL)
    {
        _check_int("global_index(r)", (long long)woort_IRv2_global_index(s_frontend_real_global), 0);
        _check_int("global_index(i)", (long long)woort_IRv2_global_index(s_frontend_int_global), 1);
    }

    const woort_IRv2Value* const four = _int(c, 4);
    const woort_IRv2Value* const five = _int(c, 5);
    const woort_IRv2Value* const seven = _int(c, 7);

    /* 公共的调用形态：结果经出参交出，返回 true */
    woort_IRv2Value* doubled = NULL;
    _check_int("call_value: result through the out-parameter", closure != NULL &&
        woort_IRv2_call_value(e, closure, &WOORT_TYPE_INT, &five, 1, &doubled) && doubled != NULL, 1);
    woort_IRv2Value* halved = NULL;
    _check_int("call_native: result through the out-parameter", real_fn != NULL &&
        woort_IRv2_call_native(e, real_fn, &seven, 1, &halved) && halved != NULL, 1);

    /* 原生闭包是常量：放进常量元组 */
    const woort_IRv2Value* const pair_items[2] = { closure, seven };
    const woort_IRv2Value* const pair =
        closure != NULL ? woort_IRv2_const_struct(c, pair_items, 2) : NULL;
    _NOT_NULL(pair);

    const woort_IRv2Value* const results[8] = {
        doubled,                                                                                   /* 10 */
        pair != NULL
            ? _call_value(e,
                woort_IRv2_index_struct(e, pair, 0, WOORT_IRv2_TYPE_CLOSURE),
                WOORT_IRv2_TYPE_INT, &five, 1)                                                         /* 10 */
            : NULL,
        pair != NULL ? woort_IRv2_index_struct(e, pair, 1, WOORT_IRv2_TYPE_INT) : NULL, /* 7 */
        halved != NULL ? _to_int(e, halved) : NULL,                                           /* 3 */
        woort_IRv2_index_vec(e, _call_native(e, vec_fn, NULL, 0), _int(c, 2), WOORT_IRv2_TYPE_INT), /* 3 */
        woort_IRv2_unbox(e, _call_native(e, dyn_fn, &five, 1), WOORT_IRv2_TYPE_INT),          /* 10 */
        NULL, /* 下面由全局槽填上 */
        NULL,
    };

    /* 不返回值的原生函数：没有结果可交，出参给 NULL，同样返回 true */
    _check_int("call_native on a native that returns nothing", void_fn != NULL && void_again != NULL &&
        woort_IRv2_call_native(e, void_fn, &four, 1, NULL) &&
        woort_IRv2_call_native(e, void_again, &five, 1, NULL), 1);

    if (s_frontend_real_global != NULL && s_frontend_int_global != NULL)
    {
        (void)woort_IRv2_store(e, s_frontend_real_global,
            woort_IRv2_add(e, woort_IRv2_load(e, s_frontend_real_global), _real(c, 1.5)));
        (void)woort_IRv2_store(e, s_frontend_int_global,
            woort_IRv2_mul(e, woort_IRv2_load(e, s_frontend_int_global), _int(c, 3)));

        /* 两个全局槽在程序里的终值：4.0 与 60 */
        const woort_IRv2Value* const final[8] = {
            results[0], results[1], results[2], results[3], results[4], results[5],
            _to_int(e, woort_IRv2_load(e, s_frontend_real_global)),
            woort_IRv2_load(e, s_frontend_int_global),
        };
        (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, final, 8));
    }
    else
    {
        (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 6));
    }
}

/* 运行之前：给两个全局槽初值 */
static void _fill_frontend_statics(woort_CodeEnv* cenv)
{
    bool locked = woort_GC_sync_marking_lock();

    woort_Value value;
    value.m_real = 2.5;
    woort_CodeEnv_set_static_value(cenv, woort_IRv2_global_index(s_frontend_real_global), &value);
    value.m_integer = 20;
    woort_CodeEnv_set_static_value(cenv, woort_IRv2_global_index(s_frontend_int_global), &value);

    if (locked) woort_GC_sync_marking_unlock();
}

/*
 * 运行之后：不返回值的原生函数与原生闭包的调用次数，原生函数常量记下的库名、符号名与种类，全局槽的终值。
 * 常量池里带着这个库名的记录恰好是五个：四个原生函数调用目标与一个原生闭包。
 */
static void _after_frontend(woort_CodeEnv* cenv)
{
    static const char* const expected_names[] = {
        "closure_native", "dyn_native", "real_native", "vec_native", "void_native",
    };
    size_t hits[5] = { 0, 0, 0, 0, 0 };
    size_t named = 0;
    size_t closures = 0;

    for (size_t i = 0; i < _woort_vector_size(&cenv->m_const_records); ++i)
    {
        const woort_ConstRecord_t* const record =
            (const woort_ConstRecord_t*)_woort_vector_at(&cenv->m_const_records, i);

        if (record->m_lib_name == NULL || strcmp(record->m_lib_name, g_frontend_library) != 0)
            continue;

        ++named;
        closures += record->m_type == WOORT_CONST_TYPE_EXTERN_CLOSURE;

        for (size_t k = 0; k < 5; ++k)
        {
            if (record->m_func_name != NULL && strcmp(record->m_func_name, expected_names[k]) == 0)
                ++hits[k];
        }
    }

    _check_int("native constants of the library", (long long)named, 5);
    _check_int("native closures of the library", (long long)closures, 1);
    for (size_t k = 0; k < 5; ++k)
        _check_int(expected_names[k], (long long)hits[k], 1);

    _check_int("void native: sum of arguments", s_void_sum, 9);
    _check_int("native closure: calls", s_closure_hits, 2);

    woort_Value value;
    woort_CodeEnv_get_static_value(cenv, woort_IRv2_global_index(s_frontend_real_global), &value);
    const woort_Real real = value.m_real;
    woort_CodeEnv_get_static_value(cenv, woort_IRv2_global_index(s_frontend_int_global), &value);
    const woort_Int integer = value.m_integer;

    if (real != 4.0)
        _fail("static r: %g, expected 4", (double)real);
    _check_int("static i", (long long)integer, 60);
}

static const long long WOORT_EXPECTED_FRONTEND[8] = { 10, 10, 7, 3, 3, 10, 4, 60 };

/* ========== 4g. 跨 CodeEnv 的调用：woort_IRv2_function_address ========== */

/*
 * REPL 的用法：前一个 CodeEnv 里的函数，在后一个 CodeEnv 里经 const_closure_at 调用。
 *   A：double(x: int) -> int { return x * 2; }，入口返回 0
 *   B：以 A 中 double 的字节码地址建闭包常量，入口经 call_value 调用它：double(21) = 42
 */

WOORT_NODISCARD static woort_IRv2Function* _build_library(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const main = _function(c, "main", NULL, 0, WOORT_IRv2_TYPE_INT, &entry);
    if (main == NULL)
        return NULL;
    (void)woort_IRv2_set_entry(c, main);

    woort_IRv2Block* body = NULL;
    woort_IRv2Function* const f = _function(c, "double", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &body);
    if (f == NULL)
        return NULL;

    (void)woort_IRv2_ret(body, woort_IRv2_mul(body, woort_IRv2_param(f, 0), _int(c, 2)));
    (void)woort_IRv2_ret(entry, _int(c, 0));
    return f;
}

/* address：A 里 double 的字节码地址，A finish 之后才取得到 */
static void _build_caller(woort_IRv2Compiler* c, const woort_Bytecode* address)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const closure = woort_IRv2_const_closure_at(c, address);
    _NOT_NULL(closure);

    /* 同样的地址是同一个常量 */
    _check_int("const_closure_at: same constant",
        closure != NULL && closure == woort_IRv2_const_closure_at(c, address), 1);

    const woort_IRv2Value* const argument = _int(c, 21);
    const woort_IRv2Value* const results[1] = {
        closure != NULL ? _call_value(e, closure, WOORT_IRv2_TYPE_INT, &argument, 1) : NULL,
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 1));
}

static void _run_address(int jit)
{
    const int failures_before = s_failures;
    int jit_linked = 0;

    char run_tag[64];
    (void)snprintf(run_tag, sizeof(run_tag), "address(%s)", jit ? "jit" : "interpreter");
    WOORT_RUN_TAG = run_tag;

    woort_IRv2Compiler* const library = woort_IRv2_compiler(WOORT_IRv2_DEBUG_FULL);
    woort_IRv2Compiler* const caller = woort_IRv2_compiler(WOORT_IRv2_DEBUG_FULL);
    woort_CodeEnv* library_cenv = NULL;
    woort_CodeEnv* caller_cenv = NULL;
    woort_VMRuntime* vm = NULL;

    if (library == NULL || caller == NULL)
    {
        _fail("compiler: out of memory");
        goto done;
    }

    {
        woort_IRv2Function* const f = _build_library(library);
        if (f == NULL || !woort_IRv2_finish(library, &library_cenv))
        {
            _fail("library: finish failed");
            goto done;
        }

        /* 地址要在 finish 之后取 */
        const woort_Bytecode* const address = woort_IRv2_function_address(f);
        if (address == NULL)
        {
            _fail("function_address: NULL");
            goto done;
        }

        _build_caller(caller, address);
        if (!woort_IRv2_finish(caller, &caller_cenv))
        {
            _fail("caller: finish failed");
            goto done;
        }
    }

    (void)woort_VMRuntime_create(&vm);
    (void)woort_VMRuntime_swap(vm);

    {
        woort_StackValue sv;
        (void)woort_push_reserve(2, &sv); /* [0] 返回值 [1] 元素 */

        if (woort_bootup(sv, caller_cenv, jit != 0) != WOORT_VM_CALL_STATUS_NORMAL)
            _fail("bootup status");
        else
        {
            jit_linked = jit && caller_cenv->m_jit_linked;

            if (woort_vec_len(sv) != 1)
                _fail("vector length %u, expected 1", (unsigned)woort_vec_len(sv));
            else if (!woort_vec_get(sv + 1, sv, 0))
                _fail("woort_vec_get(0) failed");
            else if (woort_unbox_type(sv + 1) != WOORT_BOX_VALUE_TYPE_INT)
                _fail("element 0 is not a boxed int (type %d)", (int)woort_unbox_type(sv + 1));
            else
                _check_int("double(21)", (long long)woort_unbox_int(sv + 1), 42);
        }

        woort_pop(2);
        (void)woort_VMRuntime_swap(NULL);
    }

done:
    if (caller_cenv != NULL)
        woort_CodeEnv_drop(caller_cenv);
    if (library_cenv != NULL)
        woort_CodeEnv_drop(library_cenv);
    if (vm != NULL)
        woort_VMRuntime_destroy(vm);
    if (caller != NULL)
        woort_IRv2_close(caller);
    if (library != NULL)
        woort_IRv2_close(library);

    _report("address", failures_before, jit_linked);
}

/* ========== 5. 运行时错误 ========== */

/* 入口里发 div(1, x)，x 是没有写过的全局槽（0）：除数不是常量，要先检查 */
static void _build_panic_div_zero(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);

    woort_IRv2Global* const zero = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, NULL);
    _NOT_NULL(zero);

    if (e != NULL && zero != NULL)
    {
        const woort_IRv2Value* const result[1] =
            { woort_IRv2_div(e, _int(c, 1), woort_IRv2_load(e, zero)) };
        (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
    }
}

/* INT64_MIN / -1：除数是 -1，检查的是被除数 */
static void _build_panic_div_overflow(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const result[1] = { woort_IRv2_div(e, _int(c, INT64_MIN), _int(c, -1)) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
}

/* 越界：向量下标 */
static void _build_panic_range(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const items[2] = { _int(c, 1), _int(c, 2) };
    woort_IRv2Value* const v = woort_IRv2_mk_vec(e, items, 2);
    const woort_IRv2Value* const result[1] = { woort_IRv2_index_vec(e, v, _int(c, 5), WOORT_IRv2_TYPE_INT) };

    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
}

/* typed index of a missing key */
static void _build_panic_missing_key(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    woort_IRv2Value* const m = woort_IRv2_mk_map(e, NULL, 0);
    const woort_IRv2Value* const result[1] = {
        woort_IRv2_index_map(e, m, _int(c, 1), WOORT_IRv2_TYPE_INT),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
}

/* 拆箱类型不对 */
static void _build_panic_bad_unbox(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const boxed = woort_IRv2_cast(e, _int(c, 1), WOORT_IRv2_TYPE_DYN);
    const woort_IRv2Value* const result[1] = { woort_IRv2_unbox(e, boxed, WOORT_IRv2_TYPE_REAL) };

    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
}

/* 索引保留原有的装箱类型；只有显式拆箱才报类型错误。 */
static void _build_panic_bad_index_unbox(woort_IRv2Compiler* c, bool map)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const key = _int(c, 0);
    const woort_IRv2Value* const items[] = { key, _string(c, "value") };
    const woort_IRv2Value* const boxed = map
        ? woort_IRv2_index_map(e, woort_IRv2_mk_map(e, items, 2), key, WOORT_IRv2_TYPE_DYN)
        : woort_IRv2_index_vec(e, woort_IRv2_mk_vec(e, items + 1, 1), key, WOORT_IRv2_TYPE_DYN);
    _check_type("index result", woort_IRv2_type_of(boxed), WOORT_IRv2_TYPE_DYN);
    const woort_IRv2Value* const result[] = { woort_IRv2_unbox(e, boxed, WOORT_IRv2_TYPE_INT) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
}

static void _build_panic_bad_vec_unbox(woort_IRv2Compiler* c) { _build_panic_bad_index_unbox(c, false); }
static void _build_panic_bad_map_unbox(woort_IRv2Compiler* c) { _build_panic_bad_index_unbox(c, true); }

/* assert_type 失败 */
static void _build_panic_bad_assert(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const boxed = woort_IRv2_cast(e, _int(c, 1), WOORT_IRv2_TYPE_DYN);
    (void)woort_IRv2_assert_type(e, boxed, WOORT_IRv2_TYPE_REAL);

    const woort_IRv2Value* const result[1] = { boxed };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
}

/* 展开比向量长 */
static void _build_panic_short_spread(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const add = _binary(c, "add", &_add2);

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const items[1] = { _int(c, 1) };
    woort_IRv2Value* const v = woort_IRv2_mk_vec(e, items, 1);

    const woort_IRv2Value* const args[1] = { woort_IRv2_spread(e, v, 2, false) };
    const woort_IRv2Value* const result[1] = { _call(e, add, args, 1) };

    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
}

/* 运行期展开的向量比 fixed_count 短：UNPACKVECALL 在调用之前就 panic，原生函数不会被调到 */
static void _build_panic_short_rest(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    woort_IRv2Native* const native = woort_IRv2_native(c, &_void_native, &WOORT_TYPE_INT, NULL, NULL);
    _NOT_NULL(native);
    if (native == NULL)
        return;

    const woort_IRv2Value* const items[1] = { _int(c, 1) };
    woort_IRv2Value* const v = woort_IRv2_mk_vec(e, items, 1);

    const woort_IRv2Value* const args[1] = { woort_IRv2_spread_rest(e, v, 2, false) };
    const woort_IRv2Value* const result[1] = { _call_native(e, native, args, 1) };

    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
}

/* 显式的 panic */
static void _build_panic_message(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    (void)woort_IRv2_panic(e, _string(c, "boom"));

    const woort_IRv2Value* const result[1] = { _int(c, 1) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
}

/* 被调到的函数 panic 之后返回一个不会被读到的值：panic 在前，调用它的入口也走不到返回 */
static void _build_panic_never_read(woort_IRv2Compiler* c)
{
    woort_IRv2Block* boom_entry = NULL;
    woort_IRv2Function* const boom =
        _function(c, "boom", NULL, 0, WOORT_IRv2_TYPE_STRING, &boom_entry);
    _NOT_NULL(boom);

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const entry_fn = _entry(c, &e);
    if (boom == NULL || entry_fn == NULL)
        return;

    (void)woort_IRv2_panic(boom_entry, _string(c, "boom"));
    (void)woort_IRv2_ret(boom_entry, woort_IRv2_never_read_value(boom, WOORT_IRv2_TYPE_STRING));

    (void)_call(e, boom, NULL, 0);
    (void)woort_IRv2_ret(e, woort_IRv2_never_read_value(entry_fn, WOORT_IRv2_TYPE_VEC));
}

/* INT64_MIN % -1：取余的除数是 -1，检查的是被除数 */
static void _build_panic_mod_overflow(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const result[1] = { woort_IRv2_mod(e, _int(c, INT64_MIN), _int(c, -1)) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
}

/* 坏的 cast：装着向量的 DYN 当成 STRUCT 拆箱 */
static void _build_panic_bad_cast(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const items[2] = { _int(c, 1), _int(c, 2) };
    const woort_IRv2Value* const boxed =
        woort_IRv2_cast(e, woort_IRv2_mk_vec(e, items, 2), WOORT_IRv2_TYPE_DYN);
    const woort_IRv2Value* const structure = woort_IRv2_cast(e, boxed, WOORT_IRv2_TYPE_STRUCT);

    const woort_IRv2Value* const result[1] =
        { woort_IRv2_index_struct(e, structure, 0, WOORT_IRv2_TYPE_INT) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
}

/* 装着 nil 的 DYN 转成 type：除了转成 STRING（和原样取出为 NIL），都是 bad cast */
static void _build_panic_nil_cast(woort_IRv2Compiler* c, woort_IRv2Type type)
{
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    /* 没写过的 DYN 槽里是 nil，内容是什么到运行时才知道 */
    woort_IRv2Global* const slot = woort_IRv2_global(c, WOORT_IRv2_TYPE_DYN, NULL);
    _NOT_NULL(slot);
    if (slot == NULL)
        return;

    const woort_IRv2Value* const result[1] = { woort_IRv2_cast(e, woort_IRv2_load(e, slot), type) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
}

static void _build_panic_nil_cast_int(woort_IRv2Compiler* c) { _build_panic_nil_cast(c, WOORT_IRv2_TYPE_INT); }
static void _build_panic_nil_cast_real(woort_IRv2Compiler* c) { _build_panic_nil_cast(c, WOORT_IRv2_TYPE_REAL); }
static void _build_panic_nil_cast_bool(woort_IRv2Compiler* c) { _build_panic_nil_cast(c, WOORT_IRv2_TYPE_BOOL); }

/* ========== Main ========== */

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    woort_init(0, NULL);
    setvbuf(stdout, NULL, _IONBF, 0);

    (void)printf("\n=== IRv2 (high-level typed SSA IR): values ===\n\n");

    _run_both("containers", _build_containers, NULL, NULL, WOORT_EXPECTED_CONTAINERS, 39);
    _run_both("spreads", _build_spreads, NULL, NULL, WOORT_EXPECTED_SPREADS, 17);
    _run_both("casts", _build_casts, NULL, NULL, WOORT_EXPECTED_CASTS, 38);
    _run_both("const box", _build_const_box, NULL, NULL, WOORT_EXPECTED_CONST_BOX, 14);
    _run_both("memory", _build_memory, NULL, &_after_memory, WOORT_EXPECTED_MEMORY, 9);
    _run_both("misc", _build_misc, NULL, NULL, WOORT_EXPECTED_MISC, 25);
    _run_both("never read", _build_never_read, NULL, NULL, WOORT_EXPECTED_NEVER_READ, 1);
    _run_both("srcloc", _build_srcloc, NULL, &_check_srcloc, WOORT_EXPECTED_SRCLOC, 2);
    _run_both("large", _build_large, NULL, NULL, WOORT_EXPECTED_LARGE, 5);
    _run_both("wide fields", _build_wide_fields, NULL, NULL, WOORT_EXPECTED_WIDE_FIELDS, 5);
    _run_both("frontend", _build_frontend, &_fill_frontend_statics, &_after_frontend, WOORT_EXPECTED_FRONTEND, 8);
    for (int jit = 0; jit < 2; ++jit)
        _run_address(jit);

    _expect_panic("panic(div by zero)", _build_panic_div_zero, WOORT_PANIC_INTEGER_DIV_FAIL);
    _expect_panic("panic(INT64_MIN / -1)", _build_panic_div_overflow, WOORT_PANIC_INTEGER_DIV_FAIL);
    _expect_panic("panic(INT64_MIN % -1)", _build_panic_mod_overflow, WOORT_PANIC_INTEGER_DIV_FAIL);
    _expect_panic("panic(bad cast)", _build_panic_bad_cast, WOORT_PANIC_BAD_TYPE);
    _expect_panic("panic(nil cast to int)", _build_panic_nil_cast_int, WOORT_PANIC_BAD_TYPE);
    _expect_panic("panic(nil cast to real)", _build_panic_nil_cast_real, WOORT_PANIC_BAD_TYPE);
    _expect_panic("panic(nil cast to bool)", _build_panic_nil_cast_bool, WOORT_PANIC_BAD_TYPE);
    _expect_panic("panic(index out of range)", _build_panic_range, WOORT_PANIC_INDEX_OUT_OF_RANGE);
    _expect_panic("panic(missing key)", _build_panic_missing_key, WOORT_PANIC_INDEX_OUT_OF_RANGE);
    _expect_panic("panic(bad unbox)", _build_panic_bad_unbox, WOORT_PANIC_BAD_TYPE);
    _expect_panic("panic(bad vec index unbox)", _build_panic_bad_vec_unbox, WOORT_PANIC_BAD_TYPE);
    _expect_panic("panic(bad map index unbox)", _build_panic_bad_map_unbox, WOORT_PANIC_BAD_TYPE);
    _expect_panic("panic(bad assert_type)", _build_panic_bad_assert, WOORT_PANIC_BAD_TYPE);
    _expect_panic("panic(short spread)", _build_panic_short_spread, WOORT_PANIC_INDEX_OUT_OF_RANGE);
    _expect_panic("panic(short rest)", _build_panic_short_rest, WOORT_PANIC_INDEX_OUT_OF_RANGE);
    _expect_panic("panic(message)", _build_panic_message, WOORT_PANIC_ABORTED);
    _expect_panic("panic(never-read return)", _build_panic_never_read, WOORT_PANIC_ABORTED);

    (void)printf("\n  %d failure(s).\n\n", s_failures);

    woort_shutdown(NULL, NULL);

    if (s_failures == 0)
    {
        (void)printf("test_irv2_values: ALL PASS\n");
        return 0;
    }

    (void)printf("test_irv2_values: %d FAILURES\n", s_failures);
    return 1;
}
