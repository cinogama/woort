/*
 * IRv2 黑盒测试（一）：只用公开接口建程序，在解释器与 JIT 下运行并核对结果。
 *
 *   1. calls      —— 调用：常量与寄存器实参、嵌套调用的结果直接写进外层的窗口槽、
 *                    结果被丢弃的调用、VOID 调用、全局槽；INT / REAL / STRING 的运算与比较
 *   2. loops      —— 变量与循环：while、带 if 的 for（合流点按需生成块参数）、
 *                    斐波那契（两个循环变量在回边上交叉）
 *   3. ssa        —— 块参数：菱形（声明的参数与边上的搬运）、三个变量轮换（并行搬运成环）、
 *                    两个目标相同的 cond_br、条件本身是回边上被改写的参数
 *   4. variadic   —— 变参：packargs、计数槽、静态展开、运行期展开（压栈路径）、原生函数
 *   5. closures   —— 闭包：捕获的顺序与类型、const_closure、导出符号（从 C 调用）
 *   6. increment  —— 循环变量在块参数的寄存器上就地更新：更新之前算出、之后才发射的值
 *                    （下沉的实参表达式、融进 cast 的字段读取）读到的仍是更新之前的值
 *   7. debug      —— 调试模式下的变量：结果与 SSA 模式相同
 */

#include "test_irv2_common.h"

/* ========== 1. 调用 ========== */

static void _build_calls(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const add = _binary(c, "add", &_add2);
    woort_IRv2Function* const sub = _binary(c, "sub", &_sub2);
    woort_IRv2Function* const mul = _binary(c, "mul", &_mul2);
    woort_IRv2Function* const neg = _unary(c, "neg", &_neg1);

    /* func bump(by: int) { counter += by; } */
    woort_IRv2Block* bump_entry = NULL;
    woort_IRv2Function* const bump =
        _function(c, "bump", g_one_int, 1, WOORT_IRv2_TYPE_VOID, &bump_entry);
    woort_IRv2Global* const counter = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "counter");
    _NOT_NULL(counter);

    if (bump != NULL)
    {
        (void)woort_IRv2_store(bump_entry, counter, woort_IRv2_add(bump_entry,
            woort_IRv2_load(bump_entry, counter), woort_IRv2_param(bump, 0)));
        (void)woort_IRv2_ret(bump_entry, NULL);
    }

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    (void)woort_IRv2_store(e, counter, _int(c, 100));

    /* 结果被丢弃的调用：VOID 的，和有返回值但没人要的 */
    (void)_call1(e, bump, _int(c, 5));
    (void)_call2(e, add, _int(c, 1), _int(c, 2));

    /* 常量直接加载进窗口槽；寄存器值搬运进窗口槽 */
    woort_IRv2Value* const r0 = _call2(e, add, _int(c, 1), _int(c, 2));          /* 3 */
    woort_IRv2Value* const r1 = _call2(e, add, r0, _int(c, 3));                  /* 6 */
    woort_IRv2Value* const r2 = _call2(e, add, r0, r1);                          /* 9 */
    woort_IRv2Value* const r3 = _call2(e, sub, r1, r0);                          /* 3 */

    /*
     * 嵌套调用只在这里使用：内层的结果直接写进外层的窗口槽。两种位置都要对：
     * 内层的结果是第 2 个实参（读序 1，先于其它实参写进槽），或者是第 1 个实参（读序 0，最后写）。
     * 各个值特意取得互不相同，位置写错了才看得出来。
     */
    woort_IRv2Value* const inner = _call2(e, add, r0, _int(c, 4));               /* 7 */
    woort_IRv2Value* const r4 = _call2(e, mul, r1, inner);                       /* 6 * 7 = 42 */
    woort_IRv2Value* const r8 = _call2(e, mul, _call2(e, add, r1, _int(c, 4)), r3);  /* 10 * 3 = 30 */

    /* 多次使用的值留在寄存器里 */
    woort_IRv2Value* const r5 = _call1(e, neg, r4);                              /* -42 */
    woort_IRv2Value* const r6 = _call2(e, add, r2, r2);                          /* 18 */

    /* 只在这里使用的算术直接算进窗口槽 */
    woort_IRv2Value* const r7 = _call2(e, sub, _add2(e, r2, r1), r0);            /* 12 */

    /* 全局读 */
    woort_IRv2Value* const loaded = woort_IRv2_load(e, counter);                 /* 105 */

    /* REAL 与 STRING 的运算 */
    woort_IRv2Value* const half =
        _to_int(e, woort_IRv2_add(e, _real(c, 1.5), _real(c, 2.25)));            /* 3 */
    woort_IRv2Value* const quotient =
        _to_int(e, woort_IRv2_div(e, _real(c, 7.0), _real(c, 2.0)));             /* 3 */
    woort_IRv2Value* const negative = _to_int(e, _neg1(e, _real(c, 2.5)));       /* -2 */

    /* 整数除法：除数是常量时不检查，是寄存器时先检查 */
    woort_IRv2Value* const idiv = _add2(e, woort_IRv2_div(e, _int(c, 20), r0),
        woort_IRv2_div(e, _int(c, 9), _int(c, 3)));                              /* 9 */
    woort_IRv2Value* const imod = woort_IRv2_mod(e, _int(c, 20), r0);            /* 2 */

    /* 字符串：拼接、按内容比较 */
    const woort_IRv2Value* const text = woort_IRv2_add(e, _string(c, "ab"), _string(c, "cd"));
    woort_IRv2Value* const same = _to_int(e,
        woort_IRv2_cmp(e, WOORT_IRv2_PRED_EQ, text, _string(c, "abcd")));        /* 1 */
    woort_IRv2Value* const ordered = _to_int(e,
        woort_IRv2_cmp(e, WOORT_IRv2_PRED_LT, text, _string(c, "abce")));        /* 1 */

    /* 逻辑运算 */
    woort_IRv2Value* const logic = _to_int(e, woort_IRv2_or(e,
        woort_IRv2_not(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_GE, r5, r6)),
        woort_IRv2_and(e,
            woort_IRv2_cmp(e, WOORT_IRv2_PRED_NE, r5, r6),
            woort_IRv2_cmp(e, WOORT_IRv2_PRED_LE, r6, r6))));                    /* 1 */

    const woort_IRv2Value* const elements[18] = {
        r0, r1, r2, r3, r4, r5, r6, r7, loaded,
        half, quotient, negative, idiv, imod, same, ordered, logic, r8,
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mkvec(e, elements, 18));
}

static const long long g_expected_calls[18] = {
    3, 6, 9, 3, 42, -42, 18, 12, 105, 3, 3, -2, 9, 2, 1, 1, 1, 30,
};

/* ========== 2. 变量与循环 ========== */

/*
 * 入口里的三段循环（顺序执行，每段之后进一个新的块继续）：
 *
 *   s = 0; i = 0;  while (i < 10) { s += i; ++i; }                          s == 45, i == 10
 *   acc = 0; i = 0; while (i < 10) { if (i % 2 == 0) acc += i; ++i; }      acc == 20
 *   a = 0; b = 1; i = 0; while (i < 10) { t = a + b; a = b; b = t; ++i; }  a == 55
 *
 * 最后一段里先算出下一个数再写回，所以读 a、读 b 都在写之前。
 */
static void _build_loops(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (e == NULL)
        return;

    woort_IRv2Variable* const s = _variable(main, "s");
    woort_IRv2Variable* const i = _variable(main, "i");
    woort_IRv2Variable* const acc = _variable(main, "acc");
    woort_IRv2Variable* const a = _variable(main, "a");
    woort_IRv2Variable* const b = _variable(main, "b");

    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* const one = _int(c, 1);
    const woort_IRv2Value* const ten = _int(c, 10);

    /* while (i < 10) */
    _store(e, s, zero);
    _store(e, i, zero);

    woort_IRv2Block* const w = _block(main);
    woort_IRv2Block* const w_body = _block(main);
    woort_IRv2Block* const w_exit = _block(main);

    (void)woort_IRv2_br(e, w, NULL, 0);
    (void)woort_IRv2_cond_br(w, _less(w, _load(w, i), ten), w_body, NULL, 0, w_exit, NULL, 0);

    _store(w_body, s, _add2(w_body, _load(w_body, s), _load(w_body, i)));
    _store(w_body, i, _add2(w_body, _load(w_body, i), one));
    (void)woort_IRv2_br(w_body, w, NULL, 0);

    /* 循环之后读到的 i 是最后一轮回边带回来的值 */
    const woort_IRv2Value* const sum = _load(w_exit, s);
    const woort_IRv2Value* const last = _load(w_exit, i);

    /* for (i = 0; i < 10; ++i) if (i % 2 == 0) acc += i */
    woort_IRv2Block* const c1 = _block(main);
    (void)woort_IRv2_br(w_exit, c1, NULL, 0);

    _store(c1, acc, zero);
    _store(c1, i, zero);

    woort_IRv2Block* const f = _block(main);
    woort_IRv2Block* const f_body = _block(main);
    woort_IRv2Block* const f_even = _block(main);
    woort_IRv2Block* const f_merge = _block(main);
    woort_IRv2Block* const f_exit = _block(main);

    (void)woort_IRv2_br(c1, f, NULL, 0);
    (void)woort_IRv2_cond_br(f, _less(f, _load(f, i), ten), f_body, NULL, 0, f_exit, NULL, 0);
    (void)woort_IRv2_cond_br(f_body, woort_IRv2_cmp(f_body, WOORT_IRv2_PRED_EQ,
            woort_IRv2_mod(f_body, _load(f_body, i), _int(c, 2)), zero),
        f_even, NULL, 0, f_merge, NULL, 0);

    /* 只有这一条边改了 acc：合流点要一个参数，另一条边上多一次搬运 */
    _store(f_even, acc, _add2(f_even, _load(f_even, acc), _load(f_even, i)));
    (void)woort_IRv2_br(f_even, f_merge, NULL, 0);

    _store(f_merge, i, _add2(f_merge, _load(f_merge, i), one));
    (void)woort_IRv2_br(f_merge, f, NULL, 0);

    const woort_IRv2Value* const even_sum = _load(f_exit, acc);

    /* 斐波那契 */
    woort_IRv2Block* const c2 = _block(main);
    (void)woort_IRv2_br(f_exit, c2, NULL, 0);

    _store(c2, a, zero);
    _store(c2, b, one);
    _store(c2, i, zero);

    woort_IRv2Block* const p = _block(main);
    woort_IRv2Block* const p_body = _block(main);
    woort_IRv2Block* const p_exit = _block(main);

    (void)woort_IRv2_br(c2, p, NULL, 0);
    (void)woort_IRv2_cond_br(p, _less(p, _load(p, i), ten), p_body, NULL, 0, p_exit, NULL, 0);

    const woort_IRv2Value* const next = _add2(p_body, _load(p_body, a), _load(p_body, b));
    _store(p_body, a, _load(p_body, b));
    _store(p_body, b, next);
    _store(p_body, i, _add2(p_body, _load(p_body, i), one));
    (void)woort_IRv2_br(p_body, p, NULL, 0);

    const woort_IRv2Value* const results[4] = { sum, last, even_sum, _load(p_exit, a) };
    (void)woort_IRv2_ret(p_exit, woort_IRv2_mkvec(p_exit, results, 4));
}

static const long long g_expected_loops[4] = { 45, 10, 20, 55 };

/* ========== 3. 块参数 ========== */

/* func max(a: int, b: int) -> int —— 菱形，合流点带一个声明的参数 */
static woort_IRv2Function* _make_max(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "max", g_two_ints, 2, WOORT_IRv2_TYPE_INT, &entry);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const a = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const b = woort_IRv2_param(f, 1);

    woort_IRv2Block* const larger = _block(f);
    woort_IRv2Block* const smaller = _block(f);
    woort_IRv2Block* const merge = _int_block(f);

    (void)woort_IRv2_cond_br(entry, woort_IRv2_cmp(entry, WOORT_IRv2_PRED_LT, a, b),
        larger, NULL, 0, smaller, NULL, 0);

    (void)woort_IRv2_br(larger, merge, &b, 1);
    (void)woort_IRv2_br(smaller, merge, &a, 1);

    (void)woort_IRv2_ret(merge, woort_IRv2_block_param(merge, 0));
    return f;
}

/*
 * func rotate(count: int) -> int
 *
 *   a = 1; b = 2; d = 3; i = 0;
 *   loop:  if (i < count) body else exit
 *   body:  na = d; nb = a; nd = b; a = na; b = nb; d = nd; ++i; goto loop
 *          （回边上三个循环变量轮换：搬运成环）
 *   exit:  if (a < d) pick(a) else pick(d)      —— 两个目标相同、实参不同
 *   pick(x): return x
 */
static woort_IRv2Function* _make_rotate(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "rotate", g_one_int, 1, WOORT_IRv2_TYPE_INT, &entry);
    if (f == NULL)
        return NULL;

    woort_IRv2Variable* const a = _variable(f, "a");
    woort_IRv2Variable* const b = _variable(f, "b");
    woort_IRv2Variable* const d = _variable(f, "d");
    woort_IRv2Variable* const i = _variable(f, "i");

    _store(entry, a, _int(c, 1));
    _store(entry, b, _int(c, 2));
    _store(entry, d, _int(c, 3));
    _store(entry, i, _int(c, 0));

    woort_IRv2Block* const loop = _block(f);
    woort_IRv2Block* const body = _block(f);
    woort_IRv2Block* const exit_block = _block(f);
    woort_IRv2Block* const pick = _int_block(f);

    (void)woort_IRv2_br(entry, loop, NULL, 0);
    (void)woort_IRv2_cond_br(loop, _less(loop, _load(loop, i), woort_IRv2_param(f, 0)),
        body, NULL, 0, exit_block, NULL, 0);

    /* 先把三个值都读出来，再交叉写回 */
    const woort_IRv2Value* const na = _load(body, d);
    const woort_IRv2Value* const nb = _load(body, a);
    const woort_IRv2Value* const nd = _load(body, b);
    _store(body, a, na);
    _store(body, b, nb);
    _store(body, d, nd);
    _store(body, i, _add2(body, _load(body, i), _int(c, 1)));
    (void)woort_IRv2_br(body, loop, NULL, 0);

    /* (a, b, d) 每轮变成 (d, a, b)：3 轮回到 (1, 2, 3)，4 轮是 (3, 1, 2) */
    const woort_IRv2Value* const true_arg[1] = { _load(exit_block, a) };
    const woort_IRv2Value* const false_arg[1] = { _load(exit_block, d) };
    (void)woort_IRv2_cond_br(exit_block, _less(exit_block, _load(exit_block, a), _load(exit_block, d)),
        pick, true_arg, 1, pick, false_arg, 1);

    (void)woort_IRv2_ret(pick, woort_IRv2_block_param(pick, 0));
    return f;
}

/*
 * func countdown(n: int) -> int
 *
 *   k = 0; goto loop(n)
 *   loop(x): ++k; if (x) loop(x - 1) else exit      —— 条件 x 正是回边上要改写的参数
 *   exit: return k * 100 + x
 *
 * 进 loop 的次数比 n 多一：countdown(10) 的 k 是 11、x 是 0，返回 1100。
 */
static woort_IRv2Function* _make_countdown(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f =
        _function(c, "countdown", g_one_int, 1, WOORT_IRv2_TYPE_INT, &entry);
    if (f == NULL)
        return NULL;

    woort_IRv2Variable* const k = _variable(f, "k");

    woort_IRv2Block* const loop = _int_block(f);
    woort_IRv2Block* const exit_block = _block(f);

    _store(entry, k, _int(c, 0));
    const woort_IRv2Value* const initial[1] = { woort_IRv2_param(f, 0) };
    (void)woort_IRv2_br(entry, loop, initial, 1);

    const woort_IRv2Value* const x = woort_IRv2_block_param(loop, 0);
    _store(loop, k, _add2(loop, _load(loop, k), _int(c, 1)));
    const woort_IRv2Value* const next[1] = { _sub2(loop, x, _int(c, 1)) };
    (void)woort_IRv2_cond_br(loop, x, loop, next, 1, exit_block, NULL, 0);

    /* x 在 exit 里就是 loop 的参数：loop 支配 exit */
    (void)woort_IRv2_ret(exit_block,
        _add2(exit_block, _mul2(exit_block, _load(exit_block, k), _int(c, 100)), x));
    return f;
}

static void _build_ssa(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const max = _make_max(c);
    woort_IRv2Function* const rotate = _make_rotate(c);
    woort_IRv2Function* const countdown = _make_countdown(c);

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const results[7] = {
        _call2(e, max, _int(c, 3), _int(c, 9)),     /* 9 */
        _call2(e, max, _int(c, 9), _int(c, 3)),     /* 9 */
        _call1(e, rotate, _int(c, 3)),              /* (1, 2, 3)：1 < 3，取 a == 1 */
        _call1(e, rotate, _int(c, 4)),              /* (3, 1, 2)：3 < 2 不成立，取 d == 2 */
        _call1(e, countdown, _int(c, 10)),          /* 1100 */
        _call1(e, countdown, _int(c, 0)),           /* 100 */
        _call1(e, countdown, _int(c, 3)),           /* 400 */
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mkvec(e, results, 7));
}

static const long long g_expected_ssa[7] = { 9, 9, 1, 2, 1100, 100, 400 };

/* ========== 4. 变参 ========== */

/* 原生函数：第 0 个参数是其后实参的个数（变参约定的计数槽），其后是装箱的整数 */
static woort_api _sum_native(void)
{
    const woort_Int count = woort_int(0);
    woort_Int total = 0;

    for (woort_StackValue k = 1; k <= count; ++k)
        total += woort_unbox_int(k);

    return woort_ret_int(total);
}

static woort_IRConstantIndex g_sum_native_slot;

/* func sum(n: int, ...rest) -> int：多余的实参收成向量，再把前 n 个加起来 */
static void _build_variadic(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const sum = woort_IRv2_function(c, "sum", g_one_int, 1, true,
        NULL, 0, WOORT_IRv2_TYPE_INT, &entry);
    _NOT_NULL(sum);

    if (sum != NULL)
    {
        woort_IRv2Variable* const acc = _variable(sum, "acc");
        woort_IRv2Variable* const i = _variable(sum, "i");

        const woort_IRv2Value* const vector = woort_IRv2_packargs(entry);
        _NOT_NULL(vector);

        _store(entry, acc, _int(c, 0));
        _store(entry, i, _int(c, 0));

        woort_IRv2Block* const loop = _block(sum);
        woort_IRv2Block* const body = _block(sum);
        woort_IRv2Block* const exit_block = _block(sum);

        (void)woort_IRv2_br(entry, loop, NULL, 0);
        (void)woort_IRv2_cond_br(loop, _less(loop, _load(loop, i), woort_IRv2_param(sum, 0)),
            body, NULL, 0, exit_block, NULL, 0);

        /* 向量的元素是装箱的：取出来再拆箱 */
        const woort_IRv2Value* const element =
            woort_IRv2_get(body, WOORT_IRv2_TYPE_DYN, vector, _load(body, i));
        _store(body, acc, _add2(body, _load(body, acc),
            woort_IRv2_unbox(body, element, WOORT_IRv2_TYPE_INT)));
        _store(body, i, _add2(body, _load(body, i), _int(c, 1)));
        (void)woort_IRv2_br(body, loop, NULL, 0);

        (void)woort_IRv2_ret(exit_block, _load(exit_block, acc));
    }

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    g_sum_native_slot = woort_IRv2_add_constant(c);
    woort_IRv2Native* const native = woort_IRv2_native(c, g_sum_native_slot, WOORT_IRv2_TYPE_INT);
    _NOT_NULL(native);

    /* 装箱的常量直接是常量池里的 DYN；装箱的值由 cast 算出来 */
    const woort_IRv2Value* const d1 = woort_IRv2_const_box(c, _int(c, 4));
    const woort_IRv2Value* const d2 = woort_IRv2_cast(e, _int(c, 10), WOORT_IRv2_TYPE_DYN);
    const woort_IRv2Value* const d3 = woort_IRv2_cast(e, _int(c, 100), WOORT_IRv2_TYPE_DYN);
    _NOT_NULL(d1);

    /* 全是静态实参：计数槽是一个常量 */
    const woort_IRv2Value* const static_args[4] = { _int(c, 3), d1, d2, d3 };
    woort_IRv2Value* const a = woort_IRv2_call(e, sum, static_args, 4);               /* 114 */
    const woort_IRv2Value* const none[1] = { _int(c, 0) };
    woort_IRv2Value* const b0 = woort_IRv2_call(e, sum, none, 1);                     /* 0 */

    const woort_IRv2Value* const items[3] = { d1, d2, d3 };
    woort_IRv2Value* const vector = woort_IRv2_mkvec(e, items, 3);

    /* 静态展开：装箱的元素直接进变参部分 */
    const woort_IRv2Value* const spread = woort_IRv2_spread(e, vector, 2, true);
    const woort_IRv2Value* const with_spread[2] = { _int(c, 2), spread };
    woort_IRv2Value* const a2 = woort_IRv2_call(e, sum, with_spread, 2);              /* 14 */

    /* 原生函数：计数槽由前端自己传 */
    const woort_IRv2Value* const native_args[4] = { _int(c, 3), d1, d2, d3 };
    woort_IRv2Value* const n1 = woort_IRv2_call_native(e, native, native_args, 4);    /* 114 */

    /* 运行期展开：计数槽由 lowering 在运行时加出来 */
    const woort_IRv2Value* const rest = woort_IRv2_spread_rest(e, vector, 0);
    const woort_IRv2Value* const rest_only[1] = { rest };
    woort_IRv2Value* const n2 = woort_IRv2_call_native(e, native, rest_only, 1);      /* 114 */

    /* 元素个数由消费这个展开的调用定义，之后才读得到 */
    const woort_IRv2Value* const count = woort_IRv2_spread_count(e, rest);            /* 3 */
    _NOT_NULL(rest);
    _NOT_NULL(count);

    /* 调用脚本里的变参函数：计数槽由 lowering 在运行时加出来，具名参数照常排在展开值前面 */
    const woort_IRv2Value* const rest2 = woort_IRv2_spread_rest(e, vector, 0);
    const woort_IRv2Value* const script_args[2] = { _int(c, 3), rest2 };
    woort_IRv2Value* const a3 = woort_IRv2_call(e, sum, script_args, 2);               /* 114 */

    /* 展开值前面还有静态的变参实参：计数是静态个数加上元素个数 */
    const woort_IRv2Value* const rest3 = woort_IRv2_spread_rest(e, vector, 0);
    const woort_IRv2Value* const mixed_args[3] = { _int(c, 3), d1, rest3 };
    woort_IRv2Value* const a4 = woort_IRv2_call(e, sum, mixed_args, 3);               /* 4 + 4 + 10 */
    _NOT_NULL(rest2);
    _NOT_NULL(rest3);

    const woort_IRv2Value* const results[8] = { a, b0, a2, n1, n2, count, a3, a4 };
    (void)woort_IRv2_ret(e, woort_IRv2_mkvec(e, results, 8));
}

static void _fill_variadic(woort_CodeEnv* cenv)
{
    woort_CodeEnv_lock(cenv);
    (void)woort_CodeEnv_set_const_extern_function(cenv, g_sum_native_slot, &_sum_native, NULL, NULL);
    woort_CodeEnv_unlock(cenv);
}

static const long long g_expected_variadic[8] = { 114, 0, 14, 114, 114, 3, 114, 18 };

/* ========== 5. 闭包 ========== */

/*
 * func caps(p0: int, p1: int) -> int，捕获 k0 k1 k2：
 *   return k0 * 100 + k1 * 10 + k2 + p1 * 1000 + p0      —— 捕获的顺序一目了然
 */
static woort_IRv2Function* _make_caps(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[2] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT };
    static const woort_IRv2Type captures[3] = {
        WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT
    };

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = woort_IRv2_function(c, "caps", params, 2, false,
        captures, 3, WOORT_IRv2_TYPE_INT, &entry);
    _NOT_NULL(f);

    if (f != NULL)
    {
        const woort_IRv2Value* const k0 = woort_IRv2_capture(f, 0);
        const woort_IRv2Value* const k1 = woort_IRv2_capture(f, 1);
        const woort_IRv2Value* const k2 = woort_IRv2_capture(f, 2);

        const woort_IRv2Value* const high = _add2(entry,
            _mul2(entry, k0, _int(c, 100)), _mul2(entry, k1, _int(c, 10)));
        const woort_IRv2Value* const low = _add2(entry, k2,
            _mul2(entry, woort_IRv2_param(f, 1), _int(c, 1000)));
        (void)woort_IRv2_ret(entry, _add2(entry, _add2(entry, high, low), woort_IRv2_param(f, 0)));
    }

    return f;
}

/* func scaled(p0: int) -> real，捕获 (REAL, BOOL)：p0 加上偏移，BOOL 捕获为真时再乘 2 */
static woort_IRv2Function* _make_scaled(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type captures[2] = { WOORT_IRv2_TYPE_REAL, WOORT_IRv2_TYPE_BOOL };

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = woort_IRv2_function(c, "scaled", g_one_int, 1, false,
        captures, 2, WOORT_IRv2_TYPE_REAL, &entry);
    _NOT_NULL(f);

    if (f != NULL)
    {
        woort_IRv2Block* const yes = _block(f);
        woort_IRv2Block* const no = _block(f);

        const woort_IRv2Value* const base = woort_IRv2_add(entry,
            woort_IRv2_cast(entry, woort_IRv2_param(f, 0), WOORT_IRv2_TYPE_REAL),
            woort_IRv2_capture(f, 0));
        (void)woort_IRv2_cond_br(entry, woort_IRv2_capture(f, 1), yes, NULL, 0, no, NULL, 0);

        (void)woort_IRv2_ret(yes, woort_IRv2_mul(yes, base, _real(c, 2.0)));
        (void)woort_IRv2_ret(no, base);
    }

    return f;
}

static void _check_exported(woort_CodeEnv* cenv)
{
    _check_int("exported double(21)", _call_exported_int(cenv, "double", 21), 42);
}

static void _build_closures(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const caps = _make_caps(c);
    woort_IRv2Function* const scaled = _make_scaled(c);
    woort_IRv2Function* const double_fn = _unary(c, "double", &_double1);

    /* func triple(x: int) -> int { return x * 3; } */
    woort_IRv2Block* triple_entry = NULL;
    woort_IRv2Function* const triple =
        _function(c, "triple", g_one_int, 1, WOORT_IRv2_TYPE_INT, &triple_entry);
    if (triple != NULL)
        (void)woort_IRv2_ret(triple_entry,
            _mul2(triple_entry, woort_IRv2_param(triple, 0), _int(c, 3)));

    /* func make(k: real) -> closure：捕获里带参数与常量 */
    woort_IRv2Block* make_entry = NULL;
    woort_IRv2Function* const make =
        _function(c, "make", g_one_real, 1, WOORT_IRv2_TYPE_CLOSURE, &make_entry);
    if (make != NULL)
    {
        const woort_IRv2Value* const captures[2] = { woort_IRv2_param(make, 0), _bool(c, true) };
        (void)woort_IRv2_ret(make_entry, woort_IRv2_mkclosure(make_entry, scaled, captures, 2));
    }

    if (double_fn != NULL)
        (void)woort_IRv2_function_export(double_fn, "double");

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    /* 捕获的顺序：同一份代码配上两组捕获 */
    const woort_IRv2Value* const k123[3] = { _int(c, 1), _int(c, 2), _int(c, 3) };
    const woort_IRv2Value* const k789[3] = { _int(c, 7), _int(c, 8), _int(c, 9) };
    const woort_IRv2Value* const p45[2] = { _int(c, 4), _int(c, 5) };

    woort_IRv2Value* const c123 = woort_IRv2_mkclosure(e, caps, k123, 3);
    woort_IRv2Value* const c789 = woort_IRv2_mkclosure(e, caps, k789, 3);
    woort_IRv2Value* const r1 = woort_IRv2_call_value(e, c123, WOORT_IRv2_TYPE_INT, p45, 2);   /* 5127 */
    woort_IRv2Value* const r2 = woort_IRv2_call_value(e, c789, WOORT_IRv2_TYPE_INT, p45, 2);   /* 5793 */

    /* 没有捕获的函数：常量闭包，也可以直接调用 */
    const woort_IRv2Value* const plain = woort_IRv2_const_closure(c, triple);
    const woort_IRv2Value* const six[1] = { _int(c, 6) };
    _NOT_NULL(plain);
    woort_IRv2Value* const r3 = woort_IRv2_call_value(e, plain, WOORT_IRv2_TYPE_INT, six, 1);   /* 18 */
    woort_IRv2Value* const r4 = _call1(e, triple, _int(c, 7));                                  /* 21 */

    /* REAL / BOOL 捕获 */
    const woort_IRv2Value* const yes[2] = { _real(c, 1.5), _bool(c, true) };
    const woort_IRv2Value* const no[2] = { _real(c, 1.5), _bool(c, false) };
    const woort_IRv2Value* const three[1] = { _int(c, 3) };

    woort_IRv2Value* const c_yes = woort_IRv2_mkclosure(e, scaled, yes, 2);
    woort_IRv2Value* const c_no = woort_IRv2_mkclosure(e, scaled, no, 2);
    woort_IRv2Value* const r5 = _to_int(e,
        woort_IRv2_call_value(e, c_yes, WOORT_IRv2_TYPE_REAL, three, 1));                       /* (3 + 1.5) * 2 = 9 */
    woort_IRv2Value* const r6 = _to_int(e,
        woort_IRv2_call_value(e, c_no, WOORT_IRv2_TYPE_REAL, three, 1));                       /* 4 */

    /* 闭包作为函数的返回值 */
    woort_IRv2Value* const made = _call1(e, make, _real(c, 2.5));
    const woort_IRv2Value* const ten[1] = { _int(c, 10) };
    woort_IRv2Value* const r7 = _to_int(e,
        woort_IRv2_call_value(e, made, WOORT_IRv2_TYPE_REAL, ten, 1));                         /* (10 + 2.5) * 2 = 25 */

    /* 导出的函数在本编译器里照常可以调用 */
    woort_IRv2Value* const r8 = _call1(e, double_fn, _int(c, 21));                              /* 42 */

    const woort_IRv2Value* const results[8] = { r1, r2, r3, r4, r5, r6, r7, r8 };
    (void)woort_IRv2_ret(e, woort_IRv2_mkvec(e, results, 8));
}

static const long long g_expected_closures[8] = { 5127, 5793, 18, 21, 9, 4, 25, 42 };

/* ========== 5b. 循环变量在寄存器上就地更新 ========== */

/* func bump(x: int) { g = g + x; } */
static woort_IRv2Function* _make_bump(woort_IRv2Compiler* c, const woort_IRv2Global* g)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "bump", g_one_int, 1, WOORT_IRv2_TYPE_VOID, &entry);
    if (f != NULL)
    {
        (void)woort_IRv2_store(entry, g,
            woort_IRv2_add(entry, woort_IRv2_load(entry, g), woort_IRv2_param(f, 0)));
        (void)woort_IRv2_ret(entry, NULL);
    }
    return f;
}

/* func take(d: dyn) { g = g + int(d); } */
static woort_IRv2Function* _make_take(woort_IRv2Compiler* c, const woort_IRv2Global* g)
{
    static const woort_IRv2Type params[1] = { WOORT_IRv2_TYPE_DYN };

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "take", params, 1, WOORT_IRv2_TYPE_VOID, &entry);
    if (f != NULL)
    {
        (void)woort_IRv2_store(entry, g, woort_IRv2_add(entry, woort_IRv2_load(entry, g),
            woort_IRv2_unbox(entry, woort_IRv2_param(f, 0), WOORT_IRv2_TYPE_INT)));
        (void)woort_IRv2_ret(entry, NULL);
    }
    return f;
}

/*
 * 回边上的实参只在这条边上使用时，它的定义直接写进块参数的寄存器：i = i + 1 是一条 CADDI。
 * 循环体里在更新之前算出来的值，有的要到更新之后才发射——下沉到调用处的实参表达式、
 * 融进 cast 的字段读取——它们读到的必须是更新之前的循环变量。
 *
 *   g = 0;
 *   i = 0; while (i < 4) { t = i + 5; ++i; bump(t); }             g1 = g;   5 + 6 + 7 + 8 = 26
 *   i = 0; while (i < 4) { t = add2(i, 5); ++i; bump(t); }        g2 = g;   26 + 26       = 52
 *   i = 0; do { c = i < 3; t = i * 10; ++i; } while (c);           t        = 30
 *   s = {0}; i = 0;
 *   while (i < 3) { x = s.field; s = {i + 1}; take(x as dyn); ++i; }
 *                                                                g3 = g;   52 + 0 + 1 + 2 = 55
 *                                                                s.field  = 3
 */
static void _build_increment(woort_IRv2Compiler* c)
{
    woort_IRv2Global* const g = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "g");
    woort_IRv2Function* const bump = g != NULL ? _make_bump(c, g) : NULL;
    woort_IRv2Function* const take = g != NULL ? _make_take(c, g) : NULL;
    woort_IRv2Function* const add2 = _binary(c, "add2", &_add2);
    if (bump == NULL || take == NULL || add2 == NULL)
        return;

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* const one = _int(c, 1);
    const woort_IRv2Value* const three = _int(c, 3);
    const woort_IRv2Value* const four = _int(c, 4);
    const woort_IRv2Value* const five = _int(c, 5);
    const woort_IRv2Value* const ten = _int(c, 10);

    (void)woort_IRv2_store(e, g, zero);
    woort_IRv2Variable* const index = _variable(main, "i");
    _store(e, index, zero);

    /* t 只作调用实参：下沉到 bump 的窗口槽，在自增之后才发射 */
    woort_IRv2Block* const loop1 = _block(main);
    woort_IRv2Block* const body1 = _block(main);
    woort_IRv2Block* const exit1 = _block(main);

    (void)woort_IRv2_br(e, loop1, NULL, 0);
    (void)woort_IRv2_cond_br(loop1, _less(loop1, _load(loop1, index), four),
        body1, NULL, 0, exit1, NULL, 0);

    const woort_IRv2Value* const t1 = _add2(body1, _load(body1, index), five);
    _store(body1, index, _add2(body1, _load(body1, index), one));
    (void)_call1(body1, bump, t1);
    (void)woort_IRv2_br(body1, loop1, NULL, 0);

    const woort_IRv2Value* const g1 = woort_IRv2_load(exit1, g);                            /* 26 */

    /* 内层调用的结果留在寄存器里，自增之后才交给外层调用 */
    _store(exit1, index, zero);
    woort_IRv2Block* const loop2 = _block(main);
    woort_IRv2Block* const body2 = _block(main);
    woort_IRv2Block* const exit2 = _block(main);

    (void)woort_IRv2_br(exit1, loop2, NULL, 0);
    (void)woort_IRv2_cond_br(loop2, _less(loop2, _load(loop2, index), four),
        body2, NULL, 0, exit2, NULL, 0);

    const woort_IRv2Value* const t2 = _call2(body2, add2, _load(body2, index), five);
    _store(body2, index, _add2(body2, _load(body2, index), one));
    (void)_call1(body2, bump, t2);
    (void)woort_IRv2_br(body2, loop2, NULL, 0);

    const woort_IRv2Value* const g2 = woort_IRv2_load(exit2, g);                            /* 52 */

    /* do { c = i < 3; t = i * 10; ++i; } while (c)：比较和乘法都读自增之前的 i */
    _store(exit2, index, zero);
    woort_IRv2Block* const body3 = _int_block(main);
    woort_IRv2Block* const exit3 = _int_block(main);

    const woort_IRv2Value* const start[1] = { zero };
    (void)woort_IRv2_br(exit2, body3, start, 1);

    const woort_IRv2Value* const still = _less(body3, _load(body3, index), three);
    const woort_IRv2Value* const scaled = woort_IRv2_mul(body3, _load(body3, index), ten);
    _store(body3, index, _add2(body3, _load(body3, index), one));

    const woort_IRv2Value* const next[1] = { _load(body3, index) };
    const woort_IRv2Value* const result3[1] = { scaled };
    (void)woort_IRv2_cond_br(body3, still, body3, next, 1, exit3, result3, 1);

    /* 循环变量是个结构体：x = s.field 只作 cast 的操作数，读取融进 cast，
     * 到 cast 那里（s 已经换成新的了）才读 s */
    woort_IRv2Variable* const structure = woort_IRv2_variable(main, WOORT_IRv2_TYPE_STRUCT, "s");
    _NOT_NULL(structure);
    _store(exit3, structure, woort_IRv2_mkstruct(exit3, start, 1));
    _store(exit3, index, zero);

    woort_IRv2Block* const loop4 = _block(main);
    woort_IRv2Block* const body4 = _block(main);
    woort_IRv2Block* const exit4 = _block(main);

    (void)woort_IRv2_br(exit3, loop4, NULL, 0);
    (void)woort_IRv2_cond_br(loop4, _less(loop4, _load(loop4, index), three),
        body4, NULL, 0, exit4, NULL, 0);

    const woort_IRv2Value* const field =
        woort_IRv2_get(body4, WOORT_IRv2_TYPE_INT, _load(body4, structure), _int(c, 0));
    const woort_IRv2Value* const grown[1] = { _add2(body4, _load(body4, index), one) };
    _store(body4, structure, woort_IRv2_mkstruct(body4, grown, 1));
    (void)_call1(body4, take, woort_IRv2_cast(body4, field, WOORT_IRv2_TYPE_DYN));
    _store(body4, index, _add2(body4, _load(body4, index), one));
    (void)woort_IRv2_br(body4, loop4, NULL, 0);

    const woort_IRv2Value* const g3 = woort_IRv2_load(exit4, g);                            /* 55 */
    const woort_IRv2Value* const last =
        woort_IRv2_get(exit4, WOORT_IRv2_TYPE_INT, _load(exit4, structure), _int(c, 0));    /* 3 */

    const woort_IRv2Value* const results[5] = { g1, g2, woort_IRv2_block_param(exit3, 0), g3, last };
    (void)woort_IRv2_ret(exit4, woort_IRv2_mkvec(exit4, results, 5));
}

static const long long g_expected_increment[5] = { 26, 52, 30, 55, 3 };

/* ========== 6. 调试模式 ========== */

static void _build_debug(woort_IRv2Compiler* c)
{
    woort_IRv2_set_debug_variables(c, true);
    _build_loops(c);
}

/* ========== Main ========== */

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    woort_init(0, NULL);
    setvbuf(stdout, NULL, _IONBF, 0);

    (void)printf("\n=== IRv2 (high-level typed SSA IR): calls, variables, blocks ===\n\n");

    _run_both("calls", _build_calls, NULL, NULL, g_expected_calls, 18);
    _run_both("loops", _build_loops, NULL, NULL, g_expected_loops, 4);
    _run_both("loops(debug variables)", _build_debug, NULL, NULL, g_expected_loops, 4);
    _run_both("blocks", _build_ssa, NULL, NULL, g_expected_ssa, 7);
    _run_both("variadic", _build_variadic, &_fill_variadic, NULL, g_expected_variadic, 8);
    _run_both("closures", _build_closures, NULL, &_check_exported, g_expected_closures, 8);
    _run_both("increment", _build_increment, NULL, NULL, g_expected_increment, 5);

    (void)printf("\n  %d failure(s).\n\n", g_failures);

    woort_shutdown(NULL, NULL);

    if (g_failures == 0)
    {
        (void)printf("test_irv2: ALL PASS\n");
        return 0;
    }

    (void)printf("test_irv2: %d FAILURES\n", g_failures);
    return 1;
}
