/*
 * IRv2 黑盒测试（一）：只用公开接口建程序，在解释器与 JIT 下运行并核对结果。
 *
 *   1. calls      —— 调用：常量与寄存器实参、嵌套调用的结果直接写进外层的窗口槽、
 *                    结果被丢弃的调用、不返回值的调用（直接调用、经闭包调用）、全局槽；
 *                    INT / REAL / STRING 的运算与比较
 *   2. loops      —— 变量与循环：while、带 if 的 for（合流点按需生成块参数）、
 *                    斐波那契（两个循环变量在回边上交叉）
 *   3. ssa        —— 块参数：菱形（声明的参数与边上的搬运）、三个变量轮换（并行搬运成环）、
 *                    两个目标相同的 cond_br、条件本身是回边上被改写的参数
 *   4. variadic   —— 变参：pack_args、计数槽、静态展开、运行期展开（压栈路径）、原生函数
 *   5. closures   —— 闭包：捕获的顺序与类型、const_closure、放着闭包的常量元组、导出符号（从 C 调用）
 *   6. increment  —— 循环变量在块参数的寄存器上就地更新：更新之前算出、之后才发射的值
 *                    （下沉的实参表达式、融进 cast 的字段读取）读到的仍是更新之前的值
 *   7. debug      —— 调试模式下的变量：结果与 SSA 模式相同
 *  7b. debug names —— 取了调试名的参数与捕获值：停在函数入口时，调试器按名字读到的是这次调用的实参与捕获值；
 *                    登记的是覆盖整个函数的区间
 *  7c. debug locations —— 变量位置表：停在陷阱上时按名字读局部变量，读到的是这个停点上的值；
 *                    值是常量的在常量池里；没有人再读的值、还没有值的变量读不到；
 *                    尾递归消除后的参数在循环体里读到的是这一轮的值，停在函数入口读的是参数槽；
 *                    程序存档再读回来，读到的相同；
 *                    帧很深时读的是运行期的实际槽（让开临时槽之后的），调试变量模式下也是；
 *                    命令行的 p：读得到的报出位置，读不到的回答是被优化掉了
 *  7d. debug inlined names —— 内联进来的函数的变量：名字是「被调方的名字::原名」，短名字也找得到，
 *                    与调用方同名的变量一并报出来；多层内联时前缀累加；同一个函数内联两次时两个变量同名
 *   8. gc         —— 回收：原生函数在窗口槽已写、调用还没发出时触发回收；
 *                    压栈路径构造的向量只留在一个寄存器里，跨过几十轮回收后仍可用
 *   9. recursion  —— 深层递归：直接递归、互相递归、每层往窗口槽里建闭包、每层走一次压栈路径，
 *                    期间 VM 的栈不断加长
 *  10. unreachable —— 不可达的块：带终结指令的与没有终结指令的都不影响入口块里变量读取的解析
 *  11. aliases    —— INT 与 BOOL 之间的别名：BOOL 的别名当作 INT 返回、作为块参数的实参
 *  12. condition  —— 不是比较的条件：一次调用的返回值、一次 and 的结果直接作为条件跳转的条件；
 *                    INT 显式转成 BOOL 的 cast 当条件（融进跳转；循环头里是它时回边照样旋转）
 *  13. ssa exit  —— 出 SSA：参数的寄存器还要被读时新值不能直接写进去（显式的块参数）、
 *                    定义在尾块之前的值直接写进回边的参数、菱形与嵌套循环、回边上的互换、
 *                    fannkuch 的形状（提前到分支之前的搬运不重发）
 *  14. read point —— 读取点与使用点之间隔着写变量：调试变量模式下读到的仍是读取点的值；
 *                    循环头里读、循环体里用的变量读取不能旋转（合流点之后的循环头：剪掉平凡参数时，
 *                    同一条回边上是它别名的实参）
 *  15. debug levels —— 调试等级：NONE 不带调试信息、FUNCTIONS 只带函数名、LOCATIONS 再带源码位置、
 *                    FULL 全带、DEFAULT 跟随运行期设置；各等级下字节码相同；
 *                    调用栈（带位置的与不带位置的函数）、调试器的函数断点与源码断点、按名字读变量、存档再读回来
 */

#include "test_irv2_common.h"

#include "woort_mem_gc.h" /* GC 轮数与触发回收：gc 用例 */
#include "woort_vm.h"     /* 在原生函数里应答 GC 的检查点请求 */
#include "woort_ir_function.h" /* 函数的位置表与局部变量记录：debug locations 用例 */
#include "woort_irv2_core.h"
#include "woort_platform.h"     /* 标准输入输出的重定向：命令行调试器的会话 */
#include "woort_setting.h"     /* 尾递归消除的开关 */
#include "woort_waipo_debugger.h" /* 命令行调试器的会话：debug print 用例 */

#ifdef WOORT_PLATFORM_OS_WINDOWS
#include <io.h>
#define SESSION_DUP    _dup
#define SESSION_DUP2   _dup2
#define SESSION_CLOSE  _close
#define SESSION_FILENO _fileno
#else
#include <unistd.h>
#define SESSION_DUP    dup
#define SESSION_DUP2   dup2
#define SESSION_CLOSE  close
#define SESSION_FILENO fileno
#endif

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
        _function_void(c, "bump", WOORT_ONE_INT, 1, &bump_entry);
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

    /*
     * 不返回值的调用：直接调用；经闭包调用（不声明结果的类型，不给出参）。
     * 另有一次有返回值但没人要的调用
     */
    _call1_none(e, bump, _int(c, 5));
    {
        const woort_IRv2Value* const seven = _int(c, 7);
        woort_IRv2Value* const closure = woort_IRv2_mk_closure(e, bump, NULL, 0);
        _NOT_NULL(closure);
        if (closure != NULL)
            (void)woort_IRv2_call_value(e, closure, NULL, &seven, 1, NULL);
    }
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
    woort_IRv2Value* const loaded = woort_IRv2_load(e, counter);                 /* 100 + 5 + 7 */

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
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, elements, 18));
}

static const long long WOORT_EXPECTED_CALLS[18] = {
    3, 6, 9, 3, 42, -42, 18, 12, 112, 3, 3, -2, 9, 2, 1, 1, 1, 30,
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
    (void)woort_IRv2_ret(p_exit, woort_IRv2_mk_vec(p_exit, results, 4));
}

static const long long WOORT_EXPECTED_LOOPS[4] = { 45, 10, 20, 55 };

/* ========== 3. 块参数 ========== */

/* func max(a: int, b: int) -> int —— 菱形，合流点带一个声明的参数 */
WOORT_NODISCARD static woort_IRv2Function* _make_max(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "max", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &entry);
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
WOORT_NODISCARD static woort_IRv2Function* _make_rotate(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "rotate", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &entry);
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
 *   k = 0; goto loop(n, n != 0)
 *   loop(x, more): ++k; if (more) loop(x - 1, x - 1 != 0) else exit
 *                                                                     —— 条件 more 正是回边上要改写的参数
 *   exit: return k * 100 + x
 *
 * 进 loop 的次数比 n 多一：countdown(10) 的 k 是 11、x 是 0，返回 1100。
 */
WOORT_NODISCARD static woort_IRv2Function* _make_countdown(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type loop_params[2] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_BOOL };

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f =
        _function(c, "countdown", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &entry);
    if (f == NULL)
        return NULL;

    woort_IRv2Variable* const k = _variable(f, "k");

    woort_IRv2Block* const loop = woort_IRv2_block(f, loop_params, 2, NULL);
    woort_IRv2Block* const exit_block = _block(f);
    _NOT_NULL(k);
    _NOT_NULL(loop);
    _NOT_NULL(exit_block);

    if (k == NULL || loop == NULL || exit_block == NULL)
        return NULL;

    _store(entry, k, _int(c, 0));

    /* 条件只能是 BOOL：x != 0 显式转成 BOOL，作为循环头的参数沿着回边传递 */
    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const initial[2] = { n, woort_IRv2_cast(entry, n, WOORT_IRv2_TYPE_BOOL) };
    (void)woort_IRv2_br(entry, loop, initial, 2);

    const woort_IRv2Value* const x = woort_IRv2_block_param(loop, 0);
    const woort_IRv2Value* const more = woort_IRv2_block_param(loop, 1);
    _store(loop, k, _add2(loop, _load(loop, k), _int(c, 1)));
    const woort_IRv2Value* const down = _sub2(loop, x, _int(c, 1));
    const woort_IRv2Value* const next[2] = { down, woort_IRv2_cast(loop, down, WOORT_IRv2_TYPE_BOOL) };
    (void)woort_IRv2_cond_br(loop, more, loop, next, 2, exit_block, NULL, 0);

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
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 7));
}

static const long long WOORT_EXPECTED_SSA[7] = { 9, 9, 1, 2, 1100, 100, 400 };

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

/* func sum(n: int, ...rest) -> int：多余的实参收成向量，再把前 n 个加起来 */
static void _build_variadic(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const sum = woort_IRv2_function(c, "sum", WOORT_ONE_INT, 1, true,
        NULL, 0, &WOORT_TYPE_INT, &entry);
    _NOT_NULL(sum);

    if (sum != NULL)
    {
        woort_IRv2Variable* const acc = _variable(sum, "acc");
        woort_IRv2Variable* const i = _variable(sum, "i");

        const woort_IRv2Value* const vector = woort_IRv2_pack_args(entry);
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
            woort_IRv2_index_vec(body, vector, _load(body, i), WOORT_IRv2_TYPE_DYN);
        _store(body, acc, _add2(body, _load(body, acc),
            woort_IRv2_unbox(body, element, WOORT_IRv2_TYPE_INT)));
        _store(body, i, _add2(body, _load(body, i), _int(c, 1)));
        (void)woort_IRv2_br(body, loop, NULL, 0);

        (void)woort_IRv2_ret(exit_block, _load(exit_block, acc));
    }

    static const woort_IRv2Type named_type[1] = { WOORT_IRv2_TYPE_DYN };
    woort_IRv2Block* named_entry = NULL;
    woort_IRv2Function* const named = woort_IRv2_function(c, "named_dyn", named_type, 1, true,
        NULL, 0, &WOORT_TYPE_INT, &named_entry);
    _NOT_NULL(named);
    if (named != NULL)
    {
        const woort_IRv2Value* const head =
            woort_IRv2_unbox(named_entry, woort_IRv2_param(named, 0), WOORT_IRv2_TYPE_INT);
        const woort_IRv2Value* const extra = woort_IRv2_pack_args(named_entry);
        const woort_IRv2Value* const first =
            woort_IRv2_unbox(named_entry,
                woort_IRv2_index_vec(named_entry, extra, _int(c, 0), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT);
        const woort_IRv2Value* const second =
            woort_IRv2_unbox(named_entry,
                woort_IRv2_index_vec(named_entry, extra, _int(c, 1), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT);
        (void)woort_IRv2_ret(named_entry,
            _add2(named_entry, _mul2(named_entry, head, _int(c, 100)), _add2(named_entry, first, second)));
    }

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL || named == NULL)
        return;

    woort_IRv2Native* const native = woort_IRv2_native(c, &_sum_native, &WOORT_TYPE_INT, NULL, NULL);
    _NOT_NULL(native);

    /* 装箱的常量直接是常量池里的 DYN；装箱的值由 cast 算出来 */
    const woort_IRv2Value* const d1 = woort_IRv2_const_box(c, _int(c, 4));
    const woort_IRv2Value* const d2 = woort_IRv2_cast(e, _int(c, 10), WOORT_IRv2_TYPE_DYN);
    const woort_IRv2Value* const d3 = woort_IRv2_cast(e, _int(c, 100), WOORT_IRv2_TYPE_DYN);
    _NOT_NULL(d1);

    /* 全是静态实参：计数槽是一个常量 */
    const woort_IRv2Value* const static_args[4] = { _int(c, 3), d1, d2, d3 };
    woort_IRv2Value* const a = _call(e, sum, static_args, 4);               /* 114 */
    const woort_IRv2Value* const none[1] = { _int(c, 0) };
    woort_IRv2Value* const b0 = _call(e, sum, none, 1);                     /* 0 */

    const woort_IRv2Value* const items[3] = { d1, d2, d3 };
    woort_IRv2Value* const vector = woort_IRv2_mk_vec(e, items, 3);

    /* 静态展开：装箱的元素直接进变参部分 */
    const woort_IRv2Value* const spread = woort_IRv2_spread(e, vector, 2, true);
    const woort_IRv2Value* const with_spread[2] = { _int(c, 2), spread };
    woort_IRv2Value* const a2 = _call(e, sum, with_spread, 2);              /* 14 */

    /* 原生函数：计数槽由前端自己传 */
    const woort_IRv2Value* const native_args[4] = { _int(c, 3), d1, d2, d3 };
    woort_IRv2Value* const n1 = _call_native(e, native, native_args, 4);    /* 114 */

    /* 运行期展开：计数槽由 lowering 在运行时加出来 */
    const woort_IRv2Value* const rest = woort_IRv2_spread_rest(e, vector, 0, true);
    const woort_IRv2Value* const rest_only[1] = { rest };
    woort_IRv2Value* const n2 = _call_native(e, native, rest_only, 1);      /* 114 */

    /* 元素个数由消费这个展开的调用定义，之后才读得到 */
    const woort_IRv2Value* const count = woort_IRv2_spread_count(e, rest);            /* 3 */
    _NOT_NULL(rest);
    _NOT_NULL(count);

    /* 调用脚本里的变参函数：计数槽由 lowering 在运行时加出来，具名参数照常排在展开值前面 */
    const woort_IRv2Value* const rest2 = woort_IRv2_spread_rest(e, vector, 0, true);
    const woort_IRv2Value* const script_args[2] = { _int(c, 3), rest2 };
    woort_IRv2Value* const a3 = _call(e, sum, script_args, 2);               /* 114 */

    /* 展开值前面还有静态的变参实参：计数是静态个数加上元素个数 */
    const woort_IRv2Value* const rest3 = woort_IRv2_spread_rest(e, vector, 0, true);
    const woort_IRv2Value* const mixed_args[3] = { _int(c, 3), d1, rest3 };
    woort_IRv2Value* const a4 = _call(e, sum, mixed_args, 3);               /* 4 + 4 + 10 */
    _NOT_NULL(rest2);
    _NOT_NULL(rest3);

    /* 具名参数也接收 DYN；静态展开之后的普通变参仍按展开后的位置检查。 */
    const woort_IRv2Value* const named_static[2] = { woort_IRv2_spread(e, vector, 2, true), d3 };
    const woort_IRv2Value* const named_rest = woort_IRv2_spread_rest(e, vector, 1, true);
    const woort_IRv2Value* const a5 = _call(e, named, named_static, 2);     /* 4 * 100 + 10 + 100 */
    const woort_IRv2Value* const a6 = _call(e, named, &named_rest, 1);      /* 510 */

    /* 非装箱模式只拆开具名 INT 参数，后面的变参保留装箱。 */
    const woort_IRv2Value* const prefix_vector = woort_IRv2_mk_vec(e, static_args, 4);
    const woort_IRv2Value* const prefix_rest = woort_IRv2_spread_rest(e, prefix_vector, 1, false);
    const woort_IRv2Value* const a7 = _call(e, sum, &prefix_rest, 1);       /* 114 */

    const woort_IRv2Value* const results[11] = { a, b0, a2, n1, n2, count, a3, a4, a5, a6, a7 };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 11));
}

static const long long WOORT_EXPECTED_VARIADIC[11] = { 114, 0, 14, 114, 114, 3, 114, 18, 510, 510, 114 };

/* ========== 5. 闭包 ========== */

/*
 * func caps(p0: int, p1: int) -> int，捕获 k0 k1 k2：
 *   return k0 * 100 + k1 * 10 + k2 + p1 * 1000 + p0      —— 捕获的顺序一目了然
 */
WOORT_NODISCARD static woort_IRv2Function* _make_caps(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[2] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT };
    static const woort_IRv2Type captures[3] = {
        WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT
    };

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = woort_IRv2_function(c, "caps", params, 2, false,
        captures, 3, &WOORT_TYPE_INT, &entry);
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
WOORT_NODISCARD static woort_IRv2Function* _make_scaled(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type captures[2] = { WOORT_IRv2_TYPE_REAL, WOORT_IRv2_TYPE_BOOL };

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = woort_IRv2_function(c, "scaled", WOORT_ONE_INT, 1, false,
        captures, 2, &WOORT_TYPE_REAL, &entry);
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
        _function(c, "triple", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &triple_entry);
    if (triple != NULL)
        (void)woort_IRv2_ret(triple_entry,
            _mul2(triple_entry, woort_IRv2_param(triple, 0), _int(c, 3)));

    /* func make(k: real) -> closure：捕获里带参数与常量 */
    woort_IRv2Block* make_entry = NULL;
    woort_IRv2Function* const make =
        _function(c, "make", WOORT_ONE_REAL, 1, WOORT_IRv2_TYPE_CLOSURE, &make_entry);
    if (make != NULL)
    {
        const woort_IRv2Value* const captures[2] = { woort_IRv2_param(make, 0), _bool(c, true) };
        (void)woort_IRv2_ret(make_entry, woort_IRv2_mk_closure(make_entry, scaled, captures, 2));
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

    /* 两个展开的捕获后跟一个普通捕获：按展开后的个数和顺序构造闭包。 */
    static const woort_IRv2SpreadFieldMode copy_pair[2] = {
        WOORT_IRv2_SPREAD_FIELD_COPY, WOORT_IRv2_SPREAD_FIELD_COPY
    };
    const woort_IRv2Value* const k789_args[2] = {
        woort_IRv2_spread_struct(e, woort_IRv2_mk_struct(e, k789, 2), copy_pair, 2), k789[2],
    };
    woort_IRv2Value* const c123 = woort_IRv2_mk_closure(e, caps, k123, 3);
    woort_IRv2Value* const c789 = woort_IRv2_mk_closure(e, caps, k789_args, 2);
    woort_IRv2Value* const r1 = _call_value(e, c123, WOORT_IRv2_TYPE_INT, p45, 2);   /* 5127 */
    woort_IRv2Value* const r2 = _call_value(e, c789, WOORT_IRv2_TYPE_INT, p45, 2);   /* 5793 */

    /* 没有捕获的函数：常量闭包，也可以直接调用 */
    const woort_IRv2Value* const plain = woort_IRv2_const_closure(c, triple);
    const woort_IRv2Value* const six[1] = { _int(c, 6) };
    _NOT_NULL(plain);
    woort_IRv2Value* const r3 = _call_value(e, plain, WOORT_IRv2_TYPE_INT, six, 1);   /* 18 */
    woort_IRv2Value* const r4 = _call1(e, triple, _int(c, 7));                                  /* 21 */

    /* 常量元组里放着函数：table = (triple, double)，nested = (table, 7) */
    const woort_IRv2Value* const pair[2] = { plain, woort_IRv2_const_closure(c, double_fn) };
    const woort_IRv2Value* const table = woort_IRv2_const_struct(c, pair, 2);
    _NOT_NULL(table);

    const woort_IRv2Value* const outer[2] = { table, _int(c, 7) };
    const woort_IRv2Value* const nested = woort_IRv2_const_struct(c, outer, 2);
    _NOT_NULL(nested);

    const woort_IRv2Value* const inner = nested != NULL
        ? woort_IRv2_index_struct(e, nested, 0, WOORT_IRv2_TYPE_STRUCT) : NULL;
    woort_IRv2Value* const r9 = inner != NULL
        ? _call_value(e, woort_IRv2_index_struct(e, inner, 0, WOORT_IRv2_TYPE_CLOSURE),
            WOORT_IRv2_TYPE_INT, six, 1)
        : NULL;                                                                                  /* 18 */
    const woort_IRv2Value* const twenty_one[1] = { _int(c, 21) };
    woort_IRv2Value* const r10 = table != NULL
        ? _call_value(e, woort_IRv2_index_struct(e, table, 1, WOORT_IRv2_TYPE_CLOSURE),
            WOORT_IRv2_TYPE_INT, twenty_one, 1)
        : NULL;                                                                                  /* 42 */

    /* REAL / BOOL 捕获 */
    const woort_IRv2Value* const yes[2] = { _real(c, 1.5), _bool(c, true) };
    const woort_IRv2Value* const no[2] = { _real(c, 1.5), _bool(c, false) };
    const woort_IRv2Value* const three[1] = { _int(c, 3) };

    woort_IRv2Value* const c_yes = woort_IRv2_mk_closure(e, scaled, yes, 2);
    woort_IRv2Value* const c_no = woort_IRv2_mk_closure(e, scaled, no, 2);
    woort_IRv2Value* const r5 = _to_int(e,
        _call_value(e, c_yes, WOORT_IRv2_TYPE_REAL, three, 1));                       /* (3 + 1.5) * 2 = 9 */
    woort_IRv2Value* const r6 = _to_int(e,
        _call_value(e, c_no, WOORT_IRv2_TYPE_REAL, three, 1));                       /* 4 */

    /* 闭包作为函数的返回值 */
    woort_IRv2Value* const made = _call1(e, make, _real(c, 2.5));
    const woort_IRv2Value* const ten[1] = { _int(c, 10) };
    woort_IRv2Value* const r7 = _to_int(e,
        _call_value(e, made, WOORT_IRv2_TYPE_REAL, ten, 1));                         /* (10 + 2.5) * 2 = 25 */

    /* 导出的函数在本编译器里照常可以调用 */
    woort_IRv2Value* const r8 = _call1(e, double_fn, _int(c, 21));                              /* 42 */

    const woort_IRv2Value* const results[10] = { r1, r2, r3, r4, r5, r6, r7, r8, r9, r10 };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 10));
}

static const long long WOORT_EXPECTED_CLOSURES[10] = { 5127, 5793, 18, 21, 9, 4, 25, 42, 18, 42 };

/* 带捕获的函数不能直接作为导出函数或入口，但仍可作为 mk_closure 模板。 */
static void _build_publication_guards(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type captures[1] = { WOORT_IRv2_TYPE_INT };

    woort_IRv2Block* captured_entry = NULL;
    woort_IRv2Function* const captured = woort_IRv2_function(c, "captured", NULL, 0, false,
        captures, 1, &WOORT_TYPE_INT, &captured_entry);
    _NOT_NULL(captured);

    if (captured != NULL)
    {
        (void)woort_IRv2_ret(captured_entry, woort_IRv2_capture(captured, 0));
        if (woort_IRv2_function_export(captured, "guarded"))
            _fail("captured function was exported");
        if (woort_IRv2_set_entry(c, captured))
            _fail("captured function was set as entry");
    }

    woort_IRv2Block* exported_entry = NULL;
    woort_IRv2Function* const exported = _function(c, "guarded_export", WOORT_ONE_INT, 1,
        WOORT_IRv2_TYPE_INT, &exported_entry);
    if (exported != NULL)
    {
        (void)woort_IRv2_ret(exported_entry, woort_IRv2_param(exported, 0));
        if (!woort_IRv2_function_export(exported, "guarded"))
            _fail("capture-free export was rejected");
    }

    woort_IRv2Block* main_entry = NULL;
    woort_IRv2Function* const main = _function(c, "guarded_main", NULL, 0,
        WOORT_IRv2_TYPE_VEC, &main_entry);
    if (main != NULL)
    {
        const woort_IRv2Value* const result = woort_IRv2_const_int(c, 7);
        (void)woort_IRv2_ret(main_entry, woort_IRv2_mk_vec(main_entry, &result, 1));
        if (!woort_IRv2_set_entry(c, main))
            _fail("capture-free entry was rejected");
    }
}

static void _check_publication_guards(woort_CodeEnv* cenv)
{
    _check_int("guarded export(37)", _call_exported_int(cenv, "guarded", 37), 37);
}

static const long long WOORT_EXPECTED_PUBLICATION_GUARDS[1] = { 7 };

/* ========== 5b. 循环变量在寄存器上就地更新 ========== */

/* func bump(x: int) { g = g + x; } */
WOORT_NODISCARD static woort_IRv2Function* _make_bump(woort_IRv2Compiler* c, const woort_IRv2Global* g)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function_void(c, "bump", WOORT_ONE_INT, 1, &entry);
    if (f != NULL)
    {
        (void)woort_IRv2_store(entry, g,
            woort_IRv2_add(entry, woort_IRv2_load(entry, g), woort_IRv2_param(f, 0)));
        (void)woort_IRv2_ret(entry, NULL);
    }
    return f;
}

/* func take(d: dyn) { g = g + int(d); } */
WOORT_NODISCARD static woort_IRv2Function* _make_take(woort_IRv2Compiler* c, const woort_IRv2Global* g)
{
    static const woort_IRv2Type params[1] = { WOORT_IRv2_TYPE_DYN };

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function_void(c, "take", params, 1, &entry);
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
    _call1_none(body1, bump, t1);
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
    _call1_none(body2, bump, t2);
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
    _store(exit3, structure, woort_IRv2_mk_struct(exit3, start, 1));
    _store(exit3, index, zero);

    woort_IRv2Block* const loop4 = _block(main);
    woort_IRv2Block* const body4 = _block(main);
    woort_IRv2Block* const exit4 = _block(main);

    (void)woort_IRv2_br(exit3, loop4, NULL, 0);
    (void)woort_IRv2_cond_br(loop4, _less(loop4, _load(loop4, index), three),
        body4, NULL, 0, exit4, NULL, 0);

    const woort_IRv2Value* const field =
        woort_IRv2_index_struct(body4, _load(body4, structure), 0, WOORT_IRv2_TYPE_INT);
    const woort_IRv2Value* const grown[1] = { _add2(body4, _load(body4, index), one) };
    _store(body4, structure, woort_IRv2_mk_struct(body4, grown, 1));
    _call1_none(body4, take, woort_IRv2_cast(body4, field, WOORT_IRv2_TYPE_DYN));
    _store(body4, index, _add2(body4, _load(body4, index), one));
    (void)woort_IRv2_br(body4, loop4, NULL, 0);

    const woort_IRv2Value* const g3 = woort_IRv2_load(exit4, g);                            /* 55 */
    const woort_IRv2Value* const last =
        woort_IRv2_index_struct(exit4, _load(exit4, structure), 0, WOORT_IRv2_TYPE_INT); /* 3 */

    const woort_IRv2Value* const results[5] = { g1, g2, woort_IRv2_block_param(exit3, 0), g3, last };
    (void)woort_IRv2_ret(exit4, woort_IRv2_mk_vec(exit4, results, 5));
}

static const long long WOORT_EXPECTED_INCREMENT[5] = { 26, 52, 30, 55, 3 };

/* ========== 字段读取与装箱的顺序 ========== */

typedef enum FieldWrite
{
    WOORT_FIELD_WRITE_SET,
    WOORT_FIELD_WRITE_CALL_BEFORE_BOX,
    WOORT_FIELD_WRITE_CALL_AFTER_BOX,
    WOORT_FIELD_WRITE_REBIND,
} FieldWrite;

/* 字段读取只被 cast 使用，但必须保留改写之前读到的 10。 */
static void _build_field_order(woort_IRv2Compiler* c, FieldWrite write)
{
    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* const ten = _int(c, 10);
    const woort_IRv2Value* const twenty = _int(c, 20);

    if (write == WOORT_FIELD_WRITE_REBIND)
        woort_IRv2_set_debug_variables(c, true);

    woort_IRv2Function* mutate = NULL;
    if (write == WOORT_FIELD_WRITE_CALL_BEFORE_BOX || write == WOORT_FIELD_WRITE_CALL_AFTER_BOX)
    {
        static const woort_IRv2Type params[] = { WOORT_IRv2_TYPE_STRUCT };
        woort_IRv2Block* body = NULL;
        mutate = _function_void(c, "mutate_field", params, 1, &body);
        if (mutate == NULL)
            return;
        woort_IRv2_function_set_inline(mutate, WOORT_IRv2_INLINE_NEVER);
        (void)woort_IRv2_set_struct(body, woort_IRv2_param(mutate, 0), 0, twenty);
        (void)woort_IRv2_ret(body, NULL);
    }

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    const woort_IRv2Value* s = woort_IRv2_mk_struct(e, &ten, 1);
    woort_IRv2Variable* var = NULL;
    const woort_IRv2Value* replacement = NULL;
    if (write == WOORT_FIELD_WRITE_REBIND)
    {
        var = woort_IRv2_variable(main, WOORT_IRv2_TYPE_STRUCT, "s");
        _NOT_NULL(var);
        _store(e, var, s);
        replacement = woort_IRv2_mk_struct(e, &twenty, 1);
        s = _load(e, var);
    }

    const woort_IRv2Value* const field = woort_IRv2_index_struct(e, s, 0, WOORT_IRv2_TYPE_INT);
    const woort_IRv2Value* boxed = NULL;
    if (write == WOORT_FIELD_WRITE_CALL_AFTER_BOX)
        boxed = woort_IRv2_cast(e, field, WOORT_IRv2_TYPE_DYN);

    if (write == WOORT_FIELD_WRITE_REBIND)
        _store(e, var, replacement);
    else if (write == WOORT_FIELD_WRITE_SET)
        (void)woort_IRv2_set_struct(e, s, 0, twenty);
    else
        _call_none(e, mutate, &s, 1);

    if (write != WOORT_FIELD_WRITE_CALL_AFTER_BOX)
        boxed = woort_IRv2_cast(e, field, WOORT_IRv2_TYPE_DYN);

    /* 先消费装箱结果，让 CALL_AFTER_BOX 中只有调用隔在 cast 和消费者之间。 */
    const woort_IRv2Value* const vec = woort_IRv2_mk_vec(e, &boxed, 1);
    const woort_IRv2Value* const saved =
        woort_IRv2_unbox(e, woort_IRv2_index_vec(e, vec, zero, WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT);
    const woort_IRv2Value* const current = woort_IRv2_index_struct(e, var != NULL ? _load(e, var) : s, 0, WOORT_IRv2_TYPE_INT);
    const woort_IRv2Value* const results[] = { saved, current };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

static void _build_field_set(woort_IRv2Compiler* c) { _build_field_order(c, WOORT_FIELD_WRITE_SET); }
static void _build_field_call_before_box(woort_IRv2Compiler* c) { _build_field_order(c, WOORT_FIELD_WRITE_CALL_BEFORE_BOX); }
static void _build_field_call_after_box(woort_IRv2Compiler* c) { _build_field_order(c, WOORT_FIELD_WRITE_CALL_AFTER_BOX); }
static void _build_field_rebind(woort_IRv2Compiler* c) { _build_field_order(c, WOORT_FIELD_WRITE_REBIND); }

static const long long WOORT_EXPECTED_FIELD_ORDER[2] = { 10, 20 };

/* ========== 6. 调试模式 ========== */

static void _build_debug(woort_IRv2Compiler* c)
{
    woort_IRv2_set_debug_variables(c, true);
    _build_loops(c);
}

/* ========== 6b. 调试器读参数与捕获值 ========== */

/*
 * combine(a: int, k: int [捕获]) -> int：return a + k。
 * main 用捕获 30 的闭包调它两次，实参 12 与 5。a 与 k 取了调试名，函数入口设断点：
 * 停在函数的第一条指令上时，调试器按名字读到的就是这次调用的实参与捕获值。
 * 槽里是未装箱的整数。
 */
static const long long WOORT_EXPECTED_NAMED[2] = { 42, 35 };

static woort_WAIPO_Debugger* s_named_debugger;
static size_t s_named_stops; /* 跑这一遍以来停在 combine 入口的次数 */
static woort_Int s_named_a[2];
static woort_Int s_named_k[2];
static size_t s_named_stale_hits;

WOORT_NODISCARD static bool _named_variable(const woort_WAIPO_Debugger_VariableInfo* info, void* userdata)
{
    (void)userdata;

    /* 第二次之后再停就记进第二组：停下的次数由跑完之后的检查核对 */
    const size_t stop = s_named_stops < 2 ? s_named_stops : 1;

    if (strcmp(info->m_name, "a") == 0)
        s_named_a[stop] = info->m_value->m_integer;
    else if (strcmp(info->m_name, "k") == 0)
        s_named_k[stop] = info->m_value->m_integer;

    return true;
}

WOORT_NODISCARD static bool _named_count_hit(const woort_WAIPO_Debugger_VariableInfo* info, void* userdata)
{
    (void)info;
    (void)userdata;

    ++s_named_stale_hits;
    return true;
}

WOORT_NODISCARD static woort_WAIPO_TrapEndBehavior _named_trap(
    woort_WAIPO_Debugger* debugger,
    woort_VMRuntime* vm)
{
    (void)vm;

    (void)woort_WAIPO_Debugger_do_get_variable_by_name(debugger, "a", &_named_variable, NULL);
    (void)woort_WAIPO_Debugger_do_get_variable_by_name(debugger, "k", &_named_variable, NULL);
    (void)woort_WAIPO_Debugger_do_get_variable_by_name(debugger, "stale_name", &_named_count_hit, NULL);
    (void)woort_WAIPO_Debugger_do_get_variable_by_name(debugger, "mutated", &_named_count_hit, NULL);
    if (_woort_WAIPO_Debugger_has_local_name(debugger, "stale_name") ||
        _woort_WAIPO_Debugger_has_local_name(debugger, "mutated"))
    {
        ++s_named_stale_hits;
    }
    ++s_named_stops;

    return WOORT_WAIPO_TRAP_CONTINUE;
}

static void _build_named(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type captures[1] = { WOORT_IRv2_TYPE_INT };

    woort_IRv2Block* body = NULL;
    woort_IRv2Function* const combine = woort_IRv2_function(c, "combine", WOORT_ONE_INT, 1, false,
        captures, 1, &WOORT_TYPE_INT, &body);
    _NOT_NULL(combine);

    if (combine == NULL)
        return;

    /* 重复设置以后一次为准，并且内部会复制名字：调用之后立刻改写原缓冲区不影响调试信息 */
    char name_buf[16];
    (void)snprintf(name_buf, sizeof(name_buf), "%s", "stale_name");
    if (!woort_IRv2_set_debug_name(combine, woort_IRv2_param(combine, 0), name_buf))
        _fail("set_debug_name: out of memory");
    (void)snprintf(name_buf, sizeof(name_buf), "%s", "a");
    if (!woort_IRv2_set_debug_name(combine, woort_IRv2_param(combine, 0), name_buf) ||
        !woort_IRv2_set_debug_name(combine, woort_IRv2_capture(combine, 0), "k"))
    {
        _fail("set_debug_name: out of memory");
    }
    (void)snprintf(name_buf, sizeof(name_buf), "%s", "mutated");

    (void)woort_IRv2_ret(body,
        _add2(body, woort_IRv2_param(combine, 0), woort_IRv2_capture(combine, 0)));

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);

    const woort_IRv2Value* const thirty[1] = { _int(c, 30) };
    const woort_IRv2Value* const closure = woort_IRv2_mk_closure(e, combine, thirty, 1);
    _NOT_NULL(closure);

    const woort_IRv2Value* const twelve[1] = { _int(c, 12) };
    const woort_IRv2Value* const five[1] = { _int(c, 5) };
    const woort_IRv2Value* const results[2] = {
        _call_value(e, closure, WOORT_IRv2_TYPE_INT, twelve, 1),
        _call_value(e, closure, WOORT_IRv2_TYPE_INT, five, 1),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

/* 跑之前：在 combine 的入口设断点 */
static void _set_named_breakpoint(woort_CodeEnv* cenv)
{
    (void)cenv;

    s_named_stops = 0;
    s_named_stale_hits = 0;

    woort_WAIPO_Debugger_BreakpointId id = 0;
    if (!woort_WAIPO_Debugger_set_function_breakpoint(s_named_debugger, "combine", &id))
        _fail("break at the entry of combine: no such function");
}

/* 跑之后：摘掉断点，核对入口处读到的两次 */
static void _check_named(woort_CodeEnv* cenv)
{
    (void)cenv;

    woort_WAIPO_Debugger_clear_breakpoint(s_named_debugger);

    _check_int("stops at the entry of combine", (long long)s_named_stops, 2);
    _check_int("debug names: overwritten or mutated name not matched", (long long)s_named_stale_hits, 0);

    static const woort_Int expected_a[2] = { 12, 5 };
    static const woort_Int expected_k[2] = { 30, 30 };

    for (size_t i = 0; i < 2; ++i)
    {
        char what[32];

        (void)snprintf(what, sizeof(what), "\"a\" at stop %u", (unsigned)i);
        _check_int(what, (long long)s_named_a[i], (long long)expected_a[i]);

        (void)snprintf(what, sizeof(what), "\"k\" at stop %u", (unsigned)i);
        _check_int(what, (long long)s_named_k[i], (long long)expected_k[i]);
    }

    /* 登记的是覆盖整个函数的区间 */
    for (size_t i = 0; i < _woort_vector_size(&cenv->m_function_boundaries); ++i)
    {
        const woort_FunctionBoundary_t* const boundary =
            (const woort_FunctionBoundary_t*)_woort_vector_at(
                (woort_Vector_t*)&cenv->m_function_boundaries, i);

        if (boundary->m_name == NULL || strcmp(boundary->m_name, "combine") != 0)
            continue;

        const woort_Vector_t* bucket = NULL;
        if (!_woort_CodeEnv_find_local_vars_by_boundary(cenv, boundary, &bucket))
        {
            _fail("debug names: combine has no local variable table");
            break;
        }

        /* 参数在 [SB +3]，第一个捕获值在 [SB +0] */
        static const struct { const char* m_name; int32_t m_offset; } expected[2] = { { "a", 3 }, { "k", 0 } };

        _check_int("debug names: entries of combine", (long long)_woort_vector_size(bucket), 2);

        for (size_t j = 0; j < _woort_vector_size(bucket) && j < 2; ++j)
        {
            const woort_VarLocation_t* const location =
                (const woort_VarLocation_t*)_woort_vector_at((woort_Vector_t*)bucket, j);
            char what[64];

            (void)snprintf(what, sizeof(what), "debug names: entry %u of combine", (unsigned)j);
            _check_int(what, strcmp(location->m_name, expected[j].m_name) == 0 ? 1 : 0, 1);
            _check_int(what, location->m_is_constant ? 1 : 0, 0);
            _check_int(what, location->m_stack_offset, expected[j].m_offset);
            _check_int(what, location->m_begin, 0);
            _check_int(what, location->m_end, boundary->m_code_length);
        }
    }
}

static void _test_debug_names(void)
{
    if (woort_WAIPO_Debugger_attach(&_named_trap, &s_named_debugger)
        != WOORT_DEBUGGER_ATTACH_RESULT_SUCCESS)
    {
        _fail("debug names: attach: out of memory");
        return;
    }

    _run_both("debug names", &_build_named, &_set_named_breakpoint, &_check_named,
        WOORT_EXPECTED_NAMED, 2);

    woort_VMRuntime_Debugger_detach_and_drain();
}

/* ========== 7c. 调试器读局部变量（变量位置表） ========== */

/*
 * SSA 模式下变量被提升成值，栈槽随用随弃。位置表记下每个具名变量在哪些停点上值放在哪里
 * （栈槽，或者常量池）；调试器只在这些停点上按名字读到它。见 doc/irv2.md 的「调试信息里的变量位置」。
 *
 * 每个用例是一个 LocCase：程序里放着陷阱，每停一次，调试器按名字读一遍变量，
 * 读到的值、读得到与读不到逐个停点核对。
 *
 * 第一个用例的 main 里依次是（陷阱从 0 数起）：
 *   a = native(5)（= 10；原生调用折不成常量）；b = a + 1；c = b * 2       —— 0
 *   dead = a + 100（之后再也不读）                                        —— 1
 *   c = a + b                                                            —— 2
 *   k = 7                                                                —— 3（值是常量）
 *   i = 0; acc = 0; while (i < 3) { acc += i; ++i; 陷阱 }                 —— 4、5、6
 *                                                                         —— 7（循环之后）
 *   x = acc                                                              —— 8
 *   if (a < b) y = 1 else y = 2（合流点上生成的块参数）                   —— 9
 *
 * 还没有值的变量读不到；dead 的值没有人用，c 的第一个值（b * 2）还没有人读就被第二次写盖掉了：
 * 这样的值不产生代码，哪个停点上都读不到。
 * 最后的返回值用到每一个变量，它们到函数末尾都是活的。
 */
#define LOC_MAX_STOPS 10
#define DEEP_COUNT 130              /* 帧很深的用例里同时活着的变量数 */
#define LOC_MAX_NAMES DEEP_COUNT

typedef struct LocCase
{
    const char* const* m_names;
    size_t m_name_count;
    size_t m_stops;
    const long long* m_expected;   /* 停点 × 名字：各个停点上各个变量的值 */
    const bool* m_readable;        /* 停点 × 名字：各个停点上哪些变量读得到 */

} LocCase;

#define LOC_TRAPS 10
#define LOC_NAMES 9

static const char* const WOORT_LOC_NAMES[LOC_NAMES] = { "a", "b", "c", "dead", "k", "i", "acc", "x", "y" };

/* 每个停点上各个变量的值 */
static const long long WOORT_LOC_EXPECTED[LOC_TRAPS][LOC_NAMES] = {
    /*  a   b   c  dead   k   i  acc   x   y */
    { 10, 11,  0,   0,   0,  0,   0,  0,  0 },  /* 0 */
    { 10, 11,  0,   0,   0,  0,   0,  0,  0 },  /* 1 */
    { 10, 11, 21,   0,   0,  0,   0,  0,  0 },  /* 2 */
    { 10, 11, 21,   0,   7,  0,   0,  0,  0 },  /* 3 */
    { 10, 11, 21,   0,   7,  1,   0,  0,  0 },  /* 4 */
    { 10, 11, 21,   0,   7,  2,   1,  0,  0 },  /* 5 */
    { 10, 11, 21,   0,   7,  3,   3,  0,  0 },  /* 6 */
    { 10, 11, 21,   0,   7,  3,   3,  0,  0 },  /* 7 */
    { 10, 11, 21,   0,   7,  3,   3,  3,  0 },  /* 8 */
    { 10, 11, 21,   0,   7,  3,   3,  3,  1 },  /* 9 */
};

/* 每个停点上哪些变量读得到 */
static const bool s_loc_readable[LOC_TRAPS][LOC_NAMES] = {
    { 1, 1, 0, 0, 0, 0, 0, 0, 0 },  /* 0 */
    { 1, 1, 0, 0, 0, 0, 0, 0, 0 },  /* 1 */
    { 1, 1, 1, 0, 0, 0, 0, 0, 0 },  /* 2 */
    { 1, 1, 1, 0, 1, 0, 0, 0, 0 },  /* 3 */
    { 1, 1, 1, 0, 1, 1, 1, 0, 0 },  /* 4 */
    { 1, 1, 1, 0, 1, 1, 1, 0, 0 },  /* 5 */
    { 1, 1, 1, 0, 1, 1, 1, 0, 0 },  /* 6 */
    { 1, 1, 1, 0, 1, 1, 1, 0, 0 },  /* 7 */
    { 1, 1, 1, 0, 1, 1, 1, 1, 0 },  /* 8 */
    { 1, 1, 1, 0, 1, 1, 1, 1, 1 },  /* 9 */
};

static const long long WOORT_EXPECTED_LOCATIONS[8] = { 10, 11, 21, 3, 3, 1, 7, 3 };

static const LocCase WOORT_LOC_MAIN = {
    WOORT_LOC_NAMES, LOC_NAMES, LOC_TRAPS, &WOORT_LOC_EXPECTED[0][0], &s_loc_readable[0][0],
};

static woort_WAIPO_Debugger* s_loc_debugger;
static const LocCase* WOORT_LOC_CASE;                    /* 正在跑的用例 */
static size_t s_loc_stops;                           /* 这一遍跑来停了几次 */
static long long s_loc_value[LOC_MAX_STOPS][LOC_MAX_NAMES]; /* 停点上读到的值 */
static bool s_loc_found[LOC_MAX_STOPS][LOC_MAX_NAMES];      /* 停点上读得到 */
static bool s_loc_in_pool[LOC_MAX_STOPS][LOC_MAX_NAMES];    /* 读到的值在常量池里（不在栈上） */
static int32_t s_loc_offset[LOC_MAX_STOPS][LOC_MAX_NAMES];  /* 栈上读到的位置：栈槽偏移 */
static size_t s_loc_count[LOC_MAX_STOPS];            /* 停点上 do_get_local_count 的结果 */

/* 开始跑一个用例：之前读到的都清掉 */
static void _loc_reset(const LocCase* k)
{
    WOORT_LOC_CASE = k;
    s_loc_stops = 0;
    memset(s_loc_value, 0, sizeof(s_loc_value));
    memset(s_loc_found, 0, sizeof(s_loc_found));
    memset(s_loc_in_pool, 0, sizeof(s_loc_in_pool));
    memset(s_loc_offset, 0, sizeof(s_loc_offset));
}

/* 原生函数：参数的两倍 */
static woort_api _twice_native(void)
{
    return woort_ret_int(woort_int(0) * 2);
}

WOORT_NODISCARD static bool _loc_variable(const woort_WAIPO_Debugger_VariableInfo* info, void* userdata)
{
    (void)userdata;

    const LocCase* const k = WOORT_LOC_CASE;

    if (s_loc_stops >= LOC_MAX_STOPS)
        return true;

    for (size_t n = 0; n < k->m_name_count; ++n)
    {
        if (strcmp(info->m_name, k->m_names[n]) != 0)
            continue;

        s_loc_value[s_loc_stops][n] = (long long)info->m_value->m_integer;
        s_loc_found[s_loc_stops][n] = true;
        s_loc_in_pool[s_loc_stops][n] = !info->m_is_local;
        s_loc_offset[s_loc_stops][n] = info->m_location.m_stack_frame_bp_offset;
    }

    return true;
}

WOORT_NODISCARD static woort_WAIPO_TrapEndBehavior _loc_trap(
    woort_WAIPO_Debugger* debugger,
    woort_VMRuntime* vm)
{
    (void)vm;

    const LocCase* const k = WOORT_LOC_CASE;

    for (size_t n = 0; n < k->m_name_count; ++n)
        (void)woort_WAIPO_Debugger_do_get_variable_by_name(debugger, k->m_names[n], &_loc_variable, NULL);

    if (s_loc_stops < LOC_MAX_STOPS)
    {
        const size_t count = woort_WAIPO_Debugger_do_get_local_count(debugger);
        s_loc_count[s_loc_stops] = count;

        woort_WAIPO_Debugger_VariableInfo info;
        for (size_t i = 0; i < count; ++i)
        {
            if (!woort_WAIPO_Debugger_do_query_local(debugger, i, &info) ||
                info.m_name == NULL || info.m_value == NULL)
            {
                _fail("locations: do_query_local(%u) failed at stop %u",
                    (unsigned)i, (unsigned)s_loc_stops);
                break;
            }

            size_t found = k->m_name_count;
            for (size_t n = 0; n < k->m_name_count; ++n)
            {
                if (strcmp(info.m_name, k->m_names[n]) == 0)
                {
                    found = n;
                    break;
                }
            }

            if (found >= k->m_name_count)
            {
                _fail("locations: do_query_local(%u) returned unexpected name \"%s\" at stop %u",
                    (unsigned)i, info.m_name, (unsigned)s_loc_stops);
            }
            else if (s_loc_found[s_loc_stops][found] &&
                ((long long)info.m_value->m_integer != s_loc_value[s_loc_stops][found] ||
                 !info.m_is_local != s_loc_in_pool[s_loc_stops][found]))
            {
                _fail("locations: do_query_local(\"%s\") disagrees with do_get_variable_by_name at stop %u",
                    info.m_name, (unsigned)s_loc_stops);
            }
        }

        if (woort_WAIPO_Debugger_do_query_local(debugger, count, &info))
            _fail("locations: do_query_local(count) succeeded out of range at stop %u",
                (unsigned)s_loc_stops);
    }

    ++s_loc_stops;
    return WOORT_WAIPO_TRAP_CONTINUE;
}

static void _build_locations(woort_IRv2Compiler* c)
{
    _loc_reset(&WOORT_LOC_MAIN);

    woort_IRv2Native* const native = woort_IRv2_native(c, &_twice_native, &WOORT_TYPE_INT, NULL, NULL);
    _NOT_NULL(native);

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (e == NULL || native == NULL)
        return;

    woort_IRv2Variable* const va = _variable(main, "a");
    woort_IRv2Variable* const vb = _variable(main, "b");
    woort_IRv2Variable* const vc = _variable(main, "c");
    woort_IRv2Variable* const vdead = _variable(main, "dead");
    woort_IRv2Variable* const vk = _variable(main, "k");
    woort_IRv2Variable* const vi = _variable(main, "i");
    woort_IRv2Variable* const vacc = _variable(main, "acc");
    woort_IRv2Variable* const vx = _variable(main, "x");
    woort_IRv2Variable* const vy = _variable(main, "y");

    const woort_IRv2Value* const one = _int(c, 1);
    const woort_IRv2Value* const five = _int(c, 5);

    _store(e, va, _call_native(e, native, &five, 1));
    _store(e, vb, _add2(e, _load(e, va), one));
    _store(e, vc, _mul2(e, _load(e, vb), _int(c, 2)));
    (void)woort_IRv2_debug_trap(e);                                           /* 0 */

    _store(e, vdead, _add2(e, _load(e, va), _int(c, 100)));
    (void)woort_IRv2_debug_trap(e);                                           /* 1 */

    _store(e, vc, _add2(e, _load(e, va), _load(e, vb)));
    (void)woort_IRv2_debug_trap(e);                                           /* 2 */

    _store(e, vk, _int(c, 7));
    (void)woort_IRv2_debug_trap(e);                                           /* 3 */

    _store(e, vi, _int(c, 0));
    _store(e, vacc, _int(c, 0));

    woort_IRv2Block* const w = _block(main);
    woort_IRv2Block* const w_body = _block(main);
    woort_IRv2Block* const w_exit = _block(main);

    (void)woort_IRv2_br(e, w, NULL, 0);
    (void)woort_IRv2_cond_br(w, _less(w, _load(w, vi), _int(c, 3)), w_body, NULL, 0, w_exit, NULL, 0);

    _store(w_body, vacc, _add2(w_body, _load(w_body, vacc), _load(w_body, vi)));
    _store(w_body, vi, _add2(w_body, _load(w_body, vi), one));
    (void)woort_IRv2_debug_trap(w_body);                                      /* 4、5、6 */
    (void)woort_IRv2_br(w_body, w, NULL, 0);

    (void)woort_IRv2_debug_trap(w_exit);                                      /* 7 */

    _store(w_exit, vx, _load(w_exit, vacc));
    (void)woort_IRv2_debug_trap(w_exit);                                      /* 8 */

    /* if (a < b) y = 1 else y = 2 */
    woort_IRv2Block* const yes = _block(main);
    woort_IRv2Block* const no = _block(main);
    woort_IRv2Block* const join = _block(main);

    (void)woort_IRv2_cond_br(w_exit, _less(w_exit, _load(w_exit, va), _load(w_exit, vb)),
        yes, NULL, 0, no, NULL, 0);

    _store(yes, vy, one);
    (void)woort_IRv2_br(yes, join, NULL, 0);

    _store(no, vy, _int(c, 2));
    (void)woort_IRv2_br(no, join, NULL, 0);

    (void)woort_IRv2_debug_trap(join);                                        /* 9 */

    const woort_IRv2Value* const results[8] = {
        _load(join, va), _load(join, vb), _load(join, vc), _load(join, vacc),
        _load(join, vx), _load(join, vy), _load(join, vk), _load(join, vi),
    };
    (void)woort_IRv2_ret(join, woort_IRv2_mk_vec(join, results, 8));
}

/* 跑之后：逐个停点核对读到的值、读得到与读不到 */
static void _check_loc_values(void)
{
    const LocCase* const k = WOORT_LOC_CASE;

    _check_int("locations: stops", (long long)s_loc_stops, (long long)k->m_stops);

    for (size_t stop = 0; stop < k->m_stops && stop < s_loc_stops; ++stop)
    {
        size_t readable = 0;

        for (size_t n = 0; n < k->m_name_count; ++n)
        {
            const long long expected = k->m_expected[stop * k->m_name_count + n];
            char what[64];
            (void)snprintf(what, sizeof(what), "\"%s\" at trap %u", k->m_names[n], (unsigned)stop);

            if (!k->m_readable[stop * k->m_name_count + n])
            {
                if (s_loc_found[stop][n])
                    _fail("%s: readable (value %lld), expected no location at this point",
                        what, s_loc_value[stop][n]);
                continue;
            }

            ++readable;

            if (!s_loc_found[stop][n])
                _fail("%s: no location at this point, expected %lld", what, expected);
            else
                _check_int(what, s_loc_value[stop][n], expected);
        }

        char what[64];
        (void)snprintf(what, sizeof(what), "locals at trap %u", (unsigned)stop);
        _check_int(what, (long long)s_loc_count[stop], (long long)readable);
    }
}

static void _check_locations(woort_CodeEnv* cenv)
{
    (void)cenv;

    _check_loc_values();

    /* k 的值是常量池里的常量；其余的都在栈上 */
    for (size_t stop = 0; stop < LOC_TRAPS && stop < s_loc_stops; ++stop)
    {
        for (size_t n = 0; n < LOC_NAMES; ++n)
        {
            if (!s_loc_readable[stop][n])
                continue;

            char what[64];
            (void)snprintf(what, sizeof(what), "\"%s\" at trap %u: in the constant pool",
                WOORT_LOC_NAMES[n], (unsigned)stop);
            _check_int(what, s_loc_in_pool[stop][n] ? 1 : 0, strcmp(WOORT_LOC_NAMES[n], "k") == 0 ? 1 : 0);
        }
    }
}

/*
 * 帧很深的函数：130 个变量同时活着，最深的那些栈槽在 LIR 里 <= -126，运行期整体再往下 3 格
 * （_woort_IR_fact_offset），让出来的 -126/-127/-128 是字节码指令的操作数放不下时中转用的临时槽。
 * 位置表记的必须是运行期的实际偏移：记成 LIR 的偏移，读到的是别的槽，甚至是临时槽里正在中转的值。
 *
 * main 里依次是（陷阱从 0 数起）：
 *   d_i = native(i)（= 2i），i = 0..129                              —— 0：130 个都读得到
 *   d_i = d_i + 1                                                    —— 1：130 个都读得到
 * 最后返回它们的和，所以到函数末尾都是活的。原生调用折不成常量。
 * 调试变量模式（每个变量各占一个寄存器，整个函数是一个区间）用同一个程序。
 */
#define DEEP_TRAPS 2

static const char* WOORT_DEEP_NAMES[DEEP_COUNT];
static char s_deep_text[DEEP_COUNT][8];
static long long s_deep_expected[DEEP_TRAPS][DEEP_COUNT];
static bool s_deep_readable[DEEP_TRAPS][DEEP_COUNT];

static const LocCase WOORT_LOC_DEEP = {
    WOORT_DEEP_NAMES, DEEP_COUNT, DEEP_TRAPS, &s_deep_expected[0][0], &s_deep_readable[0][0],
};

static const long long WOORT_EXPECTED_DEEP[1] = { 16900 };   /* Σ (2i + 1)，i < 130 */

static void _build_deep_program(woort_IRv2Compiler* c, bool debug_variables)
{
    if (debug_variables)
        woort_IRv2_set_debug_variables(c, true);

    for (uint32_t i = 0; i < DEEP_COUNT; ++i)
    {
        (void)snprintf(s_deep_text[i], sizeof(s_deep_text[i]), "d%03u", (unsigned)i);
        WOORT_DEEP_NAMES[i] = s_deep_text[i];
        s_deep_expected[0][i] = 2 * (long long)i;
        s_deep_expected[1][i] = 2 * (long long)i + 1;
        s_deep_readable[0][i] = true;
        s_deep_readable[1][i] = true;
    }

    _loc_reset(&WOORT_LOC_DEEP);

    woort_IRv2Native* const native = woort_IRv2_native(c, &_twice_native, &WOORT_TYPE_INT, NULL, NULL);
    _NOT_NULL(native);

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (e == NULL || native == NULL)
        return;

    woort_IRv2Variable* vars[DEEP_COUNT];

    for (uint32_t i = 0; i < DEEP_COUNT; ++i)
    {
        const woort_IRv2Value* const argument = _int(c, (woort_Int)i);
        vars[i] = _variable(main, WOORT_DEEP_NAMES[i]);
        _store(e, vars[i], _call_native(e, native, &argument, 1));
    }

    (void)woort_IRv2_debug_trap(e);                                           /* 0 */

    const woort_IRv2Value* const one = _int(c, 1);

    for (uint32_t i = 0; i < DEEP_COUNT; ++i)
        _store(e, vars[i], _add2(e, _load(e, vars[i]), one));

    (void)woort_IRv2_debug_trap(e);                                           /* 1 */

    const woort_IRv2Value* sum = _load(e, vars[0]);

    for (uint32_t i = 1; i < DEEP_COUNT; ++i)
        sum = _add2(e, sum, _load(e, vars[i]));

    const woort_IRv2Value* const results[1] = { sum };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 1));
}

static void _build_deep(woort_IRv2Compiler* c) { _build_deep_program(c, false); }
static void _build_deep_debug(woort_IRv2Compiler* c) { _build_deep_program(c, true); }

/* 跑之后：值逐个停点核对；确实用上了临时槽之下的深槽，也没有变量落在临时槽里 */
static void _check_deep(woort_CodeEnv* cenv)
{
    (void)cenv;

    _check_loc_values();

    int32_t deepest = 0;

    for (size_t n = 0; n < DEEP_COUNT; ++n)
    {
        for (size_t stop = 0; stop < DEEP_TRAPS && stop < s_loc_stops; ++stop)
        {
            if (!s_loc_found[stop][n])
                continue;

            const int32_t offset = s_loc_offset[stop][n];

            if (offset >= -128 && offset <= -126)
                _fail("deep frame: \"%s\" at trap %u is read from the temp slot [SB %d]",
                    WOORT_DEEP_NAMES[n], (unsigned)stop, (int)offset);

            if (offset < deepest)
                deepest = offset;
        }
    }

    if (deepest > -129)
        _fail("deep frame: the deepest variable slot is [SB %d], expected at or below -129", (int)deepest);
}

/*
 * down(n: int) -> int：n == 0 ? 0 : down(n - 1)，n 取调试名，递归调用之前有一个陷阱；
 * main 返回 [down(4)]。尾递归消除把参数变成了循环头的块参数，不再按整个函数登记，
 * 它在位置表里：每轮的值由回边搬进它的寄存器，停在循环体里读到的是这一轮的 n（停点依次是 4、3、2、1）。
 *
 * 再在 down 的入口设断点跑一遍：尾递归消除之后只剩外层那一次调用，停在函数的第一条指令上时，
 * 入口块还没把实参搬进循环头的寄存器，读到的是参数槽里的实参。停点依次是 4（入口）、4、3、2、1。
 */
static const char* const WOORT_TAIL_NAMES[1] = { "n" };

static const long long WOORT_TAIL_EXPECTED[4][1] = { { 4 }, { 3 }, { 2 }, { 1 } };
static const bool WOORT_TAIL_READABLE[4][1] = { { 1 }, { 1 }, { 1 }, { 1 } };

static const LocCase WOORT_LOC_TAIL = { WOORT_TAIL_NAMES, 1, 4, &WOORT_TAIL_EXPECTED[0][0], &WOORT_TAIL_READABLE[0][0] };

static const long long WOORT_TAIL_ENTRY_EXPECTED[5][1] = { { 4 }, { 4 }, { 3 }, { 2 }, { 1 } };
static const bool WOORT_TAIL_ENTRY_READABLE[5][1] = { { 1 }, { 1 }, { 1 }, { 1 }, { 1 } };

static const LocCase WOORT_LOC_TAIL_ENTRY = {
    WOORT_TAIL_NAMES, 1, 5, &WOORT_TAIL_ENTRY_EXPECTED[0][0], &WOORT_TAIL_ENTRY_READABLE[0][0],
};

static const LocCase* WOORT_TAIL_CASE = &WOORT_LOC_TAIL;    /* 这一遍按哪个用例核对停点 */

static woort_IRv2Function* s_tail_down;

static void _build_tail_locations(woort_IRv2Compiler* c)
{
    _loc_reset(WOORT_TAIL_CASE);

    static const woort_IRv2Type params[1] = { WOORT_IRv2_TYPE_INT };

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const down = _function(c, "down", params, 1, WOORT_IRv2_TYPE_INT, &entry);
    _NOT_NULL(down);

    s_tail_down = down;
    if (down == NULL)
        return;

    if (!woort_IRv2_set_debug_name(down, woort_IRv2_param(down, 0), "n"))
        _fail("debug tail locations: set_debug_name: out of memory");

    woort_IRv2Block* const zero = _block(down);
    woort_IRv2Block* const deeper = _block(down);

    (void)woort_IRv2_cond_br(entry, woort_IRv2_cmp(entry, WOORT_IRv2_PRED_EQ,
        woort_IRv2_param(down, 0), _int(c, 0)),
        zero, NULL, 0, deeper, NULL, 0);
    (void)woort_IRv2_ret(zero, _int(c, 0));

    (void)woort_IRv2_debug_trap(deeper);
    (void)woort_IRv2_ret(deeper, _call1(deeper, down, _sub2(deeper, woort_IRv2_param(down, 0), _int(c, 1))));

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);

    const woort_IRv2Value* const results[1] = { _call1(e, down, _int(c, 4)) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 1));
}

/* 跑之后：停点上读到的是各轮的 n；参数不再按整个函数登记，在位置表里 */
static void _check_tail_locations(woort_CodeEnv* cenv)
{
    (void)cenv;

    _check_loc_values();

    if (s_tail_down == NULL)
        return;

    const woort_IRFunction* const lir = s_tail_down->m_lir;

    bool recorded = false;
    for (size_t j = 0; j < _woort_vector_size(&lir->m_local_var_records); ++j)
    {
        const woort_LocalVarRecord_t* const record =
            (const woort_LocalVarRecord_t*)_woort_vector_at(&lir->m_local_var_records, j);

        recorded = recorded || strcmp(record->m_name, "n") == 0;
    }

    if (recorded)
        _fail("debug tail locations: \"n\" is still recorded for the whole function, the tail call was "
            "not eliminated");

    bool located = false;
    for (size_t j = 0; j < _woort_vector_size(&lir->m_var_locations); ++j)
    {
        const woort_VarLocation_t* const location =
            (const woort_VarLocation_t*)_woort_vector_at(&lir->m_var_locations, j);

        located = located || strcmp(location->m_name, "n") == 0;
    }

    if (!located)
        _fail("debug tail locations: \"n\" became a block parameter of the loop head, but has no range "
            "in the location table");
}

/* 跑之前：在 down 的入口设断点 */
static void _set_tail_breakpoint(woort_CodeEnv* cenv)
{
    (void)cenv;

    woort_WAIPO_Debugger_BreakpointId id = 0;
    if (!woort_WAIPO_Debugger_set_function_breakpoint(s_loc_debugger, "down", &id))
        _fail("break at the entry of down: no such function");
}

/* 跑之后：摘掉断点；停点上的值同上，表的最前面一条区间从函数入口起，读的是参数槽 */
static void _check_tail_entry(woort_CodeEnv* cenv)
{
    woort_WAIPO_Debugger_clear_breakpoint(s_loc_debugger);

    _check_tail_locations(cenv);

    if (s_tail_down == NULL)
        return;

    const woort_IRFunction* const lir = s_tail_down->m_lir;
    bool entry = false;

    for (size_t j = 0; j < _woort_vector_size(&lir->m_var_locations); ++j)
    {
        const woort_VarLocation_t* const location =
            (const woort_VarLocation_t*)_woort_vector_at(&lir->m_var_locations, j);

        if (strcmp(location->m_name, "n") != 0 || location->m_begin != 0)
            continue;

        entry = true;

        /* 第一个参数在 [SB +3] */
        _check_int("debug tail entry: the range at the function entry is on the stack",
            location->m_is_constant ? 1 : 0, 0);
        _check_int("debug tail entry: the range at the function entry reads the argument slot",
            location->m_stack_offset, 3);
        _check_int("debug tail entry: the range at the function entry ends where the loop begins",
            location->m_end != 0 ? 1 : 0, 1);
    }

    if (!entry)
        _fail("debug tail entry: \"n\" has no range from the first instruction of the function");
}

/* ========== 7d. 内联进来的函数的变量 ========== */

/*
 * leaf(k)：c = k * 3；陷阱；return c
 * inner(k)：b = k * 2；t = leaf(k + 1) + 1；陷阱；return b + t
 * outer(x)：b = x + 10；r = inner(x)；陷阱；return r + b
 * twice()：u = leaf(1)；v = leaf(2)；陷阱；return u + v
 * main 返回 [outer(5), twice()]。leaf、inner 标成总是内联：前三个陷阱停在 outer 的帧里，
 * 后三个停在 twice 的帧里。
 *
 * 内联进来的函数的变量进调用方的位置表，名字是「被调方的名字::原名」。每个停点上按几个名字各找一遍：
 *   停点 0（leaf 里）：outer 自己的 b = 15，inner::b = 10，inner::leaf::c = 18；
 *            用短名字 b 找，两个一并报出来；t、r 还没有值
 *   停点 1（inner 里）：b = 15，inner::b = 10，inner::t = 19；c 的值没有人再读，读不到
 *   停点 2（outer 里）：b = 15，r = 29；内联进来的两个函数的值都没有人再读，读不到
 *   停点 3（twice 的第一个 leaf 里）：leaf::c = 3
 *   停点 4（twice 的第二个 leaf 里）：leaf::c = 6；第一次内联的也叫 leaf::c，是常量 3，一并报出来；u = 3
 *   停点 5（twice 里）：两个 leaf::c（3、6），u = 3，v = 6
 * 读不到的只是这个停点上没有位置：t、c 在 outer 的帧里有名字，在 twice 的帧里 c 有、t 没有，nosuch 都没有。
 */
#define INL_STOPS 6
#define INL_QUERIES 7
#define INL_LOCALS 4

enum { INL_Q_B, INL_Q_C, INL_Q_INNER_B, INL_Q_INNER_LEAF_C, INL_Q_INNER_T, INL_Q_R, INL_Q_LEAF_C };
enum { INL_S_LEAF, INL_S_INNER, INL_S_OUTER, INL_S_FIRST_LEAF, INL_S_SECOND_LEAF, INL_S_TWICE };

static const char* const WOORT_INL_QUERIES[INL_QUERIES] =
    { "b", "c", "inner::b", "inner::leaf::c", "inner::t", "r", "leaf::c" };

/* 每个停点上每个名字报出来几次，依次是什么值（twice 里两个同名的 leaf::c 的先后不保证，另外核对） */
static const size_t WOORT_INL_COUNT[INL_STOPS][INL_QUERIES] = {
    /*   b  c  inner::b  inner::leaf::c  inner::t  r  leaf::c */
    {    2, 1,     1,          1,            0,     0,     1 },   /* 0 */
    {    2, 0,     1,          0,            1,     0,     0 },   /* 1 */
    {    1, 0,     0,          0,            0,     1,     0 },   /* 2 */
    {    0, 1,     0,          0,            0,     0,     1 },   /* 3 */
    {    0, 2,     0,          0,            0,     0,     2 },   /* 4 */
    {    0, 2,     0,          0,            0,     0,     2 },   /* 5 */
};

static const long long WOORT_INL_VALUE[INL_STOPS][INL_QUERIES][2] = {
    { { 15, 10 }, { 18, 0 }, { 10, 0 }, { 18, 0 }, {  0, 0 }, {  0, 0 }, { 18, 0 } },
    { { 15, 10 }, {  0, 0 }, { 10, 0 }, {  0, 0 }, { 19, 0 }, {  0, 0 }, {  0, 0 } },
    { { 15,  0 }, {  0, 0 }, {  0, 0 }, {  0, 0 }, {  0, 0 }, { 29, 0 }, {  0, 0 } },
    { {  0,  0 }, {  3, 0 }, {  0, 0 }, {  0, 0 }, {  0, 0 }, {  0, 0 }, {  3, 0 } },
    { {  0,  0 }, {  3, 6 }, {  0, 0 }, {  0, 0 }, {  0, 0 }, {  0, 0 }, {  3, 6 } },
    { {  0,  0 }, {  3, 6 }, {  0, 0 }, {  0, 0 }, {  0, 0 }, {  0, 0 }, {  3, 6 } },
};

/* 每个停点上读得到的局部变量，按名字排好 */
static const size_t WOORT_INL_LOCALS[INL_STOPS] = { 3, 3, 2, 1, 3, 4 };

static const char* const WOORT_INL_NAMES[INL_STOPS][INL_LOCALS] = {
    { "b", "inner::b", "inner::leaf::c", "" },
    { "b", "inner::b", "inner::t", "" },
    { "b", "r", "", "" },
    { "leaf::c", "", "", "" },
    { "leaf::c", "leaf::c", "u", "" },
    { "leaf::c", "leaf::c", "u", "v" },
};

/* 这个帧里有没有这个名字：前三个停点在 outer 的帧里，后三个在 twice 的帧里 */
static const bool WOORT_INL_NAMED[INL_STOPS][3] = {
    { 1, 1, 0 }, { 1, 1, 0 }, { 1, 1, 0 },
    { 0, 1, 0 }, { 0, 1, 0 }, { 0, 1, 0 },
};

/* 停点 4、5 上的 c 与 leaf::c：twice 把 leaf 内联了两次，两个变量同名，报出来的先后不保证 */
WOORT_NODISCARD static bool _inl_twice(size_t stop, size_t q)
{
    return stop >= INL_S_SECOND_LEAF && (q == INL_Q_C || q == INL_Q_LEAF_C);
}

static size_t s_inl_stops;                               /* 这一遍跑来停了几次 */
static size_t s_inl_got[INL_STOPS][INL_QUERIES];         /* 每个名字报出来几次 */
static long long s_inl_read[INL_STOPS][INL_QUERIES][2];  /* 依次读到的值 */
static size_t s_inl_local_got[INL_STOPS];                /* do_get_local_count 的结果 */
static char s_inl_local_name[INL_STOPS][INL_LOCALS][32]; /* 依次是哪几个 */
static long long s_inl_local_val[INL_STOPS][INL_LOCALS]; /* do_query_local 依次读到的值 */
static bool s_inl_local_oob[INL_STOPS];                  /* 越界下标的 do_query_local 是否误返回 true */
static size_t s_inl_param_hits[INL_STOPS];               /* 被调方参数名不应出现在调用方表里 */
static bool s_inl_named_got[INL_STOPS][3];               /* has_local_name 的结果 */

WOORT_NODISCARD static bool _inl_variable(const woort_WAIPO_Debugger_VariableInfo* info, void* userdata)
{
    const size_t query = (size_t)(uintptr_t)userdata;
    const size_t at = s_inl_got[s_inl_stops][query]++;

    if (at < 2)
        s_inl_read[s_inl_stops][query][at] = (long long)info->m_value->m_integer;

    return true;
}

WOORT_NODISCARD static bool _inl_param_hit(const woort_WAIPO_Debugger_VariableInfo* info, void* userdata)
{
    (void)info;
    size_t* const hits = (size_t*)userdata;
    ++(*hits);
    return true;
}

WOORT_NODISCARD static woort_WAIPO_TrapEndBehavior _inl_trap(
    woort_WAIPO_Debugger* debugger,
    woort_VMRuntime* vm)
{
    (void)vm;

    static const char* const named[3] = { "t", "c", "nosuch" };
    static const char* const param_names[3] = { "k", "leaf::k", "inner::leaf::k" };

    if (s_inl_stops < INL_STOPS)
    {
        const size_t stop = s_inl_stops;

        s_inl_local_got[stop] = woort_WAIPO_Debugger_do_get_local_count(debugger);

        for (size_t i = 0; i < INL_LOCALS; ++i)
        {
            woort_WAIPO_Debugger_VariableInfo info;
            s_inl_local_name[stop][i][0] = '\0';
            s_inl_local_val[stop][i] = 0;

            if (woort_WAIPO_Debugger_do_query_local(debugger, i, &info) && info.m_name != NULL)
            {
                (void)snprintf(s_inl_local_name[stop][i], sizeof(s_inl_local_name[stop][i]), "%s", info.m_name);
                if (info.m_value != NULL)
                    s_inl_local_val[stop][i] = (long long)info.m_value->m_integer;
            }
        }

        {
            woort_WAIPO_Debugger_VariableInfo oob;
            s_inl_local_oob[stop] = woort_WAIPO_Debugger_do_query_local(
                debugger, s_inl_local_got[stop], &oob);
        }

        for (size_t q = 0; q < INL_QUERIES; ++q)
        {
            s_inl_got[stop][q] = 0;
            (void)woort_WAIPO_Debugger_do_get_variable_by_name(
                debugger, WOORT_INL_QUERIES[q], &_inl_variable, (void*)(uintptr_t)q);
        }

        s_inl_param_hits[stop] = 0;
        for (size_t i = 0; i < 3; ++i)
        {
            (void)woort_WAIPO_Debugger_do_get_variable_by_name(
                debugger, param_names[i], &_inl_param_hit, &s_inl_param_hits[stop]);
            if (_woort_WAIPO_Debugger_has_local_name(debugger, param_names[i]))
                ++s_inl_param_hits[stop];
        }

        for (size_t i = 0; i < 3; ++i)
            s_inl_named_got[stop][i] = _woort_WAIPO_Debugger_has_local_name(debugger, named[i]);
    }

    ++s_inl_stops;
    return WOORT_WAIPO_TRAP_CONTINUE;
}

static void _build_inlined_names(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[1] = { WOORT_IRv2_TYPE_INT };

    s_inl_stops = 0;
    memset(s_inl_got, 0, sizeof(s_inl_got));
    memset(s_inl_read, 0, sizeof(s_inl_read));
    memset(s_inl_local_val, 0, sizeof(s_inl_local_val));
    memset(s_inl_local_oob, 0, sizeof(s_inl_local_oob));
    memset(s_inl_param_hits, 0, sizeof(s_inl_param_hits));

    woort_IRv2Block* leaf_body = NULL;
    woort_IRv2Function* const leaf = _function(c, "leaf", params, 1, WOORT_IRv2_TYPE_INT, &leaf_body);
    _NOT_NULL(leaf);

    woort_IRv2Block* inner_body = NULL;
    woort_IRv2Function* const inner = _function(c, "inner", params, 1, WOORT_IRv2_TYPE_INT, &inner_body);
    _NOT_NULL(inner);

    woort_IRv2Block* outer_body = NULL;
    woort_IRv2Function* const outer = _function(c, "outer", params, 1, WOORT_IRv2_TYPE_INT, &outer_body);
    _NOT_NULL(outer);

    woort_IRv2Block* twice_body = NULL;
    woort_IRv2Function* const twice = _function(c, "twice", NULL, 0, WOORT_IRv2_TYPE_INT, &twice_body);
    _NOT_NULL(twice);

    if (leaf == NULL || inner == NULL || outer == NULL || twice == NULL || leaf_body == NULL ||
        inner_body == NULL || outer_body == NULL || twice_body == NULL)
    {
        return;
    }

    (void)woort_IRv2_function_set_inline(leaf, WOORT_IRv2_INLINE_ALWAYS);
    (void)woort_IRv2_function_set_inline(inner, WOORT_IRv2_INLINE_ALWAYS);

    /* 被调方的参数即便取了调试名，内联进调用方时已经换成实参，不进调用方的位置表 */
    if (!woort_IRv2_set_debug_name(leaf, woort_IRv2_param(leaf, 0), "k"))
        _fail("debug inlined names: set_debug_name: out of memory");

    const woort_IRv2Value* const one = _int(c, 1);
    const woort_IRv2Value* const two = _int(c, 2);
    const woort_IRv2Value* const three = _int(c, 3);
    const woort_IRv2Value* const ten = _int(c, 10);

    /* leaf：c = k * 3；陷阱；return c */
    woort_IRv2Variable* const leaf_c = _variable(leaf, "c");
    _store(leaf_body, leaf_c, _mul2(leaf_body, woort_IRv2_param(leaf, 0), three));
    (void)woort_IRv2_debug_trap(leaf_body);
    (void)woort_IRv2_ret(leaf_body, _load(leaf_body, leaf_c));

    /* inner：b = k * 2；t = leaf(k + 1) + 1；陷阱；return b + t */
    woort_IRv2Variable* const inner_b = _variable(inner, "b");
    woort_IRv2Variable* const inner_t = _variable(inner, "t");
    _store(inner_body, inner_b, _mul2(inner_body, woort_IRv2_param(inner, 0), two));
    _store(inner_body, inner_t,
        _add2(inner_body, _call1(inner_body, leaf, _add2(inner_body, woort_IRv2_param(inner, 0), one)), one));
    (void)woort_IRv2_debug_trap(inner_body);
    (void)woort_IRv2_ret(inner_body,
        _add2(inner_body, _load(inner_body, inner_b), _load(inner_body, inner_t)));

    /* outer：b = x + 10；r = inner(x)；陷阱；return r + b */
    woort_IRv2Variable* const outer_b = _variable(outer, "b");
    woort_IRv2Variable* const outer_r = _variable(outer, "r");
    _store(outer_body, outer_b, _add2(outer_body, woort_IRv2_param(outer, 0), ten));
    _store(outer_body, outer_r, _call1(outer_body, inner, woort_IRv2_param(outer, 0)));
    (void)woort_IRv2_debug_trap(outer_body);
    (void)woort_IRv2_ret(outer_body,
        _add2(outer_body, _load(outer_body, outer_r), _load(outer_body, outer_b)));

    /* twice：u = leaf(1)；v = leaf(2)；陷阱；return u + v。leaf 在它里面内联了两次 */
    woort_IRv2Variable* const twice_u = _variable(twice, "u");
    woort_IRv2Variable* const twice_v = _variable(twice, "v");
    _store(twice_body, twice_u, _call1(twice_body, leaf, one));
    _store(twice_body, twice_v, _call1(twice_body, leaf, two));
    (void)woort_IRv2_debug_trap(twice_body);
    (void)woort_IRv2_ret(twice_body,
        _add2(twice_body, _load(twice_body, twice_u), _load(twice_body, twice_v)));

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);

    const woort_IRv2Value* const results[2] = { _call1(e, outer, _int(c, 5)), _call(e, twice, NULL, 0) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

/* 跑之后：每个停点上逐个名字核对 */
static void _check_inlined_names(woort_CodeEnv* cenv)
{
    (void)cenv;

    _check_int("debug inlined names: stops", (long long)s_inl_stops, INL_STOPS);

    static const long long expected_local_vals[INL_STOPS][INL_LOCALS] = {
        { 15, 10, 18, 0 },
        { 15, 10, 19, 0 },
        { 15, 29,  0, 0 },
        {  3,  0,  0, 0 },
        {  0,  0,  3, 0 }, /* 0、1 是两个同名的 leaf::c（3 与 6），下面单独核对 */
        {  0,  0,  3, 6 },
    };

    for (size_t stop = 0; stop < INL_STOPS && stop < s_inl_stops; ++stop)
    {
        char what[96];

        (void)snprintf(what, sizeof(what), "debug inlined names: locals readable at stop %u", (unsigned)stop);
        _check_int(what, (long long)s_inl_local_got[stop], (long long)WOORT_INL_LOCALS[stop]);

        (void)snprintf(what, sizeof(what), "debug inlined names: do_query_local out-of-range at stop %u", (unsigned)stop);
        _check_int(what, s_inl_local_oob[stop] ? 1 : 0, 0);

        (void)snprintf(what, sizeof(what), "debug inlined names: inlined callee param absent at stop %u", (unsigned)stop);
        _check_int(what, (long long)s_inl_param_hits[stop], 0);

        for (size_t i = 0; i < INL_LOCALS; ++i)
        {
            (void)snprintf(what, sizeof(what), "debug inlined names: local %u at stop %u is \"%s\"",
                (unsigned)i, (unsigned)stop, WOORT_INL_NAMES[stop][i]);
            _check_int(what, strcmp(s_inl_local_name[stop][i], WOORT_INL_NAMES[stop][i]) == 0 ? 1 : 0, 1);

            if (stop >= INL_S_SECOND_LEAF && i < 2)
                continue;

            (void)snprintf(what, sizeof(what), "debug inlined names: local %u value at stop %u",
                (unsigned)i, (unsigned)stop);
            _check_int(what, s_inl_local_val[stop][i], expected_local_vals[stop][i]);
        }

        if (stop >= INL_S_SECOND_LEAF)
        {
            const long long c0 = s_inl_local_val[stop][0];
            const long long c1 = s_inl_local_val[stop][1];
            (void)snprintf(what, sizeof(what),
                "debug inlined names: do_query_local at stop %u reads both 3 and 6 for leaf::c", (unsigned)stop);
            _check_int(what, (c0 == 3 && c1 == 6) || (c0 == 6 && c1 == 3) ? 1 : 0, 1);
        }

        for (size_t q = 0; q < INL_QUERIES; ++q)
        {
            (void)snprintf(what, sizeof(what), "debug inlined names: \"%s\" at stop %u: matches",
                WOORT_INL_QUERIES[q], (unsigned)stop);
            _check_int(what, (long long)s_inl_got[stop][q], (long long)WOORT_INL_COUNT[stop][q]);

            /* twice 里两个同名的 leaf::c 不看先后，下面另外核对 */
            if (_inl_twice(stop, q))
                continue;

            for (size_t at = 0; at < WOORT_INL_COUNT[stop][q] && at < 2; ++at)
            {
                (void)snprintf(what, sizeof(what), "debug inlined names: \"%s\" at stop %u: value %u",
                    WOORT_INL_QUERIES[q], (unsigned)stop, (unsigned)at);
                _check_int(what, s_inl_read[stop][q][at], WOORT_INL_VALUE[stop][q][at]);
            }
        }

        for (size_t i = 0; i < 3; ++i)
        {
            static const char* const named[3] = { "t", "c", "nosuch" };

            (void)snprintf(what, sizeof(what), "debug inlined names: the frame has a variable named \"%s\" (stop %u)",
                named[i], (unsigned)stop);
            _check_int(what, s_inl_named_got[stop][i] ? 1 : 0, WOORT_INL_NAMED[stop][i] ? 1 : 0);
        }
    }

    /* 同一个函数内联两次：两个变量同名，一并报出来，各是各的值 */
    static const size_t twice_queries[2] = { INL_Q_C, INL_Q_LEAF_C };

    for (size_t stop = INL_S_SECOND_LEAF; stop <= INL_S_TWICE && stop < s_inl_stops; ++stop)
    {
        for (size_t i = 0; i < 2; ++i)
        {
            const size_t q = twice_queries[i];
            const long long first = s_inl_read[stop][q][0];
            const long long second = s_inl_read[stop][q][1];
            char what[96];

            (void)snprintf(what, sizeof(what),
                "debug inlined names: \"%s\" at stop %u: the two inlined copies read 3 and 6",
                WOORT_INL_QUERIES[q], (unsigned)stop);
            _check_int(what, (first == 3 && second == 6) || (first == 6 && second == 3) ? 1 : 0, 1);
        }
    }
}

/*
 * main() { acc = 0; i = 0; k = 7; while (i < 3) { acc += i; ++i; 陷阱 } 陷阱; return [acc, i, k]; }
 * 陷阱从 0 数起：循环里三次，循环之后一次。程序存成二进制再读回来运行：位置表跟着存档走，
 * 停点上读到的值相同。
 */
static const char* const WOORT_TRIP_NAMES[3] = { "acc", "i", "k" };

static const long long WOORT_TRIP_EXPECTED[4][3] = {
    /* acc  i  k */
    {   0,  1, 7 },  /* 0 */
    {   1,  2, 7 },  /* 1 */
    {   3,  3, 7 },  /* 2 */
    {   3,  3, 7 },  /* 3 */
};

static const bool WOORT_TRIP_READABLE[4][3] = {
    { 1, 1, 1 }, { 1, 1, 1 }, { 1, 1, 1 }, { 1, 1, 1 },
};

static const LocCase WOORT_LOC_TRIP = { WOORT_TRIP_NAMES, 3, 4, &WOORT_TRIP_EXPECTED[0][0], &WOORT_TRIP_READABLE[0][0] };

static void _build_trip(woort_IRv2Compiler* c)
{
    _loc_reset(&WOORT_LOC_TRIP);

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    woort_IRv2Variable* const vacc = _variable(main, "acc");
    woort_IRv2Variable* const vi = _variable(main, "i");
    woort_IRv2Variable* const vk = _variable(main, "k");

    _store(e, vacc, _int(c, 0));
    _store(e, vi, _int(c, 0));
    _store(e, vk, _int(c, 7));

    woort_IRv2Block* const loop = _block(main);
    woort_IRv2Block* const body = _block(main);
    woort_IRv2Block* const exit_block = _block(main);

    (void)woort_IRv2_br(e, loop, NULL, 0);
    (void)woort_IRv2_cond_br(loop, _less(loop, _load(loop, vi), _int(c, 3)), body, NULL, 0, exit_block, NULL, 0);

    _store(body, vacc, _add2(body, _load(body, vacc), _load(body, vi)));
    _store(body, vi, _add2(body, _load(body, vi), _int(c, 1)));
    (void)woort_IRv2_debug_trap(body);                                         /* 0、1、2 */
    (void)woort_IRv2_br(body, loop, NULL, 0);

    (void)woort_IRv2_debug_trap(exit_block);                                   /* 3 */

    const woort_IRv2Value* const results[3] = {
        _load(exit_block, vacc), _load(exit_block, vi), _load(exit_block, vk)
    };
    (void)woort_IRv2_ret(exit_block, woort_IRv2_mk_vec(exit_block, results, 3));
}

/* 两个 CodeEnv 里每个函数的位置表逐条相同（函数按边界表的下标对应） */
static void _check_trip_tables(const woort_CodeEnv* original, const woort_CodeEnv* restored)
{
    if (_woort_vector_size(&restored->m_function_boundaries) !=
        _woort_vector_size(&original->m_function_boundaries))
    {
        _fail("debug locations(round trip): the restored CodeEnv has %u functions, the original has %u",
            (unsigned)_woort_vector_size(&restored->m_function_boundaries),
            (unsigned)_woort_vector_size(&original->m_function_boundaries));
        return;
    }

    for (size_t i = 0; i < _woort_vector_size(&original->m_function_boundaries); ++i)
    {
        const woort_FunctionBoundary_t* const before =
            (const woort_FunctionBoundary_t*)_woort_vector_at(&original->m_function_boundaries, i);
        const woort_FunctionBoundary_t* const after =
            (const woort_FunctionBoundary_t*)_woort_vector_at(&restored->m_function_boundaries, i);

        if (before->m_name == NULL || after->m_name == NULL || strcmp(before->m_name, after->m_name) != 0)
        {
            _fail("debug locations(round trip): function %u is \"%s\" before and \"%s\" after", (unsigned)i,
                before->m_name != NULL ? before->m_name : "?", after->m_name != NULL ? after->m_name : "?");
            continue;
        }

        /* OPTIONAL */ const woort_Vector_t* old_table = NULL;
        /* OPTIONAL */ const woort_Vector_t* new_table = NULL;

        const bool old_found = _woort_CodeEnv_find_local_vars_by_boundary(original, before, &old_table);
        const bool new_found = _woort_CodeEnv_find_local_vars_by_boundary(restored, after, &new_table);

        if (!old_found || !new_found || _woort_vector_size(old_table) != _woort_vector_size(new_table))
        {
            _fail("debug locations(round trip): \"%s\" has %u ranges before and %u after", before->m_name,
                old_found ? (unsigned)_woort_vector_size(old_table) : 0u,
                new_found ? (unsigned)_woort_vector_size(new_table) : 0u);
            continue;
        }

        for (size_t j = 0; j < _woort_vector_size(old_table); ++j)
        {
            const woort_VarLocation_t* const a = (const woort_VarLocation_t*)_woort_vector_at(old_table, j);
            const woort_VarLocation_t* const b = (const woort_VarLocation_t*)_woort_vector_at(new_table, j);

            if (strcmp(a->m_name, b->m_name) != 0 || a->m_begin != b->m_begin || a->m_end != b->m_end ||
                a->m_is_constant != b->m_is_constant || a->m_stack_offset != b->m_stack_offset ||
                a->m_const_index != b->m_const_index)
            {
                _fail("debug locations(round trip): \"%s\" range %u is \"%s\" [%u, %u) %s %d before and "
                    "\"%s\" [%u, %u) %s %d after",
                    before->m_name, (unsigned)j, a->m_name, a->m_begin, a->m_end,
                    a->m_is_constant ? "const" : "[SB", a->m_is_constant ? (int)a->m_const_index : (int)a->m_stack_offset,
                    b->m_name, b->m_begin, b->m_end,
                    b->m_is_constant ? "const" : "[SB", b->m_is_constant ? (int)b->m_const_index : (int)b->m_stack_offset);
            }
        }
    }
}

/* finish 之后：存成二进制再读回来，核对两个 CodeEnv 的位置表，运行读回来的那个 */
WOORT_NODISCARD static woort_CodeEnv* _roundtrip(woort_CodeEnv* cenv)
{
    void* buffer = NULL;
    size_t length = 0;
    woort_CodeEnv* restored = NULL;

    if (!woort_CodeEnv_save_binary(cenv, &buffer, &length))
    {
        _fail("debug locations(round trip): save_binary failed");
    }
    else
    {
        woort_VFile* file = NULL;

        if (!woort_vfile_open_reader(buffer, length, &file))
            _fail("debug locations(round trip): woort_vfile_open_reader failed");
        else
        {
            const woort_CodeEnv_RestoreResult result = woort_CodeEnv_restore_binary(file, &restored);

            if (result != WOORT_CODEENV_RESTORE_OK)
            {
                _fail("debug locations(round trip): restore_binary failed: %d", (int)result);
                restored = NULL;
            }

            woort_vfile_close(file);
        }

        /* 负例：截断与旧版本存档必须被拒绝 */
        if (length > 1)
        {
            woort_VFile* trunc_file = NULL;
            woort_CodeEnv* bad = NULL;
            if (woort_vfile_open_reader(buffer, length - 1, &trunc_file))
            {
                const woort_CodeEnv_RestoreResult r = woort_CodeEnv_restore_binary(trunc_file, &bad);
                _check_int("debug locations(round trip): truncated binary fails",
                    (long long)r, (long long)WOORT_CODEENV_RESTORE_FAIL_TRUNCATED_DATA);
                if (bad != NULL)
                    woort_CodeEnv_drop(bad);
                woort_vfile_close(trunc_file);
            }
        }

        if (length >= 8)
        {
            uint8_t* const patched = (uint8_t*)malloc(length);
            if (patched != NULL)
            {
                memcpy(patched, buffer, length);
                /* header +4..+7 是 little-endian 的 u32 version：把 v10 改回 v9 */
                patched[4] = 9;
                patched[5] = 0;
                patched[6] = 0;
                patched[7] = 0;

                woort_VFile* v9_file = NULL;
                woort_CodeEnv* bad = NULL;
                if (woort_vfile_open_reader(patched, length, &v9_file))
                {
                    const woort_CodeEnv_RestoreResult r = woort_CodeEnv_restore_binary(v9_file, &bad);
                    _check_int("debug locations(round trip): v9 binary rejected",
                        (long long)r, (long long)WOORT_CODEENV_RESTORE_FAIL_VERSION_DOESNT_MATCH);
                    if (bad != NULL)
                        woort_CodeEnv_drop(bad);
                    woort_vfile_close(v9_file);
                }

                patched[0] = 'X';
                woort_VFile* magic_file = NULL;
                bad = NULL;
                if (woort_vfile_open_reader(patched, length, &magic_file))
                {
                    const woort_CodeEnv_RestoreResult r = woort_CodeEnv_restore_binary(magic_file, &bad);
                    _check_int("debug locations(round trip): bad magic rejected",
                        (long long)r, (long long)WOORT_CODEENV_RESTORE_FAIL_MAGIC_DOESNT_MATCH);
                    if (bad != NULL)
                        woort_CodeEnv_drop(bad);
                    woort_vfile_close(magic_file);
                }

                free(patched);
            }
        }
    }

    woort_free(buffer);

    /* 没有读回来就照旧运行原来的：失败已经记下了 */
    if (restored == NULL)
        return cenv;

    _check_trip_tables(cenv, restored);

    woort_CodeEnv_drop(cenv);
    return restored;
}

static void _check_trip_locations(woort_CodeEnv* cenv)
{
    (void)cenv;

    _check_loc_values();
}

/* ---------- 命令行的 p ---------- */

/*
 * 命令行的 p：读得到的变量各打一行，带着它在哪里（栈槽里，或者常量池里），值照打印装箱值的写法；
 * 读不到的回答是被优化掉了，不是这个函数的变量回答没有这个名字。
 *
 * func main(): a = add(4, 4)（= 8）；n = add(4, 5)（= 9）；ten = add(5, 5)（= 10）；r = quarter()（= 2.5）；
 *              flag = yes()（= true）；pair = [a, flag]（= [8, true]）；k = 7；half = 0.5；yes = true；
 *              msg = "hello"；dead = add(a, 100)（之后没有人读）；
 *              陷阱；return [a, n, ten, int(r), int(flag), k, int(half), int(yes), msg[0], int(pair[0])]
 * 栈上的值都来自原生调用或向量构造：折不成常量，也不会被挪到使用它的地方去。
 * 陷阱上 a、n、ten、r、flag、pair 在栈槽里，k、half、yes、msg 在常量池里，dead 哪里都不在。
 */
static const char* const WOORT_PRINT_COMMANDS =
    "p a\n"
    "p n\n"
    "p ten\n"
    "p r\n"
    "p flag\n"
    "p pair\n"
    "p k\n"
    "p half\n"
    "p yes\n"
    "p msg\n"
    "p dead\n"
    "p nosuch\n"
    "c\n";

static const long long WOORT_EXPECTED_PRINT[10] = { 8, 9, 10, 2, 1, 7, 0, 1, 'h', 8 };

static char s_print_output[8192];
static bool s_print_done;   /* 这一遍运行里已经驱动过命令行 */

/*
 * 把标准输入接到命令脚本、标准输出接到临时文件，驱动一次命令行会话。
 * 返回会话的结束行为，会话输出读进 g_print_output；重定向失败时返回 false。
 */
WOORT_NODISCARD static bool _run_session(
    woort_WAIPO_Debugger* debugger,
    woort_VMRuntime* vm,
    woort_WAIPO_TrapEndBehavior* out_behavior)
{
    FILE* const input = tmpfile();
    FILE* const capture = tmpfile();
    if (input == NULL || capture == NULL)
    {
        if (input != NULL)
            (void)fclose(input);
        if (capture != NULL)
            (void)fclose(capture);
        return false;
    }

    bool ok = fputs(WOORT_PRINT_COMMANDS, input) != EOF && fseek(input, 0, SEEK_SET) == 0;

    /* 重定向期间不得向 stdout 打印，否则会混入会话输出 */
    (void)fflush(stdout);
    const int saved_stdin = ok ? SESSION_DUP(0) : -1;
    const int saved_stdout = saved_stdin >= 0 ? SESSION_DUP(1) : -1;
    /* dup2 成功时返回新描述符（这里是 0 与 1），只有 Windows 的 _dup2 才返回 0 */
    ok = saved_stdout >= 0
        && SESSION_DUP2(SESSION_FILENO(input), 0) >= 0
        && SESSION_DUP2(SESSION_FILENO(capture), 1) >= 0;

    *out_behavior = WOORT_WAIPO_TRAP_CONTINUE;
    if (ok)
        *out_behavior = _woort_WAIPO_Debugger_process_cmdline(debugger, vm);

    (void)fflush(stdout);
    if (saved_stdout >= 0)
    {
        (void)SESSION_DUP2(saved_stdout, 1);
        (void)SESSION_CLOSE(saved_stdout);
    }
    if (saved_stdin >= 0)
    {
        (void)SESSION_DUP2(saved_stdin, 0);
        (void)SESSION_CLOSE(saved_stdin);
    }

    s_print_output[0] = '\0';
    if (ok && fseek(capture, 0, SEEK_SET) == 0)
    {
        /* 去掉可能随文本模式写入的回车 */
        char raw[sizeof(s_print_output)];
        const size_t len = fread(raw, 1, sizeof(raw) - 1, capture);
        size_t kept = 0;
        for (size_t i = 0; i < len; ++i)
        {
            if (raw[i] != '\r')
                s_print_output[kept++] = raw[i];
        }
        s_print_output[kept] = '\0';
    }
    else
    {
        ok = false;
    }

    (void)fclose(input);
    (void)fclose(capture);
    return ok;
}

/* 原生函数：两个参数之和 */
static woort_api _add_native(void)
{
    return woort_ret_int(woort_int(0) + woort_int(1));
}

/* 原生函数：返回 2.5 */
static woort_api _quarter_native(void)
{
    return woort_ret_real(2.5);
}

/* 原生函数：返回 true */
static woort_api _yes_native(void)
{
    return woort_ret_bool(true);
}

WOORT_NODISCARD static woort_WAIPO_TrapEndBehavior _print_trap(woort_WAIPO_Debugger* debugger, woort_VMRuntime* vm)
{
    if (s_print_done)
        return WOORT_WAIPO_TRAP_CONTINUE;

    s_print_done = true;

    woort_WAIPO_TrapEndBehavior behavior = WOORT_WAIPO_TRAP_CONTINUE;
    if (!_run_session(debugger, vm, &behavior))
        _fail("debug print: cannot drive the command line");

    return behavior;
}

static void _build_print(woort_IRv2Compiler* c)
{
    s_print_done = false;

    woort_IRv2Native* const add = woort_IRv2_native(c, &_add_native, &WOORT_TYPE_INT, NULL, NULL);
    woort_IRv2Native* const quarter = woort_IRv2_native(c, &_quarter_native, &WOORT_TYPE_REAL, NULL, NULL);
    woort_IRv2Native* const yes = woort_IRv2_native(c, &_yes_native, &WOORT_TYPE_BOOL, NULL, NULL);
    _NOT_NULL(add);
    _NOT_NULL(quarter);
    _NOT_NULL(yes);

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (e == NULL || add == NULL || quarter == NULL || yes == NULL)
        return;

    woort_IRv2Variable* const va = _variable(main, "a");
    woort_IRv2Variable* const vn = _variable(main, "n");
    woort_IRv2Variable* const vten = _variable(main, "ten");
    woort_IRv2Variable* const vr = woort_IRv2_variable(main, WOORT_IRv2_TYPE_REAL, "r");
    woort_IRv2Variable* const vflag = woort_IRv2_variable(main, WOORT_IRv2_TYPE_BOOL, "flag");
    woort_IRv2Variable* const vpair = woort_IRv2_variable(main, WOORT_IRv2_TYPE_VEC, "pair");
    woort_IRv2Variable* const vk = _variable(main, "k");
    woort_IRv2Variable* const vhalf = woort_IRv2_variable(main, WOORT_IRv2_TYPE_REAL, "half");
    woort_IRv2Variable* const vyes = woort_IRv2_variable(main, WOORT_IRv2_TYPE_BOOL, "yes");
    woort_IRv2Variable* const vmsg = woort_IRv2_variable(main, WOORT_IRv2_TYPE_STRING, "msg");
    woort_IRv2Variable* const vdead = _variable(main, "dead");
    _NOT_NULL(vr);
    _NOT_NULL(vflag);
    _NOT_NULL(vpair);
    _NOT_NULL(vhalf);
    _NOT_NULL(vyes);
    _NOT_NULL(vmsg);

    const woort_IRv2Value* const four = _int(c, 4);
    const woort_IRv2Value* const five = _int(c, 5);
    const woort_IRv2Value* const hundred = _int(c, 100);

    const woort_IRv2Value* const sum44[2] = { four, four };
    const woort_IRv2Value* const sum45[2] = { four, five };
    const woort_IRv2Value* const sum55[2] = { five, five };

    _store(e, va, _call_native(e, add, sum44, 2));
    _store(e, vn, _call_native(e, add, sum45, 2));
    _store(e, vten, _call_native(e, add, sum55, 2));
    _store(e, vr, _call_native(e, quarter, NULL, 0));
    _store(e, vflag, _call_native(e, yes, NULL, 0));

    const woort_IRv2Value* const pair_elems[2] = { _load(e, va), _load(e, vflag) };
    _store(e, vpair, woort_IRv2_mk_vec(e, pair_elems, 2));

    _store(e, vk, _int(c, 7));
    _store(e, vhalf, _real(c, 0.5));
    _store(e, vyes, _bool(c, true));
    _store(e, vmsg, woort_IRv2_const_string(c, "hello", 5));

    const woort_IRv2Value* const sum_a100[2] = { _load(e, va), hundred };
    _store(e, vdead, _call_native(e, add, sum_a100, 2));

    (void)woort_IRv2_debug_trap(e);

    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* const results[10] = {
        _load(e, va), _load(e, vn), _load(e, vten), _to_int(e, _load(e, vr)), _to_int(e, _load(e, vflag)),
        _load(e, vk), _to_int(e, _load(e, vhalf)), _to_int(e, _load(e, vyes)),
        woort_IRv2_index_string(e, _load(e, vmsg), zero),
        woort_IRv2_index_vec(e, _load(e, vpair), zero, WOORT_IRv2_TYPE_INT),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 10));
}

/*
 * 会话输出里接下去一行是不是 "[local]  <name>@[SB±d] = <value>"（栈上的偏移由代码决定，不核对）
 * 或者 "[const]  <name> = <value>"。给出 expected 时核对精确输出，否则核对值非空且不为 "nil"。
 */
static void _check_printed(
    const char** cursor,
    bool local,
    const char* name,
    /* OPTIONAL */ const char* expected)
{
    char what[80];
    (void)snprintf(what, sizeof(what), "%s%s", local ? "[local]  " : "[const]  ", name);
    const char* rest = strstr(*cursor, what);

    if (rest == NULL)
    {
        _fail("debug print: \"%s\" was not printed; output:\n%s", name, s_print_output);
        return;
    }

    rest += strlen(what);

    const char* separator = local ? strstr(rest, "] = ") : rest;
    if (separator == NULL)
    {
        _fail("debug print: \"%s\" is printed without a value; output:\n%s", name, s_print_output);
        return;
    }

    rest = local ? separator + 4 : separator + 3;

    const char* const eol = strchr(rest, '\n');
    const size_t length = eol != NULL ? (size_t)(eol - rest) : strlen(rest);

    if (expected != NULL)
    {
        if (length != strlen(expected) || strncmp(rest, expected, length) != 0)
            _fail("debug print: \"%s\" prints \"%.*s\", expected \"%s\"",
                name, (int)length, rest, expected);
    }
    else if (length == 0 || (length == 3 && strncmp(rest, "nil", 3) == 0))
    {
        _fail("debug print: \"%s\" prints \"%.*s\"", name, (int)length, rest);
    }

    *cursor = eol != NULL ? eol + 1 : rest + length;
}

static void _check_printed_text(const char** cursor, const char* text)
{
    const char* const found = strstr(*cursor, text);

    if (found == NULL)
        _fail("debug print: \"%s\" was not printed; output:\n%s", text, s_print_output);
    else
        *cursor = found + strlen(text);
}

/* 跑之后：命令行的 p 把读得到的都打了出来，另外两个照实回答 */
static void _check_print_output(woort_CodeEnv* cenv)
{
    (void)cenv;

    const char* p = s_print_output;

    _check_printed(&p, true, "a", "8");
    _check_printed(&p, true, "n", NULL);
    _check_printed(&p, true, "ten", NULL);
    _check_printed(&p, true, "r", "2.5");
    _check_printed(&p, true, "flag", NULL);
    _check_printed(&p, true, "pair", "[8, true]");
    _check_printed(&p, false, "k", NULL);
    _check_printed(&p, false, "half", "0.5");
    _check_printed(&p, false, "yes", NULL);
    _check_printed(&p, false, "msg", "\"hello\"");

    /* dead 在这个函数里有名字，只是哪里都没有它的值；nosuch 不是这个函数的变量 */
    _check_printed_text(&p,
        "'dead' has no stored value at this point (not assigned yet, or optimized out).\n");
    _check_printed_text(&p, "No variable named 'nosuch' in current frame.\n");
}

static void _test_debug_locations(void)
{
    if (woort_WAIPO_Debugger_attach(&_loc_trap, &s_loc_debugger)
        != WOORT_DEBUGGER_ATTACH_RESULT_SUCCESS)
    {
        _fail("debug locations: attach: out of memory");
        return;
    }

    _run_both("debug locations", &_build_locations, NULL, &_check_locations, WOORT_EXPECTED_LOCATIONS, 8);

    _run_both("debug locations(deep frame)", &_build_deep, NULL, &_check_deep, WOORT_EXPECTED_DEEP, 1);
    _run_both("debug variables(deep frame)", &_build_deep_debug, NULL, &_check_deep, WOORT_EXPECTED_DEEP, 1);

    /* 尾递归消除：显式打开，两种构建的基线一致 */
    const uint32_t passes = _woort_setting_get_optimize_passes();
    const uint32_t bit = WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_TAIL_RECURSION);

    _woort_setting_set_optimize_passes(passes | bit);

    static const long long expected_tail[1] = { 0 };

    _run_both("debug tail locations", &_build_tail_locations, NULL, &_check_tail_locations, expected_tail, 1);

    WOORT_TAIL_CASE = &WOORT_LOC_TAIL_ENTRY;
    _run_both("debug tail entry", &_build_tail_locations, &_set_tail_breakpoint, &_check_tail_entry,
        expected_tail, 1);
    WOORT_TAIL_CASE = &WOORT_LOC_TAIL;

    _woort_setting_set_optimize_passes(passes);

    static const long long expected_trip[3] = { 3, 3, 7 };

    s_refit = &_roundtrip;
    _run_both("debug locations(round trip)", &_build_trip, NULL, &_check_trip_locations, expected_trip, 3);
    s_refit = NULL;

    woort_VMRuntime_Debugger_detach_and_drain();

    /* 内联进来的函数的变量：名字带着被调方的名字，短名字找得到，与调用方同名的一并报出来；
       同一个函数内联两次时两个变量同名 */
    if (woort_WAIPO_Debugger_attach(&_inl_trap, &s_loc_debugger)
        != WOORT_DEBUGGER_ATTACH_RESULT_SUCCESS)
    {
        _fail("debug inlined names: attach: out of memory");
        return;
    }

    static const long long expected_inlined[2] = { 44, 9 };

    _run_both("debug inlined names", &_build_inlined_names, NULL, &_check_inlined_names, expected_inlined, 2);

    woort_VMRuntime_Debugger_detach_and_drain();

    /* 命令行的 p */
    if (woort_WAIPO_Debugger_attach(&_print_trap, &s_loc_debugger)
        != WOORT_DEBUGGER_ATTACH_RESULT_SUCCESS)
    {
        _fail("debug print: attach: out of memory");
        return;
    }

    _run_both("debug print", &_build_print, NULL, &_check_print_output, WOORT_EXPECTED_PRINT, 10);

    woort_VMRuntime_Debugger_detach_and_drain();
}

/* ========== 7. GC ========== */

/*
 * 回收只扫描 [sp, 栈底)：函数体内 sp 不动，留在寄存器与窗口槽里的闭包要靠这段扫描存活。
 *
 * func box() -> vec，捕获 k：return [k * 2]                        —— 每次调用都分配
 * func mktouch(k: int) -> closure：touch(k)，return mk_closure(box, [k])
 * func use(a, b, c, d: closure) -> int：调用四个闭包，取向量的第 0 个元素相加。
 * native touch(x: int) -> int：x 是 10000 的倍数时回收一轮（等到结束），原样返回 x。
 *
 * 入口（i、total、k、late、keep 是变量）：
 *   i = 0; total = 0;
 *   while (i < 200000) {
 *       total += use(mktouch(i), mk_closure(box, [i + 1]),
 *                    mk_closure(box, [triple(i)]), mk_closure(box, [i - 7]));
 *       ++i;
 *   }
 *   keep = mk_vec([mk_closure(box, [total + k]) for k in 0..32]);  —— 33 个元素，走压栈路径
 *   i = 0;
 *   while (i < 100000) { total += use(同样四个闭包); ++i; }      —— 制造垃圾，keep 只在一个寄存器里
 *   k = 0; late = 0;
 *   while (k < 33) { late += get(0, call_value(get(keep, k))); ++k; }
 *   return [total, late]
 *
 * 两段循环共 30 次触发回收，每次都在 mktouch 里：
 *   - 第一段里四个闭包都是单用途的，直接写进 use 的窗口槽；窗口槽从读序靠后的写起
 *     （d、c、b、a），所以回收发生时 b、c、d 已经在窗口槽里、调用还没发出；
 *   - 第二段里 keep 只存在于 main 的一个寄存器里，它和里面 33 个闭包早已不是新单元，
 *     之后的回收真会清掉它们——寄存器里的值只能靠栈扫描保住。late 读的就是它们。
 * use 里每次调用还分配向量，也会自然触发回收。
 * 每轮四个闭包的和是 12i - 12，N 轮是 6N² - 18N。
 */

/* 建程序时的 GC 轮数；跑完之后要高出至少 20 轮，否则这些闭包并没有真的跨过回收 */
static uint64_t s_gc_cycles_before;

WOORT_NODISCARD static uint64_t _gc_cycles(void)
{
    return _woort_atomic_load_explicit(&g_woort_mem_gc->m_gc_cycle_count, WOORT_ATOMIC_MEMORY_ORDER_ACQUIRE);
}

/* 原生函数 touch：x 是 10000 的倍数时回收一轮（等到这一轮结束），原样返回 x */
static woort_api _touch_native(void)
{
    const woort_Int x = woort_int(0);

    if (x % 10000 == 0)
    {
        /*
         * 触发后 GC 主线程要等本 VM 到检查点才扫描它的栈：在本线程的检查点上应答，
         * 直到这一轮结束。同步触发会与本 VM 互相等待，所以不用。
         */
        const uint64_t before = _gc_cycles();
        _woort_mem_gc_trigger_gc(g_woort_mem_gc, true);

        uint32_t waited = 0;
        while (_gc_cycles() == before && waited < 10000000)
        {
            _woort_VMRuntime_gc_checkpoint(woort_VMRuntime_current());
            _woort_thread_yield();
            ++waited;
        }

        if (_gc_cycles() == before)
            _fail("touch(%lld): GC cycle did not finish", (long long)x);
    }

    return woort_ret_int(x);
}

static void _after_gc(woort_CodeEnv* cenv)
{
    (void)cenv;
    const uint64_t cycles = _gc_cycles() - s_gc_cycles_before;
    if (cycles < 20)
        _fail("only %llu GC cycles during the program", (unsigned long long)cycles);
}

WOORT_NODISCARD static woort_IRv2Function* _make_box(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = woort_IRv2_function(c, "box", NULL, 0, false,
        WOORT_ONE_INT, 1, &WOORT_TYPE_VEC, &entry);
    _NOT_NULL(f);

    if (f != NULL)
    {
        const woort_IRv2Value* const element[1] = {
            _mul2(entry, woort_IRv2_capture(f, 0), _int(c, 2))
        };
        (void)woort_IRv2_ret(entry, woort_IRv2_mk_vec(entry, element, 1));
    }

    return f;
}

/* func use(a, b, c, d: closure) -> int */
WOORT_NODISCARD static woort_IRv2Function* _make_use4(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[4] = {
        WOORT_IRv2_TYPE_CLOSURE, WOORT_IRv2_TYPE_CLOSURE,
        WOORT_IRv2_TYPE_CLOSURE, WOORT_IRv2_TYPE_CLOSURE
    };

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "use", params, 4, WOORT_IRv2_TYPE_INT, &entry);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* sum = NULL;

    for (uint32_t k = 0; k < 4; ++k)
    {
        /* 闭包的结果只在这里使用：留在寄存器里，直接从中读第 0 个元素 */
        const woort_IRv2Value* const vector =
            _call_value(entry, woort_IRv2_param(f, k), WOORT_IRv2_TYPE_VEC, NULL, 0);
        const woort_IRv2Value* const element =
            woort_IRv2_index_vec(entry, vector, zero, WOORT_IRv2_TYPE_INT);

        sum = sum == NULL ? element : _add2(entry, sum, element);
    }

    (void)woort_IRv2_ret(entry, sum);
    return f;
}

/* func mktouch(k: int) -> closure：touch(k)，return mk_closure(box, [k]) */
WOORT_NODISCARD static woort_IRv2Function* _make_mktouch(woort_IRv2Compiler* c, const woort_IRv2Function* box,
    const woort_IRv2Native* touch)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f =
        _function(c, "mktouch", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_CLOSURE, &entry);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const k = woort_IRv2_param(f, 0);
    (void)_call_native(entry, touch, &k, 1);

    const woort_IRv2Value* const capture[1] = { k };
    (void)woort_IRv2_ret(entry, woort_IRv2_mk_closure(entry, box, capture, 1));
    return f;
}

/*
 * total = total + use(mktouch(i), mk_closure(box, [i + 1]),
 *                     mk_closure(box, [triple(i)]), mk_closure(box, [i - 7]))
 */
static void _gc_round(
    woort_IRv2Compiler* c,
    woort_IRv2Block* b,
    const woort_IRv2Function* use,
    const woort_IRv2Function* box,
    const woort_IRv2Function* triple,
    const woort_IRv2Function* mktouch,
    const woort_IRv2Variable* index,
    const woort_IRv2Variable* total)
{
    const woort_IRv2Value* const i = _load(b, index);

    const woort_IRv2Value* const cap1[1] = { _add2(b, i, _int(c, 1)) };
    const woort_IRv2Value* const cap2[1] = { _call1(b, triple, i) };
    const woort_IRv2Value* const cap3[1] = { _add2(b, i, _int(c, -7)) };

    const woort_IRv2Value* const closures[4] = {
        _call1(b, mktouch, i),
        woort_IRv2_mk_closure(b, box, cap1, 1),
        woort_IRv2_mk_closure(b, box, cap2, 1),
        woort_IRv2_mk_closure(b, box, cap3, 1),
    };

    _store(b, total, _add2(b, _load(b, total), _call(b, use, closures, 4)));
}

/* 垃圾循环：i 从 0 数到 limit，每轮 _gc_round；exit 收到循环之后的块 */
static void _gc_loop(
    woort_IRv2Compiler* c,
    woort_IRv2Function* main,
    woort_IRv2Block* from,
    woort_IRv2Block** exit,
    const woort_IRv2Function* use,
    const woort_IRv2Function* box,
    const woort_IRv2Function* triple,
    const woort_IRv2Function* mktouch,
    const woort_IRv2Variable* index,
    const woort_IRv2Variable* total,
    const woort_IRv2Value* limit)
{
    woort_IRv2Block* const loop = _block(main);
    woort_IRv2Block* const body = _block(main);

    *exit = _block(main);

    _store(from, index, _int(c, 0));
    (void)woort_IRv2_br(from, loop, NULL, 0);
    (void)woort_IRv2_cond_br(loop, _less(loop, _load(loop, index), limit), body, NULL, 0, *exit, NULL, 0);

    _gc_round(c, body, use, box, triple, mktouch, index, total);
    _store(body, index, _add2(body, _load(body, index), _int(c, 1)));
    (void)woort_IRv2_br(body, loop, NULL, 0);
}

static void _build_gc(woort_IRv2Compiler* c)
{
    /* func triple(x: int) -> int { return x * 3; } */
    woort_IRv2Block* triple_entry = NULL;
    woort_IRv2Function* const triple =
        _function(c, "triple", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &triple_entry);
    woort_IRv2Function* const box = _make_box(c);
    woort_IRv2Function* const use = _make_use4(c);
    if (triple == NULL || box == NULL || use == NULL)
        return;

    s_gc_cycles_before = _gc_cycles();

    if (triple_entry != NULL)
        (void)woort_IRv2_ret(triple_entry,
            _mul2(triple_entry, woort_IRv2_param(triple, 0), _int(c, 3)));

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (e == NULL)
        return;

    woort_IRv2Variable* const index = _variable(main, "i");
    woort_IRv2Variable* const total = _variable(main, "total");
    woort_IRv2Variable* const k = _variable(main, "k");
    woort_IRv2Variable* const late = _variable(main, "late");
    woort_IRv2Variable* const keep = woort_IRv2_variable(main, WOORT_IRv2_TYPE_VEC, "keep");
    _NOT_NULL(keep);

    woort_IRv2Native* const touch = woort_IRv2_native(c, &_touch_native, &WOORT_TYPE_INT, NULL, NULL);
    _NOT_NULL(touch);

    woort_IRv2Function* const mktouch = _make_mktouch(c, box, touch);
    if (mktouch == NULL)
        return;

    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* const one = _int(c, 1);

    _store(e, total, zero);

    /* 第一段：回收发生在三个闭包已经写进 use 的窗口槽、调用还没发出的时候 */
    woort_IRv2Block* exit1 = NULL;
    _gc_loop(c, main, e, &exit1, use, box, triple, mktouch, index, total, _int(c, 200000));

    /* 第二段：33 个闭包装进一个向量（超过窗口，走压栈路径），之后只由一个寄存器引用着 */
    const woort_IRv2Value* kept[33];
    for (uint32_t n = 0; n < 33; ++n)
    {
        const woort_IRv2Value* const capture[1] = {
            _add2(exit1, _load(exit1, total), _int(c, (woort_Int)n))
        };
        kept[n] = woort_IRv2_mk_closure(exit1, box, capture, 1);
    }
    _store(exit1, keep, woort_IRv2_mk_vec(exit1, kept, 33));

    woort_IRv2Block* exit2 = NULL;
    _gc_loop(c, main, exit1, &exit2, use, box, triple, mktouch, index, total, _int(c, 100000));

    /* 第三段：keep 里的闭包都要还在，捕获的仍是第二段开始时的 total */
    _store(exit2, k, zero);
    _store(exit2, late, zero);

    woort_IRv2Block* const loop = _block(main);
    woort_IRv2Block* const body = _block(main);
    woort_IRv2Block* const exit = _block(main);

    (void)woort_IRv2_br(exit2, loop, NULL, 0);
    (void)woort_IRv2_cond_br(loop, _less(loop, _load(loop, k), _int(c, 33)), body, NULL, 0, exit, NULL, 0);

    const woort_IRv2Value* const closure =
        woort_IRv2_index_vec(body, _load(body, keep), _load(body, k), WOORT_IRv2_TYPE_CLOSURE);
    const woort_IRv2Value* const vector =
        _call_value(body, closure, WOORT_IRv2_TYPE_VEC, NULL, 0);

    _store(body, late, _add2(body, _load(body, late),
        woort_IRv2_index_vec(body, vector, zero, WOORT_IRv2_TYPE_INT)));
    _store(body, k, _add2(body, _load(body, k), one));
    (void)woort_IRv2_br(body, loop, NULL, 0);

    const woort_IRv2Value* const results[2] = { _load(exit, total), _load(exit, late) };
    (void)woort_IRv2_ret(exit, woort_IRv2_mk_vec(exit, results, 2));
}

/* 6 * 200000² - 18 * 200000 = 239996400000；再加 6 * 100000² - 18 * 100000；
 * late = Σ 2 * (239996400000 + k), k < 33 */
static const long long WOORT_EXPECTED_GC[2] = { 299994600000LL, 15839762401056LL };

/* ========== 8. 深层递归 ========== */

/*
 * VM 的栈初始只有 32 格，靠倍增加长：每帧都带着窗口与寄存器，加长时整段栈要搬到新内存里。
 *
 * func rec(n, a, b) -> int：n == 0 时返回 a * P + b，否则 rec(n - 1, b, (a + b) % P) + n
 * func is_even(n) / is_odd(n) -> int：互相直接递归，n == 0 时分别返回 1、0
 * func wide(n) -> int：n == 0 时返回 0，否则 use(mk_closure(box, [n]), mk_closure(box, [n + 1]),
 *      mk_closure(box, [triple(n)]), mk_closure(box, [n - 7])) + wide(n - 1)      —— 每层都往窗口槽里建闭包
 * func pushed(n) -> int：n == 0 时返回 0，否则 get(mk_vec([n .. n + 39]), n % 40) + pushed(n - 1)
 *      —— 40 个元素走压栈路径：函数体里带栈检查的压栈与弹出，在越来越深的帧上做
 *
 * 入口：return [rec(2000, 1, 1), is_even(3001), is_odd(3000), wide(3000),
 *                7 + is_even(3000), pushed(500)]       —— 3000 层 wide 大约要用 10 万格栈
 * 期望值由 _rec_reference / _pushed_reference 按同样的式子算出来。
 */

/* func rec(n: int, a: int, b: int) -> int */
WOORT_NODISCARD static woort_IRv2Function* _make_rec(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[3] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT };

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "rec", params, 3, WOORT_IRv2_TYPE_INT, &entry);
    if (f == NULL)
        return NULL;

    woort_IRv2Block* const base = _block(f);
    woort_IRv2Block* const step = _block(f);

    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const a = woort_IRv2_param(f, 1);
    const woort_IRv2Value* const b = woort_IRv2_param(f, 2);

    (void)woort_IRv2_cond_br(entry, woort_IRv2_cmp(entry, WOORT_IRv2_PRED_EQ, n, _int(c, 0)),
        base, NULL, 0, step, NULL, 0);

    (void)woort_IRv2_ret(base, _add2(base,
        _mul2(base, a, _int(c, 1000003)), b));

    const woort_IRv2Value* const next[3] = {
        _sub2(step, n, _int(c, 1)),
        b,
        woort_IRv2_mod(step, _add2(step, a, b), _int(c, 1000003)),
    };
    (void)woort_IRv2_ret(step, _add2(step, _call(step, f, next, 3), n));
    return f;
}

/* func is_even(n: int) -> int { return n == 0 ? 1 : is_odd(n - 1); }，is_odd 反之 */
WOORT_NODISCARD static woort_IRv2Function* _make_parity(woort_IRv2Compiler* c, const char* name, bool even,
    const woort_IRv2Function* other)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, name, WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &entry);
    if (f == NULL)
        return NULL;

    woort_IRv2Block* const base = _block(f);
    woort_IRv2Block* const step = _block(f);

    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    (void)woort_IRv2_cond_br(entry, woort_IRv2_cmp(entry, WOORT_IRv2_PRED_EQ, n, _int(c, 0)),
        base, NULL, 0, step, NULL, 0);

    (void)woort_IRv2_ret(base, _int(c, even ? 1 : 0));

    const woort_IRv2Value* const next[1] = { _sub2(step, n, _int(c, 1)) };
    (void)woort_IRv2_ret(step, _call(step, other, next, 1));
    return f;
}

/*
 * func wide(n: int) -> int：n == 0 返回 0，否则 gc 用例那一轮的四个闭包的和加 wide(n - 1)。
 * use、box、triple 复用 gc 用例的。
 */
WOORT_NODISCARD static woort_IRv2Function* _make_wide(
    woort_IRv2Compiler* c, const woort_IRv2Function* use, const woort_IRv2Function* box,
    const woort_IRv2Function* triple)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "wide", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &entry);
    if (f == NULL)
        return NULL;

    woort_IRv2Block* const base = _block(f);
    woort_IRv2Block* const step = _block(f);

    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    (void)woort_IRv2_cond_br(entry, woort_IRv2_cmp(entry, WOORT_IRv2_PRED_EQ, n, _int(c, 0)),
        base, NULL, 0, step, NULL, 0);

    (void)woort_IRv2_ret(base, _int(c, 0));

    const woort_IRv2Value* const cap0[1] = { n };
    const woort_IRv2Value* const cap1[1] = { _add2(step, n, _int(c, 1)) };
    const woort_IRv2Value* const cap2[1] = { _call1(step, triple, n) };
    const woort_IRv2Value* const cap3[1] = { _add2(step, n, _int(c, -7)) };

    const woort_IRv2Value* const closures[4] = {
        woort_IRv2_mk_closure(step, box, cap0, 1),
        woort_IRv2_mk_closure(step, box, cap1, 1),
        woort_IRv2_mk_closure(step, box, cap2, 1),
        woort_IRv2_mk_closure(step, box, cap3, 1),
    };

    const woort_IRv2Value* const next[1] = { _sub2(step, n, _int(c, 1)) };
    (void)woort_IRv2_ret(step, _add2(step,
        _call(step, use, closures, 4), _call(step, f, next, 1)));
    return f;
}

/* func pushed(n: int) -> int：n == 0 返回 0，否则 get(mk_vec([n .. n + 39]), n % 40) + pushed(n - 1) */
WOORT_NODISCARD static woort_IRv2Function* _make_pushed(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "pushed", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &entry);
    if (f == NULL)
        return NULL;

    woort_IRv2Block* const base = _block(f);
    woort_IRv2Block* const step = _block(f);

    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    (void)woort_IRv2_cond_br(entry, woort_IRv2_cmp(entry, WOORT_IRv2_PRED_EQ, n, _int(c, 0)),
        base, NULL, 0, step, NULL, 0);

    (void)woort_IRv2_ret(base, _int(c, 0));

    const woort_IRv2Value* elements[40];
    for (uint32_t k = 0; k < 40; ++k)
        elements[k] = _add2(step, n, _int(c, (woort_Int)k));

    const woort_IRv2Value* const element =
        woort_IRv2_index_vec(step, woort_IRv2_mk_vec(step, elements, 40),
            woort_IRv2_mod(step, n, _int(c, 40)), WOORT_IRv2_TYPE_INT);

    const woort_IRv2Value* const next[1] = { _sub2(step, n, _int(c, 1)) };
    (void)woort_IRv2_ret(step, _add2(step, element, _call(step, f, next, 1)));
    return f;
}

/* rec 的期望值：与 IRv2 里相同的式子 */
WOORT_NODISCARD static long long _rec_reference(int n, long long a, long long b)
{
    if (n == 0)
        return a * 1000003 + b;

    return _rec_reference(n - 1, b, (a + b) % 1000003) + n;
}

/* pushed 的期望值：Σ (i + i % 40)，i = 1 .. n */
WOORT_NODISCARD static long long _pushed_reference(int n)
{
    long long sum = 0;
    for (int i = 1; i <= n; ++i)
        sum += i + i % 40;

    return sum;
}

/* rec(2000, 1, 1)、0、0、6 * 3000² - 6 * 3000、7 + 1、Σ (i + i % 40)；
 * 第 0、5 个在 _build_recursion 里按式子算出 */
static long long s_expected_recursion[6] = { 0, 0, 0, 53982000, 8, 0 };

static void _build_recursion(woort_IRv2Compiler* c)
{
    s_expected_recursion[0] = _rec_reference(2000, 1, 1);
    s_expected_recursion[5] = _pushed_reference(500);

    woort_IRv2Function* const rec = _make_rec(c);
    woort_IRv2Function* const box = _make_box(c);
    woort_IRv2Function* const use = _make_use4(c);

    /* func triple(x: int) -> int { return x * 3; } */
    woort_IRv2Block* triple_entry = NULL;
    woort_IRv2Function* const triple =
        _function(c, "triple", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &triple_entry);
    if (triple_entry != NULL)
        (void)woort_IRv2_ret(triple_entry, _mul2(triple_entry, woort_IRv2_param(triple, 0), _int(c, 3)));

    woort_IRv2Function* const wide = _make_wide(c, use, box, triple);
    woort_IRv2Function* const pushed = _make_pushed(c);
    if (rec == NULL || wide == NULL || pushed == NULL)
        return;

    /* 互相递归：先建 is_even，它的分支里调用还没建的 is_odd 不行，所以先建一个只有入口块的 is_odd */
    woort_IRv2Block* odd_entry = NULL;
    woort_IRv2Function* const odd = _function(c, "is_odd", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &odd_entry);
    woort_IRv2Function* const even = _make_parity(c, "is_even", true, odd);
    if (even == NULL)
        return;

    woort_IRv2Block* const odd_base = _block(odd);
    woort_IRv2Block* const odd_step = _block(odd);

    const woort_IRv2Value* const odd_n = woort_IRv2_param(odd, 0);
    (void)woort_IRv2_cond_br(odd_entry, woort_IRv2_cmp(odd_entry, WOORT_IRv2_PRED_EQ, odd_n, _int(c, 0)),
        odd_base, NULL, 0, odd_step, NULL, 0);

    (void)woort_IRv2_ret(odd_base, _int(c, 0));

    const woort_IRv2Value* const odd_next[1] = { _sub2(odd_step, odd_n, _int(c, 1)) };
    (void)woort_IRv2_ret(odd_step, _call(odd_step, even, odd_next, 1));

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const start[3] = { _int(c, 2000), _int(c, 1), _int(c, 1) };
    const woort_IRv2Value* const n3001[1] = { _int(c, 3001) };
    const woort_IRv2Value* const n3000[1] = { _int(c, 3000) };
    const woort_IRv2Value* const n500[1] = { _int(c, 500) };

    const woort_IRv2Value* const results[6] = {
        _call(e, rec, start, 3),
        _call(e, even, n3001, 1),
        _call(e, odd, n3000, 1),
        _call(e, wide, n3000, 1),
        _add2(e, _int(c, 7), _call(e, even, n3000, 1)),
        _call(e, pushed, n500, 1),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 6));
}

/* ========== 9. 不可达块 ========== */

/*
 * finish 只处理可达的块，不可达的块可以留在函数里：前端常在建好合流块之后才发现两个分支
 * 都 return 了。它们没有名次——入口块里的变量读取只能解析一次，不可达块里的读取与写入
 * 都不算数。
 *   func pick(c: int) -> int
 *     entry:  v = 10 + c;  c != 0 ? then : else
 *     then:   return v * 10 + 1        else: return v * 10 + 2
 *     merge:  v = 99; return v         没人跳到这里，带终结指令
 *     dead:   v = v                    没人跳到这里，没有终结指令
 */
static const long long WOORT_EXPECTED_UNREACHABLE[2] = { 111, 102 };

static void _build_unreachable(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const pick = _function(c, "pick", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &entry);
    _NOT_NULL(pick);

    if (pick == NULL)
        return;

    woort_IRv2Variable* const v = _variable(pick, "v");
    _NOT_NULL(v);

    if (v == NULL)
        return;

    /* 入口块里既有写也有读：名次错一次，这里的读取就会被解析两次 */
    _store(entry, v, _add2(entry, _int(c, 10), woort_IRv2_param(pick, 0)));
    const woort_IRv2Value* const base = _mul2(entry, _load(entry, v), _int(c, 10));

    woort_IRv2Block* const then_block = _block(pick);
    woort_IRv2Block* const else_block = _block(pick);
    _NOT_NULL(then_block);
    _NOT_NULL(else_block);

    if (then_block == NULL || else_block == NULL)
        return;

    (void)woort_IRv2_ret(then_block, _add2(then_block, base, _int(c, 1)));
    (void)woort_IRv2_ret(else_block, _add2(else_block, base, _int(c, 2)));

    /* 条件是 BOOL：整数的 c 先转成 BOOL */
    (void)woort_IRv2_cond_br(entry, woort_IRv2_cast(entry, woort_IRv2_param(pick, 0), WOORT_IRv2_TYPE_BOOL),
        then_block, NULL, 0, else_block, NULL, 0);

    /* 两个分支都 return 了，合流块没有人跳 */
    woort_IRv2Block* const merge = _block(pick);
    _NOT_NULL(merge);

    if (merge != NULL)
    {
        _store(merge, v, _int(c, 99));
        (void)woort_IRv2_ret(merge, _load(merge, v));
    }

    /* 没有终结指令的不可达块也是允许的 */
    woort_IRv2Block* const dead = _block(pick);
    _NOT_NULL(dead);

    if (dead != NULL)
        _store(dead, v, _load(dead, v));

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const one[1] = { _int(c, 1) };
    const woort_IRv2Value* const zero[1] = { _int(c, 0) };
    const woort_IRv2Value* const results[2] = {
        _call(e, pick, one, 1),
        _call(e, pick, zero, 1),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

/* ========== 10. INT 与 BOOL 之间的别名 ========== */

/*
 * cast() 把 BOOL 转成 INT 时不产生指令，只换类型：别名带着转换之后的类型，它的根还是原来的类型。
 * 返回值与块参数的实参看的是前者。
 *   func flag(c: int) -> int：return (c < 1) as int     BOOL 的别名当作 INT 返回
 *   func held() -> int：变量里先放一个 BOOL 的别名（true 当整数是 1），在循环里加两次 4
 *                        第一条进入循环头的边上，块参数的实参就是这个别名
 */
static const long long WOORT_EXPECTED_ALIASES[3] = { 1, 0, 9 };

static void _build_aliases(woort_IRv2Compiler* c)
{
    woort_IRv2Block* flag_entry = NULL;
    woort_IRv2Function* const flag =
        _function(c, "flag", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &flag_entry);
    _NOT_NULL(flag);

    if (flag != NULL)
    {
        (void)woort_IRv2_ret(flag_entry,
            _to_int(flag_entry, _less(flag_entry, woort_IRv2_param(flag, 0), _int(c, 1))));
    }

    woort_IRv2Block* held_entry = NULL;
    woort_IRv2Function* const held =
        _function(c, "held", NULL, 0, WOORT_IRv2_TYPE_INT, &held_entry);
    _NOT_NULL(held);

    if (held == NULL)
        return;

    woort_IRv2Variable* const v = _variable(held, "v");
    woort_IRv2Variable* const i = _variable(held, "i");
    _NOT_NULL(v);
    _NOT_NULL(i);

    if (v == NULL || i == NULL)
        return;

    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* const one = _int(c, 1);
    const woort_IRv2Value* const two = _int(c, 2);
    const woort_IRv2Value* const four = _int(c, 4);

    /* v = true as int、i = 0；while (i < 2) { v = v + 4; i = i + 1 } */
    _store(held_entry, v, _to_int(held_entry, woort_IRv2_const_bool(c, true)));
    _store(held_entry, i, zero);

    woort_IRv2Block* const w = _block(held);
    woort_IRv2Block* const body = _block(held);
    woort_IRv2Block* const exit_block = _block(held);
    _NOT_NULL(w);
    _NOT_NULL(body);
    _NOT_NULL(exit_block);

    if (w == NULL || body == NULL || exit_block == NULL)
        return;

    (void)woort_IRv2_br(held_entry, w, NULL, 0);
    (void)woort_IRv2_cond_br(w, _less(w, _load(w, i), two), body, NULL, 0, exit_block, NULL, 0);

    _store(body, v, _add2(body, _load(body, v), four));
    _store(body, i, _add2(body, _load(body, i), one));
    (void)woort_IRv2_br(body, w, NULL, 0);

    (void)woort_IRv2_ret(exit_block, _load(exit_block, v));

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const zero_arg[1] = { zero };
    const woort_IRv2Value* const five_arg[1] = { _int(c, 5) };
    const woort_IRv2Value* const results[3] = {
        _call(e, flag, zero_arg, 1),
        _call(e, flag, five_arg, 1),
        _call(e, held, NULL, 0),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 3));
}

/* ========== 11. 不是比较的条件 ========== */

/*
 * cond_br 的条件多半是一次比较，lowering 把比较融进条件跳转；条件也可以是别的指令的结果，
 * 比如一次调用的返回值或一次 and，同样只在这里用一次。
 *   func decide() -> int：if (truthy()) return 7; else return 1;   truthy() 恒为 true
 *   func both(a: int, b: int) -> int：if (a > 0 && b > 0) return 10; else return 20;
 *   func nonzero(x: int) -> int / func down(n: int) -> int：INT 显式转成 BOOL 的 cast 当条件
 */
static const long long WOORT_EXPECTED_CONDITION[8] = { 7, 10, 20, 1, 0, 1, 15, 0 };

static void _build_condition(woort_IRv2Compiler* c)
{
    woort_IRv2Block* truthy_entry = NULL;
    woort_IRv2Function* const truthy =
        _function(c, "truthy", NULL, 0, WOORT_IRv2_TYPE_BOOL, &truthy_entry);
    _NOT_NULL(truthy);

    if (truthy != NULL)
        (void)woort_IRv2_ret(truthy_entry, woort_IRv2_const_bool(c, true));

    woort_IRv2Block* decide_entry = NULL;
    woort_IRv2Function* const decide =
        _function(c, "decide", NULL, 0, WOORT_IRv2_TYPE_INT, &decide_entry);
    _NOT_NULL(decide);

    if (decide == NULL)
        return;

    woort_IRv2Block* const yes = _block(decide);
    woort_IRv2Block* const no = _block(decide);
    _NOT_NULL(yes);
    _NOT_NULL(no);

    if (yes == NULL || no == NULL)
        return;

    /* The condition is the result of the call, used here and nowhere else. */
    (void)woort_IRv2_cond_br(decide_entry,
        _call(decide_entry, truthy, NULL, 0),
        yes, NULL, 0, no, NULL, 0);
    (void)woort_IRv2_ret(yes, _int(c, 7));
    (void)woort_IRv2_ret(no, _int(c, 1));

    woort_IRv2Block* both_entry = NULL;
    woort_IRv2Function* const both =
        _function(c, "both", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &both_entry);
    _NOT_NULL(both);

    if (both == NULL)
        return;

    woort_IRv2Block* const both_yes = _block(both);
    woort_IRv2Block* const both_no = _block(both);
    _NOT_NULL(both_yes);
    _NOT_NULL(both_no);

    if (both_yes == NULL || both_no == NULL)
        return;

    /* a > 0 && b > 0：and 的结果只作为条件用，两个比较各自还另有用途（喂给 and） */
    const woort_IRv2Value* const zero = _int(c, 0);
    (void)woort_IRv2_cond_br(both_entry,
        woort_IRv2_and(both_entry,
            woort_IRv2_cmp(both_entry, WOORT_IRv2_PRED_GT, woort_IRv2_param(both, 0), zero),
            woort_IRv2_cmp(both_entry, WOORT_IRv2_PRED_GT, woort_IRv2_param(both, 1), zero)),
        both_yes, NULL, 0, both_no, NULL, 0);
    (void)woort_IRv2_ret(both_yes, _int(c, 10));
    (void)woort_IRv2_ret(both_no, _int(c, 20));

    /*
     * 条件只能是 BOOL：INT 要先显式转过去。cast(x, BOOL) 只给 cond_br 用一次时融进跳转：
     * 跳转直接看 x 的寄存器，非零为真，不另外生成布尔值。
     *   func nonzero(x: int) -> int：if (x != 0) return 1; else return 0
     *   func down(n: int) -> int：acc = 0; i = n; while (i != 0) { acc += i; --i } return acc
     *                              —— 循环头里是 cast(i, BOOL)，回边照样旋转
     */
    woort_IRv2Block* nonzero_entry = NULL;
    woort_IRv2Function* const nonzero =
        _function(c, "nonzero", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &nonzero_entry);
    _NOT_NULL(nonzero);

    woort_IRv2Block* down_entry = NULL;
    woort_IRv2Function* const down =
        _function(c, "down", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &down_entry);
    _NOT_NULL(down);

    if (nonzero == NULL || down == NULL)
        return;

    woort_IRv2Block* const nz_yes = _block(nonzero);
    woort_IRv2Block* const nz_no = _block(nonzero);
    _NOT_NULL(nz_yes);
    _NOT_NULL(nz_no);

    woort_IRv2Variable* const acc = _variable(down, "acc");
    woort_IRv2Variable* const i = _variable(down, "i");
    _NOT_NULL(acc);
    _NOT_NULL(i);

    woort_IRv2Block* const head = _block(down);
    woort_IRv2Block* const body = _block(down);
    woort_IRv2Block* const tail = _block(down);
    _NOT_NULL(head);
    _NOT_NULL(body);
    _NOT_NULL(tail);

    if (nz_yes == NULL || nz_no == NULL || acc == NULL || i == NULL ||
        head == NULL || body == NULL || tail == NULL)
        return;

    (void)woort_IRv2_cond_br(nonzero_entry,
        woort_IRv2_cast(nonzero_entry, woort_IRv2_param(nonzero, 0), WOORT_IRv2_TYPE_BOOL),
        nz_yes, NULL, 0, nz_no, NULL, 0);
    (void)woort_IRv2_ret(nz_yes, _int(c, 1));
    (void)woort_IRv2_ret(nz_no, _int(c, 0));

    _store(down_entry, acc, _int(c, 0));
    _store(down_entry, i, woort_IRv2_param(down, 0));
    (void)woort_IRv2_br(down_entry, head, NULL, 0);
    (void)woort_IRv2_cond_br(head, woort_IRv2_cast(head, _load(head, i), WOORT_IRv2_TYPE_BOOL),
        body, NULL, 0, tail, NULL, 0);
    _store(body, acc, _add2(body, _load(body, acc), _load(body, i)));
    _store(body, i, _sub2(body, _load(body, i), _int(c, 1)));
    (void)woort_IRv2_br(body, head, NULL, 0);
    (void)woort_IRv2_ret(tail, _load(tail, acc));

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const positive[2] = { _int(c, 1), _int(c, 1) };
    const woort_IRv2Value* const mixed[2] = { _int(c, 1), _int(c, 0) };
    const woort_IRv2Value* const five[1] = { _int(c, 5) };
    const woort_IRv2Value* const minus_three[1] = { _int(c, -3) };
    const woort_IRv2Value* const results[8] = {
        _call(e, decide, NULL, 0),
        _call(e, both, positive, 2),
        _call(e, both, mixed, 2),
        _call(e, nonzero, five, 1),       /* 1 */
        _call(e, nonzero, &zero, 1),      /* 0 */
        _call(e, nonzero, minus_three, 1), /* 1 */
        _call(e, down, five, 1),          /* 15 */
        _call(e, down, &zero, 1),         /* 0 */
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 8));
}

/* 同一组程序在调试变量模式下再跑一遍：循环头里的 cast 读的是变量 */
static void _build_condition_debug(woort_IRv2Compiler* c)
{
    woort_IRv2_set_debug_variables(c, true);
    _build_condition(c);
}

/* ========== 12. 出 SSA ========== */

/*
 * 变量提升出来的块参数在各条入边上取值。各条边上都是同一个值的参数（合流点两边都没改写的变量）
 * 要去掉；回边上的新值在参数的寄存器不再被读时直接写进这个寄存器，定义可以在尾块之前的块里；
 * 寄存器还要被读的地方一个都不能盖。
 *
 *   keep(n)：显式的块参数。循环头 H(x, k)，回边带着 t = x + 1；x 在块 S 里还要读，S 是循环体
 *            另一条边的目标，所以 t 不能直接写进 x 的寄存器。返回 x * 1000 + t * 7。
 *            n = 0：10077；n = 2：11084（x 是这一轮的参数值，不是 t）。
 *   latch：  循环体与尾块是两个块（for 的 i++ 在尾块里）：x = -x 的新值在循环体里还要用，
 *            也要交给回边。x = 1, pi = 1, i = 2; while (i < 7) { x = -x; pi += x * i; ++i }
 *            pi = -3，x = -1，i = 7。
 *   diamond：菱形的两边各改一个变量，第三个变量不改，合流之后三个都读。
 *            a = 1, b = 100, s = 0; i = 0;
 *            while (i < 6) { if (i % 2 == 0) b = b + i; else a = a * 2; s += a + b; ++i }
 *            a = 8，b = 106，s = 637。
 *   old：    新值算出来之后旧值还要读：i = 0; while (i < 4) { j = i + 1; s += i * 10 + j; i = j }
 *            i = 4，s = 70。
 *   swap：   回边上两个变量互换：a = 1, b = 2; 5 轮 { t = a; a = b + 1; b = t * 2 }   a = 15，b = 14。
 *   nested： 外层变量在两层循环之间改写，也在内层菱形的一边改写；内层循环与菱形的另一边只读。
 *            a = 1, s = 0;
 *            for (i = 0; i < 3; ++i) { a *= 3; for (j = 0; j < 2; ++j) { if (j == 1) a += 1; s += a; } }
 *            a = 40，s = 111。
 *   fk：     fannkuch 的形状（_make_fk）：菱形 done 的 sum := sum' 提前到分支之前，紧跟着的 setmax
 *            再去汇合点时不重发；p、q 是向量，q 是 n + 1 个 0。
 *            fk(4, [0, 4, 3, 1, 2]) = -86，fk(3, [0, 3, 1, 2]) = 114，
 *            fk(5, [0, 2, 5, 4, 3, 1]) = 14，fk(5, [0, 5, 2, 4, 1, 3]) = 654。
 *   alias：  合流点的参数与循环头的参数共用寄存器，分支的另一条路上还要读循环头的参数（_make_alias）：
 *            带着新值进合流点的那条搬运不能提前到分支之前。alias(1, 1) = 503，alias(1, 0) = 3003，alias(0, 0) = 401。
 *   spins：  循环旋转的几种形状（_make_spins）：只有一个块的循环体（回边接到它自己上）、循环体在条件的
 *            假边上、带 continue 的循环、一轮也不转的循环。
 *            spins(4) = 30409，spins(-1) = 30009，spins(2) = 30209，spins(7) = 30709。
 *   two：    多条出边的链首被两条链共用，两个定义都想直接写进同一个寄存器（_make_two）：
 *            two(7, 334, 1) = 7，two(-2, 334, 1) = -2，two(7, 334, 0) = 3。
 *   limread：limit 在循环之前读一次，循环体改掉源变量（_make_limread）：循环旋转只能把循环头里的
 *            读取换到循环尾重读，循环前的读取仍是那一个值。limread() = 2。
 */
WOORT_NODISCARD static woort_IRv2Function* _make_keep(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type one[1] = { WOORT_IRv2_TYPE_INT };
    static const woort_IRv2Type two[2] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT };

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "keep", one, 1, WOORT_IRv2_TYPE_INT, &entry);
    if (f == NULL)
        return NULL;

    woort_IRv2Block* const head = woort_IRv2_block(f, two, 2, NULL);
    woort_IRv2Block* const body = _block(f);
    woort_IRv2Block* const other = _block(f);
    _NOT_NULL(head);
    if (head == NULL || body == NULL || other == NULL)
        return f;

    const woort_IRv2Value* const x = woort_IRv2_block_param(head, 0);
    const woort_IRv2Value* const k = woort_IRv2_block_param(head, 1);
    const woort_IRv2Value* const start[2] = { _int(c, 10), _int(c, 0) };
    (void)woort_IRv2_br(entry, head, start, 2);
    (void)woort_IRv2_br(head, body, NULL, 0);

    const woort_IRv2Value* const t = woort_IRv2_add(body, x, _int(c, 1));
    const woort_IRv2Value* const next_k = woort_IRv2_add(body, k, _int(c, 1));
    const woort_IRv2Value* const next[2] = { t, next_k };
    (void)woort_IRv2_cond_br(body, _less(body, next_k, woort_IRv2_param(f, 0)),
        head, next, 2, other, NULL, 0);

    /* x 是循环头的参数，t 定义在循环体里；这里两个都要读 */
    (void)woort_IRv2_ret(other,
        _add2(other, _mul2(other, x, _int(c, 1000)), _mul2(other, t, _int(c, 7))));

    if (!woort_IRv2_function_export(f, "keep"))
        _fail("export keep: out of memory");

    return f;
}

/*
 * fk(n, p, q)：fannkuch 的形状，q 是 n + 1 个 0。
 *   sign = 1; maxf = 0; sum = 0; k = 0;
 *   for (;;) {
 *     q1 = p[1];
 *     if (q1 != 1) {
 *       for (i = 1; i <= n; ++i) q[i] = p[i];
 *       flips = 0;
 *       for (;;) {
 *         qq = q[q1];
 *         if (qq == 1) { sum += sign * flips; if (flips > maxf) maxf = flips; break; }
 *         q[q1] = q1;
 *         if (q1 >= 4) for (i = 2, j = q1 - 1;;) { swap(q[i], q[j]); ++i; --j; if (i >= j) break; }
 *         q1 = qq; ++flips;
 *       }
 *     }
 *     rotate p[1..n] left by one; sign = -sign; ++k;
 *   } while (k < 4)
 *   return sum * 100 + maxf * 10 + k
 * 菱形 done 的两条边与外层循环头 h0 的出边汇合在 join：sum 在三条入边上是 sum'、sum' 与旧值，是真正的块参数。
 * done 那条 sum := sum' 提前到分支之前发，紧跟着的 setmax 再去 join 时不重发。
 *   fk(4, [0, 4, 3, 1, 2]) = -86      fk(3, [0, 3, 1, 2]) = 114
 *   fk(5, [0, 2, 5, 4, 3, 1]) = 14    fk(5, [0, 5, 2, 4, 1, 3]) = 654
 */
WOORT_NODISCARD static woort_IRv2Function* _make_fk(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[3] = {
        WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_VEC, WOORT_IRv2_TYPE_VEC
    };
    const woort_IRv2Type integer = WOORT_IRv2_TYPE_INT;

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "fk", params, 3, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const p = woort_IRv2_param(f, 1);
    const woort_IRv2Value* const q = woort_IRv2_param(f, 2);
    const woort_IRv2Value* const one = _int(c, 1);
    const woort_IRv2Value* const two = _int(c, 2);
    const woort_IRv2Value* const four = _int(c, 4);

    woort_IRv2Variable* const sign = _variable(f, "sign");
    woort_IRv2Variable* const maxf = _variable(f, "maxf");
    woort_IRv2Variable* const sum = _variable(f, "sum");
    woort_IRv2Variable* const k = _variable(f, "k");
    woort_IRv2Variable* const q1 = _variable(f, "q1");
    woort_IRv2Variable* const i = _variable(f, "i");
    woort_IRv2Variable* const j = _variable(f, "j");
    woort_IRv2Variable* const flips = _variable(f, "flips");
    woort_IRv2Variable* const qq = _variable(f, "qq");
    woort_IRv2Variable* const t = _variable(f, "t");
    woort_IRv2Variable* const rj = _variable(f, "rj");

    woort_IRv2Block* const h0 = _block(f);
    woort_IRv2Block* const pre = _block(f);
    woort_IRv2Block* const h1 = _block(f);
    woort_IRv2Block* const b1 = _block(f);
    woort_IRv2Block* const post1 = _block(f);
    woort_IRv2Block* const h2 = _block(f);
    woort_IRv2Block* const done = _block(f);
    woort_IRv2Block* const setmax = _block(f);
    woort_IRv2Block* const flip = _block(f);
    woort_IRv2Block* const fbody = _block(f);
    woort_IRv2Block* const h3 = _block(f);
    woort_IRv2Block* const post3 = _block(f);
    woort_IRv2Block* const join = _block(f);
    woort_IRv2Block* const rh = _block(f);
    woort_IRv2Block* const rb = _block(f);
    woort_IRv2Block* const rpost = _block(f);
    woort_IRv2Block* const exit_block = _block(f);

    if (sign == NULL || maxf == NULL || sum == NULL || k == NULL || q1 == NULL || i == NULL || j == NULL ||
        flips == NULL || qq == NULL || t == NULL || rj == NULL || h0 == NULL || pre == NULL || h1 == NULL ||
        b1 == NULL || post1 == NULL || h2 == NULL || done == NULL || setmax == NULL || flip == NULL ||
        fbody == NULL || h3 == NULL || post3 == NULL || join == NULL || rh == NULL || rb == NULL ||
        rpost == NULL || exit_block == NULL)
    {
        return f;
    }

    _store(e, sign, one);
    _store(e, maxf, _int(c, 0));
    _store(e, sum, _int(c, 0));
    _store(e, k, _int(c, 0));
    (void)woort_IRv2_br(e, h0, NULL, 0);

    /* h0：q1 = p[1]；q1 != 1 时进 pre，否则去 join */
    _store(h0, q1, woort_IRv2_index_vec(h0, p, one, integer));
    (void)woort_IRv2_cond_br(h0,
        woort_IRv2_cmp(h0, WOORT_IRv2_PRED_NE, _load(h0, q1), one), pre, NULL, 0, join, NULL, 0);

    /* pre → h1：for (i = 1; i <= n; ++i) q[i] = p[i] */
    _store(pre, i, one);
    (void)woort_IRv2_br(pre, h1, NULL, 0);
    (void)woort_IRv2_cond_br(h1, woort_IRv2_cmp(h1, WOORT_IRv2_PRED_LE, _load(h1, i), n),
        b1, NULL, 0, post1, NULL, 0);
    (void)woort_IRv2_set_vec(b1, q, _load(b1, i),
        woort_IRv2_index_vec(b1, p, _load(b1, i), integer));
    _store(b1, i, _add2(b1, _load(b1, i), one));
    (void)woort_IRv2_br(b1, h1, NULL, 0);

    /* post1 → h2：flips = 0；for (;;) { qq = q[q1]; qq == 1 ? done : flip } */
    _store(post1, flips, _int(c, 0));
    (void)woort_IRv2_br(post1, h2, NULL, 0);
    _store(h2, qq, woort_IRv2_index_vec(h2, q, _load(h2, q1), integer));
    (void)woort_IRv2_cond_br(h2, woort_IRv2_cmp(h2, WOORT_IRv2_PRED_EQ, _load(h2, qq), one),
        done, NULL, 0, flip, NULL, 0);

    /* done：sum += sign * flips；flips > maxf ? setmax : join */
    _store(done, sum, _add2(done, _load(done, sum), _mul2(done, _load(done, sign), _load(done, flips))));
    (void)woort_IRv2_cond_br(done,
        woort_IRv2_cmp(done, WOORT_IRv2_PRED_GT, _load(done, flips), _load(done, maxf)),
        setmax, NULL, 0, join, NULL, 0);
    _store(setmax, maxf, _load(setmax, flips));
    (void)woort_IRv2_br(setmax, join, NULL, 0);

    /* flip：q[q1] = q1；q1 >= 4 ? fbody : post3 */
    (void)woort_IRv2_set_vec(flip, q, _load(flip, q1), _load(flip, q1));
    (void)woort_IRv2_cond_br(flip, woort_IRv2_cmp(flip, WOORT_IRv2_PRED_GE, _load(flip, q1), four),
        fbody, NULL, 0, post3, NULL, 0);

    /* fbody → h3：for (i = 2, j = q1 - 1;;) { swap(q[i], q[j]); ++i; --j; if (i >= j) break; } */
    _store(fbody, i, two);
    _store(fbody, j, _sub2(fbody, _load(fbody, q1), one));
    (void)woort_IRv2_br(fbody, h3, NULL, 0);
    const woort_IRv2Value* const first = woort_IRv2_index_vec(h3, q, _load(h3, i), integer);
    const woort_IRv2Value* const second = woort_IRv2_index_vec(h3, q, _load(h3, j), integer);
    (void)woort_IRv2_set_vec(h3, q, _load(h3, i), second);
    (void)woort_IRv2_set_vec(h3, q, _load(h3, j), first);
    _store(h3, i, _add2(h3, _load(h3, i), one));
    _store(h3, j, _sub2(h3, _load(h3, j), one));
    (void)woort_IRv2_cond_br(h3, woort_IRv2_cmp(h3, WOORT_IRv2_PRED_GE, _load(h3, i), _load(h3, j)),
        post3, NULL, 0, h3, NULL, 0);

    /* post3 → h2：q1 = qq; ++flips */
    _store(post3, q1, _load(post3, qq));
    _store(post3, flips, _add2(post3, _load(post3, flips), one));
    (void)woort_IRv2_br(post3, h2, NULL, 0);

    /* join → rh：t = p[1]; rj = 1; for (; rj < n; ++rj) p[rj] = p[rj + 1] */
    _store(join, t, woort_IRv2_index_vec(join, p, one, integer));
    _store(join, rj, one);
    (void)woort_IRv2_br(join, rh, NULL, 0);
    (void)woort_IRv2_cond_br(rh, _less(rh, _load(rh, rj), n), rb, NULL, 0, rpost, NULL, 0);
    (void)woort_IRv2_set_vec(rb, p, _load(rb, rj),
        woort_IRv2_index_vec(rb, p, _add2(rb, _load(rb, rj), one), integer));
    _store(rb, rj, _add2(rb, _load(rb, rj), one));
    (void)woort_IRv2_br(rb, rh, NULL, 0);

    /* rpost：p[n] = t; sign = -sign; ++k; k < 4 ? h0 : exit */
    (void)woort_IRv2_set_vec(rpost, p, n, _load(rpost, t));
    _store(rpost, sign, woort_IRv2_neg(rpost, _load(rpost, sign)));
    _store(rpost, k, _add2(rpost, _load(rpost, k), one));
    (void)woort_IRv2_cond_br(rpost, _less(rpost, _load(rpost, k), four), h0, NULL, 0, exit_block, NULL, 0);

    (void)woort_IRv2_ret(exit_block,
        _add2(exit_block, _mul2(exit_block, _load(exit_block, sum), _int(c, 100)),
            _add2(exit_block, _mul2(exit_block, _load(exit_block, maxf), _int(c, 10)), _load(exit_block, k))));

    return f;
}

/*
 * alias(c, d)：合流点的参数与循环头的参数共用寄存器时，分支的另一条路上还要读循环头的参数。
 *   v = 1; i = 0; s = 0;
 *   while (i < 2) {
 *     old = v;
 *     if (c != 0) {
 *       v = v + 1;
 *       if (d != 0) goto J;     // J 的 v 在这条边上来自新值
 *       s += old * 10;          // 这条路上还要读旧值
 *     } else {
 *       s += 1;
 *     }
 *     J: s += v;                // 另一条边（else）上 v 没有改写，来自循环头的参数：J 的 v 与它共用寄存器
 *     ++i;
 *   }
 *   return s * 100 + v
 * 「J 的 v := v + 1」不能提前到分支之前：落下来的那条路上 old 读的就是那个寄存器。
 *   alias(1, 1) = 503    alias(1, 0) = 3003    alias(0, 0) = 401
 */
WOORT_NODISCARD static woort_IRv2Function* _make_alias(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type two[2] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT };

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "alias", two, 2, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const flag_c = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const flag_d = woort_IRv2_param(f, 1);
    const woort_IRv2Value* const one = _int(c, 1);
    const woort_IRv2Value* const two_c = _int(c, 2);

    woort_IRv2Variable* const v = _variable(f, "v");
    woort_IRv2Variable* const i = _variable(f, "i");
    woort_IRv2Variable* const s = _variable(f, "s");
    woort_IRv2Variable* const old = _variable(f, "old");

    woort_IRv2Block* const head = _block(f);
    woort_IRv2Block* const body = _block(f);
    woort_IRv2Block* const then_block = _block(f);
    woort_IRv2Block* const else_block = _block(f);
    woort_IRv2Block* const join = _block(f);
    woort_IRv2Block* const reads_old = _block(f);
    woort_IRv2Block* const latch = _block(f);
    woort_IRv2Block* const exit_block = _block(f);

    if (v == NULL || i == NULL || s == NULL || old == NULL || head == NULL || body == NULL ||
        then_block == NULL || else_block == NULL || join == NULL || reads_old == NULL ||
        latch == NULL || exit_block == NULL)
    {
        return f;
    }

    _store(e, v, one);
    _store(e, i, _int(c, 0));
    _store(e, s, _int(c, 0));
    (void)woort_IRv2_br(e, head, NULL, 0);
    (void)woort_IRv2_cond_br(head, _less(head, _load(head, i), two_c), body, NULL, 0, exit_block, NULL, 0);

    _store(body, old, _load(body, v));
    (void)woort_IRv2_cond_br(body, woort_IRv2_cast(body, flag_c, WOORT_IRv2_TYPE_BOOL),
        then_block, NULL, 0, else_block, NULL, 0);

    _store(then_block, v, _add2(then_block, _load(then_block, v), one));
    (void)woort_IRv2_cond_br(then_block, woort_IRv2_cast(then_block, flag_d, WOORT_IRv2_TYPE_BOOL),
        join, NULL, 0, reads_old, NULL, 0);

    _store(else_block, s, _add2(else_block, _load(else_block, s), one));
    (void)woort_IRv2_br(else_block, join, NULL, 0);

    _store(join, s, _add2(join, _load(join, s), _load(join, v)));
    (void)woort_IRv2_br(join, latch, NULL, 0);

    _store(reads_old, s, _add2(reads_old, _load(reads_old, s),
        _mul2(reads_old, _load(reads_old, old), _int(c, 10))));
    (void)woort_IRv2_br(reads_old, latch, NULL, 0);

    _store(latch, i, _add2(latch, _load(latch, i), one));
    (void)woort_IRv2_br(latch, head, NULL, 0);

    (void)woort_IRv2_ret(exit_block,
        _add2(exit_block, _mul2(exit_block, _load(exit_block, s), _int(c, 100)), _load(exit_block, v)));

    return f;
}

/*
 * spins(n)：循环旋转的几种形状。
 *   s = 0; i = 0;   while (i < n) { ++i }                 循环体只有一个块：回边接到它自己上；n <= 0 时一轮也不转
 *   s += i; j = 0;  while (!(j >= 3)) { s += 100; ++j }    循环体在条件的假边上
 *   k = 0; t = 0;   while (k < 6) { ++k; if (k % 2 == 0) continue; t += k }   另有一条回到循环头的边（continue）
 *   return s * 100 + t
 *   spins(4) = 30409    spins(-1) = 30009    spins(2) = 30209    spins(7) = 30709
 */
WOORT_NODISCARD static woort_IRv2Function* _make_spins(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type one_int[1] = { WOORT_IRv2_TYPE_INT };

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "spins", one_int, 1, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* const one = _int(c, 1);
    const woort_IRv2Value* const two = _int(c, 2);
    const woort_IRv2Value* const three = _int(c, 3);
    const woort_IRv2Value* const six = _int(c, 6);
    const woort_IRv2Value* const hundred = _int(c, 100);

    woort_IRv2Variable* const s = _variable(f, "s");
    woort_IRv2Variable* const i = _variable(f, "i");
    woort_IRv2Variable* const j = _variable(f, "j");
    woort_IRv2Variable* const k = _variable(f, "k");
    woort_IRv2Variable* const t = _variable(f, "t");

    woort_IRv2Block* const h1 = _block(f);
    woort_IRv2Block* const b1 = _block(f);
    woort_IRv2Block* const x1 = _block(f);
    woort_IRv2Block* const h2 = _block(f);
    woort_IRv2Block* const b2 = _block(f);
    woort_IRv2Block* const x2 = _block(f);
    woort_IRv2Block* const h3 = _block(f);
    woort_IRv2Block* const b3 = _block(f);
    woort_IRv2Block* const cont = _block(f);
    woort_IRv2Block* const l3 = _block(f);
    woort_IRv2Block* const x3 = _block(f);

    if (s == NULL || i == NULL || j == NULL || k == NULL || t == NULL || h1 == NULL || b1 == NULL ||
        x1 == NULL || h2 == NULL || b2 == NULL || x2 == NULL || h3 == NULL || b3 == NULL ||
        cont == NULL || l3 == NULL || x3 == NULL)
    {
        return f;
    }

    _store(e, s, zero);
    _store(e, i, zero);
    (void)woort_IRv2_br(e, h1, NULL, 0);
    (void)woort_IRv2_cond_br(h1, _less(h1, _load(h1, i), n), b1, NULL, 0, x1, NULL, 0);
    _store(b1, i, _add2(b1, _load(b1, i), one));
    (void)woort_IRv2_br(b1, h1, NULL, 0);

    _store(x1, s, _add2(x1, _load(x1, s), _load(x1, i)));
    _store(x1, j, zero);
    (void)woort_IRv2_br(x1, h2, NULL, 0);
    (void)woort_IRv2_cond_br(h2, woort_IRv2_cmp(h2, WOORT_IRv2_PRED_GE, _load(h2, j), three),
        x2, NULL, 0, b2, NULL, 0);
    _store(b2, s, _add2(b2, _load(b2, s), hundred));
    _store(b2, j, _add2(b2, _load(b2, j), one));
    (void)woort_IRv2_br(b2, h2, NULL, 0);

    _store(x2, k, zero);
    _store(x2, t, zero);
    (void)woort_IRv2_br(x2, h3, NULL, 0);
    (void)woort_IRv2_cond_br(h3, _less(h3, _load(h3, k), six), b3, NULL, 0, x3, NULL, 0);

    _store(b3, k, _add2(b3, _load(b3, k), one));
    (void)woort_IRv2_cond_br(b3,
        woort_IRv2_cmp(b3, WOORT_IRv2_PRED_EQ, woort_IRv2_mod(b3, _load(b3, k), two), zero),
        cont, NULL, 0, l3, NULL, 0);
    (void)woort_IRv2_br(cont, h3, NULL, 0);
    _store(l3, t, _add2(l3, _load(l3, t), _load(l3, k)));
    (void)woort_IRv2_br(l3, h3, NULL, 0);

    (void)woort_IRv2_ret(x3, _add2(x3, _mul2(x3, _load(x3, s), hundred), _load(x3, t)));

    return f;
}

/*
 * two(n, m, c)：多条出边的链首里，两个定义都想直接写进同一个寄存器。
 *   x0 = n % 1000003; x2 = m % 1000003;
 *   if (c != 0) { x2 = x0; }
 *   else { x0 = 2; while (x0 < 3) { x1 = 0; x2 = x2 % 1000003; ++x0 } x2 = x0; }
 *   return x2 % 1000003
 * 合流点的 x2 与循环体的 x2 共用寄存器。入口块是两条链共用的链首：x0 = n % 1000003 沿着真边那条链
 * 成为合流点的 x2，x2 = m % 1000003 沿着假边那条链成为循环体的 x2，各让一个定义直接写进同一个寄存器，
 * 后写的盖掉先写的（真边上读到的就是 m）。一个块里一个寄存器只能直接写一次。
 *   two(7, 334, 1) = 7    two(-2, 334, 1) = -2    two(7, 334, 0) = 3
 */
WOORT_NODISCARD static woort_IRv2Function* _make_two(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type three[3] = {
        WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT
    };

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "two", three, 3, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const m = woort_IRv2_param(f, 1);
    const woort_IRv2Value* const flag = woort_IRv2_param(f, 2);
    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* const one = _int(c, 1);
    const woort_IRv2Value* const two = _int(c, 2);
    const woort_IRv2Value* const three_c = _int(c, 3);
    const woort_IRv2Value* const modulus = _int(c, 1000003);

    woort_IRv2Variable* const x0 = _variable(f, "x0");
    woort_IRv2Variable* const x1 = _variable(f, "x1");
    woort_IRv2Variable* const x2 = _variable(f, "x2");

    woort_IRv2Block* const then_block = _block(f);
    woort_IRv2Block* const else_block = _block(f);
    woort_IRv2Block* const head = _block(f);
    woort_IRv2Block* const body = _block(f);
    woort_IRv2Block* const after_loop = _block(f);
    woort_IRv2Block* const join = _block(f);

    if (x0 == NULL || x1 == NULL || x2 == NULL || then_block == NULL || else_block == NULL ||
        head == NULL || body == NULL || after_loop == NULL || join == NULL)
    {
        return f;
    }

    _store(e, x0, woort_IRv2_mod(e, n, modulus));
    _store(e, x2, woort_IRv2_mod(e, m, modulus));
    (void)woort_IRv2_cond_br(e, woort_IRv2_cast(e, flag, WOORT_IRv2_TYPE_BOOL),
        then_block, NULL, 0, else_block, NULL, 0);

    _store(then_block, x2, _load(then_block, x0));
    (void)woort_IRv2_br(then_block, join, NULL, 0);

    _store(else_block, x0, two);
    (void)woort_IRv2_br(else_block, head, NULL, 0);
    (void)woort_IRv2_cond_br(head, _less(head, _load(head, x0), three_c), body, NULL, 0, after_loop, NULL, 0);
    _store(body, x1, zero);
    _store(body, x2, woort_IRv2_mod(body, _load(body, x2), modulus));
    _store(body, x0, _add2(body, _load(body, x0), one));
    (void)woort_IRv2_br(body, head, NULL, 0);
    _store(after_loop, x2, _load(after_loop, x0));
    (void)woort_IRv2_br(after_loop, join, NULL, 0);

    (void)woort_IRv2_ret(join, woort_IRv2_mod(join, _load(join, x2), modulus));

    return f;
}

/*
 * limread()：limit 在循环之前读一次，循环体改掉源变量。
 *   x = 2; limit = load_var(x); i = 0;
 *   while (i < limit) { ++i; x = 0 }
 *   return i
 * limit 固定是 2，返回 2。循环旋转若把循环前的读取当成每轮进循环头时的重读，循环尾读到的是
 * x = 0，第一轮就退出，返回 1。
 */
WOORT_NODISCARD static woort_IRv2Function* _make_limread(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "limread", NULL, 0, WOORT_IRv2_TYPE_INT, &entry);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* const one = _int(c, 1);
    const woort_IRv2Value* const two = _int(c, 2);

    woort_IRv2Variable* const x = _variable(f, "x");
    woort_IRv2Variable* const i = _variable(f, "i");

    woort_IRv2Block* const head = _block(f);
    woort_IRv2Block* const body = _block(f);
    woort_IRv2Block* const exit = _block(f);

    if (x == NULL || i == NULL || head == NULL || body == NULL || exit == NULL)
        return f;

    _store(entry, x, two);
    const woort_IRv2Value* const limit = _load(entry, x);
    _store(entry, i, zero);
    (void)woort_IRv2_br(entry, head, NULL, 0);

    (void)woort_IRv2_cond_br(head, _less(head, _load(head, i), limit), body, NULL, 0, exit, NULL, 0);

    _store(body, i, _add2(body, _load(body, i), one));
    _store(body, x, zero);
    (void)woort_IRv2_br(body, head, NULL, 0);

    (void)woort_IRv2_ret(exit, _load(exit, i));

    return f;
}

static void _build_ssa_exit(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const keep = _make_keep(c);
    woort_IRv2Function* const fk = _make_fk(c);
    woort_IRv2Function* const alias = _make_alias(c);
    woort_IRv2Function* const spins = _make_spins(c);
    woort_IRv2Function* const twofn = _make_two(c);
    woort_IRv2Function* const limread = _make_limread(c);

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* const one = _int(c, 1);
    const woort_IRv2Value* const two = _int(c, 2);
    const woort_IRv2Value* const three = _int(c, 3);
    const woort_IRv2Value* const four = _int(c, 4);
    const woort_IRv2Value* const five = _int(c, 5);
    const woort_IRv2Value* const six = _int(c, 6);
    const woort_IRv2Value* const seven = _int(c, 7);
    const woort_IRv2Value* const ten = _int(c, 10);

    const woort_IRv2Value* const kept[2] = {
        keep != NULL ? _call(e, keep, &zero, 1) : NULL,      /* keep(0) = 10077 */
        keep != NULL ? _call(e, keep, &two, 1) : NULL,       /* keep(2) = 11084 */
    };

    /* fk(n, p, q)：q 是 n + 1 个 0 */
    const woort_IRv2Value* const p4[5] = { zero, four, three, one, two };
    const woort_IRv2Value* const p3[4] = { zero, three, one, two };
    const woort_IRv2Value* const p5a[6] = { zero, two, five, four, three, one };
    const woort_IRv2Value* const p5b[6] = { zero, five, two, four, one, three };
    const woort_IRv2Value* const zeros6[6] = { zero, zero, zero, zero, zero, zero };

    const woort_IRv2Value* const args4[3] = { four, woort_IRv2_mk_vec(e, p4, 5), woort_IRv2_mk_vec(e, zeros6, 5) };
    const woort_IRv2Value* const args3[3] = { three, woort_IRv2_mk_vec(e, p3, 4), woort_IRv2_mk_vec(e, zeros6, 4) };
    const woort_IRv2Value* const args5a[3] = { five, woort_IRv2_mk_vec(e, p5a, 6), woort_IRv2_mk_vec(e, zeros6, 6) };
    const woort_IRv2Value* const args5b[3] = { five, woort_IRv2_mk_vec(e, p5b, 6), woort_IRv2_mk_vec(e, zeros6, 6) };

    const woort_IRv2Value* const fks[4] = {
        fk != NULL ? _call(e, fk, args4, 3) : NULL,      /* -86 */
        fk != NULL ? _call(e, fk, args3, 3) : NULL,      /* 114 */
        fk != NULL ? _call(e, fk, args5a, 3) : NULL,     /* 14 */
        fk != NULL ? _call(e, fk, args5b, 3) : NULL,     /* 654 */
    };

    const woort_IRv2Value* const args_c1d1[2] = { one, one };
    const woort_IRv2Value* const args_c1d0[2] = { one, zero };
    const woort_IRv2Value* const args_c0d0[2] = { zero, zero };

    const woort_IRv2Value* const aliased[3] = {
        alias != NULL ? _call(e, alias, args_c1d1, 2) : NULL,    /* 503 */
        alias != NULL ? _call(e, alias, args_c1d0, 2) : NULL,    /* 3003 */
        alias != NULL ? _call(e, alias, args_c0d0, 2) : NULL,    /* 401 */
    };

    const woort_IRv2Value* const four_n[1] = { four };
    const woort_IRv2Value* const minus_one[1] = { _int(c, -1) };
    const woort_IRv2Value* const two_n[1] = { two };
    const woort_IRv2Value* const seven_n[1] = { seven };

    const woort_IRv2Value* const spun[4] = {
        spins != NULL ? _call(e, spins, four_n, 1) : NULL,       /* 30409 */
        spins != NULL ? _call(e, spins, minus_one, 1) : NULL,    /* 30009 */
        spins != NULL ? _call(e, spins, two_n, 1) : NULL,        /* 30209 */
        spins != NULL ? _call(e, spins, seven_n, 1) : NULL,      /* 30709 */
    };

    const woort_IRv2Value* const c334 = _int(c, 334);
    const woort_IRv2Value* const args_7[3] = { seven, c334, one };
    const woort_IRv2Value* const args_m2[3] = { _int(c, -2), c334, one };
    const woort_IRv2Value* const args_0[3] = { seven, c334, zero };

    const woort_IRv2Value* const twos[3] = {
        twofn != NULL ? _call(e, twofn, args_7, 3) : NULL,          /* 7 */
        twofn != NULL ? _call(e, twofn, args_m2, 3) : NULL,         /* -2 */
        twofn != NULL ? _call(e, twofn, args_0, 3) : NULL,          /* 3 */
    };

    const woort_IRv2Value* const lim =
        limread != NULL ? _call(e, limread, NULL, 0) : NULL;        /* 2 */

    woort_IRv2Variable* const x = _variable(main, "x");
    woort_IRv2Variable* const pi = _variable(main, "pi");
    woort_IRv2Variable* const i = _variable(main, "i");
    woort_IRv2Variable* const j = _variable(main, "j");
    woort_IRv2Variable* const a = _variable(main, "a");
    woort_IRv2Variable* const b = _variable(main, "b");
    woort_IRv2Variable* const s = _variable(main, "s");
    woort_IRv2Variable* const t = _variable(main, "t");

    /* latch：循环体 body 与尾块 step 是两个块，回边在 step 上 */
    woort_IRv2Block* const head = _block(main);
    woort_IRv2Block* const body = _block(main);
    woort_IRv2Block* const step = _block(main);
    woort_IRv2Block* const exit_latch = _block(main);

    _store(e, x, one);
    _store(e, pi, one);
    _store(e, i, two);
    (void)woort_IRv2_br(e, head, NULL, 0);
    (void)woort_IRv2_cond_br(head, _less(head, _load(head, i), seven), body, NULL, 0, exit_latch, NULL, 0);

    /* x 的新值在循环体里就要用（乘 i），也要交给回边 */
    _store(body, x, woort_IRv2_neg(body, _load(body, x)));
    _store(body, pi, _add2(body, _load(body, pi), _mul2(body, _load(body, x), _load(body, i))));
    (void)woort_IRv2_br(body, step, NULL, 0);
    _store(step, i, _add2(step, _load(step, i), one));
    (void)woort_IRv2_br(step, head, NULL, 0);

    const woort_IRv2Value* const latch_pi = _load(exit_latch, pi);      /* -3 */
    const woort_IRv2Value* const latch_x = _load(exit_latch, x);        /* -1 */
    const woort_IRv2Value* const latch_i = _load(exit_latch, i);        /* 7 */

    /* diamond：then 改 b，else 改 a，合流之后读 a、b、s */
    _store(exit_latch, a, one);
    _store(exit_latch, b, _int(c, 100));
    _store(exit_latch, s, zero);
    _store(exit_latch, i, zero);

    woort_IRv2Block* const d_head = _block(main);
    woort_IRv2Block* const d_body = _block(main);
    woort_IRv2Block* const then_block = _block(main);
    woort_IRv2Block* const else_block = _block(main);
    woort_IRv2Block* const d_merge = _block(main);
    woort_IRv2Block* const d_exit = _block(main);

    (void)woort_IRv2_br(exit_latch, d_head, NULL, 0);
    (void)woort_IRv2_cond_br(d_head, _less(d_head, _load(d_head, i), six), d_body, NULL, 0, d_exit, NULL, 0);

    const woort_IRv2Value* const even =
        woort_IRv2_cmp(d_body, WOORT_IRv2_PRED_EQ,
            woort_IRv2_mod(d_body, _load(d_body, i), two), zero);
    (void)woort_IRv2_cond_br(d_body, even, then_block, NULL, 0, else_block, NULL, 0);

    _store(then_block, b, _add2(then_block, _load(then_block, b), _load(then_block, i)));
    (void)woort_IRv2_br(then_block, d_merge, NULL, 0);
    _store(else_block, a, _mul2(else_block, _load(else_block, a), two));
    (void)woort_IRv2_br(else_block, d_merge, NULL, 0);

    _store(d_merge, s, _add2(d_merge, _load(d_merge, s),
        _add2(d_merge, _load(d_merge, a), _load(d_merge, b))));
    _store(d_merge, i, _add2(d_merge, _load(d_merge, i), one));
    (void)woort_IRv2_br(d_merge, d_head, NULL, 0);

    const woort_IRv2Value* const dia_a = _load(d_exit, a);              /* 8 */
    const woort_IRv2Value* const dia_b = _load(d_exit, b);              /* 106 */
    const woort_IRv2Value* const dia_s = _load(d_exit, s);              /* 637 */

    /* old：j = i + 1 算出来之后 i 的旧值还要读 */
    woort_IRv2Block* const o_head = _block(main);
    woort_IRv2Block* const o_body = _block(main);
    woort_IRv2Block* const o_exit = _block(main);

    _store(d_exit, s, zero);
    _store(d_exit, i, zero);
    (void)woort_IRv2_br(d_exit, o_head, NULL, 0);
    (void)woort_IRv2_cond_br(o_head, _less(o_head, _load(o_head, i), four), o_body, NULL, 0, o_exit, NULL, 0);

    _store(o_body, j, _add2(o_body, _load(o_body, i), one));
    _store(o_body, s, _add2(o_body, _load(o_body, s),
        _add2(o_body, _mul2(o_body, _load(o_body, i), ten), _load(o_body, j))));
    _store(o_body, i, _load(o_body, j));
    (void)woort_IRv2_br(o_body, o_head, NULL, 0);

    const woort_IRv2Value* const old_i = _load(o_exit, i);              /* 4 */
    const woort_IRv2Value* const old_s = _load(o_exit, s);              /* 70 */

    /* swap：回边上 a 与 b 互换 */
    woort_IRv2Block* const w_head = _block(main);
    woort_IRv2Block* const w_body = _block(main);
    woort_IRv2Block* const w_exit = _block(main);

    _store(o_exit, a, one);
    _store(o_exit, b, two);
    _store(o_exit, i, zero);
    (void)woort_IRv2_br(o_exit, w_head, NULL, 0);
    (void)woort_IRv2_cond_br(w_head, _less(w_head, _load(w_head, i), _int(c, 5)),
        w_body, NULL, 0, w_exit, NULL, 0);

    _store(w_body, t, _load(w_body, a));
    _store(w_body, a, _add2(w_body, _load(w_body, b), one));
    _store(w_body, b, _mul2(w_body, _load(w_body, t), two));
    _store(w_body, i, _add2(w_body, _load(w_body, i), one));
    (void)woort_IRv2_br(w_body, w_head, NULL, 0);

    const woort_IRv2Value* const swap_a = _load(w_exit, a);             /* 15 */
    const woort_IRv2Value* const swap_b = _load(w_exit, b);             /* 14 */

    /* nested：a 在两层循环之间改写，也在内层菱形的一边改写 */
    woort_IRv2Block* const o2_head = _block(main);
    woort_IRv2Block* const o2_body = _block(main);
    woort_IRv2Block* const i2_head = _block(main);
    woort_IRv2Block* const i2_body = _block(main);
    woort_IRv2Block* const i2_then = _block(main);
    woort_IRv2Block* const i2_else = _block(main);
    woort_IRv2Block* const i2_merge = _block(main);
    woort_IRv2Block* const i2_exit = _block(main);
    woort_IRv2Block* const o2_exit = _block(main);

    _store(w_exit, a, one);
    _store(w_exit, s, zero);
    _store(w_exit, i, zero);
    (void)woort_IRv2_br(w_exit, o2_head, NULL, 0);
    (void)woort_IRv2_cond_br(o2_head, _less(o2_head, _load(o2_head, i), three), o2_body, NULL, 0, o2_exit, NULL, 0);

    _store(o2_body, a, _mul2(o2_body, _load(o2_body, a), three));
    _store(o2_body, j, zero);
    (void)woort_IRv2_br(o2_body, i2_head, NULL, 0);
    (void)woort_IRv2_cond_br(i2_head, _less(i2_head, _load(i2_head, j), two), i2_body, NULL, 0, i2_exit, NULL, 0);

    (void)woort_IRv2_cond_br(i2_body, _less(i2_body, _load(i2_body, j), one),
        i2_else, NULL, 0, i2_then, NULL, 0);
    (void)woort_IRv2_br(i2_else, i2_merge, NULL, 0);
    _store(i2_then, a, _add2(i2_then, _load(i2_then, a), one));
    (void)woort_IRv2_br(i2_then, i2_merge, NULL, 0);

    _store(i2_merge, s, _add2(i2_merge, _load(i2_merge, s), _load(i2_merge, a)));
    _store(i2_merge, j, _add2(i2_merge, _load(i2_merge, j), one));
    (void)woort_IRv2_br(i2_merge, i2_head, NULL, 0);

    _store(i2_exit, i, _add2(i2_exit, _load(i2_exit, i), one));
    (void)woort_IRv2_br(i2_exit, o2_head, NULL, 0);

    const woort_IRv2Value* const nested_a = _load(o2_exit, a);          /* 40 */
    const woort_IRv2Value* const nested_s = _load(o2_exit, s);          /* 111 */

    const woort_IRv2Value* const results[29] = {
        kept[0], kept[1],
        fks[0], fks[1], fks[2], fks[3],
        aliased[0], aliased[1], aliased[2],
        spun[0], spun[1], spun[2], spun[3],
        twos[0], twos[1], twos[2],
        lim,
        latch_pi, latch_x, latch_i,
        dia_a, dia_b, dia_s,
        old_i, old_s,
        swap_a, swap_b,
        nested_a, nested_s,
    };
    (void)woort_IRv2_ret(o2_exit, woort_IRv2_mk_vec(o2_exit, results, 29));
}

static const long long WOORT_EXPECTED_SSA_EXIT[29] = {
    10077, 11084,
    -86, 114, 14, 654,
    503, 3003, 401,
    30409, 30009, 30209, 30709,
    7, -2, 3,
    2,
    -3, -1, 7,
    8, 106, 637,
    4, 70,
    15, 14,
    40, 111,
};

/* ========== 14. 读取点与使用点之间隔着写变量 ========== */

/*
 * 读取的值是读取点的值（见 woort_IRv2_load_var）。调试变量模式下读取在使用它的指令里读变量的槽，
 * 所以读取之后、某个用途之前槽会被改写时，这个用途读的是读取点时先读出来的副本。这样的用途有：
 * 本块里读取点之后的写之后的用途、边上的实参、别的块里的用途（合流点的两边都写了、循环里写了）。
 * 推迟到使用处才发射的指令（下沉的定义与内层调用、融进条件跳转的比较）不读副本，而是不许越过写：
 * 操作数直接读槽的读取，本块里读取点之后写过它的变量，这条指令就留在写之前发射。
 * 没有这种用途的读取照旧直接读槽。
 * 循环头里创建、循环体里使用的读取不能旋转：回边不再经过循环头，别处读到的会是进循环那一轮的值。
 * 每个程序按普通模式与调试变量模式各跑一遍（解释器与 JIT），结果相同。
 *
 *   straight：v = 1; old = v; a = old + 1; v = 2; b = old + 2; t = old + 10;
 *             r = 1.5; rold = r; r = 2.5; return [a, b, t, v, int(rold)]     2, 3, 11, 2, 1
 *             （a 在写之前；b 在写之后；t 只有一个用途，下沉进 mk_vec 的槽，写之后才算）
 *   call：    f(x) = x + 10、g(x) = x + 100，不内联。v = 1; old = v; a = f(old); v = 2; return [g(a)]
 *             f 只有一个用途，下沉进 g 的窗口槽，发射 g 时才算                 111
 *   nested：  v = 1; old = v; a = f(old); b = g(a); v = 2; return [b]
 *             g 下沉进 mk_vec 的槽时带着已经下沉进去的 f，不能越过写           111
 *   cond：    v = 1; c = v < 10; v = 20; cond_br(c, A, B)；A 返回 1，B 返回 2
 *             比较只在条件里用，融进条件跳转的话是在块尾算的                   1
 *   cast cond：v = 1; old = v; N：c = cast(v, BOOL); v = 0; cond_br(c, A, B)；
 *             A 返回 [old, v + 10]，B 返回 [old, v + 20]                     1, 10
 *             INT 转 BOOL 的 cast 只在条件里用，调试变量模式下操作数直接读变量寄存器时同样不能融进跳转
 *   blocks：  v = 1; x = v; v = 2; br N(x)；N(x)：y = v; z = v; if (g) v = 10 else v = 30;
 *             return [x, y, z, v]（g 是初值为 0 的全局槽：走 else）           1, 2, 2, 30
 *   loops：   v = 7; old = v; n = 3; lim = n; acc = 0; i = 0;
 *             while (i < lim) { x = v; v += 1; acc += x; i += 1; n -= 1 }
 *             return [old, acc, v, i, n]                                     7, 24, 10, 3, 0
 *   head：    v = 0; acc = 0; i = 0; while (x = v, i < 3) { acc += x; v += 1; i += 1 }
 *             return [acc, v, i]                                            3, 3, 3
 *   join：    v = 0; acc = 0; i = 0; if (0 < 1) v = 1 else v = 2; M；
 *             while (x = v, i < 3) { acc = x; i += 1 }; v = 7; return [acc, v, i]    1, 7, 3
 *             循环头在合流点之后、有两个前驱，不旋转。普通模式下去掉循环头的平凡参数时，
 *             回边上 acc 的实参是这个参数的别名，它的用途要转给替代它的值（合流点的参数）
 *   later：   v = 1; old = v; a = old + 1; N：c = old < 10; v = 20; cond_br(c, A, B)；
 *             A 返回 [a, 1]，B 返回 [a, 2]。读取在前面的块里创建、在那里用过       2, 1
 *   later call：v = 1; old = v; a = old + 1; N：t = old + 5; v = 2; return [a, f(t)]    2, 16
 *             t 只有一个用途，下沉进 f 的窗口槽，写之后才算
 *   once：    f(x) = { v = 1; old = v; G：once(flag, T); v = 5; flag = 2; 返回 0；T：v = 6; 返回 old + 1 }，
 *             不内联，调用两次：第一次抢到初始化（flag 初值 0），第二次从 once 的边进 T    0, 2
 *             读取在前面的块里创建；G 里 once 的边在写 v 之前出去，T 里写了 v 才用
 */

/* x + k，不内联：调用方的下沉才有东西可沉 */
WOORT_NODISCARD static woort_IRv2Function* _read_callee(woort_IRv2Compiler* c, const char* name, woort_Int k)
{
    woort_IRv2Block* body = NULL;
    woort_IRv2Function* const f = _function(c, name, WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &body);
    if (f != NULL)
    {
        woort_IRv2_function_set_inline(f, WOORT_IRv2_INLINE_NEVER);
        (void)woort_IRv2_ret(body, _add2(body, woort_IRv2_param(f, 0), _int(c, k)));
    }
    return f;
}

static void _build_read_straight(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    woort_IRv2Variable* const v = _variable(main, "v");
    woort_IRv2Variable* const r = woort_IRv2_variable(main, WOORT_IRv2_TYPE_REAL, "r");
    _NOT_NULL(r);
    if (r == NULL)
        return;

    _store(e, v, _int(c, 1));
    const woort_IRv2Value* const old = _load(e, v);
    const woort_IRv2Value* const a = _add2(e, old, _int(c, 1));
    _store(e, v, _int(c, 2));
    const woort_IRv2Value* const b = _add2(e, old, _int(c, 2));
    const woort_IRv2Value* const t = _add2(e, old, _int(c, 10));

    _store(e, r, _real(c, 1.5));
    const woort_IRv2Value* const rold = _load(e, r);
    _store(e, r, _real(c, 2.5));

    const woort_IRv2Value* const results[5] = {
        a, b, t, _load(e, v), woort_IRv2_cast(e, rold, WOORT_IRv2_TYPE_INT),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 5));
}

static void _build_read_call(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const f = _read_callee(c, "read_f", 10);
    woort_IRv2Function* const g = _read_callee(c, "read_g", 100);
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    woort_IRv2Variable* const v = _variable(main, "v");
    _store(e, v, _int(c, 1));
    const woort_IRv2Value* const old = _load(e, v);
    const woort_IRv2Value* const a = f != NULL ? _call1(e, f, old) : NULL;
    _store(e, v, _int(c, 2));
    if (a == NULL)
        return;

    const woort_IRv2Value* const results[1] = { g != NULL ? _call1(e, g, a) : NULL };
    if (results[0] != NULL)
        (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 1));
}

static void _build_read_nested(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const f = _read_callee(c, "read_f", 10);
    woort_IRv2Function* const g = _read_callee(c, "read_g", 100);
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    woort_IRv2Variable* const v = _variable(main, "v");
    _store(e, v, _int(c, 1));
    const woort_IRv2Value* const old = _load(e, v);
    const woort_IRv2Value* const a = f != NULL ? _call1(e, f, old) : NULL;
    if (a == NULL)
        return;

    const woort_IRv2Value* const b = g != NULL ? _call1(e, g, a) : NULL;
    _store(e, v, _int(c, 2));
    if (b != NULL)
    {
        const woort_IRv2Value* const results[1] = { b };
        (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 1));
    }
}

static void _build_read_cond(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    woort_IRv2Block* const a = _block(main);
    woort_IRv2Block* const b = _block(main);

    woort_IRv2Variable* const v = _variable(main, "v");
    _store(e, v, _int(c, 1));
    const woort_IRv2Value* const cond = _less(e, _load(e, v), _int(c, 10));
    _store(e, v, _int(c, 20));
    (void)woort_IRv2_cond_br(e, cond, a, NULL, 0, b, NULL, 0);

    const woort_IRv2Value* const one[1] = { _int(c, 1) };
    const woort_IRv2Value* const two[1] = { _int(c, 2) };
    (void)woort_IRv2_ret(a, woort_IRv2_mk_vec(a, one, 1));
    (void)woort_IRv2_ret(b, woort_IRv2_mk_vec(b, two, 1));
}

/*
 * 读取在分支所在的块里创建，只给 INT 转 BOOL 的 cast 用；cast 之后、分支之前写变量。
 * cast 融进跳转时操作数是分支那一刻读的，会读到写之后的 0：它得留在写之前算，读到的是 1。
 */
static const long long WOORT_EXPECTED_READ_CASTCOND[2] = { 1, 10 };

static void _build_read_castcond(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    woort_IRv2Block* const n = _block(main);
    woort_IRv2Block* const a = _block(main);
    woort_IRv2Block* const b = _block(main);

    woort_IRv2Variable* const v = _variable(main, "v");
    _store(e, v, _int(c, 1));
    const woort_IRv2Value* const old = _load(e, v);
    (void)woort_IRv2_br(e, n, NULL, 0);

    const woort_IRv2Value* const cond = woort_IRv2_cast(n, _load(n, v), WOORT_IRv2_TYPE_BOOL);
    _store(n, v, _int(c, 0));
    (void)woort_IRv2_cond_br(n, cond, a, NULL, 0, b, NULL, 0);

    const woort_IRv2Value* const yes[2] = { old, _add2(a, _load(a, v), _int(c, 10)) };   /* 1, 10 */
    const woort_IRv2Value* const no[2] = { old, _add2(b, _load(b, v), _int(c, 20)) };    /* 1, 20 */
    (void)woort_IRv2_ret(a, woort_IRv2_mk_vec(a, yes, 2));
    (void)woort_IRv2_ret(b, woort_IRv2_mk_vec(b, no, 2));
}

static void _build_read_blocks(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    woort_IRv2Block* const n = _int_block(main);
    woort_IRv2Block* const a = _block(main);
    woort_IRv2Block* const b = _block(main);
    woort_IRv2Block* const m = _block(main);

    woort_IRv2Global* const g = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "read_g");
    _NOT_NULL(g);
    if (g == NULL)
        return;

    woort_IRv2Variable* const v = _variable(main, "v");
    _store(e, v, _int(c, 1));
    const woort_IRv2Value* const x = _load(e, v);
    _store(e, v, _int(c, 2));
    const woort_IRv2Value* const args[1] = { x };
    (void)woort_IRv2_br(e, n, args, 1);

    const woort_IRv2Value* const y = _load(n, v);
    const woort_IRv2Value* const z = _load(n, v);
    (void)woort_IRv2_cond_br(n, woort_IRv2_cast(n, woort_IRv2_load(n, g), WOORT_IRv2_TYPE_BOOL),
        a, NULL, 0, b, NULL, 0);

    _store(a, v, _int(c, 10));
    (void)woort_IRv2_br(a, m, NULL, 0);
    _store(b, v, _int(c, 30));
    (void)woort_IRv2_br(b, m, NULL, 0);

    const woort_IRv2Value* const results[4] = { woort_IRv2_block_param(n, 0), y, z, _load(m, v) };
    (void)woort_IRv2_ret(m, woort_IRv2_mk_vec(m, results, 4));
}

static void _build_read_loops(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    woort_IRv2Block* const loop = _block(main);
    woort_IRv2Block* const body = _block(main);
    woort_IRv2Block* const exit_block = _block(main);

    woort_IRv2Variable* const v = _variable(main, "v");
    woort_IRv2Variable* const n = _variable(main, "n");
    woort_IRv2Variable* const acc = _variable(main, "acc");
    woort_IRv2Variable* const i = _variable(main, "i");

    _store(e, v, _int(c, 7));
    const woort_IRv2Value* const old = _load(e, v);
    _store(e, n, _int(c, 3));
    const woort_IRv2Value* const lim = _load(e, n);
    _store(e, acc, _int(c, 0));
    _store(e, i, _int(c, 0));
    (void)woort_IRv2_br(e, loop, NULL, 0);
    (void)woort_IRv2_cond_br(loop, _less(loop, _load(loop, i), lim),
        body, NULL, 0, exit_block, NULL, 0);

    const woort_IRv2Value* const x = _load(body, v);
    _store(body, v, _add2(body, _load(body, v), _int(c, 1)));
    _store(body, acc, _add2(body, _load(body, acc), x));
    _store(body, i, _add2(body, _load(body, i), _int(c, 1)));
    _store(body, n, _sub2(body, _load(body, n), _int(c, 1)));
    (void)woort_IRv2_br(body, loop, NULL, 0);

    const woort_IRv2Value* const results[5] = {
        old, _load(exit_block, acc), _load(exit_block, v), _load(exit_block, i), _load(exit_block, n),
    };
    (void)woort_IRv2_ret(exit_block, woort_IRv2_mk_vec(exit_block, results, 5));
}

static void _build_read_head(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    woort_IRv2Block* const loop = _block(main);
    woort_IRv2Block* const body = _block(main);
    woort_IRv2Block* const exit_block = _block(main);

    woort_IRv2Variable* const v = _variable(main, "v");
    woort_IRv2Variable* const acc = _variable(main, "acc");
    woort_IRv2Variable* const i = _variable(main, "i");

    _store(e, v, _int(c, 0));
    _store(e, acc, _int(c, 0));
    _store(e, i, _int(c, 0));
    (void)woort_IRv2_br(e, loop, NULL, 0);

    /* 读取在循环头里创建，循环体里使用 */
    const woort_IRv2Value* const x = _load(loop, v);
    (void)woort_IRv2_cond_br(loop, _less(loop, _load(loop, i), _int(c, 3)),
        body, NULL, 0, exit_block, NULL, 0);

    _store(body, acc, _add2(body, _load(body, acc), x));
    _store(body, v, _add2(body, _load(body, v), _int(c, 1)));
    _store(body, i, _add2(body, _load(body, i), _int(c, 1)));
    (void)woort_IRv2_br(body, loop, NULL, 0);

    const woort_IRv2Value* const results[3] = {
        _load(exit_block, acc), _load(exit_block, v), _load(exit_block, i),
    };
    (void)woort_IRv2_ret(exit_block, woort_IRv2_mk_vec(exit_block, results, 3));
}

static void _build_read_join(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    woort_IRv2Block* const then_block = _block(main);
    woort_IRv2Block* const else_block = _block(main);
    woort_IRv2Block* const join = _block(main);
    woort_IRv2Block* const loop = _block(main);
    woort_IRv2Block* const body = _block(main);
    woort_IRv2Block* const exit_block = _block(main);

    woort_IRv2Variable* const v = _variable(main, "v");
    woort_IRv2Variable* const acc = _variable(main, "acc");
    woort_IRv2Variable* const i = _variable(main, "i");

    _store(e, v, _int(c, 0));
    _store(e, acc, _int(c, 0));
    _store(e, i, _int(c, 0));
    (void)woort_IRv2_cond_br(e, _less(e, _int(c, 0), _int(c, 1)),
        then_block, NULL, 0, else_block, NULL, 0);

    _store(then_block, v, _int(c, 1));
    (void)woort_IRv2_br(then_block, join, NULL, 0);
    _store(else_block, v, _int(c, 2));
    (void)woort_IRv2_br(else_block, join, NULL, 0);
    (void)woort_IRv2_br(join, loop, NULL, 0);

    /* 读取在循环头里创建（循环头在合流点之后，有两个前驱），循环体里存进另一个变量 */
    const woort_IRv2Value* const x = _load(loop, v);
    (void)woort_IRv2_cond_br(loop, _less(loop, _load(loop, i), _int(c, 3)),
        body, NULL, 0, exit_block, NULL, 0);

    _store(body, acc, x);
    _store(body, i, _add2(body, _load(body, i), _int(c, 1)));
    (void)woort_IRv2_br(body, loop, NULL, 0);

    /* 循环之后先写 v：合流点的参数此后只剩 acc 的实参这一个用途 */
    _store(exit_block, v, _int(c, 7));

    const woort_IRv2Value* const results[3] = {
        _load(exit_block, acc), _load(exit_block, v), _load(exit_block, i),
    };
    (void)woort_IRv2_ret(exit_block, woort_IRv2_mk_vec(exit_block, results, 3));
}

static void _build_read_later(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    woort_IRv2Block* const n = _block(main);
    woort_IRv2Block* const a = _block(main);
    woort_IRv2Block* const b = _block(main);

    woort_IRv2Variable* const v = _variable(main, "v");
    _store(e, v, _int(c, 1));
    const woort_IRv2Value* const old = _load(e, v);
    const woort_IRv2Value* const one = _add2(e, old, _int(c, 1));
    (void)woort_IRv2_br(e, n, NULL, 0);

    /* 读取在入口块里创建、在那里用过；这里比较之后、分支之前写变量 */
    const woort_IRv2Value* const cond = _less(n, old, _int(c, 10));
    _store(n, v, _int(c, 20));
    (void)woort_IRv2_cond_br(n, cond, a, NULL, 0, b, NULL, 0);

    const woort_IRv2Value* const yes[2] = { one, _int(c, 1) };
    const woort_IRv2Value* const no[2] = { one, _int(c, 2) };
    (void)woort_IRv2_ret(a, woort_IRv2_mk_vec(a, yes, 2));
    (void)woort_IRv2_ret(b, woort_IRv2_mk_vec(b, no, 2));
}

static void _build_read_later_call(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const f = _read_callee(c, "read_f", 10);
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    woort_IRv2Block* const n = _block(main);
    woort_IRv2Variable* const v = _variable(main, "v");
    _store(e, v, _int(c, 1));
    const woort_IRv2Value* const old = _load(e, v);
    const woort_IRv2Value* const one = _add2(e, old, _int(c, 1));
    (void)woort_IRv2_br(e, n, NULL, 0);

    /* t 只有一个用途，下沉进 f 的窗口槽，写之后才算 */
    const woort_IRv2Value* const t = _add2(n, old, _int(c, 5));
    _store(n, v, _int(c, 2));
    if (f == NULL)
        return;

    const woort_IRv2Value* const results[2] = { one, _call1(n, f, t) };
    (void)woort_IRv2_ret(n, woort_IRv2_mk_vec(n, results, 2));
}

/*
 * f(x) = { v = 1; old = v; G：once(flag, T); v = 5; flag = 2; 返回 0；T：v = 6; 返回 old + 1 }，不内联。
 * 入口调用两次：第一次抢到初始化（flag 初值 0），第二次从 once 的边进 T。那条边在 G 里写 v 之前出去，
 * T 里写了 v 才用到读取
 */
static void _build_read_once(woort_IRv2Compiler* c)
{
    woort_IRv2Global* const flag = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "read_flag");
    _NOT_NULL(flag);
    if (flag == NULL)
        return;

    woort_IRv2Block* body = NULL;
    woort_IRv2Function* const f = _function(c, "read_once", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &body);
    if (f == NULL)
        return;

    woort_IRv2_function_set_inline(f, WOORT_IRv2_INLINE_NEVER);
    woort_IRv2Block* const g = _block(f);
    woort_IRv2Block* const t = _block(f);
    woort_IRv2Variable* const v = _variable(f, "v");
    if (g == NULL || t == NULL || v == NULL)
        return;

    _store(body, v, _int(c, 1));
    const woort_IRv2Value* const old = _load(body, v);
    (void)woort_IRv2_br(body, g, NULL, 0);

    (void)woort_IRv2_once(g, flag, t);
    _store(g, v, _int(c, 5));
    (void)woort_IRv2_store(g, flag, _int(c, 2));
    (void)woort_IRv2_ret(g, _int(c, 0));

    _store(t, v, _int(c, 6));
    (void)woort_IRv2_ret(t, _add2(t, old, _int(c, 1)));

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    const woort_IRv2Value* const results[2] = { _call1(e, f, _int(c, 0)), _call1(e, f, _int(c, 0)) };
    if (results[0] != NULL && results[1] != NULL)
        (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

/*
 * 后继块 b 比入口块 e 先构建并先创建变量读取：_merge_blocks 把 b 并入 e 之后，
 * f->m_values 里位于块后半段的读取（m_def_op 更大）排在前半段的读取之前。
 *   - merged order cache：同一变量在 b 里读取（后面不再写），在 e 里读取之后有写并紧跟使用；
 *     found[] 缓存不能因先看到 b 的 UINT32_MAX 而漏掉 e 里的写。
 *   - merged order snapshot：两个需要保留读取点值的读取分别放在 b 与 e 里（不同变量），
 *     b 的读取创建在前、位置在后；m_snapshots 仍须按读取位置排序。
 */
static void _build_read_merged_order_cache(woort_IRv2Compiler* c)
{
    woort_IRv2Global* const g = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "read_merge_cache_g");
    _NOT_NULL(g);
    if (g == NULL)
        return;

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    (void)woort_IRv2_store(e, g, _int(c, 100));

    woort_IRv2Block* const b = _block(main);
    woort_IRv2Variable* const v = _variable(main, "v");
    if (b == NULL || v == NULL)
        return;

    const woort_IRv2Value* const r_b = _load(b, v);
    const woort_IRv2Value* const out = woort_IRv2_load(b, g);
    const woort_IRv2Value* const tail[2] = { out, r_b };
    (void)woort_IRv2_ret(b, woort_IRv2_mk_vec(b, tail, 2));

    _store(e, v, woort_IRv2_load(e, g));
    const woort_IRv2Value* const r_a = _load(e, v);
    _store(e, v, _add2(e, woort_IRv2_load(e, g), _int(c, 5)));
    (void)woort_IRv2_store(e, g, r_a);
    (void)woort_IRv2_br(e, b, NULL, 0);
}

static void _build_read_merged_order_snapshot(woort_IRv2Compiler* c)
{
    woort_IRv2Global* const g = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "read_merge_snap_g");
    _NOT_NULL(g);
    if (g == NULL)
        return;

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    (void)woort_IRv2_store(e, g, _int(c, 100));

    woort_IRv2Block* const b = _block(main);
    woort_IRv2Variable* const v1 = _variable(main, "v1");
    woort_IRv2Variable* const v2 = _variable(main, "v2");
    if (b == NULL || v1 == NULL || v2 == NULL)
        return;

    const woort_IRv2Value* const r_b = _load(b, v2);
    _store(b, v2, _add2(b, woort_IRv2_load(b, g), _int(c, 7)));
    const woort_IRv2Value* const out = woort_IRv2_load(b, g);
    const woort_IRv2Value* const tail[2] = { out, r_b };
    (void)woort_IRv2_ret(b, woort_IRv2_mk_vec(b, tail, 2));

    const woort_IRv2Value* const init = woort_IRv2_load(e, g);
    _store(e, v1, init);
    _store(e, v2, init);
    const woort_IRv2Value* const r_a = _load(e, v1);
    _store(e, v1, _add2(e, woort_IRv2_load(e, g), _int(c, 5)));
    (void)woort_IRv2_store(e, g, r_a);
    (void)woort_IRv2_br(e, b, NULL, 0);
}

typedef void (*ReadBuild)(woort_IRv2Compiler*);

typedef struct ReadProgram
{
    const char* m_name;
    ReadBuild m_build;
    const long long* m_expected;
    int m_count;

} ReadProgram;

static const long long WOORT_EXPECTED_READ_STRAIGHT[5] = { 2, 3, 11, 2, 1 };
static const long long WOORT_EXPECTED_READ_CALL[1] = { 111 };
static const long long WOORT_EXPECTED_READ_COND[1] = { 1 };
static const long long WOORT_EXPECTED_READ_BLOCKS[4] = { 1, 2, 2, 30 };
static const long long WOORT_EXPECTED_READ_LOOPS[5] = { 7, 24, 10, 3, 0 };
static const long long WOORT_EXPECTED_READ_HEAD[3] = { 3, 3, 3 };
static const long long WOORT_EXPECTED_READ_JOIN[3] = { 1, 7, 3 };
static const long long WOORT_EXPECTED_READ_LATER[2] = { 2, 1 };
static const long long WOORT_EXPECTED_READ_LATER_CALL[2] = { 2, 16 };
static const long long WOORT_EXPECTED_READ_ONCE[2] = { 0, 2 };
static const long long WOORT_EXPECTED_READ_MERGED_ORDER_CACHE[2] = { 100, 105 };
static const long long WOORT_EXPECTED_READ_MERGED_ORDER_SNAPSHOT[2] = { 100, 100 };

static const ReadProgram WOORT_READ_PROGRAMS[] = {
    { "straight", &_build_read_straight, WOORT_EXPECTED_READ_STRAIGHT, 5 },
    { "call", &_build_read_call, WOORT_EXPECTED_READ_CALL, 1 },
    { "nested", &_build_read_nested, WOORT_EXPECTED_READ_CALL, 1 },
    { "cond", &_build_read_cond, WOORT_EXPECTED_READ_COND, 1 },
    { "cast cond", &_build_read_castcond, WOORT_EXPECTED_READ_CASTCOND, 2 },
    { "blocks", &_build_read_blocks, WOORT_EXPECTED_READ_BLOCKS, 4 },
    { "loops", &_build_read_loops, WOORT_EXPECTED_READ_LOOPS, 5 },
    { "head", &_build_read_head, WOORT_EXPECTED_READ_HEAD, 3 },
    { "join", &_build_read_join, WOORT_EXPECTED_READ_JOIN, 3 },
    { "later", &_build_read_later, WOORT_EXPECTED_READ_LATER, 2 },
    { "later call", &_build_read_later_call, WOORT_EXPECTED_READ_LATER_CALL, 2 },
    { "once", &_build_read_once, WOORT_EXPECTED_READ_ONCE, 2 },
    { "merged order cache", &_build_read_merged_order_cache, WOORT_EXPECTED_READ_MERGED_ORDER_CACHE, 2 },
    { "merged order snapshot", &_build_read_merged_order_snapshot, WOORT_EXPECTED_READ_MERGED_ORDER_SNAPSHOT, 2 },
};

/* 当前要建的程序，以及要不要开调试变量模式 */
static const ReadProgram* WOORT_READ_PROGRAM;
static bool s_read_debug;

static void _build_read(woort_IRv2Compiler* c)
{
    if (s_read_debug)
        woort_IRv2_set_debug_variables(c, true);
    WOORT_READ_PROGRAM->m_build(c);
}

/* 每个程序按普通模式与调试变量模式各跑一遍（解释器与 JIT） */
static void _test_reads(void)
{
    for (size_t k = 0; k < sizeof(WOORT_READ_PROGRAMS) / sizeof(WOORT_READ_PROGRAMS[0]); ++k)
    {
        WOORT_READ_PROGRAM = &WOORT_READ_PROGRAMS[k];

        char tag[64];
        (void)snprintf(tag, sizeof(tag), "read %s", WOORT_READ_PROGRAM->m_name);
        _run_both(tag, &_build_read, NULL, NULL, WOORT_READ_PROGRAM->m_expected, WOORT_READ_PROGRAM->m_count);

        (void)snprintf(tag, sizeof(tag), "read %s(debug variables)", WOORT_READ_PROGRAM->m_name);
        s_read_debug = true;
        _run_both(tag, &_build_read, NULL, NULL, WOORT_READ_PROGRAM->m_expected, WOORT_READ_PROGRAM->m_count);
        s_read_debug = false;
    }
}

/* ========== 15. 调试等级 ========== */

/*
 * woort_IRv2_compiler() 的调试等级决定 CodeEnv 带多少调试信息：
 *   NONE       只有边界表（条目没有名字，JIT 按它枚举函数），调用栈里脚本帧报 <unknown>；
 *   FUNCTIONS  只有函数名：边界表与 FULL 的相同，没有源码位置，没有变量与静态变量的名字；
 *   LOCATIONS  有函数名与源码位置：边界表与源码映射都和 FULL 的相同，没有变量与静态变量的名字；
 *   FULL       全都带；
 *   DEFAULT    跟随运行期设置（_woort_setting_get_default_debug_level，命令行 --woort-debug-level）。
 * 等级只决定记什么：同一个程序各等级下的字节码逐字节相同，运行结果相同。
 *
 * step_<等级>(x: int) -> int { x 取调试名；acc = x + 1；调原生函数记下调用栈；return acc }
 *   不内联，调用栈里才有它这一帧。名字带上等级：断点按名字在全部 CodeEnv 里找，前面用例留下的、
 *   还没回收的 CodeEnv 里的同名函数会混进来，各等级的名字分开才查得准。
 * main() { counter 是有名字的静态槽；total = step(41)；counter = total；调原生函数记下调用栈；return [total] }
 * 两个函数都带源码位置。原生函数带着库名与符号名声明：这两个名字不是调试信息，哪个等级都留着，
 * 存档读回靠它们按名字取回函数。
 */
static const long long WOORT_EXPECTED_LEVELS[1] = { 42 };

/* 四个具体的等级，由低到高 */
static const woort_IRv2DebugLevel WOORT_LEVEL_VALUES[4] = {
    WOORT_IRv2_DEBUG_NONE, WOORT_IRv2_DEBUG_FUNCTIONS, WOORT_IRv2_DEBUG_LOCATIONS,
    WOORT_IRv2_DEBUG_FULL,
};

static const char* const WOORT_LEVEL_NAMES[4] = { "none", "functions", "locations", "full" };

/*
 * 原生函数的库名与符号名。这两个名字不是调试信息：哪个等级都随常量留着，存档按它们记，
 * 读回时按库名取库、按符号名取函数。库是 _test_debug_levels 登记的伪库（woort_dylib_fake），
 * 表里就是那个原生函数。
 */
static const char* const WOORT_LEVEL_LIBRARY = "test_irv2_levels";
static const char* const WOORT_LEVEL_SYMBOL = "level_trace_native";
static const char* const WOORT_LEVEL_CLOSURE_SYMBOL = "level_add1_native";
static const char* const g_level_library_2 = "test_irv2_levels_2";
static const char* const g_level_symbol_2 = "level_mul2_native";

/* OPTIONAL: 只在 _test_debug_levels 进行期间登记 */
static woort_Dylib* s_level_lib;
static woort_Dylib* s_level_lib_2;

/* level 在 g_level_values 里的下标；level 是四个具体等级之一 */
WOORT_NODISCARD static size_t _level_index(woort_IRv2DebugLevel level)
{
    size_t k = 0;

    while (WOORT_LEVEL_VALUES[k] != level)
        ++k;

    return k;
}

/* 被调函数的名字：step_none / step_functions / step_locations / step_full。指向静态缓冲区，下一次调用会改写 */
WOORT_NODISCARD static const char* _level_step_name(woort_IRv2DebugLevel level)
{
    static char name[24];

    (void)snprintf(name, sizeof(name), "step_%s", WOORT_LEVEL_NAMES[_level_index(level)]);
    return name;
}

/*
 * 这一次建程序用的等级（四个具体等级之一），决定被调函数的名字：_level_compile 按它要编的等级设置，
 * 经 _run_both 跑的时候由用例与 g_debug_level 一起设置。
 */
static woort_IRv2DebugLevel s_level_build_level;

/*
 * woort_init 之后运行期设置的取值：Debug 构建全留，Release 构建留函数名与源码位置；
 * 手动带 --woort-debug-level <n> 运行时是命令行给的（见 main：取值就是枚举值 0..4，
 * 0 即 DEFAULT，用构建的默认等级；别的值由 woort_init 报错退出）。
 */
#ifdef NDEBUG
static woort_IRv2DebugLevel s_expected_debug_level = WOORT_IRv2_DEBUG_LOCATIONS;
#else
static woort_IRv2DebugLevel s_expected_debug_level = WOORT_IRv2_DEBUG_FULL;
#endif

/*
 * 按 level 建程序并 finish，debug_variables 为真时开调试变量模式。
 * 编译器经 out_c 交回，由调用方 close；返回的 CodeEnv 由调用方 drop。
 */
WOORT_NODISCARD static woort_CodeEnv* _level_compile(
    Build build,
    woort_IRv2DebugLevel level,
    bool debug_variables,
    woort_IRv2Compiler** out_c)
{
    woort_IRv2Compiler* const c = woort_IRv2_compiler(level);

    *out_c = c;
    if (c == NULL)
    {
        _fail("compiler: out of memory");
        return NULL;
    }

    /* DEFAULT 跟随此时的运行期设置（调用方刚设好） */
    s_level_build_level = level != WOORT_IRv2_DEBUG_DEFAULT ? level : _woort_setting_get_default_debug_level();

    build(c);
    if (debug_variables)
        woort_IRv2_set_debug_variables(c, true);

    woort_CodeEnv* cenv = NULL;

    if (!woort_IRv2_finish(c, &cenv))
        _fail("finish failed");

    return cenv;
}

/* 同一个程序按各等级编出来的八个编译器与 CodeEnv */
typedef struct LevelSet
{
    /* 0..3：显式的 NONE / FUNCTIONS / LOCATIONS / FULL；4..7：DEFAULT，编译时运行期设置依次是这四个等级 */
    woort_CodeEnv* m_cenv[8];
    woort_IRv2Compiler* m_compiler[8];

} LevelSet;

static void _level_compile_set(LevelSet* set, Build build, bool debug_variables)
{
    memset(set, 0, sizeof(*set));

    for (size_t k = 0; k < 4; ++k)
        set->m_cenv[k] = _level_compile(build, WOORT_LEVEL_VALUES[k], debug_variables, &set->m_compiler[k]);

    /* DEFAULT 跟随运行期设置：设置依次取四个等级，编完恢复 */
    const woort_IRv2DebugLevel saved = _woort_setting_get_default_debug_level();

    for (size_t k = 0; k < 4; ++k)
    {
        _woort_setting_set_default_debug_level(WOORT_LEVEL_VALUES[k]);
        set->m_cenv[4 + k] =
            _level_compile(build, WOORT_IRv2_DEBUG_DEFAULT, debug_variables, &set->m_compiler[4 + k]);
    }

    _woort_setting_set_default_debug_level(saved);
}

static void _level_free_set(LevelSet* set)
{
    for (size_t k = 0; k < 8; ++k)
    {
        if (set->m_cenv[k] != NULL)
            woort_CodeEnv_drop(set->m_cenv[k]);
        if (set->m_compiler[k] != NULL)
            woort_IRv2_close(set->m_compiler[k]);
    }
}

/* 函数 name 的变量位置区间里有没有叫 wanted 的 */
WOORT_NODISCARD static int _level_has_local(const woort_CodeEnv* cenv, const char* name, const char* wanted)
{
    for (size_t i = 0; i < _woort_vector_size(&cenv->m_function_boundaries); ++i)
    {
        const woort_FunctionBoundary_t* const boundary =
            (const woort_FunctionBoundary_t*)_woort_vector_at((woort_Vector_t*)&cenv->m_function_boundaries, i);

        if (boundary->m_name == NULL || strcmp(boundary->m_name, name) != 0)
            continue;

        /* OPTIONAL */ const woort_Vector_t* bucket = NULL;

        if (!_woort_CodeEnv_find_local_vars_by_boundary(cenv, boundary, &bucket))
            return 0;

        for (size_t j = 0; j < _woort_vector_size(bucket); ++j)
        {
            const woort_VarLocation_t* const location =
                (const woort_VarLocation_t*)_woort_vector_at((woort_Vector_t*)bucket, j);

            if (strcmp(location->m_name, wanted) == 0)
                return 1;
        }
    }

    return 0;
}

/*
 * 源码映射里有没有 levels.wo 第 line 行起的条目：_build_levels 的两个位置，
 * 被调函数在第 3 行，main 在第 10 行
 */
WOORT_NODISCARD static int _level_has_source_line(const woort_CodeEnv* cenv, uint32_t line)
{
    const woort_SourceMap_t* const map = &cenv->m_pdb.m_source_map;

    for (uint32_t i = 0; i < map->m_entry_count; ++i)
    {
        const woort_SourceLocation* const location = &map->m_entries[i].m_location;

        if (location->m_begin_line == line && location->m_filepath != NULL &&
            strcmp(location->m_filepath, "levels.wo") == 0)
            return 1;
    }

    return 0;
}

/*
 * cenv 的调试信息是不是 level 该有的样子：函数边界表每个等级都有（JIT 按它枚举函数），
 * 函数名 NONE 没有、其余等级都有；源码位置 LOCATIONS 起才有（核对到文件与行）；
 * 变量的位置、静态变量的名字只有 FULL 有。原生函数的库名与符号名哪个等级都留着。
 */
static void _level_check_info(const char* which, const woort_CodeEnv* cenv, woort_IRv2DebugLevel level)
{
    if (cenv == NULL)
        return;

    /* 边界表的顺序是创建顺序：先建的是被调函数 */
    const char* const step = _level_step_name(level);
    const size_t functions = _woort_vector_size(&cenv->m_function_boundaries);
    const int has_function_names = level != WOORT_IRv2_DEBUG_NONE;
    size_t locals = 0;
    int names_ok = functions == 2;

    for (size_t i = 0; i < functions && i < 2; ++i)
    {
        const woort_FunctionBoundary_t* const boundary =
            (const woort_FunctionBoundary_t*)_woort_vector_at((woort_Vector_t*)&cenv->m_function_boundaries, i);

        if (has_function_names)
        {
            if (boundary->m_name == NULL || strcmp(boundary->m_name, i == 0 ? step : "main") != 0)
                names_ok = 0;
        }
        else if (boundary->m_name != NULL)
            names_ok = 0;

        /* OPTIONAL */ const woort_Vector_t* bucket = NULL;

        if (_woort_CodeEnv_find_local_vars_by_boundary(cenv, boundary, &bucket))
            locals += _woort_vector_size(bucket);
    }

    const int has_source =
        _level_has_source_line(cenv, 3) && _level_has_source_line(cenv, 10);
    const int has_statics = _woort_vector_size(&cenv->m_pdb.m_static_var_debug_info) != 0;
    const int named = _level_has_local(cenv, step, "x") && _level_has_local(cenv, step, "acc") &&
        _level_has_local(cenv, "main", "total");

    const int located = level >= WOORT_IRv2_DEBUG_LOCATIONS;
    const int full = level == WOORT_IRv2_DEBUG_FULL;

    /* 原生函数的常量记着库名与符号名 */
    size_t natives = 0;

    for (size_t i = 0; i < _woort_vector_size(&cenv->m_const_records); ++i)
    {
        const woort_ConstRecord_t* const record =
            (const woort_ConstRecord_t*)_woort_vector_at((woort_Vector_t*)&cenv->m_const_records, i);

        if (record->m_type == WOORT_CONST_TYPE_EXTERN_FUNC &&
            record->m_lib_name != NULL && strcmp(record->m_lib_name, WOORT_LEVEL_LIBRARY) == 0 &&
            record->m_func_name != NULL && strcmp(record->m_func_name, WOORT_LEVEL_SYMBOL) == 0)
            ++natives;
    }

    char what[96];

    (void)snprintf(what, sizeof(what), "debug levels: %s: function boundaries", which);
    _check_int(what, (long long)functions, 2);

    (void)snprintf(what, sizeof(what), "debug levels: %s: function names", which);
    _check_int(what, names_ok, 1);

    (void)snprintf(what, sizeof(what), "debug levels: %s: source locations", which);
    _check_int(what, has_source, located);

    (void)snprintf(what, sizeof(what), "debug levels: %s: variable locations", which);
    _check_int(what, locals != 0 ? 1 : 0, full);

    (void)snprintf(what, sizeof(what), "debug levels: %s: named variables", which);
    _check_int(what, named, full);

    (void)snprintf(what, sizeof(what), "debug levels: %s: static variable names", which);
    _check_int(what, has_statics, full);

    (void)snprintf(what, sizeof(what), "debug levels: %s: native library and symbol names", which);
    _check_int(what, (long long)natives, 1);
}

/* set 里的八个 CodeEnv 字节码相同 */
static void _level_check_same_code(const LevelSet* set)
{
    if (set->m_cenv[0] == NULL)
        return;

    const size_t length = (size_t)(set->m_cenv[0]->m_code_end - set->m_cenv[0]->m_code_begin);

    for (size_t k = 1; k < 8; ++k)
    {
        if (set->m_cenv[k] == NULL)
            continue;

        const char* const which = k < 4 ? WOORT_LEVEL_NAMES[k] : "default";
        const size_t other = (size_t)(set->m_cenv[k]->m_code_end - set->m_cenv[k]->m_code_begin);

        if (other != length)
            _fail("debug levels: %s emits %u words, NONE emits %u",
                which, (unsigned)other, (unsigned)length);
        else if (memcmp(set->m_cenv[0]->m_code_begin, set->m_cenv[k]->m_code_begin,
                length * sizeof(woort_Bytecode)) != 0)
            _fail("debug levels: %s emits different instructions", which);
    }
}

/*
 * locations 的源码映射与 full 的逐条相同：条数、字节码偏移、文件与起止行列。
 * 路径各是自己那个 CodeEnv 里的副本，按内容比。
 */
static void _level_check_same_source(
    const char* which,
    const woort_CodeEnv* locations,
    const woort_CodeEnv* full)
{
    if (locations == NULL || full == NULL)
        return;

    const woort_SourceMap_t* const lower = &locations->m_pdb.m_source_map;
    const woort_SourceMap_t* const upper = &full->m_pdb.m_source_map;

    if (lower->m_entry_count != upper->m_entry_count)
    {
        _fail("debug levels: %s: source map has %u entries, FULL has %u",
            which, (unsigned)lower->m_entry_count, (unsigned)upper->m_entry_count);
        return;
    }

    for (uint32_t i = 0; i < lower->m_entry_count; ++i)
    {
        const woort_SourceLocation* const a = &lower->m_entries[i].m_location;
        const woort_SourceLocation* const b = &upper->m_entries[i].m_location;

        if (lower->m_entries[i].m_bytecode_offset != upper->m_entries[i].m_bytecode_offset ||
            strcmp(a->m_filepath, b->m_filepath) != 0 || a->m_begin_line != b->m_begin_line ||
            a->m_begin_column != b->m_begin_column || a->m_end_line != b->m_end_line ||
            a->m_end_column != b->m_end_column)
            _fail("debug levels: %s: source map entry %u differs from FULL", which, (unsigned)i);
    }
}

/* 原生函数记下的调用它的脚本帧（第 1 层）与它自己的原生帧（第 0 层） */
static size_t s_level_trace_stops;
static char s_level_native_name[2][32];
static char s_level_native_lib[2][32];
static int s_level_native_located[2];
static char s_level_frame_name[2][16];
static int s_level_frame_located[2];
static char s_level_frame_file[2][16];
static size_t s_level_frame_line[2];

static woort_api _level_trace_native(void)
{
    if (s_level_trace_stops < 2)
    {
        const size_t stop = s_level_trace_stops;
        woort_VMRuntime_TraceCallstack_Iter iter;
        woort_VMRuntime_TraceCallstack frame;

        /* 第 0 层是这个原生函数自己，第 1 层是调用它的脚本函数 */
        woort_VMRuntime_trace_begin(woort_VMRuntime_current(), &iter);
        if (woort_VMRuntime_trace_next(&iter, &frame))
        {
            (void)snprintf(s_level_native_name[stop], sizeof(s_level_native_name[stop]), "%s",
                frame.m_function_name != NULL ? frame.m_function_name : "<unknown>");
            (void)snprintf(s_level_native_lib[stop], sizeof(s_level_native_lib[stop]), "%s",
                frame.m_file_or_lib_name != NULL ? frame.m_file_or_lib_name : "<none>");
            s_level_native_located[stop] = frame.m_has_location ? 1 : 0;
        }

        if (woort_VMRuntime_trace_next(&iter, &frame))
        {
            (void)snprintf(s_level_frame_name[stop], sizeof(s_level_frame_name[stop]), "%s",
                frame.m_function_name != NULL ? frame.m_function_name : "<unknown>");
            s_level_frame_located[stop] = frame.m_has_location ? 1 : 0;
            (void)snprintf(s_level_frame_file[stop], sizeof(s_level_frame_file[stop]), "%s",
                frame.m_file_or_lib_name != NULL ? frame.m_file_or_lib_name : "<none>");
            s_level_frame_line[stop] = frame.m_location_begin[0];
        }
        else
            (void)snprintf(s_level_frame_name[stop], sizeof(s_level_frame_name[stop]), "<no caller>");

        ++s_level_trace_stops;
    }

    return woort_ret_void();
}

static woort_api _level_native_add1(void)
{
    return woort_ret_int(woort_int(0) + 1);
}

static woort_api _level_native_mul2(void)
{
    return woort_ret_int(woort_int(0) * 2);
}

/* 上面说的那个程序。原生函数带着库名与符号名声明（见 g_level_library） */
static void _build_levels(woort_IRv2Compiler* c)
{
    woort_IRv2Native* const trace =
        woort_IRv2_native(c, &_level_trace_native, NULL, WOORT_LEVEL_LIBRARY, WOORT_LEVEL_SYMBOL);
    woort_IRv2Global* const counter = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "counter");

    /* step_<等级>(x: int) -> int */
    woort_IRv2Block* body = NULL;
    woort_IRv2Function* const step =
        _function(c, _level_step_name(s_level_build_level), WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &body);

    _NOT_NULL(counter);
    if (step == NULL || counter == NULL || trace == NULL)
        return;

    woort_IRv2_function_set_inline(step, WOORT_IRv2_INLINE_NEVER);

    if (!woort_IRv2_push_srcloc(step, "levels.wo", 3, 0, 3, 20) ||
        !woort_IRv2_set_debug_name(step, woort_IRv2_param(step, 0), "x"))
    {
        _fail("debug levels: step: srcloc / debug name: out of memory");
    }

    woort_IRv2Variable* const acc = _variable(step, "acc");

    if (acc == NULL)
        return;

    _store(body, acc, _add2(body, woort_IRv2_param(step, 0), _int(c, 1)));
    (void)woort_IRv2_call_native(body, trace, NULL, 0, NULL);
    (void)woort_IRv2_ret(body, _load(body, acc));

    /* main() */
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);

    if (main == NULL)
        return;

    (void)woort_IRv2_push_srcloc(main, "levels.wo", 10, 0, 10, 40);

    woort_IRv2Variable* const total = _variable(main, "total");

    if (total == NULL)
        return;

    _store(e, total, _call1(e, step, _int(c, 41)));
    (void)woort_IRv2_store(e, counter, _load(e, total));
    (void)woort_IRv2_call_native(e, trace, NULL, 0, NULL);

    const woort_IRv2Value* const result[1] = { _load(e, total) };

    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
}

static void _level_trace_reset(woort_CodeEnv* cenv)
{
    (void)cenv;

    s_level_trace_stops = 0;
    memset(s_level_native_name, 0, sizeof(s_level_native_name));
    memset(s_level_native_lib, 0, sizeof(s_level_native_lib));
    memset(s_level_native_located, 0, sizeof(s_level_native_located));
    memset(s_level_frame_name, 0, sizeof(s_level_frame_name));
    memset(s_level_frame_located, 0, sizeof(s_level_frame_located));
    memset(s_level_frame_file, 0, sizeof(s_level_frame_file));
    memset(s_level_frame_line, 0, sizeof(s_level_frame_line));
}

/*
 * 第 i 次原生调用的脚本帧：名字是 expected；located 为假时没有源码位置，
 * 为真时在 levels.wo 的第 line 行（0 起始，located 为假时不用）
 */
static void _level_check_frame(size_t i, const char* expected, int located, uint32_t line)
{
    char what[80];

    (void)snprintf(what, sizeof(what), "debug levels: frame calling the native function, stop %u", (unsigned)i);

    if (strcmp(s_level_frame_name[i], expected) != 0)
        _fail("%s: got \"%s\", expected \"%s\"", what, s_level_frame_name[i], expected);

    (void)snprintf(what, sizeof(what), "debug levels: that frame has a source location, stop %u", (unsigned)i);
    _check_int(what, s_level_frame_located[i], located);

    if (!located)
        return;

    (void)snprintf(what, sizeof(what), "debug levels: that frame's source file, stop %u", (unsigned)i);

    if (strcmp(s_level_frame_file[i], "levels.wo") != 0)
        _fail("%s: got \"%s\", expected \"levels.wo\"", what, s_level_frame_file[i]);

    (void)snprintf(what, sizeof(what), "debug levels: that frame's source line, stop %u", (unsigned)i);
    _check_int(what, (long long)s_level_frame_line[i], (long long)line);
}

/*
 * 跑之后：两次原生调用各记下调用它的脚本帧，名字与位置随等级。
 * 函数名 NONE 没有、其余等级都有；源码位置 LOCATIONS 起才有：第 0 次停在被调函数里
 * （levels.wo 第 3 行），第 1 次停在 main 里（第 10 行）。
 */
static void _check_level_trace(woort_CodeEnv* cenv)
{
    (void)cenv;

    const int named = s_debug_level != WOORT_IRv2_DEBUG_NONE;
    const int located = s_debug_level >= WOORT_IRv2_DEBUG_LOCATIONS;

    _check_int("debug levels: native calls seen", (long long)s_level_trace_stops, 2);
    _level_check_frame(0, !named ? "<unknown>" : _level_step_name(s_debug_level), located, 3);
    _level_check_frame(1, !named ? "<unknown>" : "main", located, 10);
}

/*
 * 被调函数没有压源码位置：函数名照旧进调试信息，它的帧报得出是哪个函数、报不出位置，
 * 带源码位置的等级（LOCATIONS、FULL）上也是这样（LIR 编出来的函数一直如此：函数边界总有，
 * 源码映射可有可无）。main 带位置。
 * plain(x: int) -> int { 调原生函数记下调用栈；return x }
 * main() { r = plain(1)；调原生函数记下调用栈；return [r] }
 */
static const long long WOORT_EXPECTED_LEVEL_UNLOCATED[1] = { 1 };

static void _build_level_unlocated(woort_IRv2Compiler* c)
{
    woort_IRv2Native* const trace =
        woort_IRv2_native(c, &_level_trace_native, NULL, WOORT_LEVEL_LIBRARY, WOORT_LEVEL_SYMBOL);

    /* 先建被调函数：它的代码排在最前面，查位置时前面没有别的函数的条目 */
    woort_IRv2Block* body = NULL;
    woort_IRv2Function* const plain = _function(c, "plain", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &body);

    _NOT_NULL(plain);
    if (plain == NULL || trace == NULL)
        return;

    woort_IRv2_function_set_inline(plain, WOORT_IRv2_INLINE_NEVER);
    (void)woort_IRv2_call_native(body, trace, NULL, 0, NULL);
    (void)woort_IRv2_ret(body, woort_IRv2_param(plain, 0));

    /* main() */
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);

    if (main == NULL)
        return;

    (void)woort_IRv2_push_srcloc(main, "levels.wo", 20, 0, 20, 40);

    const woort_IRv2Value* const result[1] = { _call1(e, plain, _int(c, 1)) };

    (void)woort_IRv2_call_native(e, trace, NULL, 0, NULL);
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
}

/* 跑之后（_build_level_unlocated）：第 0 次的脚本帧只有函数名，第 1 次在 main 里，有位置 */
static void _check_level_unlocated(woort_CodeEnv* cenv)
{
    (void)cenv;

    const int named = s_debug_level != WOORT_IRv2_DEBUG_NONE;
    const int located = s_debug_level >= WOORT_IRv2_DEBUG_LOCATIONS;

    _check_int("debug levels(unlocated): native calls seen", (long long)s_level_trace_stops, 2);
    _level_check_frame(0, !named ? "<unknown>" : "plain", 0, 0);
    _level_check_frame(1, !named ? "<unknown>" : "main", located, 20);
}

static woort_WAIPO_Debugger* s_level_debugger;
static int s_level_breakpoint_set; /* 这一遍按函数名在被调函数的入口设上了断点 */
static size_t s_level_stops;       /* 停在它入口的次数 */
static size_t s_level_hits;        /* 停点处按名字读到的变量的个数 */

WOORT_NODISCARD static bool _level_count_variable(const woort_WAIPO_Debugger_VariableInfo* info, void* userdata)
{
    (void)info;
    (void)userdata;

    ++s_level_hits;
    return true;
}

/* 停在被调函数的入口：x 是参数槽里的实参，acc 还没有值，counter 是静态槽 */
WOORT_NODISCARD static woort_WAIPO_TrapEndBehavior _level_trap(
    woort_WAIPO_Debugger* debugger,
    woort_VMRuntime* vm)
{
    (void)vm;

    ++s_level_stops;

    (void)woort_WAIPO_Debugger_do_get_variable_by_name(debugger, "x", &_level_count_variable, NULL);
    (void)woort_WAIPO_Debugger_do_get_variable_by_name(debugger, "acc", &_level_count_variable, NULL);
    (void)woort_WAIPO_Debugger_do_get_variable_by_name(debugger, "counter", &_level_count_variable, NULL);
    return WOORT_WAIPO_TRAP_CONTINUE;
}

/*
 * 跑之前：按函数名在被调函数的入口设断点。断点按名字在全部 CodeEnv 里找；函数名带着等级，
 * NONE 下没有哪个 CodeEnv 里有叫这个名字的函数，设不上。
 */
static void _level_set_breakpoint(woort_CodeEnv* cenv)
{
    (void)cenv;

    s_level_stops = 0;
    s_level_hits = 0;

    woort_WAIPO_Debugger_BreakpointId id = 0;

    s_level_breakpoint_set =
        woort_WAIPO_Debugger_set_function_breakpoint(s_level_debugger, _level_step_name(s_debug_level), &id) ? 1 : 0;
}

/*
 * 跑之后：函数名留着（NONE 之外）就设得上断点、停得下；变量只有 FULL 读得到，
 * SSA 模式下是 x 与 counter（2 个），调试变量模式下 acc 也覆盖整个函数（3 个）。NONE 下设不上，一次也没停。
 */
static bool s_level_build_debug_vars;

static void _check_level_debugger(woort_CodeEnv* cenv)
{
    (void)cenv;

    woort_WAIPO_Debugger_clear_breakpoint(s_level_debugger);

    const int named = s_debug_level != WOORT_IRv2_DEBUG_NONE;
    const int full = s_debug_level == WOORT_IRv2_DEBUG_FULL;
    const long long expected_hits = !full ? 0 : s_level_build_debug_vars ? 3 : 2;

    _check_int("debug levels: function breakpoint by name", s_level_breakpoint_set, named);
    _check_int("debug levels: stops at the entry of the callee", (long long)s_level_stops, named ? 1 : 0);
    _check_int("debug levels: variables read by name at the stop", (long long)s_level_hits, expected_hits);
}

/* finish 之后：存成二进制再读回来，返回读回来的那个（失败已经记下了，照旧返回原来的） */
WOORT_NODISCARD static woort_CodeEnv* _level_roundtrip(woort_CodeEnv* cenv)
{
    void* buffer = NULL;
    size_t length = 0;
    woort_CodeEnv* restored = NULL;

    if (!woort_CodeEnv_save_binary(cenv, &buffer, &length))
        _fail("debug levels: save_binary failed");
    else
    {
        woort_VFile* file = NULL;

        if (!woort_vfile_open_reader(buffer, length, &file))
            _fail("debug levels: woort_vfile_open_reader failed");
        else
        {
            const woort_CodeEnv_RestoreResult result = woort_CodeEnv_restore_binary(file, &restored);

            if (result != WOORT_CODEENV_RESTORE_OK)
            {
                _fail("debug levels: restore_binary failed: %d", (int)result);
                restored = NULL;
            }

            woort_vfile_close(file);
        }
    }

    woort_free(buffer);

    if (restored == NULL)
        return cenv;

    woort_CodeEnv_drop(cenv);
    return restored;
}

/* 跑之后：读回来的 CodeEnv 的调试信息与存进去的一样 */
static void _check_level_restored(woort_CodeEnv* cenv)
{
    _level_check_info("restored", cenv, s_debug_level);
}

/*
 * 读回来再跑之后：调试信息与存进去的一样；原生函数按库名与符号名取了回来，照旧被调到两次，
 * 调用栈里原生帧与脚本帧的名字与位置都符合预期
 */
static void _check_level_roundtrip(woort_CodeEnv* cenv)
{
    _check_level_restored(cenv);
    _check_level_trace(cenv);

    /* 读回时经 woort_dylib_load_func 解析过原生符号，所以第 0 层原生帧也能报出函数名与库名 */
    for (size_t i = 0; i < 2; ++i)
    {
        if (strcmp(s_level_native_name[i], WOORT_LEVEL_SYMBOL) != 0)
            _fail("debug levels(round trip): native frame name stop %u: got \"%s\", expected \"%s\"",
                (unsigned)i, s_level_native_name[i], WOORT_LEVEL_SYMBOL);
        if (strcmp(s_level_native_lib[i], WOORT_LEVEL_LIBRARY) != 0)
            _fail("debug levels(round trip): native frame lib stop %u: got \"%s\", expected \"%s\"",
                (unsigned)i, s_level_native_lib[i], WOORT_LEVEL_LIBRARY);
        _check_int("debug levels(round trip): native frame has no source location",
            s_level_native_located[i], 0);
    }
}

/* 两个不同库、三个原生调用（同库普通调用 + native closure，加第二库普通调用） */
static const long long WOORT_EXPECTED_MULTI_EXTERN[1] = { 84 };

static void _build_level_multi_extern(woort_IRv2Compiler* c)
{
    woort_IRv2Native* const trace =
        woort_IRv2_native(c, &_level_trace_native, NULL, WOORT_LEVEL_LIBRARY, WOORT_LEVEL_SYMBOL);
    woort_IRv2Native* const mul2 =
        woort_IRv2_native(c, &_level_native_mul2, &WOORT_TYPE_INT, g_level_library_2, g_level_symbol_2);
    const woort_IRv2Value* const closure =
        woort_IRv2_const_native_closure(c, &_level_native_add1, WOORT_LEVEL_LIBRARY, WOORT_LEVEL_CLOSURE_SYMBOL);

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);

    if (main == NULL || trace == NULL || mul2 == NULL || closure == NULL)
        return;

    const woort_IRv2Value* const arg = _int(c, 41);
    const woort_IRv2Value* const sum = _call_value(e, closure, WOORT_IRv2_TYPE_INT, &arg, 1);
    const woort_IRv2Value* const doubled = _call_native(e, mul2, &sum, 1);

    (void)woort_IRv2_call_native(e, trace, NULL, 0, NULL);
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, &doubled, 1));
}

/* 带捕获值调试名与内联被调方变量名的程序，用来验证两者仅在 FULL 等级入表且字节码不变 */
static void _build_level_inline_and_capture(woort_IRv2Compiler* c)
{
    /* helper(k: int) -> int { inner_v = k + 1; return inner_v }，强制内联 */
    woort_IRv2Block* hb = NULL;
    woort_IRv2Function* const helper =
        _function(c, "helper", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &hb);
    if (helper == NULL)
        return;
    woort_IRv2_function_set_inline(helper, WOORT_IRv2_INLINE_ALWAYS);
    woort_IRv2Variable* const inner_v = _variable(helper, "inner_v");
    if (inner_v == NULL)
        return;
    _store(hb, inner_v, _add2(hb, woort_IRv2_param(helper, 0), _int(c, 1)));
    (void)woort_IRv2_ret(hb, _load(hb, inner_v));

    /* inner(capture cap_v: int) -> int */
    woort_IRv2Block* ib = NULL;
    woort_IRv2Function* const inner =
        woort_IRv2_function(c, "inner_cap", NULL, 0, false, WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &ib);
    _NOT_NULL(inner);
    if (inner == NULL)
        return;
    woort_IRv2_function_set_inline(inner, WOORT_IRv2_INLINE_NEVER);
    (void)woort_IRv2_set_debug_name(inner, woort_IRv2_capture(inner, 0), "cap_v");
    const woort_IRv2Value* const hv = _call1(ib, helper, woort_IRv2_capture(inner, 0));
    (void)woort_IRv2_ret(ib, hv);

    /* main() */
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;
    const woort_IRv2Value* const cap_arg = _int(c, 41);
    const woort_IRv2Value* const fn = woort_IRv2_mk_closure(e, inner, &cap_arg, 1);
    const woort_IRv2Value* const res = _call_value(e, fn, WOORT_IRv2_TYPE_INT, NULL, 0);
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, &res, 1));
}

/* 调试变量模式下编译 */
static void _build_levels_maybe_debug_vars(woort_IRv2Compiler* c)
{
    _build_levels(c);
    if (s_level_build_debug_vars)
        woort_IRv2_set_debug_variables(c, true);
}

/* 混合/多库下同时检查外部闭包常量：EXTERN_FUNC 与 EXTERN_CLOSURE 的库名和符号名 */
static void _check_multi_extern_const_records(const woort_CodeEnv* cenv)
{
    int found_trace = 0;
    int found_mul2 = 0;
    int found_add1_closure = 0;

    for (size_t i = 0; i < _woort_vector_size(&cenv->m_const_records); ++i)
    {
        const woort_ConstRecord_t* const rec =
            (const woort_ConstRecord_t*)_woort_vector_at((woort_Vector_t*)&cenv->m_const_records, i);
        if (rec->m_lib_name == NULL || rec->m_func_name == NULL)
            continue;

        if (rec->m_type == WOORT_CONST_TYPE_EXTERN_FUNC &&
            strcmp(rec->m_lib_name, WOORT_LEVEL_LIBRARY) == 0 &&
            strcmp(rec->m_func_name, WOORT_LEVEL_SYMBOL) == 0)
            found_trace = 1;
        else if (rec->m_type == WOORT_CONST_TYPE_EXTERN_FUNC &&
            strcmp(rec->m_lib_name, g_level_library_2) == 0 &&
            strcmp(rec->m_func_name, g_level_symbol_2) == 0)
            found_mul2 = 1;
        else if (rec->m_type == WOORT_CONST_TYPE_EXTERN_CLOSURE &&
            strcmp(rec->m_lib_name, WOORT_LEVEL_LIBRARY) == 0 &&
            strcmp(rec->m_func_name, WOORT_LEVEL_CLOSURE_SYMBOL) == 0)
            found_add1_closure = 1;
    }

    _check_int("debug levels: extern func 1 record kept", found_trace, 1);
    _check_int("debug levels: extern func 2 record kept", found_mul2, 1);
    _check_int("debug levels: extern closure record kept", found_add1_closure, 1);
}

/* 同上，用于混合外部库：保存前已挂着第一个库，第二个库只记在常量上 */
static bool s_level_attach_first_lib_before_save;

WOORT_NODISCARD static woort_CodeEnv* _level_double_roundtrip(woort_CodeEnv* cenv)
{
    if (s_level_attach_first_lib_before_save && s_level_lib != NULL)
        (void)woort_CodeEnv_add_extern_lib(cenv, s_level_lib);

    woort_CodeEnv* const first = _level_roundtrip(cenv);

    if (first != cenv)
        _check_int("debug levels: two libs attached once across three extern constants",
            (long long)_woort_vector_size(&first->m_extern_libs), 2);

    woort_CodeEnv* const second = _level_roundtrip(first);

    if (second != first)
        _check_int("debug levels: second roundtrip keeps two extern libs",
            (long long)_woort_vector_size(&second->m_extern_libs), 2);

    return second;
}

static void _build_level_bad_lib(woort_IRv2Compiler* c)
{
    woort_IRv2Native* const bad =
        woort_IRv2_native(c, &_level_trace_native, NULL, "nonexistent_test_lib", WOORT_LEVEL_SYMBOL);
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);

    if (main == NULL || bad == NULL)
        return;

    (void)woort_IRv2_call_native(e, bad, NULL, 0, NULL);
    const woort_IRv2Value* const v = _int(c, 1);
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, &v, 1));
}

static void _build_level_bad_sym(woort_IRv2Compiler* c)
{
    woort_IRv2Native* const bad =
        woort_IRv2_native(c, &_level_trace_native, NULL, WOORT_LEVEL_LIBRARY, "nonexistent_test_sym");
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);

    if (main == NULL || bad == NULL)
        return;

    (void)woort_IRv2_call_native(e, bad, NULL, 0, NULL);
    const woort_IRv2Value* const v = _int(c, 1);
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, &v, 1));
}

static void _check_level_expect_restore_fail(const char* tag, Build build)
{
    woort_IRv2Compiler* const c = woort_IRv2_compiler(WOORT_IRv2_DEBUG_NONE);

    if (c == NULL)
    {
        _fail("%s: compiler: out of memory", tag);
        return;
    }

    build(c);
    woort_CodeEnv* cenv = NULL;

    if (!woort_IRv2_finish(c, &cenv))
        _fail("%s: finish failed", tag);
    else
    {
        void* buffer = NULL;
        size_t length = 0;

        if (!woort_CodeEnv_save_binary(cenv, &buffer, &length))
            _fail("%s: save_binary failed", tag);
        else
        {
            woort_VFile* file = NULL;

            if (woort_vfile_open_reader(buffer, length, &file))
            {
                woort_CodeEnv* restored = NULL;
                const woort_CodeEnv_RestoreResult r = woort_CodeEnv_restore_binary(file, &restored);

                _check_int(tag, (long long)r, (long long)WOORT_CODEENV_RESTORE_FAIL_EXTERN_RESOLVE);
                _check_int("debug levels: failed restore leaves output NULL", restored == NULL ? 1 : 0, 1);
                if (restored != NULL)
                    woort_CodeEnv_drop(restored);

                woort_vfile_close(file);
            }
            woort_free(buffer);
        }
        woort_CodeEnv_drop(cenv);
    }

    woort_IRv2_close(c);
}

/*
 * JIT 与调试等级无关：函数边界表哪个等级都建，JIT 按它枚举函数，NONE 下编出的程序照样被 JIT。
 * jit_callee(x: int) -> int { return x + 1 }，不内联，main 里的调用才经 CALLNJIT；
 * main() { return [jit_callee(41)] }
 */
static const long long WOORT_EXPECTED_LEVEL_JIT[1] = { 42 };

static void _build_level_jit(woort_IRv2Compiler* c)
{
    /* 先建被调函数 */
    woort_IRv2Block* body = NULL;
    woort_IRv2Function* const callee =
        _function(c, "jit_callee", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &body);

    _NOT_NULL(callee);
    if (callee == NULL)
        return;

    woort_IRv2_function_set_inline(callee, WOORT_IRv2_INLINE_NEVER);
    (void)woort_IRv2_ret(body, _add2(body, woort_IRv2_param(callee, 0), _int(c, 1)));

    /* main() */
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);

    if (main == NULL)
        return;

    const woort_IRv2Value* const result[1] = { _call1(e, callee, _int(c, 41)) };

    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, result, 1));
}

/*
 * 同一个程序按四个等级各编一次，都以 JIT 启动：结果相同，链接与否也相同，以 FULL 为基准
 * （它的边界表一直建得全）。构建不开 JIT 时四个等级都不链接，哪一边都不多要求。
 * NONE 下存档再读回来的也一样：读回来的边界表条目同样没有名字。
 */
static void _test_debug_level_jit(void)
{
    const int failures_before = s_failures;
    const woort_IRv2DebugLevel saved = s_debug_level;

    WOORT_RUN_TAG = "debug levels(jit)";

    int linked[4] = { 0, 0, 0, 0 };

    for (size_t k = 0; k < 4; ++k)
    {
        s_debug_level = WOORT_LEVEL_VALUES[k];
        linked[k] = _run_program(1, &_build_level_jit, NULL, NULL, WOORT_EXPECTED_LEVEL_JIT, 1);
    }

    for (size_t k = 0; k < 3; ++k)
    {
        char what[80];

        (void)snprintf(what, sizeof(what), "debug levels: %s is JIT-compiled as FULL is",
            WOORT_LEVEL_NAMES[k]);
        _check_int(what, linked[k], linked[3]);
    }

    /* NONE 下存档再读回来 */
    s_debug_level = WOORT_IRv2_DEBUG_NONE;
    s_refit = &_level_roundtrip;
    const int restored_linked =
        _run_program(1, &_build_level_jit, NULL, NULL, WOORT_EXPECTED_LEVEL_JIT, 1);
    s_refit = NULL;

    _check_int("debug levels: NONE restored from an archive is JIT-compiled as FULL is",
        restored_linked, linked[3]);

    s_debug_level = saved;

    _report("debug levels(jit)", failures_before, linked[0]);
}

static void _test_debug_levels(void)
{
    const int failures_before = s_failures;

    WOORT_RUN_TAG = "debug levels";

    /* 原生函数的库：登记成两份伪库，读回时按库名取到它们（见 g_level_library / g_level_library_2） */
    {
        woort_ExternLibFunc funcs[] = {
            { WOORT_LEVEL_SYMBOL, (void*)&_level_trace_native },
            { WOORT_LEVEL_CLOSURE_SYMBOL, (void*)&_level_native_add1 },
            WOORT_EXTERN_LIB_FUNC_END
        };
        woort_ExternLibFunc funcs2[] = {
            { g_level_symbol_2, (void*)&_level_native_mul2 },
            WOORT_EXTERN_LIB_FUNC_END
        };

        s_level_lib = woort_dylib_fake(WOORT_LEVEL_LIBRARY, funcs, NULL);
        s_level_lib_2 = woort_dylib_fake(g_level_library_2, funcs2, NULL);
        _check_int("debug levels: fake library for the native function", s_level_lib != NULL, 1);
        _check_int("debug levels: second fake library for native functions", s_level_lib_2 != NULL, 1);
    }

    /* 运行期设置的默认值随构建；手动带 --woort-debug-level 运行时是命令行给的（见 main） */
    _check_int("debug level: runtime setting after woort_init",
        (long long)_woort_setting_get_default_debug_level(), (long long)s_expected_debug_level);

    /* DEFAULT 在构造时换成运行期设置，构造之后再改运行期设置不影响它 */
    {
        const woort_IRv2DebugLevel saved = _woort_setting_get_default_debug_level();

        _woort_setting_set_default_debug_level(WOORT_IRv2_DEBUG_FULL);
        woort_IRv2Compiler* const c = woort_IRv2_compiler(WOORT_IRv2_DEBUG_DEFAULT);
        _woort_setting_set_default_debug_level(WOORT_IRv2_DEBUG_NONE);

        if (c == NULL)
            _fail("debug levels: default captured at create: out of memory");
        else
        {
            s_level_build_level = WOORT_IRv2_DEBUG_FULL;
            _build_levels(c);
            woort_CodeEnv* cenv = NULL;
            if (!woort_IRv2_finish(c, &cenv))
                _fail("debug levels: default captured at create: finish failed");
            else
            {
                _level_check_info("default captured at create", cenv, WOORT_IRv2_DEBUG_FULL);
                woort_CodeEnv_drop(cenv);
            }
            woort_IRv2_close(c);
        }

        _woort_setting_set_default_debug_level(saved);
    }

    /* 1. CodeEnv 里的调试信息：四个等级，以及 DEFAULT 在运行期设置的每个取值下 */
    for (int mode = 0; mode < 2; ++mode)
    {
        LevelSet set;
        const char* const suffix = mode != 0 ? "(debug variables)" : "";

        _level_compile_set(&set, &_build_levels, mode != 0);

        for (size_t k = 0; k < 4; ++k)
        {
            char which[48];

            (void)snprintf(which, sizeof(which), "%s%s", WOORT_LEVEL_NAMES[k], suffix);
            _level_check_info(which, set.m_cenv[k], WOORT_LEVEL_VALUES[k]);

            (void)snprintf(which, sizeof(which), "default as %s%s", WOORT_LEVEL_NAMES[k], suffix);
            _level_check_info(which, set.m_cenv[4 + k], WOORT_LEVEL_VALUES[k]);
        }

        _level_check_same_code(&set);

        /* LOCATIONS 的源码映射与 FULL 的逐条相同，DEFAULT 跟随这两个等级时也是 */
        _level_check_same_source(suffix, set.m_cenv[2], set.m_cenv[3]);
        _level_check_same_source(suffix, set.m_cenv[6], set.m_cenv[7]);

        _level_free_set(&set);
    }

    /* 1b. 捕获值调试名与内联被调方变量名：仅 FULL 入表，各等级字节码相同 */
    {
        const woort_SettingInlineCall_t saved_inline = _woort_setting_get_optimize_inline_call();
        _woort_setting_set_optimize_inline_call(WOORT_SETTING_INLINE_CALL_HEURISTIC);

        LevelSet set;
        _level_compile_set(&set, &_build_level_inline_and_capture, false);

        for (size_t k = 0; k < 4; ++k)
        {
            const int full = WOORT_LEVEL_VALUES[k] == WOORT_IRv2_DEBUG_FULL ? 1 : 0;

            _check_int("debug levels: capture debug name by level",
                _level_has_local(set.m_cenv[k], "inner_cap", "cap_v"), full);
            _check_int("debug levels: inlined callee variable name by level",
                _level_has_local(set.m_cenv[k], "inner_cap", "helper::inner_v"), full);
        }

        _level_check_same_code(&set);
        _level_free_set(&set);
        _woort_setting_set_optimize_inline_call(saved_inline);
    }

    /* 2. 等级不改指令：读取点的那组程序（14 节）普通模式与调试变量模式下，各等级的字节码相同 */
    for (size_t k = 0; k < sizeof(WOORT_READ_PROGRAMS) / sizeof(WOORT_READ_PROGRAMS[0]); ++k)
    {
        for (int mode = 0; mode < 2; ++mode)
        {
            static char run_tag[96];
            LevelSet set;

            (void)snprintf(run_tag, sizeof(run_tag), "debug levels: read %s%s", WOORT_READ_PROGRAMS[k].m_name,
                mode != 0 ? "(debug variables)" : "");
            WOORT_RUN_TAG = run_tag;

            _level_compile_set(&set, WOORT_READ_PROGRAMS[k].m_build, mode != 0);
            _level_check_same_code(&set);
            _level_free_set(&set);
        }
    }

    /* 3. 运行：结果相同；调用栈里脚本帧的名字与位置随等级 */
    for (size_t k = 0; k < 4; ++k)
    {
        char tag[48];

        (void)snprintf(tag, sizeof(tag), "debug levels(%s)", WOORT_LEVEL_NAMES[k]);
        s_debug_level = WOORT_LEVEL_VALUES[k];
        s_level_build_level = s_debug_level;
        _run_both(tag, &_build_levels, &_level_trace_reset, &_check_level_trace, WOORT_EXPECTED_LEVELS, 1);
    }

    /* 3b. 被调函数没有源码位置：函数名照报（NONE 之外），它的帧没有位置；main 的帧 LOCATIONS 起有位置 */
    for (size_t k = 0; k < 4; ++k)
    {
        char tag[48];

        (void)snprintf(tag, sizeof(tag), "debug levels(unlocated, %s)", WOORT_LEVEL_NAMES[k]);
        s_debug_level = WOORT_LEVEL_VALUES[k];
        _run_both(tag, &_build_level_unlocated, &_level_trace_reset, &_check_level_unlocated,
            WOORT_EXPECTED_LEVEL_UNLOCATED, 1);
    }

    /* 4. 调试器：函数断点靠函数名，按名字读变量靠位置表与静态变量的名字 */
    if (woort_WAIPO_Debugger_attach(&_level_trap, &s_level_debugger)
        != WOORT_DEBUGGER_ATTACH_RESULT_SUCCESS)
    {
        _fail("debug levels: attach: out of memory");
    }
    else
    {
        for (size_t k = 0; k < 4; ++k)
        {
            char tag[48];

            (void)snprintf(tag, sizeof(tag), "debug levels(debugger, %s)", WOORT_LEVEL_NAMES[k]);
            s_debug_level = WOORT_LEVEL_VALUES[k];
            s_level_build_level = s_debug_level;
            _run_both(tag, &_build_levels, &_level_set_breakpoint, &_check_level_debugger, WOORT_EXPECTED_LEVELS, 1);

            /* 调试变量模式：不到 FULL 显式置 m_is_debug_variable 但不登记变量名，调试器读不到 */
            (void)snprintf(tag, sizeof(tag), "debug levels(debugger, debug vars, %s)", WOORT_LEVEL_NAMES[k]);
            s_level_build_debug_vars = true;
            _run_both(tag, &_build_levels_maybe_debug_vars, &_level_set_breakpoint, &_check_level_debugger,
                WOORT_EXPECTED_LEVELS, 1);
            s_level_build_debug_vars = false;

            /* 源码断点：用独立的文件名避免命中前面未回收的 CodeEnv，LOCATIONS 起才设得上（不到它没有源码映射） */
            char srcfile[40];
            (void)snprintf(srcfile, sizeof(srcfile), "levels_srcloc_%s.wo", WOORT_LEVEL_NAMES[k]);

            woort_IRv2Compiler* const sc = woort_IRv2_compiler(WOORT_LEVEL_VALUES[k]);
            if (sc != NULL)
            {
                woort_IRv2Block* e = NULL;
                woort_IRv2Function* const f = _entry(sc, &e);
                if (f != NULL)
                {
                    (void)woort_IRv2_push_srcloc(f, srcfile, 7, 0, 7, 10);
                    const woort_IRv2Value* const v = _int(sc, 1);
                    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, &v, 1));
                }
                woort_CodeEnv* scenv = NULL;
                if (woort_IRv2_finish(sc, &scenv))
                {
                    woort_WAIPO_Debugger_BreakpointId sid = 0;
                    const int src_set =
                        woort_WAIPO_Debugger_set_source_breakpoint(s_level_debugger, srcfile, 7, &sid) ? 1 : 0;
                    _check_int("debug levels: source breakpoint by level",
                        src_set, WOORT_LEVEL_VALUES[k] >= WOORT_IRv2_DEBUG_LOCATIONS ? 1 : 0);
                    woort_WAIPO_Debugger_clear_breakpoint(s_level_debugger);
                    woort_CodeEnv_drop(scenv);
                }
                woort_IRv2_close(sc);
            }
        }

        woort_VMRuntime_Debugger_detach_and_drain();
    }

    /*
     * 5. 存档再读回来：调试信息跟着存档走，读回来的与存进去的一样。
     *    原生函数的库名与符号名不是调试信息，哪个等级都随常量存进档，读回来按名字取回函数
     */
    s_refit = &_level_roundtrip;

    for (size_t k = 0; k < 4; ++k)
    {
        char tag[48];

        (void)snprintf(tag, sizeof(tag), "debug levels(round trip, %s)", WOORT_LEVEL_NAMES[k]);
        s_debug_level = WOORT_LEVEL_VALUES[k];
        s_level_build_level = s_debug_level;
        _run_both(tag, &_build_levels, &_level_trace_reset, &_check_level_roundtrip, WOORT_EXPECTED_LEVELS, 1);
    }

    /* 6. 多库多符号、native closure 全等级存档及二次读回，混合外部库表与常量兜底，以及缺失库/符号负例 */
    for (size_t k = 0; k < 4; ++k)
    {
        char tag[64];

        s_debug_level = WOORT_LEVEL_VALUES[k];
        s_level_build_level = s_debug_level;

        woort_IRv2Compiler* const mc = woort_IRv2_compiler(s_debug_level);
        if (mc != NULL)
        {
            _build_level_multi_extern(mc);
            woort_CodeEnv* mcenv = NULL;
            if (woort_IRv2_finish(mc, &mcenv))
            {
                _check_multi_extern_const_records(mcenv);
                woort_CodeEnv_drop(mcenv);
            }
            woort_IRv2_close(mc);
        }

        s_refit = &_level_double_roundtrip;
        s_level_attach_first_lib_before_save = false;
        (void)snprintf(tag, sizeof(tag), "debug levels(multi extern double roundtrip, %s)", WOORT_LEVEL_NAMES[k]);
        _run_both(tag, &_build_level_multi_extern, NULL, NULL, WOORT_EXPECTED_MULTI_EXTERN, 1);
    }

    s_level_attach_first_lib_before_save = true;
    s_debug_level = WOORT_IRv2_DEBUG_NONE;
    _run_both("debug levels(mixed extern table + const fallback)",
        &_build_level_multi_extern, NULL, NULL, WOORT_EXPECTED_MULTI_EXTERN, 1);
    s_level_attach_first_lib_before_save = false;

    /* 调试变量模式下 FULL 存档读回仍保留变量位置信息 */
    s_refit = &_level_roundtrip;
    s_debug_level = WOORT_IRv2_DEBUG_FULL;
    s_level_build_level = WOORT_IRv2_DEBUG_FULL;
    s_level_build_debug_vars = true;
    _run_both("debug levels(debug vars round trip, full)",
        &_build_levels_maybe_debug_vars, &_level_trace_reset, &_check_level_roundtrip, WOORT_EXPECTED_LEVELS, 1);
    s_level_build_debug_vars = false;

    s_refit = NULL;

    _check_level_expect_restore_fail("debug levels: missing extern library fails", &_build_level_bad_lib);
    _check_level_expect_restore_fail("debug levels: missing extern symbol fails", &_build_level_bad_sym);

    /* 读回来的 CodeEnv drop 了但还没回收，各自还持着伪库一份引用：这里只撤掉自己这一份，并注销名字 */
    if (s_level_lib != NULL)
        woort_dylib_unload(s_level_lib, WOORT_DYLIB_UNREF_AND_BURY);
    if (s_level_lib_2 != NULL)
        woort_dylib_unload(s_level_lib_2, WOORT_DYLIB_UNREF_AND_BURY);
    s_level_lib = NULL;
    s_level_lib_2 = NULL;

    s_debug_level = WOORT_IRv2_DEBUG_FULL;
    _report("debug levels", failures_before, 0);
}

/* ========== Main ========== */

int main(int argc, char** argv)
{
    woort_init(argc, argv);
    setvbuf(stdout, NULL, _IONBF, 0);

    /* 这里的指令形状与变量位置断言按优化全开的形状核对：两种构建的基线一致 */
    _woort_setting_set_optimize_passes(WOORT_IRV2_PASS_ALL);

    /*
     * 命令行 --woort-debug-level <n> 改的是运行期设置的默认等级（15 节核对它）；
     * 取值就是枚举值 0..4，0（DEFAULT）用构建的默认等级，即上面按构建初始化好的那个，
     * 别的值 woort_init 已经报错退出。
     */
    const woort_IRv2DebugLevel build_default_level = s_expected_debug_level;

    for (int i = 1; i + 1 < argc; ++i)
    {
        if (strcmp(argv[i], "--woort-debug-level") != 0)
            continue;

        const int level = atoi(argv[++i]);

        s_expected_debug_level = level == WOORT_IRv2_DEBUG_DEFAULT
            ? build_default_level
            : (woort_IRv2DebugLevel)level;
    }

    (void)printf("\n=== IRv2 (high-level typed SSA IR): calls, variables, blocks ===\n\n");

    _run_both("calls", _build_calls, NULL, NULL, WOORT_EXPECTED_CALLS, 18);
    _run_both("loops", _build_loops, NULL, NULL, WOORT_EXPECTED_LOOPS, 4);
    _run_both("loops(debug variables)", _build_debug, NULL, NULL, WOORT_EXPECTED_LOOPS, 4);

    /*
     * 排在第一次挂调试器之前：调试器一附加，JIT 后端就移除，卸载调试器也不恢复（预期行为），
     * 之后本进程里编出的程序都不再 JIT。
     */
    _test_debug_level_jit();
    _test_debug_names();
    _test_debug_locations();
    _run_both("blocks", _build_ssa, NULL, NULL, WOORT_EXPECTED_SSA, 7);
    _run_both("variadic", _build_variadic, NULL, NULL, WOORT_EXPECTED_VARIADIC, 11);
    _run_both("closures", _build_closures, NULL, &_check_exported, WOORT_EXPECTED_CLOSURES, 10);
    _run_both("publication guards", _build_publication_guards, NULL,
        &_check_publication_guards, WOORT_EXPECTED_PUBLICATION_GUARDS, 1);
    _run_both("increment", _build_increment, NULL, NULL, WOORT_EXPECTED_INCREMENT, 5);
    _run_both("field/set", _build_field_set, NULL, NULL, WOORT_EXPECTED_FIELD_ORDER, 2);
    _run_both("field/call before box", _build_field_call_before_box, NULL, NULL, WOORT_EXPECTED_FIELD_ORDER, 2);
    _run_both("field/call after box", _build_field_call_after_box, NULL, NULL, WOORT_EXPECTED_FIELD_ORDER, 2);
    _run_both("field/debug variable rebind", _build_field_rebind, NULL, NULL, WOORT_EXPECTED_FIELD_ORDER, 2);
    _run_both("gc", _build_gc, NULL, &_after_gc, WOORT_EXPECTED_GC, 2);
    _run_both("recursion", _build_recursion, NULL, NULL, s_expected_recursion, 6);
    _run_both("unreachable", _build_unreachable, NULL, NULL, WOORT_EXPECTED_UNREACHABLE, 2);
    _run_both("aliases", _build_aliases, NULL, NULL, WOORT_EXPECTED_ALIASES, 3);
    _run_both("condition", _build_condition, NULL, NULL, WOORT_EXPECTED_CONDITION, 8);
    _run_both("condition(debug variables)", _build_condition_debug, NULL, NULL, WOORT_EXPECTED_CONDITION, 8);
    _run_both("ssa exit", _build_ssa_exit, NULL, NULL, WOORT_EXPECTED_SSA_EXIT, 29);
    _test_reads();
    _test_debug_levels();

    (void)printf("\n  %d failure(s).\n\n", s_failures);

    woort_shutdown();

    if (s_failures == 0)
    {
        (void)printf("test_irv2: ALL PASS\n");
        return 0;
    }

    (void)printf("test_irv2: %d FAILURES\n", s_failures);
    return 1;
}
