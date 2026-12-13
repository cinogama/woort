/*
 * IRv2 随机差分测试：随机生成程序，同一棵语法树一边用 IRv2 编译后在解释器与 JIT 下运行，
 * 一边用 C 直接求值，两边的结果必须一致。
 *
 * 程序由若干函数组成：下标小的函数是库函数，只能调用下标更小的（没有递归）；最后一个函数是入口，
 * 把各个变量的终值放进一个向量返回。语句有赋值、写全局槽、三元选择（带参数的合流块）、if / else、
 * 循环、向量构造、闭包创建；表达式有四则运算、取余、取负、比较与逻辑运算、读全局槽、函数调用、
 * 经闭包调用、取向量元素。全局槽最多 3 个，各个函数共用，操作数里的调用会改写它：参考求值与
 * 发射方一样先左操作数后右操作数，and / or 也不短路（IRv2 的两个操作数都会算）。
 * 宽度特意越过了操作数窗口（参数、向量元素、捕获最多 40 个），参数、向量元素、捕获里还会嵌套调用。
 *
 * 每个程序按六种方式发射：用 IRv2 的变量、调试模式下的变量、手工维护的块参数（所有变量在每条边上
 * 都作为块参数传递）、把库函数全部内联进调用方（库函数标注为强制内联，其余与用变量的方式相同；
 * 调用图无环，硬门禁里只剩变参、捕获与膨胀保护会留下调用）。内联挡位在 Debug 构建下默认是 0，
 * 强制内联在任何挡位下都生效，所以这种方式在两种构建下都在跑内联器与内联之后的化简。
 * 变量和块参数的取值都由取余约束在 ±10^6 之内，乘法的上界在生成时核算，
 * 所以整数运算不会溢出，除数只会是非零常量：两边求值都不依赖未定义的行为。
 *
 * 第五种方式取了名的变量查的是调试信息里的变量位置表（doc/irv2.md 的「调试信息里的变量位置」）：
 * 变量都取了名，每条语句之后放一个陷阱，参考求值在每条语句之后记下这一帧各个 INT 变量的值，
 * 挂着调试器运行，每停一次调试器按名字读当前函数的 INT 变量：读得到的必须与同一个停点上的参考值相同
 * （没有人再读的值读不到，不算）。这一种方式不内联。
 *
 * 第六种方式是第五种加上库函数全部内联：内联进来的函数的变量在调用方的位置表里，名字是调用链上
 * 各个被调方的名字加「::」再加原名（f2::f1::v0）。参考求值另外记下每个停点的调用链，从里往外找到
 * 停点所在的那个函数，从它往里的各层就是名字的前缀；没有被内联的调用（经闭包的、带捕获的）是真实的帧，
 * 停在它们里面时没有前缀。同一个函数在调用方里有两个调用点时，两次内联的变量同名，按名字分不清，
 * 调用链上有这样一层的停点不核对变量的值（最后单独报告有多少个这样的停点）。
 *
 * 固定跑 IRV2_RANDOM_SEEDS 个种子（默认 200 个）；设置 IRV2_RANDOM_SEED 可以只跑一个种子并打印程序，
 * IRV2_RANDOM_TRACE 逐个打印种子。出现不一致时先把它缩小（删语句、把表达式换成常量，最多试
 * IRV2_RANDOM_REDUCE 次，默认 20000，0 为不缩小），再打印种子、缩小后的程序清单与不一致的地方。
 *
 * 可选的插槽（优化）是另一个维度：每个种子先按默认设置跑，再把可选的插槽全部关掉跑一遍
 * （内联挡位 0，12 个开关全关；强制内联的标注照旧生效），关着的插槽走朴素路径，结果必须一样。
 * IRV2_RANDOM_OFF=<掩码> 把前一组换成关掉掩码里的插槽（位号见 woort_irv2_pass.h，0x 开头是十六进制）；
 * IRV2_RANDOM_OFF=random 时每个种子在生成程序之后自己抽一个掩码，同一个种子抽到的一定相同。
 */

#include "test_irv2_common.h"

#include "woort_setting.h"
#include "woort_vm.h" /* 当前指令：停点所在的函数 */

#include <inttypes.h>

#define MAX_FUNCS 8
#define MAX_VARS 5            /* INT 变量（循环计数器也是其中之一） */
#define MAX_VECS 2
#define MAX_CLOSURES 2
#define MAX_WIDE 40           /* 参数、向量元素、捕获的最多个数 */
#define MAX_EXPRS 1500
#define MAX_ARGS 4000
#define MAX_STMTS 400
#define MAX_GLOBALS 3          /* INT 全局槽：各个函数共用的变量 */
#define SLOTS (MAX_VARS + MAX_VECS + MAX_CLOSURES)

#define P 1000003LL           /* 每轮循环、每次调用之后取余的模数 */
#define BOUND_LIMIT 1000000000000000LL /* 表达式绝对值的上界：10^15，三个 10^6 相乘也不会溢出 int64 */
#define UNKNOWN_BOUND (1LL << 60)    /* 上界未知：之后不能再跟任何东西相乘 */

/* ========== 随机数 ========== */

static uint64_t s_random;

WOORT_NODISCARD static uint32_t _random(void)
{
    s_random ^= s_random >> 12;
    s_random ^= s_random << 25;
    s_random ^= s_random >> 27;
    return (uint32_t)((s_random * 2685821657736338717ULL) >> 32);
}

WOORT_NODISCARD static uint32_t _below(uint32_t n)
{
    return n != 0 ? _random() % n : 0;
}

WOORT_NODISCARD static bool _chance(uint32_t percent)
{
    return _below(100) < percent;
}

/* ========== 程序的语法树 ========== */

enum
{
    OP_CONST, OP_PARAM, OP_VAR, OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD, OP_NEG,
    OP_CALL, OP_CALL_VALUE, OP_GET, OP_CMP, OP_NOT, OP_AND, OP_OR, OP_GLOAD
};

enum { CMP_LT, CMP_LE, CMP_EQ, CMP_NE, CMP_GT, CMP_GE };

enum
{
    ST_ASSIGN, ST_SELECT, ST_IF, ST_LOOP, ST_VEC, ST_CLOSURE, ST_GSTORE,

    /* 缩小反例时删掉的语句（见 _reduce）：求值、发射、打印都跳过它们；
       IF / LOOP 两种连同嵌套在里面的语句一起跳过 */
    ST_DELETED, ST_DELETED_IF, ST_DELETED_LOOP,

    ST_FIRST_DELETED = ST_DELETED
};

typedef struct Expr
{
    uint8_t m_op;
    uint8_t m_compare;       /* OP_CMP */
    int32_t m_index;         /* 变量、参数、函数、向量变量、闭包变量的下标 */
    int32_t m_a;             /* 第一操作数（一元运算的唯一操作数） */
    int32_t m_b;             /* 第二操作数 */
    int32_t m_divisor;       /* OP_DIV / OP_MOD：非零常量除数 */
    int32_t m_arg_begin;     /* 调用的实参在实参池里的位置 */
    int32_t m_arg_count;
    int64_t m_value;         /* OP_CONST 的常量；OP_GET 的元素下标 */
    int64_t m_bound;         /* 取值的绝对值小于它 */

} Expr;

typedef struct Stmt
{
    uint8_t m_kind;
    int32_t m_var;           /* 目标变量（赋值、选择、向量、闭包） */
    int32_t m_expr;          /* 赋值的表达式、if 的条件 */
    int32_t m_a;             /* 选择语句的两个分支 */
    int32_t m_b;
    int32_t m_inner;          /* if 的两个分支、循环体：语句范围 */
    int32_t m_inner_count;
    int32_t m_other;
    int32_t m_other_count;
    int32_t m_trips;         /* 循环次数 */
    int32_t m_index;         /* 闭包：函数下标；写全局槽：全局槽下标 */
    int32_t m_first;         /* 向量元素、捕获：表达式范围 */
    int32_t m_count;

} Stmt;

typedef struct Func
{
    int32_t m_index;
    int32_t m_params;
    int32_t m_captures;
    int32_t m_var_count;
    int32_t m_vec_count;
    int32_t m_vec_len;       /* 这个函数里所有向量的长度 */
    int32_t m_closure_count;
    int32_t m_return_var;

    int32_t m_direct[MAX_FUNCS];         /* 可以直接调用的函数：下标更小、没有捕获 */
    int32_t m_direct_count;
    int32_t m_capturing[MAX_FUNCS];      /* 带捕获、只能经闭包调用的函数 */
    int32_t m_capturing_count;
    bool m_closure_ok[MAX_CLOSURES];     /* 闭包变量是否已经在入口处创建 */
    int32_t m_closure_func[MAX_CLOSURES];

    Expr m_exprs[MAX_EXPRS];
    int32_t m_expr_count;
    int32_t m_args[MAX_ARGS];
    int32_t m_arg_count;
    Stmt m_stmts[MAX_STMTS];
    int32_t m_stmt_count;

    int32_t m_init;                       /* 入口处的初始化语句 */
    int32_t m_init_count;
    int32_t m_body;
    int32_t m_body_count;

    woort_IRv2Block* m_entry;
    woort_IRv2Function* m_function;
    woort_IRv2Variable* m_vars[SLOTS];    /* 用变量发射时的各个变量 */

} Func;

typedef struct Program
{
    Func m_funcs[MAX_FUNCS];
    int32_t m_count;                      /* 最后一个函数是入口 */
    int32_t m_entry_vars;

    /* INT 全局槽：入口函数开头把它们置成初值，之后各个函数都可以读写。
     * 写进去的值先对 P 取余，所以读出来的绝对值小于 P。 */
    int32_t m_global_count;
    int64_t m_global_init[MAX_GLOBALS];
    woort_IRv2Global* m_globals[MAX_GLOBALS];

} Program;

static Program s_program;

static int64_t s_global_values[MAX_GLOBALS]; /* 参考求值时全局槽的当前值 */

/* ========== 生成 ========== */

WOORT_NODISCARD static int64_t _mul_bound(int64_t a, int64_t b)
{
    if (a != 0 && b > BOUND_LIMIT / a)
        return BOUND_LIMIT + 1;

    return a * b;
}

WOORT_NODISCARD static bool _full(const Func* f)
{
    return f->m_expr_count + 2 * MAX_WIDE + 64 > MAX_EXPRS || f->m_stmt_count + 32 > MAX_STMTS ||
        f->m_arg_count + 2 * MAX_WIDE > MAX_ARGS;
}

WOORT_NODISCARD static int32_t _new_expr(Func* f)
{
    if (f->m_expr_count == MAX_EXPRS)
        return -1;

    const int32_t index = f->m_expr_count++;
    memset(&f->m_exprs[index], 0, sizeof(Expr));
    return index;
}

WOORT_NODISCARD static int32_t _new_stmt(Func* f)
{
    if (f->m_stmt_count == MAX_STMTS)
        return -1;

    const int32_t index = f->m_stmt_count++;
    memset(&f->m_stmts[index], 0, sizeof(Stmt));
    return index;
}

/* 参数、向量元素、捕获的个数：多半不超过 32，常常越过窗口，偶尔到 40 */
WOORT_NODISCARD static int32_t _gen_width(void)
{
    const uint32_t r = _below(100);

    if (r < 35)
        return (int32_t)_below(4);
    if (r < 60)
        return 4 + (int32_t)_below(28);
    if (r < 90)
        return 32 + (int32_t)_below(2);

    return 33 + (int32_t)_below(8);
}

static int32_t _gen_int(Func* f, int depth, const int64_t* bounds);

WOORT_NODISCARD static int32_t _gen_bool(Func* f, int depth, const int64_t* bounds)
{
    const int32_t index = _new_expr(f);
    if (index < 0)
        return 0;

    Expr* const x = &f->m_exprs[index];

    if (depth <= 0 || _chance(60))
    {
        x->m_op = OP_CMP;
        x->m_compare = (uint8_t)_below(6);
        x->m_a = _gen_int(f, 1 + (int32_t)_below(2), bounds);
        x->m_b = _gen_int(f, 1 + (int32_t)_below(2), bounds);
        return index;
    }

    x->m_op = OP_NOT + (uint8_t)_below(3);
    x->m_a = _gen_bool(f, depth - 1, bounds);
    if (x->m_op != OP_NOT)
        x->m_b = _gen_bool(f, depth - 1, bounds);

    return index;
}

WOORT_NODISCARD static int32_t _gen_int(Func* f, int depth, const int64_t* bounds)
{
    const int32_t index = _new_expr(f);
    if (index < 0)
        return 0;

    Expr* const x = &f->m_exprs[index];
    x->m_op = OP_CONST;
    x->m_bound = 1;

    if (depth <= 0 || _full(f) || _chance(30))
    {
        switch (_below(10))
        {
        case 0: case 1: case 2:
            x->m_value = (int64_t)_below(19) - 9;
            break;
        case 3: case 4:
            x->m_value = (int64_t)_below(10);
            break;
        case 5: case 6:
            x->m_value = (int64_t)_below(98) + 2;
            break;
        case 7:
            x->m_value = (int64_t)_below(900) + 100;
            break;
        case 8:
            x->m_value = -(int64_t)(_below(999) + 1);
            break;
        default:
            x->m_value = (int64_t)_below(100000);
            break;
        }

        x->m_bound = x->m_value < 0 ? -x->m_value : x->m_value;
        return index;
    }

    if (_chance(25))
    {
        x->m_op = OP_VAR;
        x->m_index = (int32_t)_below((uint32_t)f->m_var_count);
        x->m_bound = bounds[x->m_index];
        return index;
    }

    if (s_program.m_global_count != 0 && _chance(12))
    {
        /* 读全局槽：写进去的值都对 P 取过余 */
        x->m_op = OP_GLOAD;
        x->m_index = (int32_t)_below((uint32_t)s_program.m_global_count);
        x->m_bound = P;
        return index;
    }

    if (f->m_vec_count != 0 && f->m_vec_len != 0 && _chance(12))
    {
        x->m_op = OP_GET;
        x->m_index = (int32_t)_below((uint32_t)f->m_vec_count);
        x->m_value = (int64_t)_below((uint32_t)f->m_vec_len);
        x->m_bound = BOUND_LIMIT;
        return index;
    }

    if (f->m_capturing_count != 0 && _chance(6))
    {
        /* 经闭包调用：调用一个已经创建好的闭包变量 */
        uint32_t candidates[MAX_CLOSURES];
        uint32_t count = 0;

        for (uint32_t k = 0; k < (uint32_t)f->m_closure_count; ++k)
        {
            if (f->m_closure_ok[k])
                candidates[count++] = k;
        }

        if (count != 0)
        {
            const uint32_t k = candidates[_below(count)];
            const Func* const callee = &s_program.m_funcs[f->m_closure_func[k]];

            x->m_op = OP_CALL_VALUE;
            x->m_index = (int32_t)k;
            x->m_arg_begin = f->m_arg_count;
            x->m_arg_count = callee->m_params;
            x->m_bound = P;

            for (int32_t a = 0; a < callee->m_params; ++a)
            {
                const int32_t arg = _gen_int(f, depth - 1, bounds);
                f->m_args[f->m_arg_count++] = arg;
            }

            return index;
        }
    }

    if (f->m_direct_count != 0 && _chance(12))
    {
        const Func* const callee = &s_program.m_funcs[f->m_direct[_below((uint32_t)f->m_direct_count)]];

        x->m_op = OP_CALL;
        x->m_index = callee->m_index;
        x->m_arg_begin = f->m_arg_count;
        x->m_arg_count = callee->m_params;
        x->m_bound = P;

        for (int32_t a = 0; a < callee->m_params; ++a)
        {
            const int32_t arg = _gen_int(f, depth - 1, bounds);
            f->m_args[f->m_arg_count++] = arg;
        }

        return index;
    }

    const uint32_t choice = _below(100);
    x->m_a = _gen_int(f, depth - 1, bounds);

    if (choice < 24)
    {
        x->m_op = OP_ADD;
        x->m_b = _gen_int(f, depth - 1, bounds);
        x->m_bound = f->m_exprs[x->m_a].m_bound + f->m_exprs[x->m_b].m_bound;
    }
    else if (choice < 46)
    {
        x->m_op = OP_SUB;
        x->m_b = _gen_int(f, depth - 1, bounds);
        x->m_bound = f->m_exprs[x->m_a].m_bound + f->m_exprs[x->m_b].m_bound;
    }
    else if (choice < 62)
    {
        x->m_op = OP_MUL;
        x->m_b = _gen_int(f, depth - 1, bounds);
        x->m_bound = _mul_bound(f->m_exprs[x->m_a].m_bound, f->m_exprs[x->m_b].m_bound);

        if (x->m_bound > BOUND_LIMIT)
        {
            /* 上界太大：改成加法 */
            x->m_op = OP_ADD;
            x->m_bound = f->m_exprs[x->m_a].m_bound + f->m_exprs[x->m_b].m_bound;
        }
    }
    else if (choice < 72)
    {
        x->m_op = OP_DIV;
        x->m_divisor = 2 + (int32_t)_below(98);
    }
    else if (choice < 82)
    {
        x->m_op = OP_MOD;
        x->m_divisor = 2 + (int32_t)_below(98);
    }
    else
    {
        x->m_op = OP_NEG;
    }

    return index;
}

/* 目标变量：避开外层循环的计数器；一个都不剩时返回 -1 */
WOORT_NODISCARD static int32_t _gen_target(const Func* f, uint32_t protected_vars)
{
    uint32_t candidates[MAX_VARS];
    uint32_t count = 0;

    for (uint32_t k = 0; k < (uint32_t)f->m_var_count; ++k)
    {
        if ((protected_vars & (1u << k)) == 0)
            candidates[count++] = k;
    }

    return count != 0 ? (int32_t)candidates[_below(count)] : -1;
}

/* x = x % P：循环体末尾把变量收回到 ±P 之内（计数器不动）。返回是否全部生成了 */
WOORT_NODISCARD static bool _gen_normalize(Func* f, uint32_t counters)
{
    for (int32_t k = 0; k < f->m_var_count; ++k)
    {
        if ((counters & (1u << k)) != 0)
            continue;

        const int32_t stmt = _new_stmt(f);
        const int32_t var = _new_expr(f);
        const int32_t mod = _new_expr(f);
        if (stmt < 0 || var < 0 || mod < 0)
            return false;

        f->m_exprs[var].m_op = OP_VAR;
        f->m_exprs[var].m_index = k;
        f->m_exprs[mod].m_op = OP_MOD;
        f->m_exprs[mod].m_a = var;
        f->m_exprs[mod].m_divisor = (int32_t)P;
        f->m_exprs[mod].m_bound = P;

        f->m_stmts[stmt].m_kind = ST_ASSIGN;
        f->m_stmts[stmt].m_var = k;
        f->m_stmts[stmt].m_expr = mod;
    }

    return true;
}

/* 一个常量表达式 */
WOORT_NODISCARD static int32_t _gen_const(Func* f, int64_t value)
{
    const int32_t index = _new_expr(f);
    if (index < 0)
        return 0;

    f->m_exprs[index].m_op = OP_CONST;
    f->m_exprs[index].m_value = value;
    f->m_exprs[index].m_bound = value < 0 ? -value : value;
    return index;
}

/* 一个读变量的表达式 */
WOORT_NODISCARD static int32_t _gen_read(Func* f, int32_t var, int64_t bound)
{
    const int32_t index = _new_expr(f);
    if (index < 0)
        return 0;

    f->m_exprs[index].m_op = OP_VAR;
    f->m_exprs[index].m_index = var;
    f->m_exprs[index].m_bound = bound;
    return index;
}

/*
 * 循环：计数器 = 0；while (计数器 < 次数) { 体; 各变量取余; 计数器 += 1 }。
 * 计数器在体里受保护，循环最多 6 轮。取余和加一必须生成得出来，否则循环不会结束：
 * _full() 留的余量覆盖两层循环的这部分。
 */
static void _gen_block(Func* f, int depth, int loop_depth, int64_t* bounds, uint32_t protected_vars);

/* 闭包变量的静态状态：此刻能不能经它调用、调的是哪个函数 */
typedef struct ClosureState
{
    bool m_ok[MAX_CLOSURES];
    int32_t m_function[MAX_CLOSURES];

} ClosureState;

static void _save_closures(const Func* f, ClosureState* out)
{
    for (int32_t k = 0; k < MAX_CLOSURES; ++k)
    {
        out->m_ok[k] = f->m_closure_ok[k];
        out->m_function[k] = f->m_closure_func[k];
    }
}

/*
 * 两条路径合流（if 的两个分支，或者循环体执行了与没执行）：闭包变量在两边不是同一个状态时，
 * 运行到合流点之后它里面是哪个函数不确定，不能再经它调用；之后重新创建它的语句会恢复确定。
 */
static void _merge_closures(Func* f, const ClosureState* a, const ClosureState* b)
{
    for (int32_t k = 0; k < MAX_CLOSURES; ++k)
    {
        if (a->m_ok[k] && b->m_ok[k] && a->m_function[k] == b->m_function[k])
        {
            f->m_closure_ok[k] = true;
            f->m_closure_func[k] = a->m_function[k];
        }
        else
        {
            f->m_closure_ok[k] = false;
        }
    }
}

static void _gen_loop(Func* f, int depth, int loop_depth, int64_t* bounds, uint32_t protected_vars)
{
    const int32_t counter = _gen_target(f, protected_vars);
    if (counter < 0)
        return;

    const uint32_t counters = protected_vars | (1u << counter);

    ClosureState before;
    _save_closures(f, &before);

    const int32_t zero = _new_stmt(f);
    if (zero < 0)
        return;

    f->m_stmts[zero].m_kind = ST_ASSIGN;
    f->m_stmts[zero].m_var = counter;
    f->m_stmts[zero].m_expr = _gen_const(f, 0);
    bounds[counter] = 1;

    const int32_t stmt = _new_stmt(f);
    if (stmt < 0)
        return;

    Stmt* const s = &f->m_stmts[stmt];
    s->m_kind = ST_LOOP;
    s->m_var = counter;
    s->m_trips = (int32_t)_below(7);

    const int32_t cond = _new_expr(f);
    if (cond < 0)
        return;

    f->m_exprs[cond].m_op = OP_CMP;
    f->m_exprs[cond].m_compare = CMP_LT;
    f->m_exprs[cond].m_a = _gen_read(f, counter, 7);
    f->m_exprs[cond].m_b = _gen_const(f, s->m_trips);
    s->m_expr = cond;

    s->m_inner = f->m_stmt_count;

    /*
     * 第二轮起，循环体开头各个闭包变量是上一轮体尾的状态。体里换成别的函数的闭包变量，在换之前不能经它调用：
     * 上一轮已经换成了别的函数，参数个数对不上（创建语句自己的捕获表达式里调它也一样）。
     * 体先生成一遍，找出这样的变量，退回去带着「开头不能调」重新生成；重新生成的体里又冒出别的，再来一遍。
     * 随机数也退回去：没有这样的变量时，生成的程序与只生成一遍时相同。
     */
    uint32_t switched = 0;
    for (;;)
    {
        const uint64_t random = s_random;
        const int32_t expr_count = f->m_expr_count;
        const int32_t stmt_count = f->m_stmt_count;
        const int32_t arg_count = f->m_arg_count;
        int64_t body_bounds[MAX_VARS];
        ClosureState start;

        memcpy(body_bounds, bounds, sizeof(body_bounds));
        _save_closures(f, &start);

        for (int32_t k = 0; k < MAX_CLOSURES; ++k)
            f->m_closure_ok[k] = start.m_ok[k] && (switched & (1u << k)) == 0;

        _gen_block(f, depth + 1, loop_depth + 1, bounds, counters);

        uint32_t found = 0;
        for (int32_t i = s->m_inner; i < f->m_stmt_count; ++i)
        {
            const Stmt* const t = &f->m_stmts[i];

            if (t->m_kind == ST_CLOSURE && start.m_ok[t->m_var] && start.m_function[t->m_var] != t->m_index)
                found |= 1u << t->m_var;
        }

        if ((found & ~switched) == 0)
            break;

        switched |= found;

        s_random = random;
        f->m_expr_count = expr_count;
        f->m_stmt_count = stmt_count;
        f->m_arg_count = arg_count;
        memcpy(bounds, body_bounds, sizeof(body_bounds));
    }

    /* 循环可能一轮都不跑：之后的状态是「进循环之前」与「跑过循环体」的合流 */
    {
        ClosureState after;
        _save_closures(f, &after);
        _merge_closures(f, &before, &after);
    }

    /* 循环体末尾：取余、计数器加一 */
    const bool normalized = _gen_normalize(f, counters);

    const int32_t inc = _new_stmt(f);
    const int32_t sum = _new_expr(f);
    if (inc >= 0 && sum >= 0)
    {
        f->m_exprs[sum].m_op = OP_ADD;
        f->m_exprs[sum].m_a = _gen_read(f, counter, 7);
        f->m_exprs[sum].m_b = _gen_const(f, 1);
        f->m_exprs[sum].m_bound = 8;

        f->m_stmts[inc].m_kind = ST_ASSIGN;
        f->m_stmts[inc].m_var = counter;
        f->m_stmts[inc].m_expr = sum;
    }

    s->m_inner_count = f->m_stmt_count - s->m_inner;

    /* 取余之后各个变量在 ±P 之内；没能取余的只好当作上界未知 */
    for (int32_t k = 0; k < f->m_var_count; ++k)
        bounds[k] = normalized ? P : UNKNOWN_BOUND;

    bounds[counter] = 8;
}

static void _gen_statement(Func* f, int depth, int loop_depth, int64_t* bounds, uint32_t protected_vars)
{
    uint32_t r = _below(100);

    /* 用不上的语句种类改成赋值 */
    if (loop_depth >= 2 && r >= 52 && r < 64)
        r = 10;
    if (depth >= 3 && r >= 52 && r < 78)
        r = 10;
    if (f->m_vec_count == 0 && r >= 78 && r < 88)
        r = 10;
    if ((f->m_capturing_count == 0 || f->m_closure_count == 0) && r >= 88)
        r = 10;
    if (s_program.m_global_count == 0 && r >= 40 && r < 44)
        r = 10;

    if (r >= 52 && r < 64)
    {
        _gen_loop(f, depth, loop_depth, bounds, protected_vars);
        return;
    }

    int32_t stmt = -1;

    if (r >= 40 && r < 44)
    {
        /* 写全局槽：g = 表达式 % P */
        stmt = _new_stmt(f);
        if (stmt < 0)
            return;

        Stmt* const s = &f->m_stmts[stmt];
        const int32_t inner = _gen_int(f, 1 + (int32_t)_below(3), bounds);
        const int32_t mod = _new_expr(f);
        if (mod < 0)
            return;

        s->m_kind = ST_GSTORE;
        s->m_index = (int32_t)_below((uint32_t)s_program.m_global_count);
        f->m_exprs[mod].m_op = OP_MOD;
        f->m_exprs[mod].m_a = inner;
        f->m_exprs[mod].m_divisor = (int32_t)P;
        f->m_exprs[mod].m_bound = P;
        s->m_expr = mod;
        return;
    }

    if (r < 52)
    {
        /* 赋值或三元选择：没有可以写的变量（都成了外层循环的计数器）就不生成 */
        const int32_t target = _gen_target(f, protected_vars);
        if (target < 0)
            return;

        stmt = _new_stmt(f);
        if (stmt < 0)
            return;

        Stmt* const s = &f->m_stmts[stmt];
        s->m_var = target;

        if (r < 40)
        {
            s->m_kind = ST_ASSIGN;
            s->m_expr = _gen_int(f, 1 + (int32_t)_below(3), bounds);
            bounds[s->m_var] = f->m_exprs[s->m_expr].m_bound;
        }
        else
        {
            s->m_kind = ST_SELECT;
            s->m_expr = _gen_bool(f, 1 + (int32_t)_below(2), bounds);
            s->m_a = _gen_int(f, 1 + (int32_t)_below(2), bounds);
            s->m_b = _gen_int(f, 1 + (int32_t)_below(2), bounds);
            bounds[s->m_var] = f->m_exprs[s->m_a].m_bound > f->m_exprs[s->m_b].m_bound
                ? f->m_exprs[s->m_a].m_bound : f->m_exprs[s->m_b].m_bound;
        }
        return;
    }

    stmt = _new_stmt(f);
    if (stmt < 0)
        return;

    Stmt* const s = &f->m_stmts[stmt];

    if (r < 78)
    {
        /* if / else */
        s->m_kind = ST_IF;
        s->m_expr = _gen_bool(f, 1 + (int32_t)_below(2), bounds);

        int64_t then_bounds[MAX_VARS];
        memcpy(then_bounds, bounds, sizeof(then_bounds));

        /* 闭包变量的状态：两个分支各自从 if 之前的状态出发，之后取两边的合流 */
        ClosureState before;
        ClosureState branch;
        _save_closures(f, &before);

        s->m_inner = f->m_stmt_count;
        _gen_block(f, depth + 1, loop_depth, then_bounds, protected_vars);
        s->m_inner_count = f->m_stmt_count - s->m_inner;
        _save_closures(f, &branch);

        for (int32_t k = 0; k < MAX_CLOSURES; ++k)
        {
            f->m_closure_ok[k] = before.m_ok[k];
            f->m_closure_func[k] = before.m_function[k];
        }

        s->m_other = f->m_stmt_count;
        _gen_block(f, depth + 1, loop_depth, bounds, protected_vars);
        s->m_other_count = f->m_stmt_count - s->m_other;

        {
            ClosureState other;
            _save_closures(f, &other);
            _merge_closures(f, &branch, &other);
        }

        for (int32_t k = 0; k < f->m_var_count; ++k)
            bounds[k] = then_bounds[k] > bounds[k] ? then_bounds[k] : bounds[k];

        return;
    }

    if (r < 88)
    {
        /* 向量 */
        s->m_kind = ST_VEC;
        s->m_var = (int32_t)_below((uint32_t)f->m_vec_count);
        s->m_first = f->m_arg_count;
        s->m_count = f->m_vec_len;

        for (int32_t k = 0; k < f->m_vec_len; ++k)
        {
            const int32_t arg = _gen_int(f, 1 + (int32_t)_below(2), bounds);
            f->m_args[f->m_arg_count++] = arg;
        }

        return;
    }

    /*
     * 闭包。捕获里可以调用别的闭包，也可以是这个闭包变量里原来的闭包（先求值捕获，后替换旧闭包）；
     * 循环体里换成别的函数的情形见 _gen_loop
     */
    s->m_kind = ST_CLOSURE;
    s->m_var = (int32_t)_below((uint32_t)f->m_closure_count);
    s->m_index = s_program.m_funcs[f->m_capturing[_below((uint32_t)f->m_capturing_count)]].m_index;
    s->m_first = f->m_arg_count;
    s->m_count = s_program.m_funcs[s->m_index].m_captures;

    for (int32_t k = 0; k < s->m_count; ++k)
    {
        const int32_t arg = _gen_int(f, 1 + (int32_t)_below(2), bounds);
        f->m_args[f->m_arg_count++] = arg;
    }

    f->m_closure_ok[s->m_var] = true;
    f->m_closure_func[s->m_var] = s->m_index;
}

static void _gen_block(Func* f, int depth, int loop_depth, int64_t* bounds, uint32_t protected_vars)
{
    const int32_t count = 1 + (int32_t)_below(depth == 0 ? 4u : 2u);

    for (int32_t k = 0; k < count && !_full(f); ++k)
        _gen_statement(f, depth, loop_depth, bounds, protected_vars);
}

/* 函数入口：每个变量都初始化，向量变量和闭包变量也都创建好 */
static void _gen_entry(Func* f)
{
    f->m_init = f->m_stmt_count;
    int64_t bounds[MAX_VARS];

    for (int32_t k = 0; k < f->m_var_count; ++k)
    {
        const int32_t stmt = _new_stmt(f);
        const int32_t expr = _new_expr(f);
        if (stmt < 0 || expr < 0)
            return;

        f->m_stmts[stmt].m_kind = ST_ASSIGN;
        f->m_stmts[stmt].m_var = k;

        if (k < f->m_params)
        {
            const int32_t param = _new_expr(f);
            if (param < 0)
                return;

            f->m_exprs[param].m_op = OP_PARAM;
            f->m_exprs[param].m_index = k;
            f->m_exprs[expr].m_op = OP_MOD;
            f->m_exprs[expr].m_a = param;
            f->m_exprs[expr].m_divisor = (int32_t)P;
        }
        else
        {
            f->m_exprs[expr].m_op = OP_CONST;
            f->m_exprs[expr].m_value = (int64_t)_below(50) - 10;
        }

        f->m_exprs[expr].m_bound = P;
        f->m_stmts[stmt].m_expr = expr;
        bounds[k] = P;
    }

    for (int32_t j = 0; j < f->m_vec_count; ++j)
    {
        const int32_t stmt = _new_stmt(f);
        if (stmt < 0)
            return;

        f->m_stmts[stmt].m_kind = ST_VEC;
        f->m_stmts[stmt].m_var = j;
        f->m_stmts[stmt].m_first = f->m_arg_count;
        f->m_stmts[stmt].m_count = f->m_vec_len;

        for (int32_t k = 0; k < f->m_vec_len; ++k)
        {
            const int32_t element = _gen_int(f, 0, bounds);
            f->m_args[f->m_arg_count++] = element;
        }
    }

    for (int32_t k = 0; k < f->m_closure_count; ++k)
    {
        if (f->m_capturing_count == 0)
            break;

        const int32_t stmt = _new_stmt(f);
        if (stmt < 0)
            return;

        const int32_t callee = f->m_capturing[_below((uint32_t)f->m_capturing_count)];
        f->m_stmts[stmt].m_kind = ST_CLOSURE;
        f->m_stmts[stmt].m_var = k;
        f->m_stmts[stmt].m_index = callee;
        f->m_stmts[stmt].m_first = f->m_arg_count;
        f->m_stmts[stmt].m_count = s_program.m_funcs[callee].m_captures;

        for (int32_t c = 0; c < f->m_stmts[stmt].m_count; ++c)
        {
            const int32_t arg = _gen_int(f, 1, bounds);
            f->m_args[f->m_arg_count++] = arg;
        }

        f->m_closure_ok[k] = true;
        f->m_closure_func[k] = callee;
    }

    f->m_init_count = f->m_stmt_count - f->m_init;
}

static void _generate(Program* p)
{
    memset(p, 0, sizeof(*p));
    p->m_count = 2 + (int32_t)_below(MAX_FUNCS - 1);
    p->m_global_count = (int32_t)_below(MAX_GLOBALS + 1);

    for (int32_t k = 0; k < p->m_global_count; ++k)
        p->m_global_init[k] = (int64_t)_below(1000);

    for (int32_t i = 0; i < p->m_count; ++i)
    {
        Func* const f = &p->m_funcs[i];
        memset(f, 0, sizeof(*f));
        f->m_index = i;

        const bool entry = i == p->m_count - 1;
        f->m_params = entry ? 0 : _gen_width();
        f->m_captures = !entry && _chance(45) ? _gen_width() : 0;
        f->m_var_count = 1 + (int32_t)_below(MAX_VARS);
        f->m_vec_count = (int32_t)_below(MAX_VECS + 1);
        f->m_vec_len = _chance(45) ? (int32_t)_below(MAX_WIDE + 1) : (int32_t)_below(5);
        f->m_closure_count = (int32_t)_below(MAX_CLOSURES + 1);
        f->m_return_var = (int32_t)_below((uint32_t)f->m_var_count);

        /* 下标 0 的表达式是常量 0：生成失败时的兜底 */
        f->m_exprs[0].m_op = OP_CONST;
        f->m_exprs[0].m_bound = 1;
        f->m_expr_count = 1;

        for (int32_t j = 0; j < i; ++j)
        {
            if (p->m_funcs[j].m_captures == 0)
                f->m_direct[f->m_direct_count++] = j;
            else
                f->m_capturing[f->m_capturing_count++] = j;
        }

        if (f->m_capturing_count == 0)
            f->m_closure_count = 0;
    }

    for (int32_t i = 0; i < p->m_count; ++i)
    {
        Func* const f = &p->m_funcs[i];
        int64_t bounds[MAX_VARS];

        for (int32_t k = 0; k < MAX_VARS; ++k)
            bounds[k] = P;

        if (i == p->m_count - 1)
        {
            /* 入口函数最先给全局槽置初值，排在入口的初始化语句之前：创建闭包的参数里就会调用
             * 库函数，它们只会从入口被调到，读到的必须都是写过的值 */
            for (int32_t k = 0; k < p->m_global_count; ++k)
            {
                const int32_t stmt = _new_stmt(f);
                if (stmt < 0)
                    break;

                f->m_stmts[stmt].m_kind = ST_GSTORE;
                f->m_stmts[stmt].m_index = k;
                f->m_stmts[stmt].m_expr = _gen_const(f, p->m_global_init[k]);
            }
        }

        _gen_entry(f);

        f->m_body = f->m_stmt_count;
        _gen_block(f, 0, 0, bounds, 0);
        f->m_body_count = f->m_stmt_count - f->m_body;
    }

    p->m_entry_vars = p->m_funcs[p->m_count - 1].m_var_count;
}

/* ========== 参考求值 ========== */

typedef struct Vector
{
    int64_t m_items[MAX_WIDE];

} Vector;

typedef struct Closure
{
    int32_t m_function;
    int64_t m_captures[MAX_WIDE];

} Closure;

typedef struct Frame
{
    int64_t m_params[MAX_WIDE];
    int64_t m_captures[MAX_WIDE];
    int64_t m_vars[MAX_VARS];
    Vector m_vectors[MAX_VECS];
    Closure m_closures[MAX_CLOSURES];

} Frame;

/* 循环没有在兜底的轮数内结束：生成器出了问题，这个种子作废 */
static bool s_runaway;

/*
 * 参考求值在每条语句之后记下的一帧（停下来按名字读变量的两种方式）：哪个函数、当时的调用链
 * （入口在最外面，当前函数在最里面）、各个 INT 变量当时的值。
 * 发射方在每条语句之后放一个陷阱，第 n 个停点上读到的变量必须与第 n 帧相同。
 */
typedef struct Snapshot
{
    int32_t m_function;
    int32_t m_chain[MAX_FUNCS];   /* 调用链上各个函数的下标，最后一项是 m_function */
    int32_t m_chain_length;
    int64_t m_vars[MAX_VARS];

} Snapshot;

static Snapshot* s_snapshots;
static size_t s_snapshot_count;
static size_t s_snapshot_capacity;
static bool s_record;   /* 参考求值现在记不记 */

/* 参考求值现在的调用链，不含入口函数：每层被调函数的下标。调用只往下标更小的函数去，没有递归 */
static int32_t s_chain[MAX_FUNCS];
static int32_t s_chain_length;

/* 每个函数里直接调用各个函数的调用点个数（见 _count_calls） */
static int32_t s_calls[MAX_FUNCS][MAX_FUNCS];

/* 调试器这一遍运行里的情况 */
static size_t s_loc_stops;      /* 停了几次 */
static size_t s_loc_reads;      /* 按名字读了多少次 */
static size_t s_loc_readable;   /* 其中读得到的 */
static size_t s_loc_ambiguous;  /* inlined locations 方式下名字重复、没有核对的停点 */
static size_t s_loc_qualified;  /* inlined locations 方式下读得到的、名字带「::」的 */
static bool s_loc_broken;       /* 已经记过失败：后面的停点不再逐个核对 */
static bool s_loc_got;          /* do_get_variable_by_name 找到了 */
static long long s_loc_value;   /* 读到的值 */
static const char* WOORT_LOC_WANTED;   /* 这一次要读的全名 */

static size_t s_loc_total_stops[2];      /* [0]：locations 方式；[1]：inlined locations 方式 */
static size_t s_loc_total_reads[2];
static size_t s_loc_total_readable[2];
static size_t s_loc_total_qualified;   /* inlined locations 方式下读得到的、名字带「::」的 */
static size_t s_loc_total_ambiguous;

static void _snap(const Func* f, const Frame* frame)
{
    if (!s_record)
        return;

    if (s_snapshot_count == s_snapshot_capacity)
    {
        const size_t capacity = s_snapshot_capacity != 0 ? s_snapshot_capacity * 2 : 1024;
        Snapshot* const grown = (Snapshot*)realloc(s_snapshots, capacity * sizeof(Snapshot));

        /* 内存不够就不再记：停点比记下的多，运行时会被查出来 */
        if (grown == NULL)
        {
            s_record = false;
            return;
        }

        s_snapshots = grown;
        s_snapshot_capacity = capacity;
    }

    Snapshot* const snapshot = &s_snapshots[s_snapshot_count++];
    snapshot->m_function = f->m_index;
    snapshot->m_chain_length = s_chain_length + 1;
    snapshot->m_chain[0] = s_program.m_count - 1;
    memcpy(snapshot->m_chain + 1, s_chain, (size_t)s_chain_length * sizeof(int32_t));
    memcpy(snapshot->m_vars, frame->m_vars, sizeof(snapshot->m_vars));
}

/*
 * 数一遍每个函数里直接调用各个函数的调用点个数，按用到的次数数：实参池里的同一格可以既是一个向量的
 * 元素、又是一次调用的实参，发射方每用到一次发一条调用（缩小反例时删掉的语句不算）。
 * inlined locations 方式据此判断调用链上有没有哪一层是被内联了两次的。
 */
static void _count_calls_in(const Func* f, int32_t e, int32_t* calls)
{
    const Expr* const x = &f->m_exprs[e];

    if (x->m_op == OP_CALL)
        ++calls[x->m_index];

    switch (x->m_op)
    {
    case OP_CONST:
    case OP_PARAM:
    case OP_VAR:
    case OP_GLOAD:
    case OP_GET:
        break;

    case OP_CALL:
    case OP_CALL_VALUE:
        for (int32_t k = 0; k < x->m_arg_count; ++k)
            _count_calls_in(f, f->m_args[x->m_arg_begin + k], calls);
        break;

    default:
        _count_calls_in(f, x->m_a, calls);
        if (x->m_op != OP_NEG && x->m_op != OP_NOT && x->m_op != OP_DIV && x->m_op != OP_MOD)
            _count_calls_in(f, x->m_b, calls);
        break;
    }
}

static void _count_calls(void)
{
    memset(s_calls, 0, sizeof(s_calls));

    for (int32_t i = 0; i < s_program.m_count; ++i)
    {
        const Func* const f = &s_program.m_funcs[i];

        for (int32_t s = 0; s < f->m_stmt_count; ++s)
        {
            const Stmt* const t = &f->m_stmts[s];

            if (t->m_kind >= ST_FIRST_DELETED)
                continue;

            if (t->m_kind == ST_VEC || t->m_kind == ST_CLOSURE)
            {
                for (int32_t k = 0; k < t->m_count; ++k)
                    _count_calls_in(f, f->m_args[t->m_first + k], s_calls[i]);
            }
            else
            {
                _count_calls_in(f, t->m_expr, s_calls[i]);

                if (t->m_kind == ST_SELECT)
                {
                    _count_calls_in(f, t->m_a, s_calls[i]);
                    _count_calls_in(f, t->m_b, s_calls[i]);
                }
            }
        }
    }
}

/* 嵌套的语句紧挨在这条语句后面：返回它们之后第一条语句的下标（if 是两个分支，循环是循环体）；没有嵌套时为 0 */
static int32_t _after_nested(const Stmt* s);

/* 跳过一条删掉的语句，连同它嵌套的语句；返回循环里 ++i 之后应当到达的下标 */
WOORT_NODISCARD static int32_t _skip_deleted(const Stmt* s, int32_t i)
{
    const int32_t after = _after_nested(s);
    return after != 0 ? after : i + 1;
}

WOORT_NODISCARD static int32_t _after_nested(const Stmt* s)
{
    switch (s->m_kind)
    {
    case ST_IF:
    case ST_DELETED_IF:
        return s->m_other + s->m_other_count;

    case ST_LOOP:
    case ST_DELETED_LOOP:
        return s->m_inner + s->m_inner_count;

    default:
        return 0; /* 没有嵌套 */
    }
}

static int64_t _eval_int(const Program* p, const Func* f, const Frame* frame, int32_t e);

WOORT_NODISCARD static bool _eval_bool(const Program* p, const Func* f, const Frame* frame, int32_t e)
{
    const Expr* const x = &f->m_exprs[e];

    switch (x->m_op)
    {
    case OP_CMP:
    {
        const int64_t a = _eval_int(p, f, frame, x->m_a);
        const int64_t b = _eval_int(p, f, frame, x->m_b);

        switch (x->m_compare)
        {
        case CMP_LT: return a < b;
        case CMP_LE: return a <= b;
        case CMP_EQ: return a == b;
        case CMP_NE: return a != b;
        case CMP_GT: return a > b;
        default: return a >= b;
        }
    }

    /* 操作数里的调用会写全局槽：每个操作数只求值一次，而且 and / or 不短路——
       IRv2 的 and / or 是把两个已经算出来的值合并，发射时两个操作数都会算 */
    case OP_NOT:
        return !_eval_bool(p, f, frame, x->m_a);

    case OP_AND:
    {
        const bool a = _eval_bool(p, f, frame, x->m_a);
        const bool d = _eval_bool(p, f, frame, x->m_b);
        return a && d;
    }

    default:
    {
        const bool a = _eval_bool(p, f, frame, x->m_a);
        const bool d = _eval_bool(p, f, frame, x->m_b);
        return a || d;
    }
    }
}

/* 调用一个函数：args 与 captures 各自按个数取用，返回它指定变量的值（对 P 取余） */
static int64_t _invoke(const Program* p, const Func* f, const int64_t* args,
    const int64_t* captures, Frame* frame);

WOORT_NODISCARD static int64_t _eval_int(const Program* p, const Func* f, const Frame* frame, int32_t e)
{
    const Expr* const x = &f->m_exprs[e];

    switch (x->m_op)
    {
    case OP_CONST:
        return x->m_value;

    case OP_PARAM:
        return frame->m_params[x->m_index];

    case OP_VAR:
        return frame->m_vars[x->m_index];

    case OP_GLOAD:
        return s_global_values[x->m_index];

    case OP_GET:
        return frame->m_vectors[x->m_index].m_items[x->m_value];

    /* 与发射方相同：先左操作数、后右操作数（操作数里的调用会写全局槽，C 没有规定两个操作数的求值顺序） */
    case OP_ADD:
    case OP_SUB:
    case OP_MUL:
    {
        const int64_t a = _eval_int(p, f, frame, x->m_a);
        const int64_t d = _eval_int(p, f, frame, x->m_b);

        return x->m_op == OP_ADD ? a + d : x->m_op == OP_SUB ? a - d : a * d;
    }

    case OP_DIV:
        return _eval_int(p, f, frame, x->m_a) / x->m_divisor;

    case OP_MOD:
        return _eval_int(p, f, frame, x->m_a) % x->m_divisor;

    case OP_NEG:
        return -_eval_int(p, f, frame, x->m_a);

    case OP_CALL:
    case OP_CALL_VALUE:
    {
        int64_t captures[MAX_WIDE] = { 0 };
        const Func* callee;

        if (x->m_op == OP_CALL)
        {
            callee = &p->m_funcs[x->m_index];
        }
        else
        {
            const Closure* const closure = &frame->m_closures[x->m_index];
            callee = &p->m_funcs[closure->m_function];
            memcpy(captures, closure->m_captures, sizeof(captures));
        }

        int64_t args[MAX_WIDE];
        for (int32_t k = 0; k < x->m_arg_count; ++k)
            args[k] = _eval_int(p, f, frame, f->m_args[x->m_arg_begin + k]);

        Frame inner;
        s_chain[s_chain_length++] = callee->m_index;
        const int64_t result = _invoke(p, callee, args, captures, &inner);
        --s_chain_length;
        return result;
    }

    default:
        return _eval_bool(p, f, frame, e) ? 1 : 0;
    }
}

static void _exec(const Program* p, const Func* f, Frame* frame, int32_t begin, int32_t count)
{
    for (int32_t i = begin; i < begin + count && !s_runaway; ++i)
    {
        const Stmt* const s = &f->m_stmts[i];

        if (s->m_kind >= ST_FIRST_DELETED)
        {
            i = _skip_deleted(s, i) - 1;
            continue;
        }

        switch (s->m_kind)
        {
        case ST_ASSIGN:
            frame->m_vars[s->m_var] = _eval_int(p, f, frame, s->m_expr);
            break;

        case ST_SELECT:
            frame->m_vars[s->m_var] = _eval_bool(p, f, frame, s->m_expr)
                ? _eval_int(p, f, frame, s->m_a) : _eval_int(p, f, frame, s->m_b);
            break;

        case ST_IF:
            if (_eval_bool(p, f, frame, s->m_expr))
                _exec(p, f, frame, s->m_inner, s->m_inner_count);
            else
                _exec(p, f, frame, s->m_other, s->m_other_count);
            i = _after_nested(s) - 1;
            break;

        case ST_LOOP:
        {
            int32_t rounds = 0;

            while (frame->m_vars[s->m_var] < s->m_trips)
            {
                _exec(p, f, frame, s->m_inner, s->m_inner_count);

                if (++rounds > 10000)
                {
                    s_runaway = true;
                    return;
                }
            }
            i = _after_nested(s) - 1;
            break;
        }

        case ST_VEC:
        {
            /* 元素全部求值之后才替换旧向量：元素里可能读的是这个向量自己（vec = [vec[1], vec[0]]） */
            Vector next;
            memset(&next, 0, sizeof(next));

            for (int32_t k = 0; k < s->m_count; ++k)
                next.m_items[k] = _eval_int(p, f, frame, f->m_args[s->m_first + k]);

            frame->m_vectors[s->m_var] = next;
            break;
        }

        case ST_GSTORE:
            s_global_values[s->m_index] = _eval_int(p, f, frame, s->m_expr);
            break;

        default:
        {
            /* 捕获全部求值之后才替换旧闭包：捕获里可能经旧闭包调用（cl = closure(cl(), ...)） */
            Closure next;
            next.m_function = s->m_index;
            memset(next.m_captures, 0, sizeof(next.m_captures));

            for (int32_t k = 0; k < s->m_count; ++k)
                next.m_captures[k] = _eval_int(p, f, frame, f->m_args[s->m_first + k]);

            frame->m_closures[s->m_var] = next;
            break;
        }
        }

        _snap(f, frame);
    }
}

WOORT_NODISCARD static int64_t _invoke(const Program* p, const Func* f, const int64_t* args, const int64_t* captures, Frame* frame)
{
    memset(frame, 0, sizeof(*frame));

    for (int32_t k = 0; k < f->m_params; ++k)
        frame->m_params[k] = args[k];
    for (int32_t k = 0; k < f->m_captures; ++k)
        frame->m_captures[k] = captures[k];

    _exec(p, f, frame, 0, f->m_stmt_count);
    return frame->m_vars[f->m_return_var] % P;
}

/* ========== 程序清单 ========== */

static void _print_expr(const Func* f, int32_t e);

static void _print_bool(const Func* f, int32_t e)
{
    const Expr* const x = &f->m_exprs[e];
    static const char* const compares[6] = { "<", "<=", "==", "!=", ">", ">=" };

    (void)printf("(");

    if (x->m_op == OP_CMP)
    {
        _print_expr(f, x->m_a);
        (void)printf(" %s ", compares[x->m_compare]);
        _print_expr(f, x->m_b);
    }
    else if (x->m_op == OP_NOT)
    {
        (void)printf("!");
        _print_bool(f, x->m_a);
    }
    else
    {
        _print_bool(f, x->m_a);
        (void)printf(" %s ", x->m_op == OP_AND ? "&&" : "||");
        _print_bool(f, x->m_b);
    }

    (void)printf(")");
}

static void _print_args(const Func* f, int32_t first, int32_t count)
{
    for (int32_t k = 0; k < count; ++k)
    {
        if (k != 0)
            (void)printf(", ");

        _print_expr(f, f->m_args[first + k]);
    }
}

static void _print_expr(const Func* f, int32_t e)
{
    const Expr* const x = &f->m_exprs[e];

    switch (x->m_op)
    {
    case OP_CONST:
        (void)printf("%" PRId64, x->m_value);
        return;

    case OP_PARAM:
        (void)printf("p%d", x->m_index);
        return;

    case OP_VAR:
        (void)printf("x%d", x->m_index);
        return;

    case OP_GLOAD:
        (void)printf("g%d", x->m_index);
        return;

    case OP_GET:
        (void)printf("vec%d[%" PRId64 "]", x->m_index, x->m_value);
        return;

    case OP_CALL:
        (void)printf("f%d(", x->m_index);
        _print_args(f, x->m_arg_begin, x->m_arg_count);
        (void)printf(")");
        return;

    case OP_CALL_VALUE:
        (void)printf("cl%d(", x->m_index);
        _print_args(f, x->m_arg_begin, x->m_arg_count);
        (void)printf(")");
        return;

    case OP_CMP:
    case OP_NOT:
    case OP_AND:
    case OP_OR:
        _print_bool(f, e);
        return;

    case OP_NEG:
        (void)printf("(-");
        _print_expr(f, x->m_a);
        (void)printf(")");
        return;

    case OP_DIV:
    case OP_MOD:
        (void)printf("(");
        _print_expr(f, x->m_a);
        (void)printf(x->m_op == OP_DIV ? " / %d)" : " %% %d)", x->m_divisor);
        return;

    default:
        break;
    }

    (void)printf("(");
    _print_expr(f, x->m_a);
    (void)printf(" %c ", x->m_op == OP_ADD ? '+' : x->m_op == OP_SUB ? '-' : '*');
    _print_expr(f, x->m_b);
    (void)printf(")");
}

static void _print_statements(const Func* f, int32_t begin, int32_t count, int indent)
{
    for (int32_t i = begin; i < begin + count; ++i)
    {
        const Stmt* const s = &f->m_stmts[i];
        if (s->m_kind >= ST_FIRST_DELETED)
        {
            i = _skip_deleted(s, i) - 1;
            continue;
        }


        (void)printf("%*s", indent * 2, "");

        switch (s->m_kind)
        {
        case ST_ASSIGN:
            (void)printf("x%d = ", s->m_var);
            _print_expr(f, s->m_expr);
            (void)printf("\n");
            break;

        case ST_SELECT:
            (void)printf("x%d = ", s->m_var);
            _print_bool(f, s->m_expr);
            (void)printf(" ? ");
            _print_expr(f, s->m_a);
            (void)printf(" : ");
            _print_expr(f, s->m_b);
            (void)printf("\n");
            break;

        case ST_IF:
            (void)printf("if ");
            _print_bool(f, s->m_expr);
            (void)printf("\n");
            _print_statements(f, s->m_inner, s->m_inner_count, indent + 1);
            (void)printf("%*selse\n", indent * 2, "");
            _print_statements(f, s->m_other, s->m_other_count, indent + 1);
            i = _after_nested(s) - 1;
            break;

        case ST_LOOP:
            (void)printf("while (x%d < %d)\n", s->m_var, s->m_trips);
            _print_statements(f, s->m_inner, s->m_inner_count, indent + 1);
            i = _after_nested(s) - 1;
            break;

        case ST_VEC:
            (void)printf("vec%d = [", s->m_var);
            _print_args(f, s->m_first, s->m_count);
            (void)printf("]\n");
            break;

        case ST_GSTORE:
            (void)printf("g%d = ", s->m_index);
            _print_expr(f, s->m_expr);
            (void)printf("\n");
            break;

        default:
            (void)printf("cl%d = closure of f%d(", s->m_var, s->m_index);
            _print_args(f, s->m_first, s->m_count);
            (void)printf(")\n");
            break;
        }
    }
}

static void _print_program(const Program* p)
{
    (void)printf("%d global slots:", p->m_global_count);
    for (int32_t k = 0; k < p->m_global_count; ++k)
        (void)printf(" g%d = %" PRId64, k, p->m_global_init[k]);
    (void)printf("\n");

    for (int32_t i = 0; i < p->m_count; ++i)
    {
        const Func* const f = &p->m_funcs[i];

        (void)printf("func f%d(%d params, %d captures, %d vars, %d vectors of %d, %d closures) -> x%d %% P\n",
            i, f->m_params, f->m_captures, f->m_var_count, f->m_vec_count, f->m_vec_len,
            f->m_closure_count, f->m_return_var);
        _print_statements(f, 0, f->m_stmt_count, 1);
    }
}

/* ========== 发射成 IRv2 ========== */

/* 变量的位置：INT 变量在前，然后是向量变量、闭包变量 */
enum { KIND_INT, KIND_VEC, KIND_CLOSURE };

WOORT_NODISCARD static uint32_t _slot_count(const Func* f)
{
    return (uint32_t)(f->m_var_count + f->m_vec_count + f->m_closure_count);
}

WOORT_NODISCARD static int32_t _slot_of(const Func* f, int32_t kind, int32_t index)
{
    if (kind == KIND_VEC)
        return f->m_var_count + index;
    if (kind == KIND_CLOSURE)
        return f->m_var_count + f->m_vec_count + index;

    return index;
}

enum { MODE_VARIABLES, MODE_DEBUG_VARIABLES, MODE_BLOCK_PARAMS, MODE_INLINED, MODE_LOCATIONS,
    MODE_INLINED_LOCATIONS, MODE_COUNT };

static int s_mode;

/* 停下来按名字读变量的两种方式：不内联的，与库函数全部内联的 */
WOORT_NODISCARD static bool _located(void)
{
    return s_mode == MODE_LOCATIONS || s_mode == MODE_INLINED_LOCATIONS;
}

typedef struct State
{
    woort_IRv2Compiler* m_compiler;
    Func* m_func;
    bool m_block_params;
    const woort_IRv2Value* m_env[SLOTS];   /* 用块参数时：当前块里各个变量的值 */
    bool m_failed;

} State;

static const woort_IRv2Value* _emit_int(State* s, woort_IRv2Block* b, int32_t e);

/* 读变量：用块参数时是当前块的值，用变量时是一条读取 */
WOORT_NODISCARD static const woort_IRv2Value* _read_var(State* s, woort_IRv2Block* b, int32_t kind, int32_t index)
{
    const int32_t slot = _slot_of(s->m_func, kind, index);

    if (s->m_block_params)
        return s->m_env[slot];

    return woort_IRv2_load_var(b, s->m_func->m_vars[slot]);
}

WOORT_NODISCARD static bool _write_var(State* s, woort_IRv2Block* b, int32_t kind, int32_t index, const woort_IRv2Value* value)
{
    const int32_t slot = _slot_of(s->m_func, kind, index);

    if (s->m_block_params)
    {
        s->m_env[slot] = value;
        return true;
    }

    return woort_IRv2_store_var(b, s->m_func->m_vars[slot], value);
}

/* 新块。用块参数时带着全部变量作为参数，最后再加 extra 个 INT 参数（三元选择的合流块收选中的值） */
WOORT_NODISCARD static woort_IRv2Block* _new_block(State* s, uint32_t extra)
{
    const Func* const f = s->m_func;
    woort_IRv2Type types[SLOTS + 1];
    uint32_t count = 0;

    if (s->m_block_params)
    {
        for (int32_t k = 0; k < f->m_var_count; ++k)
            types[count++] = WOORT_IRv2_TYPE_INT;
        for (int32_t k = 0; k < f->m_vec_count; ++k)
            types[count++] = WOORT_IRv2_TYPE_VEC;
        for (int32_t k = 0; k < f->m_closure_count; ++k)
            types[count++] = WOORT_IRv2_TYPE_CLOSURE;
    }

    for (uint32_t k = 0; k < extra; ++k)
        types[count++] = WOORT_IRv2_TYPE_INT;

    woort_IRv2Block* const block = woort_IRv2_block(f->m_function, count != 0 ? types : NULL, count, NULL);
    if (block == NULL)
        s->m_failed = true;

    return block;
}

/* 用块参数时：进入一个块，各个变量的值就是它的块参数 */
static void _enter(State* s, woort_IRv2Block* block)
{
    for (uint32_t k = 0; s->m_block_params && k < _slot_count(s->m_func); ++k)
        s->m_env[k] = woort_IRv2_block_param(block, k);
}

/* 跳到 target：用块参数时带着全部变量；extra 给合流块的最后一个参数 */
WOORT_NODISCARD static bool _jump(State* s, woort_IRv2Block* from, woort_IRv2Block* target, const woort_IRv2Value* extra)
{
    const woort_IRv2Value* args[SLOTS + 1];
    uint32_t count = 0;

    if (s->m_block_params)
    {
        for (uint32_t k = 0; k < _slot_count(s->m_func); ++k)
            args[count++] = s->m_env[k];
    }

    if (extra != NULL)
        args[count++] = extra;

    return woort_IRv2_br(from, target, count != 0 ? args : NULL, count);
}

WOORT_NODISCARD static bool _branch(State* s, woort_IRv2Block* from, const woort_IRv2Value* cond,
    woort_IRv2Block* if_true, woort_IRv2Block* if_false)
{
    if (!s->m_block_params)
        return woort_IRv2_cond_br(from, cond, if_true, NULL, 0, if_false, NULL, 0);

    return woort_IRv2_cond_br(from, cond, if_true, s->m_env, _slot_count(s->m_func),
        if_false, s->m_env, _slot_count(s->m_func));
}

WOORT_NODISCARD static const woort_IRv2Value* _emit_bool(State* s, woort_IRv2Block* b, int32_t e)
{
    if (s->m_failed)
        return NULL;

    const Expr* const x = &s->m_func->m_exprs[e];
    static const woort_IRv2Predicate compares[6] = {
        WOORT_IRv2_PRED_LT, WOORT_IRv2_PRED_LE, WOORT_IRv2_PRED_EQ,
        WOORT_IRv2_PRED_NE, WOORT_IRv2_PRED_GT, WOORT_IRv2_PRED_GE
    };

    if (x->m_op == OP_CMP)
    {
        const woort_IRv2Value* const a = _emit_int(s, b, x->m_a);
        const woort_IRv2Value* const d = _emit_int(s, b, x->m_b);
        return a != NULL && d != NULL ? woort_IRv2_cmp(b, compares[x->m_compare], a, d) : NULL;
    }

    const woort_IRv2Value* const a = _emit_bool(s, b, x->m_a);
    if (a == NULL)
        return NULL;

    if (x->m_op == OP_NOT)
        return woort_IRv2_not(b, a);

    const woort_IRv2Value* const d = _emit_bool(s, b, x->m_b);
    if (d == NULL)
        return NULL;

    return x->m_op == OP_AND ? woort_IRv2_and(b, a, d) : woort_IRv2_or(b, a, d);
}

WOORT_NODISCARD static const woort_IRv2Value* _emit_int(State* s, woort_IRv2Block* b, int32_t e)
{
    if (s->m_failed)
        return NULL;

    Func* const f = s->m_func;
    const Expr* const x = &f->m_exprs[e];
    woort_IRv2Compiler* const c = s->m_compiler;

    switch (x->m_op)
    {
    case OP_CONST:
        return _int(c, x->m_value);

    case OP_PARAM:
        return woort_IRv2_param(f->m_function, x->m_index);

    case OP_VAR:
        return _read_var(s, b, KIND_INT, x->m_index);

    case OP_GLOAD:
        return woort_IRv2_load(b, s_program.m_globals[x->m_index]);

    case OP_GET:
    {
        const woort_IRv2Value* const vector = _read_var(s, b, KIND_VEC, x->m_index);
        return vector != NULL
            ? woort_IRv2_index_vec(b, vector, _int(c, x->m_value), WOORT_IRv2_TYPE_INT) : NULL;
    }

    case OP_CALL:
    case OP_CALL_VALUE:
    {
        const woort_IRv2Value* args[MAX_WIDE];

        for (int32_t k = 0; k < x->m_arg_count; ++k)
        {
            args[k] = _emit_int(s, b, f->m_args[x->m_arg_begin + k]);
            if (args[k] == NULL)
                return NULL;
        }

        if (x->m_op == OP_CALL)
            return _call(b, s_program.m_funcs[x->m_index].m_function, args, x->m_arg_count);

        const woort_IRv2Value* const closure = _read_var(s, b, KIND_CLOSURE, x->m_index);
        return closure != NULL
            ? _call_value(b, closure, WOORT_IRv2_TYPE_INT, args, x->m_arg_count) : NULL;
    }

    default:
        break;
    }

    const woort_IRv2Value* const a = _emit_int(s, b, x->m_a);
    if (a == NULL)
        return NULL;

    switch (x->m_op)
    {
    case OP_ADD: case OP_SUB: case OP_MUL:
    {
        const woort_IRv2Value* const d = _emit_int(s, b, x->m_b);
        if (d == NULL)
            return NULL;

        return x->m_op == OP_ADD ? woort_IRv2_add(b, a, d)
            : x->m_op == OP_SUB ? woort_IRv2_sub(b, a, d) : woort_IRv2_mul(b, a, d);
    }

    case OP_DIV:
        return woort_IRv2_div(b, a, _int(c, x->m_divisor));

    case OP_MOD:
        return woort_IRv2_mod(b, a, _int(c, x->m_divisor));

    default:
        return woort_IRv2_neg(b, a);
    }
}

/* 发射一段语句，返回之后接着发射的块 */
WOORT_NODISCARD static woort_IRv2Block* _emit_range(State* s, woort_IRv2Block* b, int32_t begin, int32_t count)
{
    Func* const f = s->m_func;

    for (int32_t i = begin; i < begin + count && !s->m_failed; ++i)
    {
        const Stmt* const t = &f->m_stmts[i];
        if (t->m_kind >= ST_FIRST_DELETED)
        {
            i = _skip_deleted(t, i) - 1;
            continue;
        }

        switch (t->m_kind)
        {
        case ST_ASSIGN:
        {
            const woort_IRv2Value* const value = _emit_int(s, b, t->m_expr);
            if (value != NULL)
                s->m_failed = !_write_var(s, b, KIND_INT, t->m_var, value);
            break;
        }

        case ST_SELECT:
        {
            const woort_IRv2Value* const cond = _emit_bool(s, b, t->m_expr);

            /* 合流块多一个参数：选中的值 */
            woort_IRv2Block* const then_block = _new_block(s, 0);
            woort_IRv2Block* const else_block = _new_block(s, 0);
            woort_IRv2Block* const merge = _new_block(s, 1);
            if (s->m_failed || cond == NULL)
            {
                s->m_failed = true;
                break;
            }

            s->m_failed = !_branch(s, b, cond, then_block, else_block);

            /* 两个值各自在自己的分支里算：只走到的那个分支里的调用、除法才会发生 */
            _enter(s, then_block);
            const woort_IRv2Value* const a = _emit_int(s, then_block, t->m_a);
            if (a != NULL)
                s->m_failed = s->m_failed || !_jump(s, then_block, merge, a);
            else
                s->m_failed = true;

            _enter(s, else_block);
            const woort_IRv2Value* const d = _emit_int(s, else_block, t->m_b);
            if (d != NULL)
                s->m_failed = s->m_failed || !_jump(s, else_block, merge, d);
            else
                s->m_failed = true;

            _enter(s, merge);
            const woort_IRv2Value* const value = woort_IRv2_block_param(merge, s->m_block_params ? _slot_count(f) : 0);
            s->m_failed = s->m_failed || !_write_var(s, merge, KIND_INT, t->m_var, value);
            b = merge;
            break;
        }

        case ST_IF:
        {
            const woort_IRv2Value* const cond = _emit_bool(s, b, t->m_expr);

            woort_IRv2Block* const then_block = _new_block(s, 0);
            woort_IRv2Block* const else_block = _new_block(s, 0);
            woort_IRv2Block* const merge = _new_block(s, 0);
            if (s->m_failed || cond == NULL)
            {
                s->m_failed = true;
                break;
            }

            s->m_failed = !_branch(s, b, cond, then_block, else_block);

            _enter(s, then_block);
            woort_IRv2Block* end = _emit_range(s, then_block, t->m_inner, t->m_inner_count);
            if (end != NULL)
                s->m_failed = s->m_failed || !_jump(s, end, merge, NULL);

            _enter(s, else_block);
            end = _emit_range(s, else_block, t->m_other, t->m_other_count);
            if (end != NULL)
                s->m_failed = s->m_failed || !_jump(s, end, merge, NULL);

            _enter(s, merge);
            b = merge;
            i = _after_nested(t) - 1;
            break;
        }

        case ST_LOOP:
        {
            woort_IRv2Block* const loop = _new_block(s, 0);
            woort_IRv2Block* const body = _new_block(s, 0);
            woort_IRv2Block* const exit_block = _new_block(s, 0);
            if (s->m_failed)
                break;

            s->m_failed = !_jump(s, b, loop, NULL);

            _enter(s, loop);
            const woort_IRv2Value* const counter = _read_var(s, loop, KIND_INT, t->m_var);
            const woort_IRv2Value* const cond = counter != NULL
                ? woort_IRv2_cmp(loop, WOORT_IRv2_PRED_LT, counter, _int(s->m_compiler, t->m_trips)) : NULL;
            if (cond != NULL)
                s->m_failed = !_branch(s, loop, cond, body, exit_block);
            else
                s->m_failed = true;

            _enter(s, body);
            woort_IRv2Block* const end = _emit_range(s, body, t->m_inner, t->m_inner_count);
            if (end != NULL)
                s->m_failed = s->m_failed || !_jump(s, end, loop, NULL);

            _enter(s, exit_block);
            b = exit_block;
            i = _after_nested(t) - 1;
            break;
        }

        case ST_VEC:
        {
            const woort_IRv2Value* elements[MAX_WIDE];

            for (int32_t k = 0; k < t->m_count; ++k)
            {
                elements[k] = _emit_int(s, b, f->m_args[t->m_first + k]);
                if (elements[k] == NULL)
                    break;
            }

            if (!s->m_failed)
            {
                woort_IRv2Value* const vector = woort_IRv2_mk_vec(b, elements, t->m_count);
                if (vector == NULL)
                    s->m_failed = true;
                else
                    s->m_failed = !_write_var(s, b, KIND_VEC, t->m_var, vector);
            }
            break;
        }

        case ST_GSTORE:
        {
            const woort_IRv2Value* const value = _emit_int(s, b, t->m_expr);
            if (value != NULL)
                s->m_failed = !woort_IRv2_store(b, s_program.m_globals[t->m_index], value);
            else
                s->m_failed = true;
            break;
        }

        default:
        {
            const woort_IRv2Value* captures[MAX_WIDE];

            for (int32_t k = 0; k < t->m_count; ++k)
            {
                captures[k] = _emit_int(s, b, f->m_args[t->m_first + k]);
                if (captures[k] == NULL)
                    break;
            }

            if (!s->m_failed)
            {
                woort_IRv2Value* const closure = woort_IRv2_mk_closure(
                    b, s_program.m_funcs[t->m_index].m_function, captures, t->m_count);
                if (closure == NULL)
                    s->m_failed = true;
                else
                    s->m_failed = !_write_var(s, b, KIND_CLOSURE, t->m_var, closure);
            }
            break;
        }
        }

        /* 停下来按名字读变量的两种方式：每条语句之后停一下，调试器在这里读变量 */
        if (_located() && !s->m_failed)
            s->m_failed = !woort_IRv2_debug_trap(b);
    }

    return b;
}

/* 用变量发射时的一个变量：停下来按名字读变量的方式下取了名字，调试器按名字读它（INT 变量是 v0、v1…） */
WOORT_NODISCARD static woort_IRv2Variable* _new_variable(const Func* f, woort_IRv2Type type, int32_t slot)
{
    char name[16];

    (void)snprintf(name, sizeof(name), "%c%d",
        type == WOORT_IRv2_TYPE_INT ? 'v' : type == WOORT_IRv2_TYPE_VEC ? 'w' : 'c', slot);

    return woort_IRv2_variable(f->m_function, type, _located() ? name : NULL);
}

static void _build_random(woort_IRv2Compiler* c)
{
    Program* const p = &s_program;
    woort_IRv2Type types[MAX_WIDE];
    const bool inline_always = s_mode == MODE_INLINED || s_mode == MODE_INLINED_LOCATIONS;

    for (int32_t k = 0; k < MAX_WIDE; ++k)
        types[k] = WOORT_IRv2_TYPE_INT;

    if (s_mode == MODE_DEBUG_VARIABLES)
        woort_IRv2_set_debug_variables(c, true);

    for (int32_t k = 0; k < p->m_global_count; ++k)
    {
        p->m_globals[k] = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, NULL);
        if (p->m_globals[k] == NULL)
            return;
    }

    /* 先建好全部函数：调用要引用被调方 */
    for (int32_t i = 0; i < p->m_count; ++i)
    {
        Func* const f = &p->m_funcs[i];
        const bool entry = i == p->m_count - 1;
        char name[8];

        (void)snprintf(name, sizeof(name), entry ? "main" : "f%d", i);

        f->m_entry = NULL;
        f->m_function = woort_IRv2_function(c, name, types, f->m_params, false,
            types, f->m_captures, entry ? &WOORT_TYPE_VEC : &WOORT_TYPE_INT, &f->m_entry);

        if (f->m_function == NULL)
            return;

        if (entry)
            (void)woort_IRv2_set_entry(c, f->m_function);
        else if (inline_always)
        {
            /* 强制内联在任何挡位下都生效，所以 Debug 构建下（挡位 0）也在跑内联器 */
            (void)woort_IRv2_function_set_inline(f->m_function, WOORT_IRv2_INLINE_ALWAYS);
        }

        if (s_mode == MODE_BLOCK_PARAMS)
            continue;

        for (int32_t k = 0; k < f->m_var_count; ++k)
            f->m_vars[k] = _new_variable(f, WOORT_IRv2_TYPE_INT, k);
        for (int32_t k = 0; k < f->m_vec_count; ++k)
            f->m_vars[f->m_var_count + k] = _new_variable(f, WOORT_IRv2_TYPE_VEC, f->m_var_count + k);
        for (int32_t k = 0; k < f->m_closure_count; ++k)
            f->m_vars[f->m_var_count + f->m_vec_count + k] =
                _new_variable(f, WOORT_IRv2_TYPE_CLOSURE, f->m_var_count + f->m_vec_count + k);
    }

    for (int32_t i = 0; i < p->m_count; ++i)
    {
        Func* const f = &p->m_funcs[i];
        const bool entry = i == p->m_count - 1;

        State state;
        memset(&state, 0, sizeof(state));
        state.m_compiler = c;
        state.m_func = f;
        state.m_block_params = s_mode == MODE_BLOCK_PARAMS;

        woort_IRv2Block* const end = _emit_range(&state, f->m_entry, 0, f->m_stmt_count);
        if (state.m_failed || end == NULL)
            return;

        const woort_IRv2Value* const modulus = _int(c, P);

        if (!entry)
        {
            const woort_IRv2Value* const value = _read_var(&state, end, KIND_INT, f->m_return_var);
            if (value != NULL)
                (void)woort_IRv2_ret(end, woort_IRv2_mod(end, value, modulus));
            continue;
        }

        const woort_IRv2Value* results[MAX_VARS];

        for (int32_t k = 0; k < f->m_var_count; ++k)
        {
            const woort_IRv2Value* const value = _read_var(&state, end, KIND_INT, k);
            if (value == NULL)
                return;

            results[k] = woort_IRv2_mod(end, value, modulus);
        }

        (void)woort_IRv2_ret(end, woort_IRv2_mk_vec(end, results, f->m_var_count));
    }
}

/* ========== 缩小反例 ========== */

/*
 * 结果不一致时把程序缩小，让剩下的程序仍然不一致：逐条试着删语句（if、循环连同里面的语句一起）、
 * 把表达式换成常量 0，改完之后结果仍然不一致就留下这个改动，直到一轮下来再也没有可留下的。
 *
 * 只用「变量 + 解释器」这一种方式判断，它是发射方式里最快的一种；不一致出在变量位置上
 * （停下来按名字读变量的方式：调试器按名字读到的值不对）时用同一种方式判断，调试器仍然挂着。入口处的
 * 初始化语句不删，创建闭包的语句也不删（删了之后经闭包调用时实参的个数就对不上被调的函数），
 * 所以剩下的程序始终合法。最多试 IRV2_RANDOM_REDUCE 次（默认 20000）。
 */
static int s_reduce_evaluations;
static int s_reduce_limit = 20000;
static int s_reduce_mode = MODE_VARIABLES;

/* 当前程序（可能已经删改过）在「变量 + 解释器」（或 g_reduce_mode 那一种方式）下的结果与参考结果
 * 是否不一致。quiet 为假时把不一致的地方照常打印出来（缩小结束时给最终的那个程序用）。 */
WOORT_NODISCARD static bool _mismatch(bool quiet)
{
    const Func* const entry = &s_program.m_funcs[s_program.m_count - 1];

    Frame frame;
    s_runaway = false;
    s_snapshot_count = 0;
    s_chain_length = 0;
    _count_calls();
    s_mode = s_reduce_mode;
    s_record = _located();
    _exec(&s_program, entry, &frame, 0, entry->m_stmt_count);
    s_record = false;
    if (s_runaway)
        return false;

    long long expected[MAX_VARS];
    for (int32_t k = 0; k < entry->m_var_count; ++k)
        expected[k] = (long long)(frame.m_vars[k] % P);

    ++s_reduce_evaluations;

    const int failures_before = s_failures;
    WOORT_RUN_TAG = "reduced";
    s_loc_stops = 0;
    s_loc_broken = false;
    s_quiet += quiet ? 1 : 0;
    (void)_run_program(0, &_build_random, NULL, NULL, expected, entry->m_var_count);
    s_quiet -= quiet ? 1 : 0;

    /* 这里的失败只用来判断，不计入测试的结果 */
    const bool mismatch = s_failures != failures_before;
    s_failures = failures_before;
    return mismatch;
}

WOORT_NODISCARD static uint8_t _deleted_kind(uint8_t kind)
{
    return kind == ST_IF ? ST_DELETED_IF : kind == ST_LOOP ? ST_DELETED_LOOP : ST_DELETED;
}

/* 删掉下标 i 的语句；if 和循环连同嵌套在里面的语句一起标记为删掉 */
static void _delete_statement(Func* f, int32_t i)
{
    const int32_t after = _after_nested(&f->m_stmts[i]);

    f->m_stmts[i].m_kind = _deleted_kind(f->m_stmts[i].m_kind);
    for (int32_t k = i + 1; k < after; ++k)
        f->m_stmts[k].m_kind = _deleted_kind(f->m_stmts[k].m_kind);
}

/* 返回是否用「变量 + 解释器」复现了不一致（复现了就打印缩小后的程序） */
WOORT_NODISCARD static bool _reduce(void)
{
    s_reduce_evaluations = 0;

    if (!_mismatch(true))
        return false;

    bool changed = true;

    while (changed && s_reduce_evaluations < s_reduce_limit)
    {
        changed = false;

        /* 删语句 */
        for (int32_t fi = 0; fi < s_program.m_count && s_reduce_evaluations < s_reduce_limit; ++fi)
        {
            Func* const f = &s_program.m_funcs[fi];
            Stmt trial[MAX_STMTS];

            for (int32_t i = f->m_stmt_count; i-- > f->m_body && s_reduce_evaluations < s_reduce_limit;)
            {
                Stmt* const s = &f->m_stmts[i];

                if (s->m_kind >= ST_FIRST_DELETED)
                {
                    --i;
                    continue;
                }

                /* 创建闭包的语句、写全局槽的语句留着 */
                if (s->m_kind == ST_CLOSURE || s->m_kind == ST_GSTORE)
                {
                    --i;
                    continue;
                }

                memcpy(trial, f->m_stmts, sizeof(trial));
                _delete_statement(f, i);

                if (_mismatch(true))
                    changed = true;
                else
                    memcpy(f->m_stmts, trial, sizeof(trial));

                --i;
            }
        }

        /* 表达式换成常量 0 */
        for (int32_t fi = 0; fi < s_program.m_count && s_reduce_evaluations < s_reduce_limit; ++fi)
        {
            Func* const f = &s_program.m_funcs[fi];

            for (int32_t e = f->m_expr_count; e-- > 1 && s_reduce_evaluations < s_reduce_limit;)
            {
                Expr* const x = &f->m_exprs[e];

                if (x->m_op == OP_CONST)
                {
                    --e;
                    continue;
                }

                const Expr saved = *x;
                const bool boolean =
                    x->m_op == OP_CMP || x->m_op == OP_NOT || x->m_op == OP_AND || x->m_op == OP_OR;

                /* 整数表达式换成常量 0；布尔表达式换成恒假的比较（0 < 0），位置上还得是布尔值 */
                memset(x, 0, sizeof(*x));
                x->m_op = boolean ? OP_CMP : OP_CONST;
                x->m_compare = CMP_LT;
                x->m_bound = 1;

                if (_mismatch(true))
                    changed = true;
                else
                    *x = saved;

                --e;
            }
        }
    }

    (void)printf("---- reduced program, still mismatching (%d evaluations):\n", s_reduce_evaluations);
    _print_program(&s_program);
    (void)fflush(stdout);

    /* 把缩小后的程序再跑一遍，照常打印不一致的地方 */
    (void)_mismatch(false);
    return true;
}

/* ========== 运行 ========== */

static const char* const WOORT_MODE_NAMES[MODE_COUNT] =
    { "variables", "debug variables", "block params", "inlined", "locations", "inlined locations" };

static bool s_trace;   /* IRV2_RANDOM_TRACE：每个种子、每次运行打印一行 */
static bool s_list;    /* 同时打印程序清单 */

/* ========== 插槽配置 ========== */

enum { SLOTS_FIRST, SLOTS_ALL_OFF, SLOTS_COUNT };

static uint32_t s_passes_default;      /* woort_init 之后的开关（默认值随构建不同） */
static woort_SettingInlineCall_t s_inline_default;   /* woort_init 之后的内联挡位 */
static uint32_t s_off[SLOTS_COUNT];    /* 各组关掉的插槽 */
static bool s_off_random;              /* IRV2_RANDOM_OFF=random：第一组的掩码每个种子现抽 */
static char s_slots_names[SLOTS_COUNT][48];

/* 应用第 slots 组的插槽设置（finish 时读运行期设置） */
static void _apply_slots(int slots)
{
    _woort_setting_set_optimize_passes(s_passes_default & ~s_off[slots]);
    _woort_setting_set_optimize_inline_call(
        slots == SLOTS_ALL_OFF ? WOORT_SETTING_INLINE_CALL_OFF : s_inline_default);
}

static void _name_slots(void)
{
    for (int slots = 0; slots < SLOTS_COUNT; ++slots)
    {
        if (slots == SLOTS_ALL_OFF)
            (void)snprintf(s_slots_names[slots], sizeof(s_slots_names[slots]), "all optional slots off");
        else if (s_off[slots] == 0)
            (void)snprintf(s_slots_names[slots], sizeof(s_slots_names[slots]), "default slots");
        else
            (void)snprintf(s_slots_names[slots], sizeof(s_slots_names[slots]), "slots off 0x%x", s_off[slots]);
    }
}

/* ========== 调试信息里的变量位置 ========== */

static woort_WAIPO_Debugger* s_loc_debugger;

WOORT_NODISCARD static bool _loc_variable(const woort_WAIPO_Debugger_VariableInfo* info, void* userdata)
{
    (void)userdata;

    /* 短名字会连带找出「被调方::短名字」的变量：只认全名相同的那个 */
    if (strcmp(info->m_name, WOORT_LOC_WANTED) == 0)
    {
        s_loc_got = true;
        s_loc_value = (long long)info->m_value->m_integer;
    }

    return true;
}

/* 函数的名字：入口是 main，库函数是 f 加下标 */
static void _function_name(int32_t index, char* out, size_t size)
{
    if (index == s_program.m_count - 1)
        (void)snprintf(out, size, "main");
    else
        (void)snprintf(out, size, "f%d", index);
}

/*
 * 停下来按名字读变量的方式的一个停点：参考求值在同一个地方记下的是第 g_loc_stops 帧。
 *
 * 不内联时停点所在的函数就是那一帧的函数。库函数全部内联时，停点落在调用链从里往外第一个没被内联掉的
 * 函数里，从它往里的各层被调方的变量在它的位置表里，名字是「各层被调方的名字::原名」。调用链上有哪一层
 * 在它的调用方里被内联了两次（同一个函数两个调用点），两次的变量同名、按名字分不清：这样的停点只核对
 * 停在哪个函数里，不核对变量的值。
 *
 * 按名字读得到的 INT 变量，值必须与那一帧相同（读不到的不算）。
 */
WOORT_NODISCARD static woort_WAIPO_TrapEndBehavior _loc_trap(
    woort_WAIPO_Debugger* debugger,
    woort_VMRuntime* vm)
{
    (void)vm;

    const size_t stop = s_loc_stops++;

    if (s_loc_broken)
        return WOORT_WAIPO_TRAP_CONTINUE;

    if (stop >= s_snapshot_count)
    {
        _fail("locations: stop %u has no reference frame (the reference recorded %u statements)",
            (unsigned)stop, (unsigned)s_snapshot_count);
        s_loc_broken = true;
        return WOORT_WAIPO_TRAP_CONTINUE;
    }

    const Snapshot* const snapshot = &s_snapshots[stop];
    const int32_t* const chain = snapshot->m_chain;
    const int32_t length = snapshot->m_chain_length;
    const Func* const f = &s_program.m_funcs[snapshot->m_function];

    char expected[8];
    _function_name(snapshot->m_function, expected, sizeof(expected));

    /* 停在哪个函数里：指令偏移落在哪个函数的边界里 */
    const woort_VMRuntime* const runtime = woort_WAIPO_Debugger_do_get_current_vm(debugger);
    const uint32_t offset = (uint32_t)(runtime->m_ip - runtime->m_env->m_code_begin);

    /* OPTIONAL */ const woort_FunctionBoundary_t* const boundary =
        _woort_CodeEnv_find_function_boundary_by_offset(runtime->m_env, offset);

    const char* const where = boundary != NULL && boundary->m_name != NULL ? boundary->m_name : "?";

    /* 停点在调用链上的哪一层里：不内联时就是当前这一层；内联时从里往外找 */
    int32_t depth = 0;
    while (s_mode == MODE_INLINED_LOCATIONS && depth + 1 < length)
    {
        char name[8];
        _function_name(chain[length - 1 - depth], name, sizeof(name));

        if (strcmp(where, name) == 0)
            break;

        ++depth;
    }

    char at[8];
    _function_name(chain[length - 1 - depth], at, sizeof(at));

    if (strcmp(where, at) != 0)
    {
        char path[8 * MAX_FUNCS] = "";

        for (int32_t j = 0; j < length; ++j)
        {
            char name[8];
            _function_name(chain[j], name, sizeof(name));
            (void)snprintf(path + strlen(path), sizeof(path) - strlen(path), "%s%s", j != 0 ? " > " : "", name);
        }

        _fail("locations: stop %u is in \"%s\", the reference frame is in \"%s\" (call chain %s)",
            (unsigned)stop, where, expected, path);
        s_loc_broken = true;
        return WOORT_WAIPO_TRAP_CONTINUE;
    }

    /* 变量的全名：从停点所在函数往里的各层被调方的名字加「::」 */
    char prefix[8 * MAX_FUNCS] = "";
    int32_t used = 0;

    for (int32_t level = length - depth; level < length; ++level)
    {
        if (s_calls[chain[level - 1]][chain[level]] != 1)
        {
            ++s_loc_ambiguous;
            return WOORT_WAIPO_TRAP_CONTINUE;
        }

        char name[8];
        _function_name(chain[level], name, sizeof(name));
        (void)snprintf(prefix + used, sizeof(prefix) - (size_t)used, "%s::", name);
        used += (int32_t)strlen(prefix + used);
    }

    for (int32_t k = 0; k < f->m_var_count; ++k)
    {
        char name[sizeof(prefix) + 8];
        (void)snprintf(name, sizeof(name), "%sv%d", prefix, k);

        s_loc_got = false;
        WOORT_LOC_WANTED = name;
        (void)woort_WAIPO_Debugger_do_get_variable_by_name(debugger, name, &_loc_variable, NULL);

        ++s_loc_reads;
        if (!s_loc_got)
            continue;

        ++s_loc_readable;
        if (used != 0)
            ++s_loc_qualified;

        if (s_loc_value != (long long)snapshot->m_vars[k])
        {
            _fail("locations: stop %u in \"%s\": \"%s\" reads %lld, the reference has %lld",
                (unsigned)stop, where, name, s_loc_value, (long long)snapshot->m_vars[k]);

            s_loc_broken = true;
            break;
        }
    }

    return WOORT_WAIPO_TRAP_CONTINUE;
}

/* 生成并求值一个种子，再按各种方式发射、在解释器与 JIT 下运行、与参考结果比较 */
WOORT_NODISCARD static bool _check_seed(uint64_t seed, int* jit_linked)
{
    s_random = seed * 0x9E3779B97F4A7C15ULL + 0xD1B54A32D192ED03ULL;
    (void)_random();

    _generate(&s_program);

    /* 掩码在程序生成之后抽：不改变生成器读到的那一串随机数，同一种子的程序与以前相同 */
    if (s_off_random)
    {
        s_off[SLOTS_FIRST] = _below(1u << WOORT_IRV2_PASS_COUNT);
        _name_slots();
    }

    if (s_trace)
    {
        (void)printf("--- seed %" PRIu64 "\n", seed);
        if (s_list)
            _print_program(&s_program);
        (void)fflush(stdout);
    }

    /* 参考结果；停下来按名字读变量的两种方式还要每条语句之后的一帧 */
    Frame frame;
    s_runaway = false;
    s_snapshot_count = 0;
    s_chain_length = 0;
    _count_calls();
    s_record = true;
    _exec(&s_program, &s_program.m_funcs[s_program.m_count - 1], &frame, 0, s_program.m_funcs[s_program.m_count - 1].m_stmt_count);
    s_record = false;

    if (s_runaway)
    {
        WOORT_RUN_TAG = "random";
        _fail("seed %" PRIu64 ": a loop of the generated program does not terminate", seed);
        return false;
    }

    long long expected[MAX_VARS];
    for (int32_t k = 0; k < s_program.m_entry_vars; ++k)
        expected[k] = (long long)(frame.m_vars[k] % P);

    const int failures_before = s_failures;
    bool listed = false;

    for (int slots = 0; slots < SLOTS_COUNT; ++slots)
    {
        _apply_slots(slots);

        for (int mode = 0; mode < MODE_COUNT; ++mode)
        {
            s_mode = mode;

            const bool located = _located();
            const bool inlined = mode == MODE_INLINED_LOCATIONS;

            if (located)
            {
                /* 内联会把被调方的语句搬进调用方，停点所在的函数就对不上：不内联的这种方式不内联 */
                if (!inlined)
                    _woort_setting_set_optimize_inline_call(WOORT_SETTING_INLINE_CALL_OFF);

                if (woort_WAIPO_Debugger_attach(&_loc_trap, &s_loc_debugger)
                    != WOORT_DEBUGGER_ATTACH_RESULT_SUCCESS)
                {
                    _fail("locations: attach: out of memory");
                    break;
                }
            }

            for (int jit = 0; jit < 2; ++jit)
            {
                char tag[160];
                (void)snprintf(tag, sizeof(tag), "random(seed %" PRIu64 ", %s, %s, %s)", seed,
                    WOORT_MODE_NAMES[mode], jit ? "jit" : "interpreter", s_slots_names[slots]);
                WOORT_RUN_TAG = tag;

                if (s_trace)
                {
                    (void)printf("run %s\n", tag);
                    (void)fflush(stdout);
                }

                s_loc_stops = 0;
                s_loc_reads = 0;
                s_loc_readable = 0;
                s_loc_ambiguous = 0;
                s_loc_qualified = 0;
                s_loc_broken = false;

                *jit_linked = _run_program(jit, &_build_random, NULL, NULL, expected, s_program.m_entry_vars) || *jit_linked;

                if (located && !s_loc_broken && s_loc_stops != s_snapshot_count)
                    _fail("locations: the program stopped %u times, the reference recorded %u statements",
                        (unsigned)s_loc_stops, (unsigned)s_snapshot_count);

                if (located)
                {
                    const int which = inlined ? 1 : 0;
                    s_loc_total_stops[which] += s_loc_stops;
                    s_loc_total_reads[which] += s_loc_reads;
                    s_loc_total_readable[which] += s_loc_readable;
                    s_loc_total_ambiguous += s_loc_ambiguous;
                    s_loc_total_qualified += s_loc_qualified;
                }

                if (s_failures != failures_before && !listed)
                {
                    listed = true;
                    s_reduce_mode = located ? mode : MODE_VARIABLES;
                    (void)printf("---- mismatch in %s (expected:", tag);
                    for (int32_t k = 0; k < s_program.m_entry_vars; ++k)
                        (void)printf(" %lld", expected[k]);
                    (void)printf(")\n");

                    /* 能用「变量 + 解释器」复现就打印缩小后的程序；不能就打印原程序 */
                    if (!_reduce())
                        _print_program(&s_program);

                    (void)fflush(stdout);
                }

                if (s_failures != failures_before)
                    break;
            }

            if (located)
            {
                woort_VMRuntime_Debugger_detach_and_drain();
                _apply_slots(slots);
            }

            if (s_failures != failures_before)
                return false;
        }
    }

    return true;
}

/* ========== Main ========== */

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    woort_init(0, NULL);
    setvbuf(stdout, NULL, _IONBF, 0);

    (void)printf("\n=== IRv2 (high-level typed SSA IR): random programs against a C reference ===\n\n");

    s_trace = getenv("IRV2_RANDOM_TRACE") != NULL;
    s_list = getenv("IRV2_RANDOM_LIST") != NULL;

    uint64_t first = 1;
    uint64_t seeds = 200;

    const char* const count = getenv("IRV2_RANDOM_SEEDS");
    const char* const one = getenv("IRV2_RANDOM_SEED");
    const char* const reduce = getenv("IRV2_RANDOM_REDUCE");

    if (count != NULL)
        seeds = (uint64_t)strtoull(count, NULL, 10);
    if (reduce != NULL)
        s_reduce_limit = atoi(reduce);
    if (one != NULL)
    {
        first = (uint64_t)strtoull(one, NULL, 10);
        seeds = 1;
        s_trace = true;
        s_list = true;
    }

    /* 插槽配置：默认设置（或 IRV2_RANDOM_OFF 指定的），加上全部关掉 */
    s_passes_default = _woort_setting_get_optimize_passes();
    s_inline_default = _woort_setting_get_optimize_inline_call();

    const char* const off = getenv("IRV2_RANDOM_OFF");
    if (off != NULL && strcmp(off, "random") == 0)
        s_off_random = true;
    else if (off != NULL)
        s_off[SLOTS_FIRST] = (uint32_t)strtoul(off, NULL, 0);

    s_off[SLOTS_ALL_OFF] = WOORT_IRV2_PASS_ALL;
    _name_slots();
    (void)printf("slot settings: %s; %s\n",
        s_off_random ? "a random mask per seed (IRV2_RANDOM_OFF=random)" : s_slots_names[SLOTS_FIRST],
        s_slots_names[SLOTS_ALL_OFF]);

    int jit_linked = 0;
    uint64_t passed = 0;

    for (uint64_t seed = first; seed < first + seeds; ++seed)
    {
        if (_check_seed(seed, &jit_linked))
            ++passed;
    }

    if (passed == seeds)
        (void)printf("ok random: %" PRIu64 " seeds x %d emission modes x %d slot settings%s\n", seeds, MODE_COUNT,
            SLOTS_COUNT, jit_linked ? " [jit linked]" : "");
    else
        (void)printf("FAIL random: %" PRIu64 " of %" PRIu64 " seeds mismatched\n", seeds - passed, seeds);

    (void)printf("locations: %u stops, %u of %u variable reads readable\n",
        (unsigned)s_loc_total_stops[0], (unsigned)s_loc_total_readable[0], (unsigned)s_loc_total_reads[0]);
    (void)printf("inlined locations: %u stops, %u of %u variable reads readable (%u of them named \"callee::var\"),"
        " %u stops not checked (a function inlined twice into one frame)\n",
        (unsigned)s_loc_total_stops[1], (unsigned)s_loc_total_readable[1], (unsigned)s_loc_total_reads[1],
        (unsigned)s_loc_total_qualified, (unsigned)s_loc_total_ambiguous);

    (void)printf("\n  %d failure(s).\n\n", s_failures);

    woort_shutdown(NULL, NULL);

    if (s_failures == 0)
    {
        (void)printf("test_irv2_random: ALL PASS\n");
        return 0;
    }

    (void)printf("test_irv2_random: %d FAILURES\n", s_failures);
    return 1;
}
