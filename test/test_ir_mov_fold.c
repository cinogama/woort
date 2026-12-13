/*
 * LIR：只被一条 MOV 消费的结果直接写进 MOV 的目的地（src/woort_ir_function.c 的 Phase 5）。
 *
 * 每个用例用公开的 LIR 接口建一个 f(a, b: int) -> int，解码它的字节码逐条核对，再在解释器
 * 与 JIT 下用几组实参调用、核对结果（JIT 默认只在 Release 构建开启，是否真的走了 JIT 由
 * cenv->m_jit_linked 报告）。解码要在 JIT 改写字节码之前做，所以每个用例编译两遍。
 * 需要访问 CodeEnv 的代码区与 IR 函数的代码偏移，本翻译单元以 WOORT_IMPL 方式包含公共头
 * （同 test_ir_ldidstbox.c）。
 *
 * 目的地都取参数槽 [SB +3]：刚建的虚拟寄存器作目的地时会和源分到同一个栈槽，那条 MOV
 * 本来就不会发射，看不出改写。改写之后目的地与生产者的第一个源是同一个槽时，发射层会
 * 选复合形式（a /= b）。
 *
 *   1. fold          —— 除法的结果直接写进参数槽：一条 CDIVI，没有 MOV
 *   2. chain         —— t = a / b; u = t; a = u：两条 MOV 都并进除法
 *   3. mov_chain     —— u = b; a = u 并成 a = b（源不是虚拟寄存器时，前一条 MOV 自己是生产者）
 *   4. call_result   —— 调用的结果（RESULT）直接写进参数槽
 *   5. reads_dst     —— 生产者先读目的地那一格再写（a = b % a）：MODI 的源和目的地是同一格
 *   6. multi_use     —— 结果还有别的用途：不改写
 *   7. dst_written   —— 生产者与 MOV 之间目的地被写过：不改写
 *   8. call_between  —— 中间有一次调用：不改写
 *   9. cas           —— 生产者是 CAS（它的目的地同时是输入）：不改写；改写了比较的初值就不对
 *  10. other_block            —— 生产者与 MOV 跨块，且早一条路径读了目的地（a < b ? b : a / b）：不改写
 *  11. far_dst                —— 目的地超出除法的编码范围：经临时槽 -126 再搬回，结果照常
 *  12. window_barrier         —— 目的地是操作数窗口的槽，中间的调用把它当实参读走：不改写
 *            （窗口是 IRv2 专用的内部机制，这个用例直接设置 m_operand_window 来构造同样的情形）
 *  13. chain_blocked_mid      —— MOV 链中间环节因栈槽冲突被挡住，后继折叠解除冲突后迭代并进生产者
 *  14. multi_mov_fanout       —— 同一结果被两条不同 MOV 消费（a = t; b = t）：不改写
 *  15. reused_vreg            —— 可变虚拟寄存器 t 在不重叠的两个区段复用，两次各自折叠
 *  16. cross_diamond          —— 跨基本块菱形：B0 生产、B1/B2 不碰目的地、B3 合并后 MOV：折叠
 *  17. cross_multi_producer   —— 跨基本块多生产者合流（if/else 两条分支都写 t，合流块 MOV a = t）：双双折叠
 *  18. cross_chain            —— 跨基本块 MOV 链（B0 生产 -> B1 MOV u = t -> B2 MOV a = u）：折叠到 B0
 *  19. cross_diverge_dead_dst —— 跨基本块分叉，另一支不读目的地直接返回：折叠
 *  20. cross_diverge_killed_dst —— 跨基本块分叉，另一支先覆写目的地再读：折叠
 *  21. cross_loop_merge       —— 循环回边合流 MOV r = t，退出块不读 r：折叠消去循环内 MOV
 *  22. conflict_user_cross    —— 跨块冲突（ADDI t=a+b; 分支改写并使用 a; 合流 MOV a=t）：不改写
 *  23. cross_diverge_reads_dst —— 跨块分叉的另一支读取目的地：不改写
 *  24. cross_loop_reads_dst   —— 循环内生产者读目的地、循环外 MOV 写目的地：不改写
 *  25. cross_loop_reads_src   —— 循环内生产者读并写源寄存器、循环外 MOV：不改写
 *  26. cross_loop_exit_reads_dst —— 循环回边合流 MOV，但循环退出后读改写前的目的地：不改写
 *  27. cross_diverge_window_barrier —— 跨块分叉的另一支调用函数读取窗口槽：不改写
 *  28. cross_call_between     —— 跨基本块路径上经过调用屏障：不改写
 *  29. cross_const_load_clobber —— 跨基本块路径上块头 m_const_loads 覆写目的地所在栈槽：不改写
 */
#define WOORT_IMPL
#include "woort.h"

#include "woort_codeenv.h"
#include "woort_disassembly.h"
#include "woort_ir.h"
#include "woort_ir_compiler.h"
#include "woort_ir_function.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_INSTRUCTIONS 512
#define FILLERS 130

static int s_failures = 0;
static const char* WOORT_RUN_TAG = "";

WOORT_NODISCARD static int _fail(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    (void)printf("FAIL %s: ", WOORT_RUN_TAG);
    (void)vprintf(fmt, ap);
    (void)printf("\n");
    va_end(ap);
    ++s_failures;
    return 1;
}

static void _report(const char* tag, int failures_before, int jit_linked)
{
    if (s_failures == failures_before)
        (void)printf("ok %s%s\n", tag, jit_linked ? " [jit linked]" : "");
}

/* ========== 解码 ========== */

typedef struct Ins
{
    const woort_Bytecode* m_code;
    char m_text[128];

} Ins;

typedef struct Fn
{
    Ins m_ins[MAX_INSTRUCTIONS];
    size_t m_count;

} Fn;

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

static void _decode(const woort_CodeEnv* cenv, const woort_IRFunction* f, Fn* fn)
{
    const woort_Bytecode* p = cenv->m_code_begin + f->m_code_offset;
    const woort_Bytecode* const end = p + f->m_code_length;

    fn->m_count = 0;
    while (p < end && fn->m_count < MAX_INSTRUCTIONS)
    {
        s_text_length = 0;
        s_text[0] = '\0';

        const woort_Bytecode* const next = _woort_disassembly(p, &_text_callback);

        Ins* const ins = &fn->m_ins[fn->m_count++];
        ins->m_code = p;
        memcpy(ins->m_text, s_text, s_text_length + 1);

        /* 反汇编文本以换行结尾；失败信息里要把它打印成一行 */
        if (s_text_length != 0 && ins->m_text[s_text_length - 1] == '\n')
            ins->m_text[s_text_length - 1] = '\0';

        p = next;
    }
}

/* 助记符：反汇编文本的第一个词 */
WOORT_NODISCARD static const char* _mnemonic(const Ins* ins, char* out, size_t size)
{
    size_t length = 0;
    while (ins->m_text[length] != '\0' && ins->m_text[length] != ' ')
        ++length;

    if (length >= size)
        length = size - 1;

    memcpy(out, ins->m_text, length);
    out[length] = '\0';
    return out;
}

WOORT_NODISCARD static bool _is(const Ins* ins, const char* mnemonic)
{
    char word[32];
    return strcmp(_mnemonic(ins, word, sizeof(word)), mnemonic) == 0;
}

/* 反汇编文本里第 which 个「[SB n]」的 n（which 从 0 数） */
WOORT_NODISCARD static bool _sb(const Ins* ins, uint32_t which, int32_t* out)
{
    const char* p = ins->m_text;

    for (uint32_t found = 0;; ++found)
    {
        p = strstr(p, "[SB ");
        if (p == NULL)
            return false;

        p += 4;
        if (found == which)
        {
            *out = (int32_t)strtol(p, NULL, 10);
            return true;
        }
    }
}

/* 设置环境变量 IR_MOV_FOLD_DUMP 后，把解码出来的函数逐条打印出来 */
static void _dump(const Fn* fn)
{
    if (getenv("IR_MOV_FOLD_DUMP") == NULL)
        return;

    (void)printf("--- %s: %u instructions\n", WOORT_RUN_TAG, (unsigned)fn->m_count);
    for (size_t i = 0; i < fn->m_count; ++i)
        (void)printf("%4u  %s\n", (unsigned)i, fn->m_ins[i].m_text);
}

/* 第 index 条指令是 mnemonic，它的第 which 个栈槽是 [SB slot] */
static void _expect_slot(const Fn* fn, size_t index, const char* mnemonic, uint32_t which, int32_t slot)
{
    int32_t got = 0;

    if (index >= fn->m_count)
    {
        (void)_fail("no instruction %u (%u instructions)", (unsigned)index, (unsigned)fn->m_count);
        return;
    }

    if (!_is(&fn->m_ins[index], mnemonic))
    {
        (void)_fail("instruction %u is \"%s\", expected %s", (unsigned)index, fn->m_ins[index].m_text,
            mnemonic);
        return;
    }

    if (!_sb(&fn->m_ins[index], which, &got))
        (void)_fail("instruction %u (\"%s\") has no stack operand %u", (unsigned)index,
            fn->m_ins[index].m_text, (unsigned)which);
    else if (got != slot)
        (void)_fail("instruction %u (\"%s\"): stack operand %u is [SB %d], expected [SB %d]",
            (unsigned)index, fn->m_ins[index].m_text, (unsigned)which, (int)got, (int)slot);
}

static void _expect_count(const Fn* fn, size_t count)
{
    if (fn->m_count != count)
        (void)_fail("%u instructions, expected %u", (unsigned)fn->m_count, (unsigned)count);
}

WOORT_NODISCARD static size_t _count(const Fn* fn, const char* mnemonic)
{
    size_t count = 0;
    for (size_t i = 0; i < fn->m_count; ++i)
        count += _is(&fn->m_ins[i], mnemonic);
    return count;
}

static void _expect_count_of(const Fn* fn, const char* mnemonic, size_t count)
{
    const size_t found = _count(fn, mnemonic);
    if (found != count)
        (void)_fail("%u %s instructions, expected %u", (unsigned)found, mnemonic, (unsigned)count);
}

/* 第一条 mnemonic 指令的下标；没有时记一次失败并返回 SIZE_MAX */
WOORT_NODISCARD static size_t _find(const Fn* fn, const char* mnemonic)
{
    for (size_t i = 0; i < fn->m_count; ++i)
    {
        if (_is(&fn->m_ins[i], mnemonic))
            return i;
    }

    (void)_fail("no %s instruction", mnemonic);
    return SIZE_MAX;
}

/*
 * 没有改写时的形状：mnemonic 指令的结果先写进自己的栈槽，之后经一条 MOV 进参数槽 [SB +3]。
 * 返回那条 MOV 的下标；除法直接写了 [SB +3]（被改写了）或者找不到这样的 MOV 时记一次失败。
 */
WOORT_NODISCARD static size_t _expect_moved_into_a(const Fn* fn, const char* mnemonic)
{
    const size_t div = _find(fn, mnemonic);
    int32_t result = 0;

    if (div == SIZE_MAX || !_sb(&fn->m_ins[div], 2, &result))
        return SIZE_MAX;

    if (result == 3)
    {
        (void)_fail("the %s writes [SB +3] directly: it was folded", mnemonic);
        return SIZE_MAX;
    }

    for (size_t i = div + 1; i < fn->m_count; ++i)
    {
        int32_t dst = 0;
        int32_t src = 0;

        if (_is(&fn->m_ins[i], "MOV") &&
            _sb(&fn->m_ins[i], 0, &dst) && _sb(&fn->m_ins[i], 1, &src) &&
            dst == 3 && src == result)
        {
            return i;
        }
    }

    (void)_fail("no \"MOV [SB +3] = [SB %d]\" after the %s: its result does not go through a MOV",
        (int)result, mnemonic);
    return SIZE_MAX;
}

/* ========== 模块 ========== */

enum Callee
{
    WOORT_CALLEE_NONE,
    WOORT_CALLEE_INT,     /* func g() -> int { return 5; } */
    WOORT_CALLEE_VOID,    /* func g() {} */
    WOORT_CALLEE_ARG,     /* func g(x: int) -> int { return x + 100; } */

};

typedef struct Module
{
    woort_IRCompiler* m_irc;
    woort_CodeEnv* m_cenv;
    woort_IRFunction* m_f;                  /* 被测的 f(a, b) */
    woort_IRFunction* m_g;                  /* 被调函数 */
    woort_IRConstantIndex m_c_entry;
    woort_IRConstantIndex m_c_g;
    woort_IRConstantIndex m_c_1;
    woort_IRConstantIndex m_c_2;
    woort_IRConstantIndex m_c_5;
    woort_IRConstantIndex m_c_9;
    woort_IRConstantIndex m_c_100;
    woort_IRStaticIndex m_s_g;

} Module;

static void _module_begin(Module* m, int callee, int with_static)
{
    memset(m, 0, sizeof(*m));

    m->m_irc = woort_IRCompiler_create();
    m->m_c_entry = woort_IRCompiler_add_constant(m->m_irc);
    m->m_c_g = woort_IRCompiler_add_constant(m->m_irc);
    m->m_c_1 = woort_IRCompiler_add_constant(m->m_irc);
    m->m_c_2 = woort_IRCompiler_add_constant(m->m_irc);
    m->m_c_5 = woort_IRCompiler_add_constant(m->m_irc);
    m->m_c_9 = woort_IRCompiler_add_constant(m->m_irc);
    m->m_c_100 = woort_IRCompiler_add_constant(m->m_irc);

    if (with_static)
        m->m_s_g = woort_IRCompiler_add_static(m->m_irc);

    if (callee == WOORT_CALLEE_INT || callee == WOORT_CALLEE_VOID)
    {
        (void)woort_IRCompiler_add_function(m->m_irc, 0, 0, &m->m_g);
        if (callee == WOORT_CALLEE_INT)
            (void)woort_IR_ret(m->m_g, woort_IRFunction_fetch_const(m->m_g, m->m_c_5));
        else
            (void)woort_IR_ret_void(m->m_g);
    }
    else if (callee == WOORT_CALLEE_ARG)
    {
        (void)woort_IRCompiler_add_function(m->m_irc, 1, 0, &m->m_g);

        woort_IRValue* const r = woort_IRFunction_new_vreg(m->m_g);
        (void)woort_IR_ADDI(m->m_g, r, woort_IRFunction_get_argument(m->m_g, 0),
            woort_IRFunction_fetch_const(m->m_g, m->m_c_100));
        (void)woort_IR_ret(m->m_g, r);
    }

    (void)woort_IRCompiler_add_function(m->m_irc, 2, 0, &m->m_f);
}

static void _module_finish(Module* m, int callee)
{
    (void)woort_IRCompiler_finish(m->m_irc, &m->m_cenv);

    const woort_Bytecode* f_addr = NULL;
    const woort_Bytecode* addr = NULL;
    (void)woort_CodeEnv_query_function(m->m_cenv, m->m_f, &f_addr);
    if (callee != WOORT_CALLEE_NONE)
        (void)woort_CodeEnv_query_function(m->m_cenv, m->m_g, &addr);

    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(m->m_cenv, m->m_c_1, 1);
    woort_CodeEnv_set_const_int(m->m_cenv, m->m_c_2, 2);
    woort_CodeEnv_set_const_int(m->m_cenv, m->m_c_5, 5);
    woort_CodeEnv_set_const_int(m->m_cenv, m->m_c_9, 9);
    woort_CodeEnv_set_const_int(m->m_cenv, m->m_c_100, 100);
    woort_CodeEnv_set_const_script_closure(m->m_cenv, m->m_c_entry, f_addr);
    if (callee != WOORT_CALLEE_NONE)
        woort_CodeEnv_set_const_script_function(m->m_cenv, m->m_c_g, addr);
    if (locked) woort_GC_sync_marking_unlock();
}

/* 调用 f(a, b)，返回值写到 out */
WOORT_NODISCARD static bool _invoke(const Module* m, woort_Int a, woort_Int b, long long* out)
{
    woort_StackValue sv;
    (void)woort_push_reserve(3, &sv); /* [0] a [1] b [2] 函数，调用结束后是返回值 */

    woort_CodeEnv_load_const(sv + 2, m->m_cenv, m->m_c_entry);
    woort_set_int(sv, a);
    woort_set_int(sv + 1, b);

    const woort_VmCallStatus status = woort_invoke(sv + 2, sv + 2);
    if (status == WOORT_VM_CALL_STATUS_NORMAL)
        *out = (long long)woort_int(sv + 2);

    woort_pop(3);
    return status == WOORT_VM_CALL_STATUS_NORMAL;
}

typedef struct Call
{
    woort_Int m_a;
    woort_Int m_b;
    long long m_result;

} Call;

typedef void (*Body)(woort_IRFunction* f, Module* m);
typedef void (*Check)(const Fn* fn);

/* 建模块、解码、核对字节码，（可选）JIT 之后逐组实参调用核对结果 */
static void _run_case(
    const char* name,
    Body body,
    Check check,
    int callee,
    int with_static,
    const Call* calls,
    size_t call_count,
    int jit)
{
    char tag[64];
    (void)snprintf(tag, sizeof(tag), "fold(%s, %s)", name, jit ? "jit" : "interpreter");
    WOORT_RUN_TAG = tag;
    const int failures_before = s_failures;

    Module m;
    _module_begin(&m, callee, with_static);
    body(m.m_f, &m);
    _module_finish(&m, callee);

    Fn fn;
    _decode(m.m_cenv, m.m_f, &fn);
    _dump(&fn);
    check(&fn);

    if (jit)
        woort_CodeEnv_jit(m.m_cenv);

    const bool jit_linked = jit && m.m_cenv->m_jit_linked;

    woort_VMRuntime* vm;
    (void)woort_VMRuntime_create(&vm);
    (void)woort_VMRuntime_swap(vm);

    for (size_t k = 0; k < call_count; ++k)
    {
        long long got = 0;
        char what[48];
        (void)snprintf(what, sizeof(what), "f(%lld, %lld)", (long long)calls[k].m_a,
            (long long)calls[k].m_b);

        if (!_invoke(&m, calls[k].m_a, calls[k].m_b, &got))
            (void)_fail("%s: invoke failed", what);
        else if (got != calls[k].m_result)
            (void)_fail("%s = %lld, expected %lld", what, got, calls[k].m_result);
    }

    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);
    woort_CodeEnv_drop(m.m_cenv);
    woort_IRCompiler_close(m.m_irc);

    _report(tag, failures_before, jit_linked);
}

static const Call WOORT_DIVIDE[] = { { 7, 2, 3 }, { 9, 4, 2 } };          /* a / b */
static const Call WOORT_TWICE_DIVIDE[] = { { 7, 2, 6 }, { 9, 4, 4 } };    /* 2 * (a / b) */
static const Call WOORT_SECOND[] = { { 7, 2, 2 }, { 9, 4, 4 } };          /* b */
static const Call WOORT_FIVE[] = { { 7, 2, 5 }, { 9, 4, 5 } };
static const Call WOORT_NINE[] = { { 7, 2, 9 }, { 9, 4, 9 } };
static const Call WOORT_B_MOD_A[] = { { 7, 2, 2 }, { 9, 4, 4 } };         /* b % a */
static const Call WOORT_UNLESS_SMALLER[] = { { 7, 2, 3 }, { 2, 7, 7 }, { 9, 4, 2 } }; /* a < b ? b : a / b */
static const Call WOORT_ARG_AND_QUOTIENT[] = { { 7, 2, 105 }, { 9, 4, 106 } };         /* (b + 100) + a / b */

/* ========== 1. fold：a = a / b ========== */

static void _body_fold(woort_IRFunction* f, Module* m)
{
    (void)m;
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);

    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ret(f, a);
}

/* PUSHRCHK; CDIVI [SB +3] /= [SB +4]; RETVS [SB +3] */
static void _check_fold(const Fn* fn)
{
    _expect_count(fn, 3);
    if (fn->m_count != 3)
        return;

    if (!_is(&fn->m_ins[0], "PUSHRCHK"))
        (void)_fail("instruction 0 is \"%s\", expected PUSHRCHK", fn->m_ins[0].m_text);

    _expect_slot(fn, 1, "CDIVI", 0, 3);
    _expect_slot(fn, 1, "CDIVI", 1, 4);
    _expect_slot(fn, 2, "RETVS", 0, 3);
    _expect_count_of(fn, "MOV", 0);
}

/* ========== 2. chain：t = a / b; u = t; a = u ========== */

static void _body_chain(woort_IRFunction* f, Module* m)
{
    (void)m;
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const u = woort_IRFunction_new_vreg(f);

    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_MOV(f, u, t);
    (void)woort_IR_MOV(f, a, u);
    (void)woort_IR_ret(f, a);
}

/* ========== 3. mov_chain：u = b; a = u ========== */

static void _body_mov_chain(woort_IRFunction* f, Module* m)
{
    (void)m;
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    woort_IRValue* const u = woort_IRFunction_new_vreg(f);

    (void)woort_IR_MOV(f, u, b);
    (void)woort_IR_MOV(f, a, u);
    (void)woort_IR_ret(f, a);
}

/* PUSHRCHK; MOV [SB +3] = [SB +4]; RETVS [SB +3] */
static void _check_mov_chain(const Fn* fn)
{
    _expect_count(fn, 3);
    if (fn->m_count != 3)
        return;

    _expect_slot(fn, 1, "MOV", 0, 3);
    _expect_slot(fn, 1, "MOV", 1, 4);
    _expect_slot(fn, 2, "RETVS", 0, 3);
    _expect_count_of(fn, "MOV", 1);
}

/* ========== 4. call_result ========== */

static void _body_call_result(woort_IRFunction* f, Module* m)
{
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);

    (void)woort_IR_CALLNWO(f, m->m_c_g, 0, t);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ret(f, a);
}

/* PUSHRCHK; CALLNWO; RESULT [SB +3]; RETVS [SB +3] */
static void _check_call_result(const Fn* fn)
{
    _expect_count(fn, 4);
    if (fn->m_count != 4)
        return;

    if (!_is(&fn->m_ins[1], "CALLNWO"))
        (void)_fail("instruction 1 is \"%s\", expected CALLNWO", fn->m_ins[1].m_text);

    _expect_slot(fn, 2, "RESULT", 0, 3);
    _expect_slot(fn, 3, "RETVS", 0, 3);
    _expect_count_of(fn, "MOV", 0);
}

/* ========== 5. reads_dst：a = b % a ========== */

static void _body_reads_dst(woort_IRFunction* f, Module* m)
{
    (void)m;
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);

    (void)woort_IR_MODI(f, t, b, a);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ret(f, a);
}

/* PUSHRCHK; MODI [SB +4] % [SB +3] -> [SB +3]; RETVS [SB +3] */
static void _check_reads_dst(const Fn* fn)
{
    _expect_count(fn, 3);
    if (fn->m_count != 3)
        return;

    _expect_slot(fn, 1, "MODI", 0, 4);
    _expect_slot(fn, 1, "MODI", 1, 3);
    _expect_slot(fn, 1, "MODI", 2, 3);
    _expect_slot(fn, 2, "RETVS", 0, 3);
    _expect_count_of(fn, "MOV", 0);
}

/* ========== 6. multi_use：a = t; r = t + a ========== */

static void _body_multi_use(woort_IRFunction* f, Module* m)
{
    (void)m;
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const r = woort_IRFunction_new_vreg(f);

    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ADDI(f, r, t, a);
    (void)woort_IR_ret(f, r);
}

static void _check_multi_use(const Fn* fn)
{
    (void)_expect_moved_into_a(fn, "DIVI");
}

/* ========== 7. dst_written：t = a / b; a = b; a = t ========== */

static void _body_dst_written(woort_IRFunction* f, Module* m)
{
    (void)m;
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);

    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_MOV(f, a, b);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ret(f, a);
}

static void _check_dst_written(const Fn* fn)
{
    const size_t div = _find(fn, "DIVI");
    if (div == SIZE_MAX)
        return;

    /* 紧跟在除法后面的是 a = b，a = t 排在它后面 */
    _expect_slot(fn, div + 1, "MOV", 0, 3);
    _expect_slot(fn, div + 1, "MOV", 1, 4);

    if (_expect_moved_into_a(fn, "DIVI") != div + 2)
        (void)_fail("the DIVI result is not moved into [SB +3] after a = b");

    _expect_count_of(fn, "MOV", 2);
}

/* ========== 8. call_between：t = a / b; g(); a = t ========== */

static void _body_call_between(woort_IRFunction* f, Module* m)
{
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);

    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_CALLNWO(f, m->m_c_g, 0, NULL);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ret(f, a);
}

static void _check_call_between(const Fn* fn)
{
    const size_t div = _find(fn, "DIVI");
    if (div == SIZE_MAX)
        return;

    /* 除法之后先是调用，结果在调用之后才经 MOV 进参数槽 */
    if (div + 1 >= fn->m_count || !_is(&fn->m_ins[div + 1], "CALLNWO"))
        (void)_fail("instruction after the DIVI is \"%s\", expected the CALLNWO in between",
            div + 1 < fn->m_count ? fn->m_ins[div + 1].m_text : "<none>");
    else if (_expect_moved_into_a(fn, "DIVI") != div + 2)
        (void)_fail("the DIVI result is not moved into [SB +3] right after the CALLNWO");
}

/* ========== 9. cas：g = 5; e = 5; CAS g (e, 9); a = e; r = g ========== */

static void _body_cas(woort_IRFunction* f, Module* m)
{
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    const woort_IRValue* const v5 = woort_IRFunction_fetch_const(f, m->m_c_5);
    const woort_IRValue* const v9 = woort_IRFunction_fetch_const(f, m->m_c_9);
    woort_IRValue* const e = woort_IRFunction_new_vreg(f);
    woort_IRValue* const r = woort_IRFunction_new_vreg(f);

    (void)woort_IR_STORE(f, m->m_s_g, v5);
    (void)woort_IR_MOV(f, e, v5);
    (void)woort_IR_CAS(f, m->m_s_g, e, v9);
    (void)woort_IR_MOV(f, a, e);
    (void)woort_IR_LOAD(f, r, m->m_s_g);
    (void)woort_IR_ret(f, r);
}

static void _check_cas(const Fn* fn)
{
    const size_t cas = _find(fn, "CAS");
    if (cas == SIZE_MAX)
        return;

    int32_t expected = 0;
    if (!_sb(&fn->m_ins[cas], 1, &expected))
        return;

    /* CAS 的目的地那一格（EXPECTED）经一条 MOV 进参数槽：没有被改写成 CAS 直接写参数槽 */
    _expect_slot(fn, cas + 1, "MOV", 0, 3);
    _expect_slot(fn, cas + 1, "MOV", 1, expected);
    _expect_count_of(fn, "CAS", 1);
}

/* ========== 10. other_block：t = b; if (a < b) goto L; t = a / b; L: a = t; return a ========== */

/*
 * a = t 与除法不在同一个基本块里：除法所在的块不以跳转结尾，直接落进标号 L；
 * a < b 时从前面跳过除法来到 L，此时 t 还是 b。把除法改成直接写 a 的话，这条路上 a = t 就没了。
 */
static void _body_other_block(woort_IRFunction* f, Module* m)
{
    (void)m;
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const c = woort_IRFunction_new_vreg(f);
    woort_IRLabel* const label = woort_IRFunction_new_label(f);

    (void)woort_IR_MOV(f, t, b);
    (void)woort_IR_LTI(f, c, a, b);
    (void)woort_IR_jcc(f, c, label);
    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_bind(f, label);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ret(f, a);
}

/* a < b 时 a = b（跳过除法）；否则 a = a / b */
static void _check_other_block(const Fn* fn)
{
    (void)_expect_moved_into_a(fn, "DIVI");
}

/* ========== 11. far_dst ========== */

/*
 * 130 个从 a 拷出来的填充值一直活到末尾，far 排在它们之后分到第 130 个槽
 * （[SB -130]，发射时越过了临时槽，实际是 [SB -133]）：far 先写一次 a，再被除法的结果覆盖。
 * 填充值在末尾各读一次（r_k = f_k），读它们的 MOV 与源同槽，不发射。
 *
 * PUSHRCHK; 131 × MOV [...] = [SB +3]; DIVI -> [SB -126]; MOV [SB -133] = [SB -126]; RETVS [SB -133]
 */
static void _body_far_dst(woort_IRFunction* f, Module* m)
{
    (void)m;
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);

    woort_IRValue* fillers[FILLERS];
    for (size_t k = 0; k < FILLERS; ++k)
    {
        fillers[k] = woort_IRFunction_new_vreg(f);
        (void)woort_IR_MOV(f, fillers[k], a);
    }

    woort_IRValue* const far = woort_IRFunction_new_vreg(f);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);

    (void)woort_IR_MOV(f, far, a);
    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_MOV(f, far, t);

    for (size_t k = 0; k < FILLERS; ++k)
        (void)woort_IR_MOV(f, woort_IRFunction_new_vreg(f), fillers[k]);

    (void)woort_IR_ret(f, far);
}

static void _check_far_dst(const Fn* fn)
{
    _expect_count(fn, FILLERS + 5);
    if (fn->m_count != FILLERS + 5)
        return;

    for (size_t i = 1; i <= FILLERS + 1; ++i)
        _expect_slot(fn, i, "MOV", 1, 3);

    /* 除法写不进 [SB -133]（超出 8 位偏移）：先写临时槽 -126，再由一条 MOV 搬过去 */
    _expect_slot(fn, FILLERS + 2, "DIVI", 2, -126);
    _expect_slot(fn, FILLERS + 3, "MOV", 0, -133);
    _expect_slot(fn, FILLERS + 3, "MOV", 1, -126);
    _expect_slot(fn, FILLERS + 4, "RETVS", 0, -133);
    _expect_count_of(fn, "MOV", FILLERS + 2);
}

/* ========== 12. window_barrier：slot0 = b; t = a / b; u = g(); slot0 = t; return u + slot0 ========== */

/*
 * 带操作数窗口的函数（IRv2 的做法，窗口是它专用的内部机制，这里直接设置 m_operand_window）：
 * 调用 g 时不压栈，g 从调用者的窗口槽 0 读它唯一的实参。除法与写 slot0 的 MOV 之间没有任何指令
 * 碰 slot0，只有「调用会读窗口槽」这一条拦着：除法若提前写进 slot0，g 读到的就是 a / b 而不是 b。
 */
static woort_IRValue* s_slot0;

static void _body_window_barrier(woort_IRFunction* f, Module* m)
{
    f->m_operand_window = 2;

    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const u = woort_IRFunction_new_vreg(f);
    woort_IRValue* const r = woort_IRFunction_new_vreg(f);

    s_slot0 = _woort_IRFunction_new_slot(f, 0);

    (void)woort_IR_MOV(f, s_slot0, b);         /* g 的实参 */
    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_CALLNWO(f, m->m_c_g, 0, u); /* g(slot0) = slot0 + 100 */
    (void)woort_IR_MOV(f, s_slot0, t);
    (void)woort_IR_ADDI(f, r, u, s_slot0);
    (void)woort_IR_ret(f, r);
}

/* g 返回之后，除法的结果才经 MOV 写进 slot0 */
static void _check_window_barrier(const Fn* fn)
{
    const int32_t slot0 = s_slot0->m_assigned_stack_offset;
    const size_t div = _find(fn, "DIVI");
    const size_t call = _find(fn, "CALLNWO");
    int32_t result = 0;

    if (div == SIZE_MAX || call == SIZE_MAX)
        return;

    if (!_sb(&fn->m_ins[div], 2, &result))
        return;

    if (result == slot0)
        (void)_fail("the DIVI writes the window slot [SB %d] itself: it was folded across g's call, "
            "which reads that slot as its argument", (int)slot0);

    /* 实参在除法之前写进 slot0；结果在调用之后才写进 slot0 */
    _expect_slot(fn, 1, "MOV", 0, slot0);
    _expect_slot(fn, 1, "MOV", 1, 4);

    for (size_t i = call + 1; i < fn->m_count; ++i)
    {
        int32_t dst = 0;
        int32_t src = 0;

        if (_is(&fn->m_ins[i], "MOV") &&
            _sb(&fn->m_ins[i], 0, &dst) && _sb(&fn->m_ins[i], 1, &src) &&
            dst == slot0 && src == result)
        {
            return;
        }
    }

    (void)_fail("no \"MOV [SB %d] = [SB %d]\" after the CALLNWO: the DIVI result is not moved into the "
        "window slot after g returned", (int)slot0, (int)result);
}

/* ========== 13. chain_blocked_mid：中间环节因栈槽冲突被挡住，后继折叠后迭代并进生产者 ========== */

static void _body_chain_blocked_mid(woort_IRFunction* f, Module* m)
{
    (void)m;
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const u = woort_IRFunction_new_vreg(f);
    woort_IRValue* const r = woort_IRFunction_new_vreg(f);

    (void)woort_IR_DIVI(f, t, a, b);   /* t = a / b */
    (void)woort_IR_ADDI(f, u, b, b);   /* 中间读写 u 所在的槽（不碰 a） */
    (void)woort_IR_ADDI(f, r, u, b);   /* r = 3b */
    (void)woort_IR_MOV(f, u, t);       /* 第一轮因上面读写 u 槽无法折进 DIVI */
    (void)woort_IR_MOV(f, a, u);       /* 先折进上一条变成 a = t，第二轮再折进 CDIVI a /= b */
    (void)woort_IR_ADDI(f, r, a, r);   /* r = a / b + 3b */
    (void)woort_IR_ret(f, r);
}

static void _check_chain_blocked_mid(const Fn* fn)
{
    const size_t cdiv = _find(fn, "CDIVI");
    if (cdiv != SIZE_MAX)
    {
        _expect_slot(fn, cdiv, "CDIVI", 0, 3);
        _expect_slot(fn, cdiv, "CDIVI", 1, 4);
    }
    _expect_count_of(fn, "DIVI", 0);
    _expect_count_of(fn, "MOV", 0);
}

static const Call WOORT_CHAIN_BLOCKED[] = { { 7, 2, 9 }, { 9, 4, 14 } };

/* ========== 14. multi_mov_fanout：ADDI t = a + b; MOV a = t; MOV b = t ========== */

static void _body_multi_mov_fanout(woort_IRFunction* f, Module* m)
{
    (void)m;
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const r = woort_IRFunction_new_vreg(f);

    (void)woort_IR_ADDI(f, t, a, b);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_MOV(f, b, t);
    (void)woort_IR_ADDI(f, r, a, b);
    (void)woort_IR_ret(f, r);
}

static void _check_multi_mov_fanout(const Fn* fn)
{
    (void)_expect_moved_into_a(fn, "ADDI");
    _expect_count_of(fn, "MOV", 2);
}

static const Call WOORT_TWICE_SUM[] = { { 7, 2, 18 }, { 9, 4, 26 } };

/* ========== 15. reused_vreg：可变 vreg t 在不重叠的两个区段复用 ========== */

static void _body_reused_vreg(woort_IRFunction* f, Module* m)
{
    (void)m;
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const r = woort_IRFunction_new_vreg(f);

    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ADDI(f, t, a, b);
    (void)woort_IR_MOV(f, b, t);
    (void)woort_IR_ADDI(f, r, a, b);
    (void)woort_IR_ret(f, r);
}

static void _check_reused_vreg(const Fn* fn)
{
    const size_t cdiv = _find(fn, "CDIVI");
    if (cdiv != SIZE_MAX)
    {
        _expect_slot(fn, cdiv, "CDIVI", 0, 3);
        _expect_slot(fn, cdiv, "CDIVI", 1, 4);
    }
    _expect_count_of(fn, "DIVI", 0);
    _expect_count_of(fn, "MOV", 0);
}

static const Call WOORT_REUSED_VREG[] = { { 7, 2, 8 }, { 9, 4, 8 } };

/* ========== 16. cross_diamond：跨基本块菱形单生产者 ========== */

static void _body_cross_diamond(woort_IRFunction* f, Module* m)
{
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    const woort_IRValue* const v5 = woort_IRFunction_fetch_const(f, m->m_c_5);
    const woort_IRValue* const v9 = woort_IRFunction_fetch_const(f, m->m_c_9);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const c = woort_IRFunction_new_vreg(f);
    woort_IRValue* const x = woort_IRFunction_new_vreg(f);
    woort_IRValue* const r = woort_IRFunction_new_vreg(f);
    woort_IRLabel* const l_small = woort_IRFunction_new_label(f);
    woort_IRLabel* const l_merge = woort_IRFunction_new_label(f);

    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_LTI(f, c, b, v5);
    (void)woort_IR_jcc(f, c, l_small);

    (void)woort_IR_ADDI(f, x, b, v5);
    (void)woort_IR_jmp(f, l_merge);

    (void)woort_IR_bind(f, l_small);
    (void)woort_IR_ADDI(f, x, b, v9);

    (void)woort_IR_bind(f, l_merge);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ADDI(f, r, a, x);
    (void)woort_IR_ret(f, r);
}

static void _check_cdiv_no_mov(const Fn* fn)
{
    const size_t cdiv = _find(fn, "CDIVI");
    if (cdiv != SIZE_MAX)
    {
        _expect_slot(fn, cdiv, "CDIVI", 0, 3);
        _expect_slot(fn, cdiv, "CDIVI", 1, 4);
    }
    _expect_count_of(fn, "DIVI", 0);
    _expect_count_of(fn, "MOV", 0);
}

static const Call WOORT_CROSS_DIAMOND[] = { { 7, 2, 14 }, { 9, 4, 15 }, { 20, 6, 14 } };

/* ========== 17. cross_multi_producer：跨基本块多生产者合流 ========== */

static void _body_cross_multi_producer(woort_IRFunction* f, Module* m)
{
    (void)m;
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const c = woort_IRFunction_new_vreg(f);
    woort_IRLabel* const l_lt = woort_IRFunction_new_label(f);
    woort_IRLabel* const l_merge = woort_IRFunction_new_label(f);

    (void)woort_IR_LTI(f, c, a, b);
    (void)woort_IR_jcc(f, c, l_lt);

    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_jmp(f, l_merge);

    (void)woort_IR_bind(f, l_lt);
    (void)woort_IR_ADDI(f, t, a, b);

    (void)woort_IR_bind(f, l_merge);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ret(f, a);
}

static void _check_cross_multi_producer(const Fn* fn)
{
    const size_t cdiv = _find(fn, "CDIVI");
    const size_t cadd = _find(fn, "CADDI");
    if (cdiv != SIZE_MAX)
    {
        _expect_slot(fn, cdiv, "CDIVI", 0, 3);
        _expect_slot(fn, cdiv, "CDIVI", 1, 4);
    }
    if (cadd != SIZE_MAX)
    {
        _expect_slot(fn, cadd, "CADDI", 0, 3);
        _expect_slot(fn, cadd, "CADDI", 1, 4);
    }
    _expect_count_of(fn, "DIVI", 0);
    _expect_count_of(fn, "ADDI", 0);
    _expect_count_of(fn, "MOV", 0);
}

static const Call WOORT_CROSS_MULTI_PRODUCER[] = { { 7, 2, 3 }, { 2, 7, 9 }, { 9, 4, 2 } };

/* ========== 18. cross_chain：跨基本块 MOV 链 ========== */

static void _body_cross_chain(woort_IRFunction* f, Module* m)
{
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    const woort_IRValue* const v5 = woort_IRFunction_fetch_const(f, m->m_c_5);
    const woort_IRValue* const v9 = woort_IRFunction_fetch_const(f, m->m_c_9);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const u = woort_IRFunction_new_vreg(f);
    woort_IRValue* const c1 = woort_IRFunction_new_vreg(f);
    woort_IRValue* const c2 = woort_IRFunction_new_vreg(f);
    woort_IRLabel* const l_b1 = woort_IRFunction_new_label(f);
    woort_IRLabel* const l_b2 = woort_IRFunction_new_label(f);

    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_LTI(f, c1, b, v5);
    (void)woort_IR_jcc(f, c1, l_b1);
    (void)woort_IR_ret(f, b);

    (void)woort_IR_bind(f, l_b1);
    (void)woort_IR_MOV(f, u, t);
    (void)woort_IR_LTI(f, c2, b, v9);
    (void)woort_IR_jcc(f, c2, l_b2);
    (void)woort_IR_ret(f, b);

    (void)woort_IR_bind(f, l_b2);
    (void)woort_IR_MOV(f, a, u);
    (void)woort_IR_ret(f, a);
}

static const Call WOORT_CROSS_CHAIN[] = { { 7, 2, 3 }, { 9, 4, 2 }, { 20, 6, 6 } };

/* ========== 19. cross_diverge_dead_dst：分叉另一支不读目的地直接返回 ========== */

static void _body_cross_diverge_dead_dst(woort_IRFunction* f, Module* m)
{
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    const woort_IRValue* const v5 = woort_IRFunction_fetch_const(f, m->m_c_5);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const c = woort_IRFunction_new_vreg(f);
    woort_IRLabel* const l_b1 = woort_IRFunction_new_label(f);

    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_LTI(f, c, b, v5);
    (void)woort_IR_jcc(f, c, l_b1);
    (void)woort_IR_ret(f, b);

    (void)woort_IR_bind(f, l_b1);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ret(f, a);
}

/* ========== 20. cross_diverge_killed_dst：分叉另一支先覆写目的地再读 ========== */

static void _body_cross_diverge_killed_dst(woort_IRFunction* f, Module* m)
{
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    const woort_IRValue* const v5 = woort_IRFunction_fetch_const(f, m->m_c_5);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const c = woort_IRFunction_new_vreg(f);
    woort_IRValue* const r = woort_IRFunction_new_vreg(f);
    woort_IRLabel* const l_b1 = woort_IRFunction_new_label(f);

    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_LTI(f, c, b, v5);
    (void)woort_IR_jcc(f, c, l_b1);

    (void)woort_IR_MOV(f, a, b);
    (void)woort_IR_ADDI(f, r, a, b);
    (void)woort_IR_ret(f, r);

    (void)woort_IR_bind(f, l_b1);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ret(f, a);
}

static void _check_cross_diverge_killed_dst(const Fn* fn)
{
    const size_t cdiv = _find(fn, "CDIVI");
    if (cdiv != SIZE_MAX)
    {
        _expect_slot(fn, cdiv, "CDIVI", 0, 3);
        _expect_slot(fn, cdiv, "CDIVI", 1, 4);
    }
    _expect_count_of(fn, "DIVI", 0);
    _expect_count_of(fn, "MOV", 1); /* 只剩另一支的 a = b */
}

static const Call WOORT_CROSS_DIVERGE_KILLED[] = { { 7, 2, 3 }, { 20, 6, 12 } };

/* ========== 21. cross_loop_merge：循环回边合流 MOV a = t，退出块不读 a ========== */

static void _body_cross_loop_merge(woort_IRFunction* f, Module* m)
{
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    const woort_IRValue* const v1 = woort_IRFunction_fetch_const(f, m->m_c_1);
    const woort_IRValue* const v5 = woort_IRFunction_fetch_const(f, m->m_c_5);
    const woort_IRValue* const v9 = woort_IRFunction_fetch_const(f, m->m_c_9);
    woort_IRValue* const n = woort_IRFunction_new_vreg(f);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const z = woort_IRFunction_new_vreg(f);
    woort_IRLabel* const l_loop = woort_IRFunction_new_label(f);

    (void)woort_IR_MOV(f, n, b);
    (void)woort_IR_MOV(f, t, a);
    (void)woort_IR_jmp(f, l_loop);

    (void)woort_IR_bind(f, l_loop);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ADDI(f, z, a, v5);
    (void)woort_IR_ADDI(f, t, z, v9);
    (void)woort_IR_SUBI(f, n, n, v1);
    (void)woort_IR_jcc(f, n, l_loop);

    (void)woort_IR_ret(f, z);
}

static void _check_cross_loop_merge(const Fn* fn)
{
    /* MOV a = t 折进循环前的 MOV a = a（省略）与循环内的 ADDI a = z + 9，只剩循环前一条 MOV n = b */
    _expect_count_of(fn, "MOV", 1);
}

static const Call WOORT_CROSS_LOOP_MERGE[] = { { 7, 2, 26 }, { 9, 3, 42 } };

/* ========== 22. conflict_user_cross：ADDI t=a+b; 分支改写并使用 a; 合流 MOV a=t ========== */

static void _body_conflict_user_cross(woort_IRFunction* f, Module* m)
{
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    const woort_IRValue* const v5 = woort_IRFunction_fetch_const(f, m->m_c_5);
    const woort_IRValue* const v9 = woort_IRFunction_fetch_const(f, m->m_c_9);
    woort_IRValue* const x = woort_IRFunction_new_vreg(f);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const c = woort_IRFunction_new_vreg(f);
    woort_IRValue* const r = woort_IRFunction_new_vreg(f);
    woort_IRLabel* const l_merge = woort_IRFunction_new_label(f);

    (void)woort_IR_MOV(f, x, v9);
    (void)woort_IR_ADDI(f, t, a, b);
    (void)woort_IR_LTI(f, c, b, v5);
    (void)woort_IR_jcc(f, c, l_merge);

    (void)woort_IR_MOV(f, a, b);
    (void)woort_IR_ADDI(f, x, a, v5);

    (void)woort_IR_bind(f, l_merge);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ADDI(f, r, a, x);
    (void)woort_IR_ret(f, r);
}

static void _check_conflict_user_cross(const Fn* fn)
{
    (void)_expect_moved_into_a(fn, "ADDI");
}

static const Call WOORT_CONFLICT_USER_CROSS[] = { { 7, 2, 18 }, { 20, 6, 37 } };

/* ========== 23. cross_diverge_reads_dst：分叉另一支读目的地 ========== */

static void _body_cross_diverge_reads_dst(woort_IRFunction* f, Module* m)
{
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    const woort_IRValue* const v5 = woort_IRFunction_fetch_const(f, m->m_c_5);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const c = woort_IRFunction_new_vreg(f);
    woort_IRLabel* const l_b1 = woort_IRFunction_new_label(f);

    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_LTI(f, c, b, v5);
    (void)woort_IR_jcc(f, c, l_b1);
    (void)woort_IR_ret(f, a);

    (void)woort_IR_bind(f, l_b1);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ret(f, a);
}

static const Call WOORT_CROSS_DIVERGE_READS_DST[] = { { 7, 2, 3 }, { 20, 6, 20 } };

/* ========== 24. cross_loop_reads_dst：循环内生产者读目的地、循环外 MOV ========== */

static void _body_cross_loop_reads_dst(woort_IRFunction* f, Module* m)
{
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    const woort_IRValue* const v1 = woort_IRFunction_fetch_const(f, m->m_c_1);
    woort_IRValue* const n = woort_IRFunction_new_vreg(f);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRLabel* const l_loop = woort_IRFunction_new_label(f);

    (void)woort_IR_MOV(f, n, b);
    (void)woort_IR_bind(f, l_loop);
    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_SUBI(f, n, n, v1);
    (void)woort_IR_jcc(f, n, l_loop);

    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ret(f, a);
}

static const Call WOORT_CROSS_LOOP_READS_DST[] = { { 16, 2, 8 }, { 27, 3, 9 } };

/* ========== 25. cross_loop_reads_src：循环内生产者读并写源寄存器、循环外 MOV ========== */

static void _body_cross_loop_reads_src(woort_IRFunction* f, Module* m)
{
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    const woort_IRValue* const v1 = woort_IRFunction_fetch_const(f, m->m_c_1);
    const woort_IRValue* const v5 = woort_IRFunction_fetch_const(f, m->m_c_5);
    woort_IRValue* const n = woort_IRFunction_new_vreg(f);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRLabel* const l_loop = woort_IRFunction_new_label(f);

    (void)woort_IR_MOV(f, n, b);
    (void)woort_IR_MOV(f, t, a);
    (void)woort_IR_bind(f, l_loop);
    (void)woort_IR_ADDI(f, t, t, v5);
    (void)woort_IR_SUBI(f, n, n, v1);
    (void)woort_IR_jcc(f, n, l_loop);

    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ret(f, a);
}

static void _check_cross_loop_reads_src(const Fn* fn)
{
    const size_t cadd = _find(fn, "CADDI");
    if (cadd == SIZE_MAX)
        return;

    int32_t target = 0;
    if (!_sb(&fn->m_ins[cadd], 0, &target))
        return;

    if (target == 3)
        (void)_fail("CADDI writes [SB +3] directly: loop-carried source was wrongly folded");

    for (size_t i = cadd + 1; i < fn->m_count; ++i)
    {
        int32_t dst = 0;
        int32_t src = 0;
        if (_is(&fn->m_ins[i], "MOV") &&
            _sb(&fn->m_ins[i], 0, &dst) && _sb(&fn->m_ins[i], 1, &src) &&
            dst == 3 && src == target)
        {
            return;
        }
    }

    (void)_fail("no \"MOV [SB +3] = [SB %d]\" after the loop", (int)target);
}

static const Call WOORT_CROSS_LOOP_READS_SRC[] = { { 7, 2, 17 }, { 9, 3, 24 } };

/* ========== 26. cross_loop_exit_reads_dst：循环回边合流 MOV 但退出块读旧目的地 ========== */

static void _body_cross_loop_exit_reads_dst(woort_IRFunction* f, Module* m)
{
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    const woort_IRValue* const v1 = woort_IRFunction_fetch_const(f, m->m_c_1);
    const woort_IRValue* const v5 = woort_IRFunction_fetch_const(f, m->m_c_5);
    woort_IRValue* const n = woort_IRFunction_new_vreg(f);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const r = woort_IRFunction_new_vreg(f);
    woort_IRLabel* const l_loop = woort_IRFunction_new_label(f);

    (void)woort_IR_MOV(f, n, b);
    (void)woort_IR_MOV(f, t, a);
    (void)woort_IR_jmp(f, l_loop);

    (void)woort_IR_bind(f, l_loop);
    (void)woort_IR_MOV(f, r, t);
    (void)woort_IR_ADDI(f, t, r, v5);
    (void)woort_IR_SUBI(f, n, n, v1);
    (void)woort_IR_jcc(f, n, l_loop);

    (void)woort_IR_ret(f, r);
}

static void _check_cross_loop_exit_reads_dst(const Fn* fn)
{
    /* 循环前的两条 MOV + 循环内的 MOV r = t 都在 */
    _expect_count_of(fn, "MOV", 3);
}

static const Call WOORT_CROSS_LOOP_EXIT_READS_DST[] = { { 7, 2, 12 }, { 9, 3, 19 } };

/* ========== 27. cross_diverge_window_barrier：分叉另一支调用函数读窗口槽 ========== */

static void _body_cross_diverge_window_barrier(woort_IRFunction* f, Module* m)
{
    f->m_operand_window = 2;

    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    const woort_IRValue* const v5 = woort_IRFunction_fetch_const(f, m->m_c_5);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const c = woort_IRFunction_new_vreg(f);
    woort_IRValue* const u = woort_IRFunction_new_vreg(f);
    woort_IRValue* const u2 = woort_IRFunction_new_vreg(f);
    woort_IRLabel* const l_b1 = woort_IRFunction_new_label(f);

    s_slot0 = _woort_IRFunction_new_slot(f, 0);

    (void)woort_IR_MOV(f, s_slot0, b);
    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_LTI(f, c, b, v5);
    (void)woort_IR_jcc(f, c, l_b1);

    (void)woort_IR_CALLNWO(f, m->m_c_g, 0, u);
    (void)woort_IR_ret(f, u);

    (void)woort_IR_bind(f, l_b1);
    (void)woort_IR_MOV(f, s_slot0, t);
    (void)woort_IR_CALLNWO(f, m->m_c_g, 0, u2);
    (void)woort_IR_ret(f, u2);
}

static void _check_cross_diverge_window_barrier(const Fn* fn)
{
    const int32_t slot0 = s_slot0->m_assigned_stack_offset;
    const size_t div = _find(fn, "DIVI");
    int32_t result = 0;

    if (div == SIZE_MAX || !_sb(&fn->m_ins[div], 2, &result))
        return;

    if (result == slot0)
        (void)_fail("DIVI writes window slot [SB %d] directly despite diverging CALL reading it", (int)slot0);
}

static const Call WOORT_CROSS_DIVERGE_WINDOW[] = { { 7, 2, 103 }, { 20, 6, 106 } };

/* ========== 28. cross_call_between：跨基本块路径上经过调用屏障 ========== */

static void _body_cross_call_between(woort_IRFunction* f, Module* m)
{
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    const woort_IRValue* const v5 = woort_IRFunction_fetch_const(f, m->m_c_5);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const c = woort_IRFunction_new_vreg(f);
    woort_IRLabel* const l_b1 = woort_IRFunction_new_label(f);

    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_LTI(f, c, b, v5);
    (void)woort_IR_jcc(f, c, l_b1);
    (void)woort_IR_ret(f, b);

    (void)woort_IR_bind(f, l_b1);
    (void)woort_IR_CALLNWO(f, m->m_c_g, 0, NULL);
    (void)woort_IR_MOV(f, a, t);
    (void)woort_IR_ret(f, a);
}

/* ========== 29. cross_const_load_clobber：中间块头 m_const_loads 覆写目的地槽位 ========== */

static const woort_IRValue* WOORT_CLOBBER_C5;
static woort_IRValue* s_clobber_dst;

static void _body_cross_const_load_clobber(woort_IRFunction* f, Module* m)
{
    woort_IRValue* const a = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* const b = woort_IRFunction_get_argument(f, 1);
    const woort_IRValue* const v2 = woort_IRFunction_fetch_const(f, m->m_c_2);
    const woort_IRValue* const v5 = woort_IRFunction_fetch_const(f, m->m_c_5);
    const woort_IRValue* const v9 = woort_IRFunction_fetch_const(f, m->m_c_9);
    woort_IRValue* const t = woort_IRFunction_new_vreg(f);
    woort_IRValue* const c1 = woort_IRFunction_new_vreg(f);
    woort_IRValue* const c2 = woort_IRFunction_new_vreg(f);
    woort_IRValue* const x1 = woort_IRFunction_new_vreg(f);
    woort_IRValue* const x2 = woort_IRFunction_new_vreg(f);
    woort_IRValue* const dst = woort_IRFunction_new_vreg(f);
    woort_IRValue* const r = woort_IRFunction_new_vreg(f);
    woort_IRLabel* const l_early = woort_IRFunction_new_label(f);
    woort_IRLabel* const l_b2a = woort_IRFunction_new_label(f);
    woort_IRLabel* const l_b2b = woort_IRFunction_new_label(f);
    woort_IRLabel* const l_b3 = woort_IRFunction_new_label(f);

    WOORT_CLOBBER_C5 = v5;
    s_clobber_dst = dst;

    /* B0：DIVI 产出 t，跳过 L_early 落入 B1（仅读参数 a，不碰局部槽） */
    (void)woort_IR_DIVI(f, t, a, b);
    (void)woort_IR_jccz(f, a, l_early);

    /* B1：B2a 与 B2b 的公共支配者，块头发射 LOAD c5 -> slot K；但本路径 B0->B1->B1_mid->B3 不读 c5 */
    (void)woort_IR_LTI(f, c1, b, v2);
    (void)woort_IR_jcc(f, c1, l_b2a);

    /* B1_mid */
    (void)woort_IR_LTI(f, c2, b, v9);
    (void)woort_IR_jcc(f, c2, l_b2b);
    (void)woort_IR_jmp(f, l_b3);

    /* B2a / B2b：仅在此处两次使用 c5，c5 在 B2b 结束后死亡 */
    (void)woort_IR_bind(f, l_b2a);
    (void)woort_IR_ADDI(f, x1, v5, b);
    (void)woort_IR_ret(f, x1);

    (void)woort_IR_bind(f, l_b2b);
    (void)woort_IR_ADDI(f, x2, v5, a);
    (void)woort_IR_ret(f, x2);

    /* B3：dst 拿走 c5 刚释放的槽 K，t 在后面被重定义因此不释放自己的槽 */
    (void)woort_IR_bind(f, l_b3);
    (void)woort_IR_MOV(f, dst, t);
    (void)woort_IR_ADDI(f, t, b, b);
    (void)woort_IR_ADDI(f, r, dst, t);
    (void)woort_IR_ret(f, r);

    (void)woort_IR_bind(f, l_early);
    (void)woort_IR_ret(f, a);
}

static void _check_cross_const_load_clobber(const Fn* fn)
{
    const int32_t c5_slot = WOORT_CLOBBER_C5->m_assigned_stack_offset;
    const int32_t dst_slot = s_clobber_dst->m_assigned_stack_offset;

    if (c5_slot == WOORT_IRVALUE_STACK_NOT_ASSIGN || c5_slot != dst_slot)
    {
        (void)_fail("test setup invalid: c5 ([SB %d]) and dst ([SB %d]) did not share a slot",
            (int)c5_slot, (int)dst_slot);
    }

    const size_t div = _find(fn, "DIVI");
    int32_t result = 0;
    if (div == SIZE_MAX || !_sb(&fn->m_ins[div], 2, &result))
        return;

    if (result == dst_slot)
        (void)_fail("DIVI writes [SB %d] directly despite B1 m_const_loads clobbering that slot",
            (int)dst_slot);
}

static const Call WOORT_CROSS_CONST_LOAD_CLOBBER[] = {
    { 7, 1, 6 },
    { 7, 2, 12 },
    { 27, 9, 21 },
    { 45, 10, 24 },
    { 0, 2, 0 },
};

/* ========== Main ========== */

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    woort_init(0, NULL);
    setvbuf(stdout, NULL, _IONBF, 0);

    (void)printf("\n=== LIR: a result consumed by a single MOV is written into the MOV's destination ===\n\n");

    for (int jit = 0; jit < 2; ++jit)
    {
        _run_case("fold", &_body_fold, &_check_fold, WOORT_CALLEE_NONE, 0, WOORT_DIVIDE, 2, jit);
        _run_case("chain", &_body_chain, &_check_fold, WOORT_CALLEE_NONE, 0, WOORT_DIVIDE, 2, jit);
        _run_case("mov_chain", &_body_mov_chain, &_check_mov_chain, WOORT_CALLEE_NONE, 0, WOORT_SECOND, 2, jit);
        _run_case("call_result", &_body_call_result, &_check_call_result, WOORT_CALLEE_INT, 0, WOORT_FIVE, 2, jit);
        _run_case("reads_dst", &_body_reads_dst, &_check_reads_dst, WOORT_CALLEE_NONE, 0, WOORT_B_MOD_A, 2, jit);
        _run_case("multi_use", &_body_multi_use, &_check_multi_use, WOORT_CALLEE_NONE, 0, WOORT_TWICE_DIVIDE, 2, jit);
        _run_case("dst_written", &_body_dst_written, &_check_dst_written, WOORT_CALLEE_NONE, 0, WOORT_DIVIDE, 2, jit);
        _run_case("call_between", &_body_call_between, &_check_call_between, WOORT_CALLEE_VOID, 0, WOORT_DIVIDE, 2, jit);
        _run_case("cas", &_body_cas, &_check_cas, WOORT_CALLEE_NONE, 1, WOORT_NINE, 2, jit);
        _run_case("other_block", &_body_other_block, &_check_other_block, WOORT_CALLEE_NONE, 0, WOORT_UNLESS_SMALLER, 3, jit);
        _run_case("far_dst", &_body_far_dst, &_check_far_dst, WOORT_CALLEE_NONE, 0, WOORT_DIVIDE, 2, jit);
        _run_case("window_barrier", &_body_window_barrier, &_check_window_barrier, WOORT_CALLEE_ARG, 0,
            WOORT_ARG_AND_QUOTIENT, 2, jit);
        _run_case("chain_blocked_mid", &_body_chain_blocked_mid, &_check_chain_blocked_mid, WOORT_CALLEE_NONE, 0,
            WOORT_CHAIN_BLOCKED, 2, jit);
        _run_case("multi_mov_fanout", &_body_multi_mov_fanout, &_check_multi_mov_fanout, WOORT_CALLEE_NONE, 0,
            WOORT_TWICE_SUM, 2, jit);
        _run_case("reused_vreg", &_body_reused_vreg, &_check_reused_vreg, WOORT_CALLEE_NONE, 0,
            WOORT_REUSED_VREG, 2, jit);
        _run_case("cross_diamond", &_body_cross_diamond, &_check_cdiv_no_mov, WOORT_CALLEE_NONE, 0,
            WOORT_CROSS_DIAMOND, 3, jit);
        _run_case("cross_multi_producer", &_body_cross_multi_producer, &_check_cross_multi_producer, WOORT_CALLEE_NONE, 0,
            WOORT_CROSS_MULTI_PRODUCER, 3, jit);
        _run_case("cross_chain", &_body_cross_chain, &_check_cdiv_no_mov, WOORT_CALLEE_NONE, 0,
            WOORT_CROSS_CHAIN, 3, jit);
        _run_case("cross_diverge_dead_dst", &_body_cross_diverge_dead_dst, &_check_cdiv_no_mov, WOORT_CALLEE_NONE, 0,
            WOORT_CROSS_CHAIN, 3, jit);
        _run_case("cross_diverge_killed_dst", &_body_cross_diverge_killed_dst, &_check_cross_diverge_killed_dst,
            WOORT_CALLEE_NONE, 0, WOORT_CROSS_DIVERGE_KILLED, 2, jit);
        _run_case("cross_loop_merge", &_body_cross_loop_merge, &_check_cross_loop_merge, WOORT_CALLEE_NONE, 0,
            WOORT_CROSS_LOOP_MERGE, 2, jit);
        _run_case("conflict_user_cross", &_body_conflict_user_cross, &_check_conflict_user_cross, WOORT_CALLEE_NONE, 0,
            WOORT_CONFLICT_USER_CROSS, 2, jit);
        _run_case("cross_diverge_reads_dst", &_body_cross_diverge_reads_dst, &_check_other_block, WOORT_CALLEE_NONE, 0,
            WOORT_CROSS_DIVERGE_READS_DST, 2, jit);
        _run_case("cross_loop_reads_dst", &_body_cross_loop_reads_dst, &_check_other_block, WOORT_CALLEE_NONE, 0,
            WOORT_CROSS_LOOP_READS_DST, 2, jit);
        _run_case("cross_loop_reads_src", &_body_cross_loop_reads_src, &_check_cross_loop_reads_src, WOORT_CALLEE_NONE, 0,
            WOORT_CROSS_LOOP_READS_SRC, 2, jit);
        _run_case("cross_loop_exit_reads_dst", &_body_cross_loop_exit_reads_dst, &_check_cross_loop_exit_reads_dst,
            WOORT_CALLEE_NONE, 0, WOORT_CROSS_LOOP_EXIT_READS_DST, 2, jit);
        _run_case("cross_diverge_window_barrier", &_body_cross_diverge_window_barrier,
            &_check_cross_diverge_window_barrier, WOORT_CALLEE_ARG, 0, WOORT_CROSS_DIVERGE_WINDOW, 2, jit);
        _run_case("cross_call_between", &_body_cross_call_between, &_check_other_block, WOORT_CALLEE_VOID, 0,
            WOORT_CROSS_CHAIN, 3, jit);
        _run_case("cross_const_load_clobber", &_body_cross_const_load_clobber, &_check_cross_const_load_clobber,
            WOORT_CALLEE_NONE, 0, WOORT_CROSS_CONST_LOAD_CLOBBER, 5, jit);
    }

    (void)printf("\n  %d failure(s).\n\n", s_failures);

    woort_shutdown(NULL, NULL);

    if (s_failures == 0)
    {
        (void)printf("test_ir_mov_fold: ALL PASS\n");
        return 0;
    }
    (void)printf("test_ir_mov_fold: %d FAILURES\n", s_failures);
    return 1;
}
