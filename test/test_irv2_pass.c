/*
 * IRv2 的插槽（可选的优化，见 doc/irv2.md 的「层级框架」）：每一项一个开关，逐项验证。
 *
 * 每个插槽一个小程序，看其中某个函数的指令。同一个程序编译两遍——全部插槽打开，再关掉这一个——
 * 两遍的指令形状都要对得上：关掉之后多出来的正是这项优化省掉的东西（搬运、检查、单独的比较、
 * 回边上的无条件跳转……），打开之后不再有。两种设置下程序都在解释器与 JIT 下运行，结果相同。
 *
 *   1. simplify         —— 常量折叠与常量分支剪枝
 *   2. tail-recursion   —— 自尾调用换成回边
 *   3. loop-rotation    —— 回边直接回到条件的两边
 *   4. param-pruning    —— 穿过合流点时没被改写的变量不再搬运
 *   5. param-coalescing —— 内外层循环头上的同一个变量共用寄存器
 *   6. direct-write     —— 循环里的新值直接写进循环头参数的寄存器
 *   7. dead-code        —— 没人读的结果整条去掉
 *   8. load-box-fusion  —— 字段读取与装箱融成一条指令
 *   9. sinking          —— 只用一次的实参表达式直接算进实参槽
 *  10. branch-fusion    —— 比较融进条件跳转
 *  11. copy-hoisting    —— 条件跳转两条边上的相同搬运只发一次
 *  12. div-check        —— 除数是安全的常量时不发除法检查
 *  13. builtin-call     —— 内置原生函数的调用换成对应的指令：身份调用留下实参，长度与判空、位运算换成指令，map_set_* 换成写映射
 *  14. super-instruction —— 字段读取并进算术、加载并进长度指令（这一项在 LIR 里运行）
 *
 * 「预留」是入口 PUSHRCHK 的那个数：函数帧为寄存器与操作数窗口预留的格数，少一个只用一次的值就少一格。
 * 内联挡位设为 0，程序里没有强制内联的函数：内联不改变这里的形状（内联自己的挡位在
 * test_irv2_inline.c）。Debug 构建下优化默认全关，这里显式设置每组要打开的插槽。
 *
 * 设置 IRV2_PASS_DUMP 后把每个用例两种设置下的反汇编都打印出来。
 */

#include "test_irv2_common.h"

#include "woort_disassembly.h"
#include "woort_ir_function.h"
#include "woort_irv2_core.h"
#include "woort_opcode.h"
#include "woort_setting.h"

#include <inttypes.h>

#define MAX_INSTRUCTIONS 512
#define MAX_FUNCTIONS 8

/* ========== 解码 ========== */

typedef struct Ins
{
    uint32_t m_op;           /* 主操作码（跳转按它分组：助记符的后缀随比较方式变） */
    char m_mnemonic[16];     /* 助记符：反汇编文本的第一个词 */
    char m_text[128];        /* 反汇编文本 */

} Ins;

typedef struct Fn
{
    const woort_IRv2Function* m_function;
    Ins* m_ins;
    size_t m_count;

} Fn;

typedef struct Module
{
    woort_IRv2Compiler* m_compiler;
    woort_CodeEnv* m_cenv;
    Fn m_functions[MAX_FUNCTIONS];
    size_t m_count;

} Module;

static char s_text[128];
static size_t s_text_length;

WOORT_NODISCARD static int _text_callback(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(s_text + s_text_length, sizeof(s_text) - s_text_length, fmt, ap);
    va_end(ap);

    if (n > 0)
    {
        s_text_length += (size_t)n;
        if (s_text_length >= sizeof(s_text))
            s_text_length = sizeof(s_text) - 1;
    }

    return n;
}

/* 把函数的字节码解码成指令列表（助记符与反汇编文本） */
static void _decode(const woort_CodeEnv* cenv, const woort_IRv2Function* f, Fn* fn)
{
    const woort_Bytecode* p = cenv->m_code_begin + f->m_lir->m_code_offset;
    const woort_Bytecode* const end = p + f->m_lir->m_code_length;

    fn->m_function = f;
    fn->m_count = 0;

    while (p < end && fn->m_count < MAX_INSTRUCTIONS)
    {
        s_text_length = 0;
        s_text[0] = '\0';

        const woort_Bytecode* const next = _woort_disassembly(p, &_text_callback);

        /* 反汇编文本带着行尾的换行，去掉 */
        if (s_text_length > 0 && s_text[s_text_length - 1] == '\n')
            s_text[--s_text_length] = '\0';

        Ins* const ins = &fn->m_ins[fn->m_count++];
        ins->m_op = WOORT_BYTECODE(OP6, p[0]);
        memcpy(ins->m_text, s_text, s_text_length + 1);

        size_t length = 0;
        while (s_text[length] != '\0' && s_text[length] != ' ' && length < sizeof(ins->m_mnemonic) - 1)
            ++length;

        memcpy(ins->m_mnemonic, s_text, length);
        ins->m_mnemonic[length] = '\0';

        p = next;
    }
}

/* 建程序、finish、把每个函数解码出来 */
static void _compile(Build build, Module* m)
{
    memset(m, 0, sizeof(*m));

    m->m_compiler = woort_IRv2_compiler(WOORT_IRv2_DEBUG_FULL);
    if (m->m_compiler == NULL)
    {
        _fail("compiler: out of memory");
        return;
    }

    build(m->m_compiler);

    if (!woort_IRv2_finish(m->m_compiler, &m->m_cenv))
    {
        _fail("finish failed");
        return;
    }

    for (size_t i = 0; i < _woort_vector_size(&m->m_compiler->m_functions); ++i)
    {
        if (m->m_count == MAX_FUNCTIONS)
        {
            _fail("too many functions for the decoder");
            break;
        }

        Fn* const fn = &m->m_functions[m->m_count++];
        fn->m_ins = (Ins*)malloc(MAX_INSTRUCTIONS * sizeof(Ins));
        if (fn->m_ins == NULL)
        {
            _fail("decoder: out of memory");
            break;
        }

        _decode(m->m_cenv, *(const woort_IRv2Function* const*)_woort_vector_at(&m->m_compiler->m_functions, i), fn);

        if (fn->m_count == MAX_INSTRUCTIONS)
            _fail("function %s has more than %d instructions",
                fn->m_function->m_name != NULL ? fn->m_function->m_name : "?", MAX_INSTRUCTIONS);
    }
}

static void _dispose(Module* m)
{
    for (size_t i = 0; i < m->m_count; ++i)
        free(m->m_functions[i].m_ins);

    if (m->m_cenv != NULL)
        woort_CodeEnv_drop(m->m_cenv);
    if (m->m_compiler != NULL)
        woort_IRv2_close(m->m_compiler);
}

WOORT_NODISCARD static const Fn* _decoded(const Module* m, const char* name)
{
    for (size_t i = 0; i < m->m_count; ++i)
    {
        const char* const other = m->m_functions[i].m_function->m_name;
        if (other != NULL && strcmp(other, name) == 0)
            return &m->m_functions[i];
    }

    return NULL;
}

/* ========== 数指令 ========== */

/* fn 里助记符恰好是 mnemonic 的指令条数 */
WOORT_NODISCARD static size_t _count(const Fn* fn, const char* mnemonic)
{
    size_t count = 0;
    for (size_t i = 0; i < fn->m_count; ++i)
        count += strcmp(fn->m_ins[i].m_mnemonic, mnemonic) == 0;
    return count;
}

/* fn 里助记符以 prefix 开头的指令条数 */
WOORT_NODISCARD static size_t _count_prefix(const Fn* fn, const char* prefix)
{
    size_t count = 0;
    for (size_t i = 0; i < fn->m_count; ++i)
        count += strncmp(fn->m_ins[i].m_mnemonic, prefix, strlen(prefix)) == 0;
    return count;
}

/* fn 里这种主操作码的指令条数 */
WOORT_NODISCARD static size_t _count_op(const Fn* fn, uint32_t opcode)
{
    size_t count = 0;
    for (size_t i = 0; i < fn->m_count; ++i)
        count += fn->m_ins[i].m_op == opcode;
    return count;
}

/* 调用指令：直接调用与经闭包的调用 */
WOORT_NODISCARD static size_t _calls(const Fn* fn)
{
    return _count_prefix(fn, "CALL");
}

/* 无条件跳转 */
WOORT_NODISCARD static size_t _jumps(const Fn* fn)
{
    return _count_op(fn, WOORT_OPCODE_JFWD) + _count_op(fn, WOORT_OPCODE_JBCK);
}

/* 比较融在里面的条件跳转（JFWDLT、JFWDEL、JBCKLT 一类） */
WOORT_NODISCARD static size_t _compare_jumps(const Fn* fn)
{
    return _count_op(fn, WOORT_OPCODE_JFDCMP) + _count_op(fn, WOORT_OPCODE_JBCKCMP);
}

/* 看一个寄存器的条件跳转（JFWDZ、JFWDNZ 一类） */
WOORT_NODISCARD static size_t _register_jumps(const Fn* fn)
{
    return _count_op(fn, WOORT_OPCODE_JFWDCND) + _count_op(fn, WOORT_OPCODE_JBCKCND);
}

/* 比较指令：单独算出布尔值的比较（融进跳转的不算）：LTI、LT、LTR 一族 */
WOORT_NODISCARD static size_t _compares(const Fn* fn)
{
    return _count_prefix(fn, "LT") + _count_prefix(fn, "LE") + _count_prefix(fn, "GT") + _count_prefix(fn, "GE") +
        _count_prefix(fn, "EQ") + _count_prefix(fn, "NE");
}

/* 乘法指令：MULI、CMULI、MUL、CMUL */
WOORT_NODISCARD static size_t _multiplies(const Fn* fn)
{
    return _count(fn, "MUL") + _count(fn, "MULI") + _count(fn, "CMUL") + _count(fn, "CMULI");
}

/* 入口预留的格数（PUSHRCHK 的操作数）；没有 PUSHRCHK 时是 -1 */
WOORT_NODISCARD static long long _frame(const Fn* fn)
{
    if (fn->m_count == 0 || strcmp(fn->m_ins[0].m_mnemonic, "PUSHRCHK") != 0)
        return -1;

    return strtoll(fn->m_ins[0].m_text + strlen("PUSHRCHK"), NULL, 10);
}

/* ========== 用例 ========== */

typedef void (*Check)(const char* tag, const Fn* on, const Fn* off);

typedef struct Case
{
    const char* m_name;                 /* 插槽在命令行里的名字 */
    woort_IRv2Pass_t m_pass;
    Build m_build;
    const char* m_function;             /* 看哪个函数的指令 */
    Check m_check;
    const long long* m_expected;        /* 入口返回的向量 */
    int m_count;

} Case;

/* 一个量在两种设置下的条数：on 是全部插槽打开时，off 是再关掉这个插槽时 */
static void _shape(const char* tag, const char* what, size_t on, size_t expected_on, size_t off, size_t expected_off)
{
    char text[96];

    (void)snprintf(text, sizeof(text), "%s: %s, slot on", tag, what);
    _check_int(text, (long long)on, (long long)expected_on);

    (void)snprintf(text, sizeof(text), "%s: %s, slot off", tag, what);
    _check_int(text, (long long)off, (long long)expected_off);
}

/* 入口预留的格数，同上 */
static void _shape_frame(const char* tag, const Fn* on, long long expected_on, const Fn* off, long long expected_off)
{
    _shape(tag, "frame slots", (size_t)_frame(on), (size_t)expected_on, (size_t)_frame(off), (size_t)expected_off);
}

static void _dump(const char* tag, const char* which, const Fn* fn)
{
    if (getenv("IRV2_PASS_DUMP") == NULL)
        return;

    (void)printf("---- %s, %s: %s (%u instructions)\n", tag, which,
        fn->m_function->m_name != NULL ? fn->m_function->m_name : "?", (unsigned)fn->m_count);
    for (size_t i = 0; i < fn->m_count; ++i)
        (void)printf("  %3u  %s\n", (unsigned)i, fn->m_ins[i].m_text);
}

/* 编译两遍、核对形状，再在两种设置下各跑解释器与 JIT */
static void _run_case(const Case* const k)
{
    const uint32_t all = WOORT_IRV2_PASS_ALL;
    const int failures_before = s_failures;

    char tag[64];
    (void)snprintf(tag, sizeof(tag), "%s(shape)", k->m_name);
    WOORT_RUN_TAG = tag;
    _woort_setting_set_optimize_inline_call(WOORT_SETTING_INLINE_CALL_OFF);

    Module on;
    _woort_setting_set_optimize_passes(all);
    _compile(k->m_build, &on);

    Module off;
    _woort_setting_set_optimize_passes(all & ~WOORT_IRV2_PASS_BIT(k->m_pass));
    _compile(k->m_build, &off);

    const Fn* const fn_on = _decoded(&on, k->m_function);
    const Fn* const fn_off = _decoded(&off, k->m_function);
    if (fn_on == NULL || fn_off == NULL)
        _fail("function \"%s\" not decoded", k->m_function);
    else
    {
        _dump(k->m_name, "on", fn_on);
        _dump(k->m_name, "off", fn_off);
        k->m_check(k->m_name, fn_on, fn_off);
    }

    _dispose(&on);
    _dispose(&off);

    _report(k->m_name, failures_before, 0);

    for (int enabled = 1; enabled >= 0; --enabled)
    {
        char run_tag[64];
        (void)snprintf(run_tag, sizeof(run_tag), "%s(%s)", k->m_name, enabled ? "on" : "off");
        WOORT_RUN_TAG = run_tag;

        _woort_setting_set_optimize_passes(enabled ? all : all & ~WOORT_IRV2_PASS_BIT(k->m_pass));

        const int run_failures = s_failures;
        int jit_linked = 0;
        for (int jit = 0; jit < 2; ++jit)
            jit_linked = _run_program(jit, k->m_build, NULL, NULL, k->m_expected, k->m_count) || jit_linked;

        _report(run_tag, run_failures, jit_linked);
    }
}

/* ========== 1. 化简 ========== */

/*
 * fold(x) = x + 2 * 3 + (4 + 5)，写在一个恒真的条件分支里：常量乘法与常量加法在编译时算掉；
 * 条件 1 < 2 是常量，分支剪掉，走不到的 else 块删掉，剩下的直线块并成一个。
 */
static void _build_simplify(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "fold", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    woort_IRv2Block* const yes = f != NULL ? _block(f) : NULL;
    woort_IRv2Block* const no = f != NULL ? _block(f) : NULL;
    if (no == NULL)
        return;

    (void)woort_IRv2_cond_br(e, _less(e, _int(c, 1), _int(c, 2)), yes, NULL, 0, no, NULL, 0);
    (void)woort_IRv2_ret(yes, _add2(yes,
        _add2(yes, _mul2(yes, _int(c, 2), _int(c, 3)), _add2(yes, _int(c, 4), _int(c, 5))), woort_IRv2_param(f, 0)));
    (void)woort_IRv2_ret(no, _sub2(no, woort_IRv2_param(f, 0), _int(c, 100)));

    e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const results[2] = { _call1(e, f, _int(c, 1)), _call1(e, f, _int(c, 20)) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

static const long long WOORT_EXPECTED_SIMPLIFY[2] = { 16, 35 };

static void _check_simplify(const char* tag, const Fn* on, const Fn* off)
{
    _shape(tag, "multiplications", _multiplies(on), 0, _multiplies(off), 1);
    _shape(tag, "jumps", _count_prefix(on, "J"), 0, _count_prefix(off, "J"), 1);
    _shape(tag, "returns", _count_prefix(on, "RET"), 1, _count_prefix(off, "RET"), 2);
    _shape_frame(tag, on, 1, off, 4);
}

/* ========== 2. 尾递归消除 ========== */

/* sum(a, n) = n == 0 ? a : sum(a + n, n - 1)：自尾调用换成回边，函数里不再有调用指令 */
static void _build_tail(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "sum", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &e);
    woort_IRv2Block* const base = f != NULL ? _block(f) : NULL;
    woort_IRv2Block* const step = f != NULL ? _block(f) : NULL;
    if (step == NULL)
        return;

    (void)woort_IRv2_cond_br(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_EQ, woort_IRv2_param(f, 1), _int(c, 0)),
        base, NULL, 0, step, NULL, 0);
    (void)woort_IRv2_ret(base, woort_IRv2_param(f, 0));

    const woort_IRv2Value* const next[2] = {
        _add2(step, woort_IRv2_param(f, 0), woort_IRv2_param(f, 1)),
        _sub2(step, woort_IRv2_param(f, 1), _int(c, 1)),
    };
    (void)woort_IRv2_ret(step, _call(step, f, next, 2));

    e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const start[2] = { _int(c, 0), _int(c, 3000) };
    const woort_IRv2Value* const results[1] = { _call(e, f, start, 2) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 1));
}

static const long long WOORT_EXPECTED_TAIL[1] = { 4501500 };

static void _check_tail(const char* tag, const Fn* on, const Fn* off)
{
    _shape(tag, "calls", _calls(on), 0, _calls(off), 1);
    _shape(tag, "unconditional backward jumps", _count_op(on, WOORT_OPCODE_JBCK), 1,
        _count_op(off, WOORT_OPCODE_JBCK), 0);
}

/* ========== 3 / 6. 循环 ========== */

/*
 * total(n): s = 0; i = 0; while (i < n) { s += i; i += 1 }; return s
 * 循环旋转把回边接到条件的两边，每轮少一条无条件的回边跳转；
 * i 的新值直接写进循环头参数的寄存器，回边上不用搬。
 */
static void _build_loop(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "total", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return;

    woort_IRv2Variable* const s = _variable(f, "s");
    woort_IRv2Variable* const i = _variable(f, "i");
    woort_IRv2Block* const head = _block(f);
    woort_IRv2Block* const body = _block(f);
    woort_IRv2Block* const exit_block = _block(f);
    if (s == NULL || i == NULL || head == NULL || body == NULL || exit_block == NULL)
        return;

    _store(e, s, _int(c, 0));
    _store(e, i, _int(c, 0));
    (void)woort_IRv2_br(e, head, NULL, 0);

    (void)woort_IRv2_cond_br(head, _less(head, _load(head, i), woort_IRv2_param(f, 0)),
        body, NULL, 0, exit_block, NULL, 0);

    _store(body, s, _add2(body, _load(body, s), _load(body, i)));
    _store(body, i, _add2(body, _load(body, i), _int(c, 1)));
    (void)woort_IRv2_br(body, head, NULL, 0);

    (void)woort_IRv2_ret(exit_block, _load(exit_block, s));

    e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const results[2] = { _call1(e, f, _int(c, 5)), _call1(e, f, _int(c, 0)) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

static const long long WOORT_EXPECTED_LOOP[2] = { 10, 0 };

static void _check_rotation(const char* tag, const Fn* on, const Fn* off)
{
    _shape(tag, "unconditional jumps", _jumps(on), 0, _jumps(off), 1);
}

static void _check_direct_write(const char* tag, const Fn* on, const Fn* off)
{
    _shape(tag, "moves", _count(on, "MOV"), 0, _count(off, "MOV"), 1);
    _shape_frame(tag, on, 4, off, 5);
}

/* ========== 4. 削减平凡的块参数 ========== */

/*
 * both(x, c): v = x * 2; t = c ? v + 1 : v + 2; return t + v
 * v 穿过合流点时在哪条路上都没被改写：合流点上 v 的块参数是平凡的，连同两条入边上的搬运一起削掉。
 */
static void _build_prune(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "both", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return;

    woort_IRv2Variable* const v = _variable(f, "v");
    woort_IRv2Variable* const t = _variable(f, "t");
    woort_IRv2Block* const yes = _block(f);
    woort_IRv2Block* const no = _block(f);
    woort_IRv2Block* const join = _block(f);
    if (v == NULL || t == NULL || yes == NULL || no == NULL || join == NULL)
        return;

    _store(e, v, _mul2(e, woort_IRv2_param(f, 0), _int(c, 2)));
    (void)woort_IRv2_cond_br(e, woort_IRv2_cast(e, woort_IRv2_param(f, 1), WOORT_IRv2_TYPE_BOOL),
        yes, NULL, 0, no, NULL, 0);

    _store(yes, t, _add2(yes, _load(yes, v), _int(c, 1)));
    (void)woort_IRv2_br(yes, join, NULL, 0);
    _store(no, t, _add2(no, _load(no, v), _int(c, 2)));
    (void)woort_IRv2_br(no, join, NULL, 0);

    (void)woort_IRv2_ret(join, _add2(join, _load(join, t), _load(join, v)));

    e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const yes_args[2] = { _int(c, 3), _int(c, 1) };
    const woort_IRv2Value* const no_args[2] = { _int(c, 3), _int(c, 0) };
    const woort_IRv2Value* const results[2] = { _call(e, f, yes_args, 2), _call(e, f, no_args, 2) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

static const long long WOORT_EXPECTED_PRUNE[2] = { 13, 14 };

static void _check_prune(const char* tag, const Fn* on, const Fn* off)
{
    _shape(tag, "moves", _count(on, "MOV"), 0, _count(off, "MOV"), 2);
    _shape_frame(tag, on, 3, off, 4);
}

/* ========== 5. 块参数共用寄存器 ========== */

/*
 * nest(n): s = 0; i = 0; while (i < n) { j = 0; while (j < n) { s += 1; j += 1 }; i += 1 }; return s
 * 内层循环不改写 i 与外层的 s：它们在内层循环头上的参数与外层循环头上的共用一个寄存器，
 * 进出内层、回到外层时都不用搬。
 */
static void _build_coalesce(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "nest", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return;

    woort_IRv2Variable* const s = _variable(f, "s");
    woort_IRv2Variable* const i = _variable(f, "i");
    woort_IRv2Variable* const j = _variable(f, "j");
    woort_IRv2Block* const outer = _block(f);
    woort_IRv2Block* const obody = _block(f);
    woort_IRv2Block* const inner = _block(f);
    woort_IRv2Block* const ibody = _block(f);
    woort_IRv2Block* const ostep = _block(f);
    woort_IRv2Block* const exit_block = _block(f);
    if (s == NULL || i == NULL || j == NULL || outer == NULL || obody == NULL || inner == NULL ||
        ibody == NULL || ostep == NULL || exit_block == NULL)
    {
        return;
    }

    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const one = _int(c, 1);

    _store(e, s, _int(c, 0));
    _store(e, i, _int(c, 0));
    (void)woort_IRv2_br(e, outer, NULL, 0);

    (void)woort_IRv2_cond_br(outer, _less(outer, _load(outer, i), n), obody, NULL, 0, exit_block, NULL, 0);

    _store(obody, j, _int(c, 0));
    (void)woort_IRv2_br(obody, inner, NULL, 0);

    (void)woort_IRv2_cond_br(inner, _less(inner, _load(inner, j), n), ibody, NULL, 0, ostep, NULL, 0);

    _store(ibody, s, _add2(ibody, _load(ibody, s), one));
    _store(ibody, j, _add2(ibody, _load(ibody, j), one));
    (void)woort_IRv2_br(ibody, inner, NULL, 0);

    _store(ostep, i, _add2(ostep, _load(ostep, i), one));
    (void)woort_IRv2_br(ostep, outer, NULL, 0);

    (void)woort_IRv2_ret(exit_block, _load(exit_block, s));

    e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const results[2] = { _call1(e, f, _int(c, 3)), _call1(e, f, _int(c, 0)) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

static const long long WOORT_EXPECTED_COALESCE[2] = { 9, 0 };

static void _check_coalesce(const char* tag, const Fn* on, const Fn* off)
{
    _shape(tag, "moves", _count(on, "MOV"), 0, _count(off, "MOV"), 5);
    _shape_frame(tag, on, 5, off, 8);
}

/* ========== 7. 删除没人用的结果 ========== */

/* unused(x): t = x * 3，t 没有人读；return x + 1 */
static void _build_dead(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "unused", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return;

    woort_IRv2Variable* const t = _variable(f, "t");
    if (t == NULL)
        return;

    _store(e, t, _mul2(e, woort_IRv2_param(f, 0), _int(c, 3)));
    (void)woort_IRv2_ret(e, _add2(e, woort_IRv2_param(f, 0), _int(c, 1)));

    e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const results[1] = { _call1(e, f, _int(c, 5)) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 1));
}

static const long long WOORT_EXPECTED_DEAD[1] = { 6 };

static void _check_dead(const char* tag, const Fn* on, const Fn* off)
{
    _shape(tag, "multiplications", _multiplies(on), 0, _multiplies(off), 1);
    _shape_frame(tag, on, 1, off, 2);
}

/* ========== 8. 字段读取装箱融合 ========== */

/*
 * boxed(s) = [cast(int(s[0]), DYN)]：结构体字段的读取与紧跟着的装箱融成一条 LDIDSTBOX，
 * 在装箱的位置读取；关掉之后是单独的读取（LDIDSTRUCT）加一条 BOXDYN。
 */
static void _build_box(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[1] = { WOORT_IRv2_TYPE_STRUCT };

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "boxed", params, 1, WOORT_IRv2_TYPE_VEC, &e);
    if (f == NULL)
        return;

    const woort_IRv2Value* const items[1] = {
        woort_IRv2_cast(e, woort_IRv2_index_struct(e, woort_IRv2_param(f, 0), 0, WOORT_IRv2_TYPE_INT), WOORT_IRv2_TYPE_DYN),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, items, 1));

    e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    /* [7] 与 [12] */
    const woort_IRv2Value* const seven[1] = { _int(c, 7) };
    const woort_IRv2Value* const twelve[1] = { _int(c, 12) };
    const woort_IRv2Value* const results[2] = {
        woort_IRv2_unbox(e, woort_IRv2_index_vec(e, _call1(e, f, woort_IRv2_mk_struct(e, seven, 1)), _int(c, 0),
            WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT),
        woort_IRv2_unbox(e, woort_IRv2_index_vec(e, _call1(e, f, woort_IRv2_mk_struct(e, twelve, 1)), _int(c, 0),
            WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

static const long long WOORT_EXPECTED_BOX[2] = { 7, 12 };

static void _check_box(const char* tag, const Fn* on, const Fn* off)
{
    _shape(tag, "fused loads (LDIDSTBOX)", _count_prefix(on, "LDIDSTBOX"), 1, _count_prefix(off, "LDIDSTBOX"), 0);
    _shape(tag, "field loads (LDIDSTRUCT)", _count_prefix(on, "LDIDSTRUCT"), 0, _count_prefix(off, "LDIDSTRUCT"), 1);
    _shape(tag, "BOXDYN", _count(on, "BOXDYN"), 0, _count(off, "BOXDYN"), 1);
}

/* ========== 9. 下沉 ========== */

/*
 * twice(y) = y * 2；pair(a, b) = a * 10 + b；sink(x) = pair(x + 1, twice(x))
 * x + 1 只用一次：下沉到 pair 的调用里，在 twice 返回之后才算进 pair 的实参槽，不占寄存器、不用搬。
 * 不下沉时它先算进一个寄存器，跨过 twice 的调用，再搬进实参槽。
 */
static void _build_sinking(woort_IRv2Compiler* c)
{
    woort_IRv2Block* body = NULL;
    woort_IRv2Function* const twice = _function(c, "twice", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &body);
    if (twice != NULL)
        (void)woort_IRv2_ret(body, _mul2(body, woort_IRv2_param(twice, 0), _int(c, 2)));

    body = NULL;
    woort_IRv2Function* const pair = _function(c, "pair", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &body);
    if (pair != NULL)
        (void)woort_IRv2_ret(body, _add2(body, _mul2(body, woort_IRv2_param(pair, 0), _int(c, 10)), woort_IRv2_param(pair, 1)));

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "sink", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return;

    const woort_IRv2Value* const args[2] = {
        _add2(e, woort_IRv2_param(f, 0), _int(c, 1)), _call1(e, twice, woort_IRv2_param(f, 0)),
    };
    (void)woort_IRv2_ret(e, _call(e, pair, args, 2));

    e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const results[2] = { _call1(e, f, _int(c, 3)), _call1(e, f, _int(c, 0)) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

static const long long WOORT_EXPECTED_SINKING[2] = { 46, 10 };

static void _check_sinking(const char* tag, const Fn* on, const Fn* off)
{
    _shape(tag, "moves", _count(on, "MOV"), 1, _count(off, "MOV"), 2);
    _shape_frame(tag, on, 3, off, 4);
}

/* ========== 10. 分支融合 ========== */

/* pick(x, y) = x < y ? 1 : 2：比较只给条件跳转用，融进跳转，不再单独算出布尔值，也不用寄存器 */
static void _build_branch(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "pick", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &e);
    woort_IRv2Block* const yes = f != NULL ? _block(f) : NULL;
    woort_IRv2Block* const no = f != NULL ? _block(f) : NULL;
    if (no == NULL)
        return;

    (void)woort_IRv2_cond_br(e, _less(e, woort_IRv2_param(f, 0), woort_IRv2_param(f, 1)), yes, NULL, 0, no, NULL, 0);
    (void)woort_IRv2_ret(yes, _int(c, 1));
    (void)woort_IRv2_ret(no, _int(c, 2));

    e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const up[2] = { _int(c, 1), _int(c, 2) };
    const woort_IRv2Value* const down[2] = { _int(c, 2), _int(c, 1) };
    const woort_IRv2Value* const results[2] = { _call(e, f, up, 2), _call(e, f, down, 2) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

static const long long WOORT_EXPECTED_BRANCH[2] = { 1, 2 };

static void _check_branch(const char* tag, const Fn* on, const Fn* off)
{
    _shape(tag, "separate compares", _compares(on), 0, _compares(off), 1);
    _shape(tag, "compare jumps", _compare_jumps(on), 1, _compare_jumps(off), 0);
    _shape(tag, "register-condition jumps", _register_jumps(on), 0, _register_jumps(off), 1);
    _shape(tag, "instructions", on->m_count, 3, off->m_count, 5);
}

/* ========== 11. 搬运提前 ========== */

/*
 * carry(x, n): v = x; s = 0; x >= n 时直接结束；否则循环 { t = v + 1; s += t + v; v = t; t < n 时继续 }；
 * return s + v。
 * 循环尾的条件跳转两条边（回到循环头、出循环到合流点）带着同一个新值 v。回边那组搬运提前到分支之前，
 * 出循环那条路上相同的搬运不再发；关掉之后两条边各搬一次。t + v 在 t 定义之后还读旧的 v，
 * 所以 t 不能直接写进 v 的寄存器，这一组搬运省不掉。
 */
static void _build_hoist(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "carry", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return;

    woort_IRv2Variable* const v = _variable(f, "v");
    woort_IRv2Variable* const s = _variable(f, "s");
    woort_IRv2Variable* const t = _variable(f, "t");
    woort_IRv2Block* const loop = _block(f);
    woort_IRv2Block* const exit_block = _block(f);
    if (v == NULL || s == NULL || t == NULL || loop == NULL || exit_block == NULL)
        return;

    _store(e, v, woort_IRv2_param(f, 0));
    _store(e, s, _int(c, 0));
    (void)woort_IRv2_cond_br(e, _less(e, woort_IRv2_param(f, 0), woort_IRv2_param(f, 1)),
        loop, NULL, 0, exit_block, NULL, 0);

    _store(loop, t, _add2(loop, _load(loop, v), _int(c, 1)));
    _store(loop, s, _add2(loop, _load(loop, s), _add2(loop, _load(loop, t), _load(loop, v))));
    _store(loop, v, _load(loop, t));
    (void)woort_IRv2_cond_br(loop, _less(loop, _load(loop, t), woort_IRv2_param(f, 1)),
        loop, NULL, 0, exit_block, NULL, 0);

    (void)woort_IRv2_ret(exit_block, _add2(exit_block, _load(exit_block, s), _load(exit_block, v)));

    e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const zero_four[2] = { _int(c, 0), _int(c, 4) };
    const woort_IRv2Value* const five_four[2] = { _int(c, 5), _int(c, 4) };
    const woort_IRv2Value* const results[2] = { _call(e, f, zero_four, 2), _call(e, f, five_four, 2) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

static const long long WOORT_EXPECTED_HOIST[2] = { 20, 5 };

static void _check_hoist(const char* tag, const Fn* on, const Fn* off)
{
    _shape(tag, "moves", _count(on, "MOV"), 2, _count(off, "MOV"), 4);
    _shape(tag, "instructions", on->m_count, 12, off->m_count, 18);
}

/*
 * 前驱 P 提前搬了 J.p := 5；紧跟着的 B 没有参数，但它的两条边分别传新值与 5。
 * 新值是常量时不能再提前覆盖 5；新值直接写进 J.p 时必须重新搬 5。
 */
static void _build_hoist_conflict(woort_IRv2Compiler* c, bool direct)
{
    woort_IRv2Block* p = NULL;
    woort_IRv2Function* const f = _function(c, "conflict", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &p);
    if (f == NULL)
        return;

    woort_IRv2Block* const b = _block(f);
    woort_IRv2Block* const j = _int_block(f);
    if (b == NULL || j == NULL)
        return;

    const woort_IRv2Value* const old = _int(c, 5);
    const woort_IRv2Value* const x = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const y = woort_IRv2_param(f, 1);
    (void)woort_IRv2_cond_br(p, _less(p, _int(c, 0), x), b, NULL, 0, j, &old, 1);
    const woort_IRv2Value* const next = direct ? _add2(b, x, _int(c, 8)) : _int(c, 9);
    (void)woort_IRv2_cond_br(b, _less(b, _int(c, 0), y), j, &next, 1, j, &old, 1);
    (void)woort_IRv2_ret(j, woort_IRv2_block_param(j, 0));

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const results[] = {
        _call2(e, f, _int(c, 1), _int(c, 1)),
        _call2(e, f, _int(c, 1), _int(c, 0)),
        _call2(e, f, _int(c, 0), _int(c, 1)),
        _call2(e, f, _int(c, 0), _int(c, 0)),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 4));
}

static void _build_hoist_overwrite(woort_IRv2Compiler* c)
{
    _build_hoist_conflict(c, false);
}

static void _build_hoist_direct(woort_IRv2Compiler* c)
{
    _build_hoist_conflict(c, true);
}

static void _run_hoist_conflicts(void)
{
    static const long long expected[] = { 9, 5, 5, 5 };
    for (int direct = 0; direct < 2; ++direct)
    {
        for (int hoist = 0; hoist < 2; ++hoist)
        {
            _woort_setting_set_optimize_passes(WOORT_IRV2_PASS_ALL);
            if (!direct)
                _woort_setting_set_optimize_passes(
                    _woort_setting_get_optimize_passes() & ~WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_DIRECT_WRITE));
            if (!hoist)
                _woort_setting_set_optimize_passes(
                    _woort_setting_get_optimize_passes() & ~WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_COPY_HOISTING));

            for (int use_result = 0; use_result < 2; ++use_result)
            {
                char tag[96];
                (void)snprintf(tag, sizeof(tag), "hoist-%s (hoist=%d, direct=%d)",
                    use_result ? "direct" : "overwrite", hoist, direct);
                const Build build = use_result ? &_build_hoist_direct : &_build_hoist_overwrite;
                if (getenv("IRV2_PASS_DUMP") != NULL)
                {
                    Module m;
                    _compile(build, &m);
                    const Fn* const fn = _decoded(&m, "conflict");
                    if (fn != NULL)
                        _dump(tag, "", fn);
                    _dispose(&m);
                }
                _run_both(tag, build, NULL, NULL, expected, 4);
            }
        }
    }
}

/* ========== 12. 除法检查省略 ========== */

/* third(x) = x / 3：除数是非 0、非 -1 的常量，不发除法检查 */
static void _build_div(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "third", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return;

    (void)woort_IRv2_ret(e, woort_IRv2_div(e, woort_IRv2_param(f, 0), _int(c, 3)));

    e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const results[2] = { _call1(e, f, _int(c, 7)), _call1(e, f, _int(c, -7)) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

static const long long WOORT_EXPECTED_DIV[2] = { 2, -2 };

static void _check_div(const char* tag, const Fn* on, const Fn* off)
{
    _shape(tag, "divide checks (CHKDIV)", _count_prefix(on, "CHKDIV"), 0, _count_prefix(off, "CHKDIV"), 1);
}

/* ========== 13. 内置调用替换 ========== */

static woort_api _fake_return_it_self(void)
{
    return woort_ret_value(0);
}

/* 内置库里的原生函数；没有时记一次失败并返回 NULL */
WOORT_NODISCARD static /* OPTIONAL */ woort_NativeFunction _builtin_native(const char* name)
{
    woort_Dylib* const lib = woort_get_builtin_lib();
    if (lib == NULL)
    {
        _fail("the built-in library is not loaded");
        return NULL;
    }

    const woort_NativeFunction function = (woort_NativeFunction)woort_dylib_load_func(lib, name);
    if (function == NULL)
        _fail("%s is missing from the built-in library", name);
    return function;
}

/*
 * builtin(x, v, m, s)：身份调用、长度与判空、位运算与 map_set_* 都换成对应的指令。
 * self 是内置的 woostd_return_it_self：两个单实参调用改写成实参本身，不再发 CALLNFP。
 * 第一个调用把 x 的原始位按 REAL 解释再 RTOI，结果为 0，与第二个调用的 42 相加得 42：
 * 说明只换了静态类型，没有做数值转换。六个长度与判空调用各换成一条指令。
 * 七个 woostd_bit_* 换成 BIT* 超级指令（x = 42：42 + 298 + 213 - 43 + 168 + 21 + 21 = 720）。
 * 六个 woostd_map_set_* 换成 SET_OR_INSERT，lowering 按实参类型选出 STIDMAP*；sets 之后 m 有 6 对
 * （一个改写了已有的键），读回 11 + 0 + 77 + 50 + 77 = 215，map_len(m) 得 6。
 * 多一个实参的调用、单实参带展开的调用、借同名符号注册的其它原生函数、实参类型或个数对不上的
 * 位运算与 map_set（bit_and(x, 1.0)、bit_not(m)、map_set_ii(m, 1.0, 1)）保持原调用。
 * empty 是空向量，array_empty(empty) 为真；v 三个元素，s 三个字符。
 * 结果：42 + (3 + 60 + 300 + 1000) + 720 + 215 = 2340。
 */
static void _build_builtin(woort_IRv2Compiler* c)
{
    const woort_NativeFunction self = _builtin_native("woostd_return_it_self");
    const woort_NativeFunction array_len = _builtin_native("woostd_array_len");
    const woort_NativeFunction map_len = _builtin_native("woostd_map_len");
    const woort_NativeFunction str_char_len = _builtin_native("woostd_str_char_len");
    const woort_NativeFunction array_empty = _builtin_native("woostd_array_empty");
    const woort_NativeFunction map_empty = _builtin_native("woostd_map_empty");
    const woort_NativeFunction bit_or = _builtin_native("woostd_bit_or");
    const woort_NativeFunction bit_and = _builtin_native("woostd_bit_and");
    const woort_NativeFunction bit_xor = _builtin_native("woostd_bit_xor");
    const woort_NativeFunction bit_not = _builtin_native("woostd_bit_not");
    const woort_NativeFunction bit_shl = _builtin_native("woostd_bit_shl");
    const woort_NativeFunction bit_shr = _builtin_native("woostd_bit_shr");
    const woort_NativeFunction bit_ashr = _builtin_native("woostd_bit_ashr");
    const woort_NativeFunction map_set_ii = _builtin_native("woostd_map_set_ii");
    const woort_NativeFunction map_set_rr = _builtin_native("woostd_map_set_rr");
    const woort_NativeFunction map_set_bb = _builtin_native("woostd_map_set_bb");
    const woort_NativeFunction map_set_ix = _builtin_native("woostd_map_set_ix");
    const woort_NativeFunction map_set_xi = _builtin_native("woostd_map_set_xi");
    const woort_NativeFunction map_set_xx = _builtin_native("woostd_map_set_xx");
    if (self == NULL || array_len == NULL || map_len == NULL || str_char_len == NULL ||
        array_empty == NULL || map_empty == NULL || bit_or == NULL || bit_and == NULL ||
        bit_xor == NULL || bit_not == NULL || bit_shl == NULL || bit_shr == NULL ||
        bit_ashr == NULL || map_set_ii == NULL || map_set_rr == NULL || map_set_bb == NULL ||
        map_set_ix == NULL || map_set_xi == NULL || map_set_xx == NULL)
    {
        return;
    }

    static const woort_IRv2Type params[4] =
        { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_VEC, WOORT_IRv2_TYPE_MAP, WOORT_IRv2_TYPE_STRING };
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "builtin", params, 4, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return;

    woort_IRv2Native* const self_as_real =
        woort_IRv2_native(c, self, &WOORT_TYPE_REAL, "woolang", "woostd_return_it_self");
    woort_IRv2Native* const self_as_int =
        woort_IRv2_native(c, self, &WOORT_TYPE_INT, "woolang", "woostd_return_it_self");
    woort_IRv2Native* const other =
        woort_IRv2_native(c, &_fake_return_it_self, &WOORT_TYPE_INT, "woolang", "woostd_return_it_self");
    woort_IRv2Native* const n_len =
        woort_IRv2_native(c, array_len, &WOORT_TYPE_INT, "woolang", "woostd_array_len");
    woort_IRv2Native* const n_map_len =
        woort_IRv2_native(c, map_len, &WOORT_TYPE_INT, "woolang", "woostd_map_len");
    woort_IRv2Native* const n_str_len =
        woort_IRv2_native(c, str_char_len, &WOORT_TYPE_INT, "woolang", "woostd_str_char_len");
    woort_IRv2Native* const n_vec_empty =
        woort_IRv2_native(c, array_empty, &WOORT_TYPE_BOOL, "woolang", "woostd_array_empty");
    woort_IRv2Native* const n_map_empty =
        woort_IRv2_native(c, map_empty, &WOORT_TYPE_BOOL, "woolang", "woostd_map_empty");
    woort_IRv2Native* const n_bit_or =
        woort_IRv2_native(c, bit_or, &WOORT_TYPE_INT, "woolang", "woostd_bit_or");
    woort_IRv2Native* const n_bit_and =
        woort_IRv2_native(c, bit_and, &WOORT_TYPE_INT, "woolang", "woostd_bit_and");
    woort_IRv2Native* const n_bit_xor =
        woort_IRv2_native(c, bit_xor, &WOORT_TYPE_INT, "woolang", "woostd_bit_xor");
    woort_IRv2Native* const n_bit_not =
        woort_IRv2_native(c, bit_not, &WOORT_TYPE_INT, "woolang", "woostd_bit_not");
    woort_IRv2Native* const n_bit_shl =
        woort_IRv2_native(c, bit_shl, &WOORT_TYPE_INT, "woolang", "woostd_bit_shl");
    woort_IRv2Native* const n_bit_shr =
        woort_IRv2_native(c, bit_shr, &WOORT_TYPE_INT, "woolang", "woostd_bit_shr");
    woort_IRv2Native* const n_bit_ashr =
        woort_IRv2_native(c, bit_ashr, &WOORT_TYPE_INT, "woolang", "woostd_bit_ashr");
    woort_IRv2Native* const n_set_ii =
        woort_IRv2_native(c, map_set_ii, NULL, "woolang", "woostd_map_set_ii");
    woort_IRv2Native* const n_set_rr =
        woort_IRv2_native(c, map_set_rr, NULL, "woolang", "woostd_map_set_rr");
    woort_IRv2Native* const n_set_bb =
        woort_IRv2_native(c, map_set_bb, NULL, "woolang", "woostd_map_set_bb");
    woort_IRv2Native* const n_set_ix =
        woort_IRv2_native(c, map_set_ix, NULL, "woolang", "woostd_map_set_ix");
    woort_IRv2Native* const n_set_xi =
        woort_IRv2_native(c, map_set_xi, NULL, "woolang", "woostd_map_set_xi");
    woort_IRv2Native* const n_set_xx =
        woort_IRv2_native(c, map_set_xx, NULL, "woolang", "woostd_map_set_xx");
    if (self_as_real == NULL || self_as_int == NULL || other == NULL || n_len == NULL ||
        n_map_len == NULL || n_str_len == NULL || n_vec_empty == NULL || n_map_empty == NULL ||
        n_bit_or == NULL || n_bit_and == NULL || n_bit_xor == NULL || n_bit_not == NULL ||
        n_bit_shl == NULL || n_bit_shr == NULL || n_bit_ashr == NULL || n_set_ii == NULL ||
        n_set_rr == NULL || n_set_bb == NULL || n_set_ix == NULL || n_set_xi == NULL ||
        n_set_xx == NULL)
    {
        return;
    }

    const woort_IRv2Value* const x = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const v = woort_IRv2_param(f, 1);
    const woort_IRv2Value* const m = woort_IRv2_param(f, 2);
    const woort_IRv2Value* const s = woort_IRv2_param(f, 3);

    const woort_IRv2Value* const raw = _call_native(e, self_as_real, &x, 1);
    const woort_IRv2Value* const same = _call_native(e, self_as_int, &x, 1);
    if (raw == NULL || same == NULL)
        return;

    const woort_IRv2Value* const raw_bits = woort_IRv2_cast(e, raw, WOORT_IRv2_TYPE_INT);
    const woort_IRv2Value* const two_args[2] = { x, x };
    const woort_IRv2Value* const ignored_multi = _call_native(e, self_as_int, two_args, 2);
    const woort_IRv2Value* const ignored_other = _call_native(e, other, &x, 1);
    const woort_IRv2Value* const spread_items[1] = { x };
    woort_IRv2Value* const spread_vec = woort_IRv2_mk_vec(e, spread_items, 1);
    const woort_IRv2Value* const spread = spread_vec != NULL ? woort_IRv2_spread(e, spread_vec, 1, false) : NULL;
    const woort_IRv2Value* const ignored_spread = spread != NULL ? _call_native(e, self_as_int, &spread, 1) : NULL;

    /* map_set_*：插入新键、改写已有的键；实参类型对不上（键是 REAL）的保持调用，写到另一个空映射上，
       不改动 m（它在运行时仍由原生函数执行，会把键的位当整数插进去） */
    const woort_IRv2Value* const dyn_key = woort_IRv2_cast(e, _int(c, 100), WOORT_IRv2_TYPE_DYN);
    const woort_IRv2Value* const dyn_value = woort_IRv2_cast(e, _int(c, 77), WOORT_IRv2_TYPE_DYN);
    const woort_IRv2Value* const other_map = woort_IRv2_mk_map(e, NULL, 0);
    const woort_IRv2Value* const set_ii_new[3] = { m, _int(c, 5), _int(c, 50) };
    const woort_IRv2Value* const set_ii_old[3] = { m, _int(c, 1), _int(c, 11) };
    const woort_IRv2Value* const set_rr[3] = { m, _real(c, 2.5), _real(c, 0.5) };
    const woort_IRv2Value* const set_bb[3] = { m, _bool(c, true), _bool(c, false) };
    const woort_IRv2Value* const set_ix[3] = { m, _int(c, 9), dyn_value };
    const woort_IRv2Value* const set_xi[3] = { m, dyn_key, _int(c, 7) };
    const woort_IRv2Value* const set_xx[3] = { m, dyn_key, dyn_value };
    const woort_IRv2Value* const bad_set[3] = { other_map, _real(c, 1.0), _int(c, 1) };
    const bool sets_ok =
        other_map != NULL &&
        woort_IRv2_call_native(e, n_set_ii, set_ii_new, 3, NULL) &&
        woort_IRv2_call_native(e, n_set_ii, set_ii_old, 3, NULL) &&
        woort_IRv2_call_native(e, n_set_rr, set_rr, 3, NULL) &&
        woort_IRv2_call_native(e, n_set_bb, set_bb, 3, NULL) &&
        woort_IRv2_call_native(e, n_set_ix, set_ix, 3, NULL) &&
        woort_IRv2_call_native(e, n_set_xi, set_xi, 3, NULL) &&
        woort_IRv2_call_native(e, n_set_xx, set_xx, 3, NULL) &&
        woort_IRv2_call_native(e, n_set_ii, bad_set, 3, NULL);

    /* 位运算：七个都换成指令；实参类型对不上、实参是容器的保持调用 */
    const woort_IRv2Value* const and_args[2] = { x, _int(c, 0xFF) };
    const woort_IRv2Value* const or_args[2] = { x, _int(c, 0x100) };
    const woort_IRv2Value* const xor_args[2] = { x, _int(c, 0xFF) };
    const woort_IRv2Value* const shl_args[2] = { x, _int(c, 2) };
    const woort_IRv2Value* const shr_args[2] = { x, _int(c, 1) };
    const woort_IRv2Value* const ashr_args[2] = { x, _int(c, 1) };
    const woort_IRv2Value* const bad_type_args[2] = { x, _real(c, 1.0) };
    const woort_IRv2Value* const bit_and_r = _call_native(e, n_bit_and, and_args, 2);
    const woort_IRv2Value* const bit_or_r = _call_native(e, n_bit_or, or_args, 2);
    const woort_IRv2Value* const bit_xor_r = _call_native(e, n_bit_xor, xor_args, 2);
    const woort_IRv2Value* const bit_not_r = _call_native(e, n_bit_not, &x, 1);
    const woort_IRv2Value* const bit_shl_r = _call_native(e, n_bit_shl, shl_args, 2);
    const woort_IRv2Value* const bit_shr_r = _call_native(e, n_bit_shr, shr_args, 2);
    const woort_IRv2Value* const bit_ashr_r = _call_native(e, n_bit_ashr, ashr_args, 2);
    const woort_IRv2Value* const ignored_bit_type = _call_native(e, n_bit_and, bad_type_args, 2);
    const woort_IRv2Value* const ignored_bit_not = _call_native(e, n_bit_not, &m, 1);

    const woort_IRv2Value* const empty = woort_IRv2_mk_vec(e, NULL, 0);
    const woort_IRv2Value* const v_len = _call_native(e, n_len, &v, 1);
    const woort_IRv2Value* const m_len = _call_native(e, n_map_len, &m, 1);
    const woort_IRv2Value* const s_len = _call_native(e, n_str_len, &s, 1);
    const woort_IRv2Value* const empty_len = _call_native(e, n_len, &empty, 1);
    const woort_IRv2Value* const v_empty = _call_native(e, n_vec_empty, &empty, 1);
    const woort_IRv2Value* const m_empty = _call_native(e, n_map_empty, &m, 1);

    /* 从 map 读回 */
    const woort_IRv2Value* const get_1 = woort_IRv2_index_map(e, m, _int(c, 1), WOORT_IRv2_TYPE_INT);
    const woort_IRv2Value* const get_true = woort_IRv2_index_map(e, m, _bool(c, true), WOORT_IRv2_TYPE_BOOL);
    const woort_IRv2Value* const get_dyn = woort_IRv2_index_map(e, m, dyn_key, WOORT_IRv2_TYPE_INT);
    const woort_IRv2Value* const get_5 = woort_IRv2_index_map(e, m, _int(c, 5), WOORT_IRv2_TYPE_INT);
    const woort_IRv2Value* const get_9 = woort_IRv2_index_map(e, m, _int(c, 9), WOORT_IRv2_TYPE_INT);

    if (!sets_ok || raw_bits == NULL || spread_vec == NULL || spread == NULL ||
        dyn_key == NULL || dyn_value == NULL || empty == NULL ||
        v_len == NULL || m_len == NULL || s_len == NULL ||
        empty_len == NULL || v_empty == NULL || m_empty == NULL ||
        bit_and_r == NULL || bit_or_r == NULL || bit_xor_r == NULL || bit_not_r == NULL ||
        bit_shl_r == NULL || bit_shr_r == NULL || bit_ashr_r == NULL ||
        get_1 == NULL || get_true == NULL || get_dyn == NULL ||
        get_5 == NULL || get_9 == NULL)
    {
        return;
    }

    (void)ignored_multi;
    (void)ignored_other;
    (void)ignored_spread;
    (void)ignored_bit_type;
    (void)ignored_bit_not;
    const woort_IRv2Value* const terms[] = {
        raw_bits, same,
        v_len, _mul2(e, m_len, _int(c, 10)), _mul2(e, s_len, _int(c, 100)),
        _mul2(e, woort_IRv2_cast(e, v_empty, WOORT_IRv2_TYPE_INT), _int(c, 1000)),
        _mul2(e, woort_IRv2_cast(e, m_empty, WOORT_IRv2_TYPE_INT), _int(c, 2000)),
        _mul2(e, empty_len, _int(c, 7)),
        bit_and_r, bit_or_r, bit_xor_r, bit_not_r, bit_shl_r, bit_shr_r, bit_ashr_r,
        get_1, woort_IRv2_cast(e, get_true, WOORT_IRv2_TYPE_INT), get_dyn, get_5, get_9,
    };
    const woort_IRv2Value* sum = _int(c, 0);
    bool terms_ok = sum != NULL;
    for (size_t i = 0; terms_ok && i < sizeof(terms) / sizeof(terms[0]); ++i)
    {
        if (terms[i] == NULL)
            terms_ok = false;
        else
            sum = _add2(e, sum, terms[i]);
        terms_ok = terms_ok && sum != NULL;
    }
    if (terms_ok)
        (void)woort_IRv2_ret(e, sum);

    e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const items[3] = { _int(c, 1), _int(c, 2), _int(c, 3) };
    const woort_IRv2Value* const pair[2] = { _int(c, 1), _int(c, 2) };
    const woort_IRv2Value* const args[4] = {
        _int(c, 42),
        woort_IRv2_mk_vec(e, items, 3),
        woort_IRv2_mk_map(e, pair, 2),
        _string(c, "a\xC3\xA9\xE4\xB8\xAD")
    };
    const woort_IRv2Value* const results[1] = { _call(e, f, args, 4) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 1));
}

static const long long WOORT_EXPECTED_BUILTIN[1] = { 2340 };

static void _check_builtin(const char* tag, const Fn* on, const Fn* off)
{
    _shape(tag, "native calls (CALLNFP)", _count_op(on, WOORT_OPCODE_CALLNFP), 6,
        _count_op(off, WOORT_OPCODE_CALLNFP), 28);
    _shape(tag, "vector lengths (VECLEN)", _count(on, "VECLEN"), 2, _count(off, "VECLEN"), 0);
    _shape(tag, "map lengths (MAPLEN)", _count(on, "MAPLEN"), 1, _count(off, "MAPLEN"), 0);
    _shape(tag, "string lengths (STRLEN)", _count(on, "STRLEN"), 1, _count(off, "STRLEN"), 0);
    _shape(tag, "vector emptiness (VECEMPTY)", _count(on, "VECEMPTY"), 1, _count(off, "VECEMPTY"), 0);
    _shape(tag, "map emptiness (MAPEMPTY)", _count(on, "MAPEMPTY"), 1, _count(off, "MAPEMPTY"), 0);
    _shape(tag, "bit and (BITAND)", _count(on, "BITAND"), 1, _count(off, "BITAND"), 0);
    _shape(tag, "bit or (BITOR)", _count(on, "BITOR"), 1, _count(off, "BITOR"), 0);
    _shape(tag, "bit xor (BITXOR)", _count(on, "BITXOR"), 1, _count(off, "BITXOR"), 0);
    _shape(tag, "bit not (BITNOT)", _count(on, "BITNOT"), 1, _count(off, "BITNOT"), 0);
    _shape(tag, "bit shl (BITSHL)", _count(on, "BITSHL"), 1, _count(off, "BITSHL"), 0);
    _shape(tag, "bit shr (BITSHR)", _count(on, "BITSHR"), 1, _count(off, "BITSHR"), 0);
    _shape(tag, "bit ashr (BITASHR)", _count(on, "BITASHR"), 1, _count(off, "BITASHR"), 0);
    _shape(tag, "map set ii (STIDMAPII)", _count(on, "STIDMAPII"), 2, _count(off, "STIDMAPII"), 0);
    _shape(tag, "map set rr (STIDMAPRR)", _count(on, "STIDMAPRR"), 1, _count(off, "STIDMAPRR"), 0);
    _shape(tag, "map set bb (STIDMAPBB)", _count(on, "STIDMAPBB"), 1, _count(off, "STIDMAPBB"), 0);
    _shape(tag, "map set ix (STIDMAPIX)", _count(on, "STIDMAPIX"), 1, _count(off, "STIDMAPIX"), 0);
    _shape(tag, "map set xi (STIDMAPXI)", _count(on, "STIDMAPXI"), 1, _count(off, "STIDMAPXI"), 0);
    _shape(tag, "map set xx (STIDMAPXX)", _count(on, "STIDMAPXX"), 1, _count(off, "STIDMAPXX"), 0);
}

/* ========== 14. 超指令合并 ========== */

/*
 * fuse(s, r) = s.1 + r + str_char_len("aé中") + s.1
 * 字段 s.1 读两次，每次只给一条加法用：两次读取都并进各自的加法（LDIDSTEXADDI），第二次字段在右边也行
 * （中间那条加法写的是累加器，不是结构体，不妨碍）。剩下的一条加法把三段接起来，照常是 CADDI。
 * 字符串常量的长度直接读常量槽（LDEXSTRLEN），不再先把常量加载进寄存器。
 * s = struct(6, 5)，r = 7，字符串三个字符，得 20。这一项在 LIR 里运行，不在 IRv2。
 */
static void _build_super(woort_IRv2Compiler* c)
{
    const woort_NativeFunction str_char_len = _builtin_native("woostd_str_char_len");
    if (str_char_len == NULL)
        return;

    static const woort_IRv2Type params[2] = { WOORT_IRv2_TYPE_STRUCT, WOORT_IRv2_TYPE_INT };
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "fuse", params, 2, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return;

    woort_IRv2Native* const n_str_len =
        woort_IRv2_native(c, str_char_len, &WOORT_TYPE_INT, "woolang", "woostd_str_char_len");
    if (n_str_len == NULL)
        return;

    const woort_IRv2Value* const s = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const text = _string(c, "a\xC3\xA9\xE4\xB8\xAD");
    const woort_IRv2Value* const first = woort_IRv2_index_struct(e, s, 1, WOORT_IRv2_TYPE_INT);
    const woort_IRv2Value* const sum = _add2(e, first, woort_IRv2_param(f, 1));
    const woort_IRv2Value* const length = _call_native(e, n_str_len, &text, 1);
    const woort_IRv2Value* const second = woort_IRv2_index_struct(e, s, 1, WOORT_IRv2_TYPE_INT);
    if (first == NULL || sum == NULL || length == NULL || second == NULL)
        return;

    (void)woort_IRv2_ret(e, _add2(e, _add2(e, sum, length), second));

    e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* const fields[2] = { _int(c, 6), _int(c, 5) };
    const woort_IRv2Value* const args[2] = { woort_IRv2_mk_struct(e, fields, 2), _int(c, 7) };
    const woort_IRv2Value* const results[1] = { _call(e, f, args, 2) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 1));
}

static const long long WOORT_EXPECTED_SUPER[1] = { 20 };

static void _check_super(const char* tag, const Fn* on, const Fn* off)
{
    _shape(tag, "field reads fused into adds (LDIDSTEXADDI)", _count(on, "LDIDSTEXADDI"), 2,
        _count(off, "LDIDSTEXADDI"), 0);
    _shape(tag, "separate field reads (LDIDSTRUCT)", _count(on, "LDIDSTRUCT"), 0,
        _count(off, "LDIDSTRUCT"), 2);
    _shape(tag, "separate adds (ADDI / CADDI)", _count(on, "ADDI") + _count(on, "CADDI"), 1,
        _count(off, "ADDI") + _count(off, "CADDI"), 3);
    _shape(tag, "length straight from the constant slot (LDEXSTRLEN)", _count(on, "LDEXSTRLEN"), 1,
        _count(off, "LDEXSTRLEN"), 0);
    _shape(tag, "length instructions (STRLEN)", _count(on, "STRLEN"), 0, _count(off, "STRLEN"), 1);
}

/* ========== 直接写入与多级下沉 ========== */

typedef struct DirectSink
{
    const woort_IRv2Value* m_old;
    const woort_IRv2Value* m_inner;
    const woort_IRv2Value* m_boxed;
    const woort_IRv2Value* m_next;

} DirectSink;

enum
{
    DIRECT_SINK_CROSSING,
    DIRECT_SINK_DEAD,
    DIRECT_SINK_CAST_DYN,
    DIRECT_SINK_SAFE,
    DIRECT_SINK_CASES
};
static const char* const WOORT_DIRECT_SINK_NAMES[DIRECT_SINK_CASES] =
{
    "direct_sink", "direct_sink_dead", "direct_sink_cast_dyn", "direct_sink_safe"
};
static DirectSink s_direct_sink[DIRECT_SINK_CASES];

/*
 * loop(p): old = p + 1; inner = struct(old); [boxed = cast(inner, DYN);] next = p + 10;
 *          result = field(arg); next < 20 ? loop(next) : result
 * 两级下沉把 old 和 inner（连同跨类型到 DYN 的自由转换 boxed）都推迟到 field 的调用处。
 * 回边的 next 不能直接写进 p 的寄存器，否则 old 会读到 next。第二个用例给 old 多加一个无用的读，
 * 逐块死代码删除后才只用一次。第三个用例经自由 CAST 到 DYN 透传下沉。
 * 最后一个用例把 next 移到调用之后：两级下沉仍发生，但不再跨过写点。
 */
WOORT_NODISCARD static woort_IRv2Function* _direct_sink_loop(
    woort_IRv2Compiler* c,
    const char* name,
    const woort_IRv2Function* callee,
    bool crossing,
    bool dead_use,
    bool cast_dyn,
    DirectSink* values)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, name, WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return NULL;

    woort_IRv2Block* const loop = _int_block(f);
    woort_IRv2Block* const exit_block = _block(f);
    if (loop == NULL || exit_block == NULL)
        return NULL;

    const woort_IRv2Value* const start = woort_IRv2_param(f, 0);
    (void)woort_IRv2_br(e, loop, &start, 1);

    const woort_IRv2Value* const p = woort_IRv2_block_param(loop, 0);
    const woort_IRv2Value* const old = _add2(loop, p, _int(c, 1));
    const woort_IRv2Value* const inner = woort_IRv2_mk_struct(loop, &old, 1);
    const woort_IRv2Value* const boxed = cast_dyn ? woort_IRv2_cast(loop, inner, WOORT_IRv2_TYPE_DYN) : NULL;
    if (dead_use)
        (void)woort_IRv2_neg(loop, old);
    const woort_IRv2Value* next = crossing ? _add2(loop, p, _int(c, 10)) : NULL;
    const woort_IRv2Value* const result = _call1(loop, callee, cast_dyn ? boxed : inner);
    if (!crossing)
        next = _add2(loop, p, _int(c, 10));
    (void)woort_IRv2_cond_br(loop, _less(loop, next, _int(c, 20)), loop, &next, 1, exit_block, NULL, 0);
    (void)woort_IRv2_ret(exit_block, result);

    *values = (DirectSink){ old, inner, boxed, next };
    return f;
}

static void _build_direct_sinks(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[1] = { WOORT_IRv2_TYPE_STRUCT };
    static const woort_IRv2Type dyn_params[1] = { WOORT_IRv2_TYPE_DYN };
    memset(s_direct_sink, 0, sizeof(s_direct_sink));

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const field = _function(c, "field", params, 1, WOORT_IRv2_TYPE_INT, &e);
    if (field == NULL)
        return;
    (void)woort_IRv2_ret(e, woort_IRv2_index_struct(e, woort_IRv2_param(field, 0), 0, WOORT_IRv2_TYPE_INT));

    e = NULL;
    woort_IRv2Function* const field_dyn = _function(c, "field_dyn", dyn_params, 1, WOORT_IRv2_TYPE_INT, &e);
    if (field_dyn == NULL)
        return;
    (void)woort_IRv2_ret(e, woort_IRv2_index_struct(
        e, woort_IRv2_unbox(e, woort_IRv2_param(field_dyn, 0), WOORT_IRv2_TYPE_STRUCT), 0, WOORT_IRv2_TYPE_INT));

    woort_IRv2Function* loops[DIRECT_SINK_CASES];
    for (size_t i = 0; i < DIRECT_SINK_CASES; ++i)
    {
        const bool cast_dyn = i == DIRECT_SINK_CAST_DYN;
        loops[i] = _direct_sink_loop(c, WOORT_DIRECT_SINK_NAMES[i], cast_dyn ? field_dyn : field,
            i != DIRECT_SINK_SAFE, i == DIRECT_SINK_DEAD, cast_dyn, &s_direct_sink[i]);
        if (loops[i] == NULL)
            return;
    }

    e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Value* results[DIRECT_SINK_CASES];
    for (size_t i = 0; i < DIRECT_SINK_CASES; ++i)
        results[i] = _call1(e, loops[i], _int(c, 3));
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, DIRECT_SINK_CASES));
}

static void _run_direct_sinks(void)
{
    static const long long expected[DIRECT_SINK_CASES] = { 14, 14, 14, 14 };
    _woort_setting_set_optimize_inline_call(WOORT_SETTING_INLINE_CALL_OFF);
    for (int direct = 0; direct < 2; ++direct)
    {
        for (int sink = 0; sink < 2; ++sink)
        {
            _woort_setting_set_optimize_passes(WOORT_IRV2_PASS_ALL & ~WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_COPY_HOISTING));
            if (!direct)
                _woort_setting_set_optimize_passes(
                    _woort_setting_get_optimize_passes() & ~WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_DIRECT_WRITE));
            if (!sink)
                _woort_setting_set_optimize_passes(
                    _woort_setting_get_optimize_passes() & ~WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_SINKING));

            char tag[80];
            (void)snprintf(tag, sizeof(tag), "direct-sinking (direct=%d, sink=%d)", direct, sink);
            WOORT_RUN_TAG = tag;
            Module m;
            _compile(&_build_direct_sinks, &m);
            for (size_t i = 0; i < DIRECT_SINK_CASES; ++i)
            {
                const Fn* const fn = _decoded(&m, WOORT_DIRECT_SINK_NAMES[i]);
                if (fn == NULL || s_direct_sink[i].m_next == NULL)
                {
                    _fail("function %s not decoded", WOORT_DIRECT_SINK_NAMES[i]);
                    continue;
                }

                _dump(tag, WOORT_DIRECT_SINK_NAMES[i], fn);
                _check_int(WOORT_DIRECT_SINK_NAMES[i], (s_direct_sink[i].m_next->m_flags & WOORT_IRV2_VALUE_DIRECT) != 0,
                    direct && (!sink || i == DIRECT_SINK_SAFE));
                _check_int("old sunk", (s_direct_sink[i].m_old->m_flags & WOORT_IRV2_VALUE_SUNK) != 0, sink);
                _check_int("inner sunk", (s_direct_sink[i].m_inner->m_flags & WOORT_IRV2_VALUE_SUNK) != 0, sink);
                if (s_direct_sink[i].m_boxed != NULL)
                    _check_int("boxed sunk", (s_direct_sink[i].m_boxed->m_flags & WOORT_IRV2_VALUE_SUNK) != 0, sink);
            }
            _dispose(&m);
            _run_both(tag, &_build_direct_sinks, NULL, NULL, expected, DIRECT_SINK_CASES);
        }
    }
}

/* ========== Main ========== */

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    woort_init(0, NULL);
    setvbuf(stdout, NULL, _IONBF, 0);

    (void)printf("\n=== IRv2 (high-level typed SSA IR): optimization slots, each switched off ===\n\n");

    const woort_SettingInlineCall_t saved_inline_call = _woort_setting_get_optimize_inline_call();
    const uint32_t saved_passes = _woort_setting_get_optimize_passes();

    static const Case cases[] =
    {
        { "simplify", WOORT_IRV2_PASS_SIMPLIFY, &_build_simplify, "fold", &_check_simplify, WOORT_EXPECTED_SIMPLIFY, 2 },
        { "tail-recursion", WOORT_IRV2_PASS_TAIL_RECURSION, &_build_tail, "sum", &_check_tail, WOORT_EXPECTED_TAIL, 1 },
        { "loop-rotation", WOORT_IRV2_PASS_LOOP_ROTATION, &_build_loop, "total", &_check_rotation, WOORT_EXPECTED_LOOP, 2 },
        { "param-pruning", WOORT_IRV2_PASS_PARAM_PRUNING, &_build_prune, "both", &_check_prune, WOORT_EXPECTED_PRUNE, 2 },
        { "param-coalescing", WOORT_IRV2_PASS_PARAM_COALESCING, &_build_coalesce, "nest", &_check_coalesce,
            WOORT_EXPECTED_COALESCE, 2 },
        { "direct-write", WOORT_IRV2_PASS_DIRECT_WRITE, &_build_loop, "total", &_check_direct_write, WOORT_EXPECTED_LOOP, 2 },
        { "dead-code", WOORT_IRV2_PASS_DEAD_CODE, &_build_dead, "unused", &_check_dead, WOORT_EXPECTED_DEAD, 1 },
        { "load-box-fusion", WOORT_IRV2_PASS_LOAD_BOX_FUSION, &_build_box, "boxed", &_check_box, WOORT_EXPECTED_BOX, 2 },
        { "sinking", WOORT_IRV2_PASS_SINKING, &_build_sinking, "sink", &_check_sinking, WOORT_EXPECTED_SINKING, 2 },
        { "branch-fusion", WOORT_IRV2_PASS_BRANCH_FUSION, &_build_branch, "pick", &_check_branch, WOORT_EXPECTED_BRANCH, 2 },
        { "copy-hoisting", WOORT_IRV2_PASS_COPY_HOISTING, &_build_hoist, "carry", &_check_hoist, WOORT_EXPECTED_HOIST, 2 },
        { "div-check", WOORT_IRV2_PASS_DIV_CHECK, &_build_div, "third", &_check_div, WOORT_EXPECTED_DIV, 2 },
        { "builtin-call", WOORT_IRV2_PASS_BUILTIN_CALL, &_build_builtin, "builtin", &_check_builtin,
            WOORT_EXPECTED_BUILTIN, 1 },
        { "super-instruction", WOORT_IRV2_PASS_SUPER_INSTRUCTION, &_build_super, "fuse", &_check_super,
            WOORT_EXPECTED_SUPER, 1 },
    };

    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); ++k)
        _run_case(&cases[k]);

    _check_int("slots", (long long)(sizeof(cases) / sizeof(cases[0])), WOORT_IRV2_PASS_COUNT);

    _run_hoist_conflicts();
    _run_direct_sinks();

    _woort_setting_set_optimize_inline_call(saved_inline_call);
    _woort_setting_set_optimize_passes(saved_passes);

    (void)printf("\n  %d failure(s).\n\n", s_failures);
    woort_shutdown();

    if (s_failures == 0)
    {
        (void)printf("test_irv2_pass: ALL PASS\n");
        return 0;
    }

    (void)printf("test_irv2_pass: %d FAILURES\n", s_failures);
    return 1;
}
