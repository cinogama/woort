/*
 * test_super_opcode.c
 *
 * SUPER 超级指令族：WOORT_OPCODE_SUPER 主指令 + C8 中的超指令编码。
 * 覆盖 23 条超指令（VECLEN/MAPLEN/STRLEN、LDEX*LEN、VECEMPTY/MAPEMPTY、LDEX*EMPTY、LDIDSTEX*、BIT*）
 * 在解释器与 JIT 下的执行结果，并核对反汇编输出。
 *
 * 长度与判空的五条与位运算的七条由 LIR 的发射器直接发射。LDEX 族与 LDIDSTEX 族是 LIR 的超指令合并
 * （--woort-optimize-super-instruction）从两条指令合成的，所以目标函数里写的是合并前的形状：
 * VECLEN 一类指令读一个只被它读的 LOAD（常量或静态槽），算术读一个只被它读的 LDIDSTRUCT。
 * 每个用例在插槽打开与关掉两种设置下各跑一遍：打开时反汇编里是对应的超指令，关掉时是合并前的
 * 两条指令，两种设置下结果相同。
 * LDEX 族用静态存储槽（vec / map）与常量槽（string）覆盖 C32 的两条来源，静态槽在读它之后被换成
 * 另一个向量时读取不能挪过去，不合并；LDIDSTEX 族的字段下标取
 * 257 / 513 / 769，让 N10 的高两位落在 M2 上。LDIDSTEX 族还看六种形状：读完字段紧跟着算术；
 * 中间先写累加器再把字段运算到累加器上（中间写的是右操作数的槽，照常合并，字段在右边也行）；
 * 结构体所在的寄存器在读字段之后被改写（读取不能挪过它，这一处不合并，其后紧跟着的那次读取照常合并）；
 * 读字段之后先把字段写成右操作数（直接写，或经另一个寄存器里的同一个对象写）或者先调用一个写这个字段的
 * 函数，再做算术（读取不能挪过写字段与调用，不合并，结果是改动之前的字段值参与运算）。
 * BIT* 每个用例在参数下标小（近，S8）与大（远，S16，落在 AB16 与 EX 字上）两种操作数放置下各跑一遍，
 * 移位量的 63 / 64 / -1 与负数操作数覆盖低位取模与逻辑/算术右移的差别。
 */
#define WOORT_IMPL
#include "woort.h"
#include "woort_ir.h"

#include "woort_codeenv.h"
#include "woort_disassembly.h"
#include "woort_ir_compiler.h"
#include "woort_ir_function.h"
#include "woort_irv2_pass.h"
#include "woort_setting.h"
#include "woort_vm.h"

#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int s_failures = 0;

WOORT_NODISCARD static int _fail(const char* tag, const char* fmt, ...)
{
    ++s_failures;

    va_list ap;
    va_start(ap, fmt);
    (void)printf("FAIL %s: ", tag);
    (void)vprintf(fmt, ap);
    (void)printf("\n");
    va_end(ap);
    return 0;
}

/* ========== 反汇编输出捕获 ========== */

static char s_dis_text[1024];
static size_t s_dis_len;

WOORT_NODISCARD static int _dis_callback(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(
        s_dis_text + s_dis_len, sizeof(s_dis_text) - s_dis_len, fmt, ap);
    va_end(ap);
    if (n > 0)
    {
        if ((size_t)n >= sizeof(s_dis_text) - s_dis_len)
            s_dis_len = sizeof(s_dis_text) - 1;
        else
            s_dis_len += (size_t)n;
    }
    return n;
}

/* 把一个函数的字节码反汇编进 s_dis_text */
static void _disassemble_function(const woort_Bytecode* begin, size_t words)
{
    s_dis_len = 0;
    s_dis_text[0] = '\0';

    const woort_Bytecode* p = begin;
    const woort_Bytecode* const end = begin + words;
    while (p < end)
        p = _woort_disassembly(p, &_dis_callback);
}

/* 反汇编文本里有几行的指令名以 prefix 开头（LDIDSTEXADDI 不算在 ADDI 里） */
WOORT_NODISCARD static size_t _count_lines(const char* prefix)
{
    const size_t n = strlen(prefix);
    size_t count = 0;

    for (const char* line = s_dis_text; *line != '\0';)
    {
        const char* const end = strchr(line, '\n');
        if ((end != NULL ? end - line : (ptrdiff_t)strlen(line)) >= (ptrdiff_t)n &&
            strncmp(line, prefix, n) == 0)
        {
            ++count;
        }

        line = end != NULL ? end + 1 : line + strlen(line);
    }

    return count;
}

/* 反汇编里该有的指令在、不该有的不在 */
static void _check_disassembly(const char* tag, const char* wanted, const char* unwanted)
{
    if (_count_lines(wanted) == 0)
        (void)_fail(tag, "disassembly has no %s line:\n%s", wanted, s_dis_text);
    if (_count_lines(unwanted) != 0)
        (void)_fail(tag, "disassembly has an unexpected %s line:\n%s", unwanted, s_dis_text);
}

/* 算术指令的条数：指令名是 root 的，加上复合形式 C<root> 的（CADDI 算一条 ADDI） */
WOORT_NODISCARD static size_t _count_arith_lines(const char* root)
{
    char compound[16];
    (void)snprintf(compound, sizeof(compound), "C%s", root);
    return _count_lines(root) + _count_lines(compound);
}

/* 反汇编里的条数与期望不符时记一次失败 */
static void _check_count(const char* tag, const char* what, size_t got, size_t expected)
{
    if (got != expected)
        (void)_fail(tag, "disassembly has %u %s line(s), expected %u:\n%s",
            (unsigned)got, what, (unsigned)expected, s_dis_text);
}

/* ========== 运行 ========== */

typedef struct ExpectValue
{
    bool m_is_real;
    woort_Int m_int;
    woort_Real m_real;

} ExpectValue;

static void _run_and_check(
    woort_CodeEnv* cenv,
    woort_IRConstantIndex c_entry,
    const ExpectValue* expected,
    const char* tag,
    const char* phase)
{
    woort_VMRuntime* vm = NULL;
    if (!woort_VMRuntime_create(&vm))
    {
        (void)_fail(tag, "%s: cannot create vm", phase);
        return;
    }
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv); /* [0] 入口闭包 [1] 返回值 */
    woort_CodeEnv_load_const(sv, cenv, c_entry);

    const woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    if (status != WOORT_VM_CALL_STATUS_NORMAL)
    {
        (void)_fail(tag, "%s: invoke status %d", phase, (int)status);
    }
    else if (expected->m_is_real)
    {
        const woort_Real got = woort_real(sv + 1);
        if (got != expected->m_real)
        {
            (void)_fail(tag, "%s: got %g, expected %g",
                phase, (double)got, (double)expected->m_real);
        }
    }
    else
    {
        const woort_Int got = woort_int(sv + 1);
        if (got != expected->m_int)
        {
            (void)_fail(tag, "%s: got %lld, expected %lld",
                phase, (long long)got, (long long)expected->m_int);
        }
    }

    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);
}

/* 解释器与 JIT 各跑一遍，返回 JIT 是否真的链接了 */
WOORT_NODISCARD static int _run_interpreter_and_jit(
    woort_CodeEnv* cenv,
    woort_IRConstantIndex c_entry,
    const ExpectValue* expected,
    const char* tag)
{
    _run_and_check(cenv, c_entry, expected, tag, "interpreter");

    woort_CodeEnv_jit(cenv);
    const int jit_linked = cenv->m_jit_linked;
    _run_and_check(cenv, c_entry, expected, tag, "jit");

    return jit_linked;
}

/* 设置超指令合并插槽 */
static void _set_super_slot(bool enabled)
{
    _woort_setting_set_optimize_passes(enabled
        ? WOORT_IRV2_PASS_ALL
        : WOORT_IRV2_PASS_ALL & ~WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_SUPER_INSTRUCTION));
}

static void _report(const char* tag, int failures_before, int jit_linked)
{
    if (s_failures == failures_before)
        (void)printf("ok %s%s\n", tag, jit_linked ? " [jit linked]" : " [jit not linked]");
}

/* ========== 长度与判空 ========== */

typedef enum SuperInputKind
{
    SUPER_INPUT_VEC,
    SUPER_INPUT_MAP,
    SUPER_INPUT_STR,

} SuperInputKind;

/* 容器从哪儿来：寄存器（不合并）、静态槽或常量槽（合并成 LDEX*）；
   静态槽在读它之后被换成另一个容器时读取挪不过去，也不合并 */
typedef enum SuperSourceKind
{
    SUPER_SOURCE_REGISTER,
    SUPER_SOURCE_STATIC,
    SUPER_SOURCE_CONST,
    SUPER_SOURCE_STATIC_REWRITTEN,

} SuperSourceKind;

typedef struct SuperCase
{
    const char* m_tag;
    SuperInputKind m_input;
    SuperSourceKind m_source;
    size_t m_count;
    bool m_empty;
    woort_Int m_expected;

} SuperCase;

/* 超指令的名字：fused 为真时是读 G 的 LDEX* 变体 */
WOORT_NODISCARD static const char* _len_name(SuperInputKind input, bool empty, bool fused)
{
    switch (input)
    {
    case SUPER_INPUT_VEC:
        return empty ? (fused ? "LDEXVECEMPTY" : "VECEMPTY")
                     : (fused ? "LDEXVECLEN" : "VECLEN");

    case SUPER_INPUT_MAP:
        return empty ? (fused ? "LDEXMAPEMPTY" : "MAPEMPTY")
                     : (fused ? "LDEXMAPLEN" : "MAPLEN");

    default:
        assert(!empty);
        return fused ? "LDEXSTRLEN" : "STRLEN";
    }
}

/* 发射长度或判空指令，由容器种类选 */
WOORT_NODISCARD static bool _emit_len(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* src,
    SuperInputKind input,
    bool empty)
{
    switch (input)
    {
    case SUPER_INPUT_VEC:
        return empty ? woort_IR_VECEMPTY(f, dst, src) : woort_IR_VECLEN(f, dst, src);

    case SUPER_INPUT_MAP:
        return empty ? woort_IR_MAPEMPTY(f, dst, src) : woort_IR_MAPLEN(f, dst, src);

    default:
        assert(!empty);
        return woort_IR_STRLEN(f, dst, src);
    }
}

/* 按容器种类把容器构造出来：向量与映射用 IR 构造，字符串直接取常量 */
WOORT_NODISCARD static /* OPTIONAL */ const woort_IRValue* _emit_container(
    woort_IRFunction* f,
    SuperInputKind input,
    size_t count,
    woort_IRConstantIndex c_box_item,
    woort_IRConstantIndex c_map_key,
    woort_IRConstantIndex c_map_val,
    woort_IRConstantIndex c_str)
{
    if (input == SUPER_INPUT_STR)
        return woort_IRFunction_fetch_const(f, c_str);

    woort_IRValue* const result = woort_IRFunction_new_vreg(f);
    if (result == NULL)
        return NULL;

    switch (input)
    {
    case SUPER_INPUT_VEC:
        for (size_t i = 0; i < count; ++i)
            (void)woort_IR_PUSHCHK(f, woort_IRFunction_fetch_const(f, c_box_item));
        (void)woort_IR_MKVEC(f, result, (uint32_t)count);
        break;

    case SUPER_INPUT_MAP:
        for (size_t i = 0; i < count; ++i)
        {
            /* 测试最多两对，用两个不同的装箱整数作键，避免重复键被合并 */
            const woort_IRConstantIndex c_key = i == 0 ? c_map_key : c_box_item;
            (void)woort_IR_PUSHCHK(f, woort_IRFunction_fetch_const(f, c_key));
            (void)woort_IR_PUSHCHK(f, woort_IRFunction_fetch_const(f, c_map_val));
        }
        (void)woort_IR_MKMAP(f, result, (uint32_t)count);
        break;

    default:
        assert(false);
        break;
    }
    return result;
}

static void _run_len_case(const SuperCase* tc)
{
    for (int enabled = 1; enabled >= 0; --enabled)
    {
        const int failures_before = s_failures;
        char tag[64];
        (void)snprintf(tag, sizeof(tag), "%s [slot %s]", tc->m_tag, enabled ? "on" : "off");
        _set_super_slot(enabled != 0);

        woort_IRCompiler* const irc = woort_IRCompiler_create();
        if (irc == NULL)
        {
            (void)_fail(tag, "IRCompiler_create failed");
            return;
        }

        const woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);
        const woort_IRConstantIndex c_fn = woort_IRCompiler_add_constant(irc);
        const woort_IRConstantIndex c_dummy0 = woort_IRCompiler_add_constant(irc);
        const woort_IRConstantIndex c_dummy1 = woort_IRCompiler_add_constant(irc);
        const woort_IRConstantIndex c_box_item = woort_IRCompiler_add_constant(irc);
        const woort_IRConstantIndex c_map_key = woort_IRCompiler_add_constant(irc);
        const woort_IRConstantIndex c_map_val = woort_IRCompiler_add_constant(irc);
        const woort_IRConstantIndex c_str = woort_IRCompiler_add_constant(irc);
        const woort_IRStaticIndex s_slot = woort_IRCompiler_add_static(irc);

        /* 目标函数：2 个参数（SB+3 为容器、SB+4 为结果槽） */
        woort_IRFunction* f_target = NULL;
        if (!woort_IRCompiler_add_function(irc, 2, 0, &f_target))
        {
            (void)_fail(tag, "add_function(target) failed");
            woort_IRCompiler_close(irc);
            return;
        }
        {
            woort_IRValue* const dst = woort_IRFunction_get_argument(f_target, 1);
            const woort_IRValue* src = NULL;

            if (tc->m_source == SUPER_SOURCE_STATIC ||
                tc->m_source == SUPER_SOURCE_STATIC_REWRITTEN)
            {
                /* 静态槽里的容器先进一个只被长度指令读的寄存器 */
                woort_IRValue* const loaded = woort_IRFunction_new_vreg(f_target);
                if (loaded == NULL || !woort_IR_LOAD(f_target, loaded, s_slot))
                {
                    (void)_fail(tag, "emit LOAD failed");
                    woort_IRCompiler_close(irc);
                    return;
                }

                src = loaded;
            }
            else if (tc->m_source == SUPER_SOURCE_CONST)
            {
                src = woort_IRFunction_fetch_const(f_target, c_str);
            }
            else
            {
                src = woort_IRFunction_get_argument(f_target, 0);
            }

            if (tc->m_source == SUPER_SOURCE_STATIC_REWRITTEN)
            {
                /* 长度指令之前静态槽换成另一个向量：读取不能挪过写这个槽的指令，不合并 */
                const woort_IRValue* const other = _emit_container(f_target, SUPER_INPUT_VEC, 1,
                    c_box_item, c_map_key, c_map_val, c_str);
                if (other == NULL || !woort_IR_STORE(f_target, s_slot, other))
                {
                    (void)_fail(tag, "emit STORE failed");
                    woort_IRCompiler_close(irc);
                    return;
                }
            }

            if (!_emit_len(f_target, dst, src, tc->m_input, tc->m_empty) ||
                !woort_IR_ret(f_target, dst))
            {
                (void)_fail(tag, "emit target failed");
                woort_IRCompiler_close(irc);
                return;
            }
        }

        /* 入口函数：构造参数（读 G 的用例把容器写进静态槽）后调用目标函数 */
        woort_IRFunction* f_main = NULL;
        if (!woort_IRCompiler_add_function(irc, 0, 0, &f_main))
        {
            (void)_fail(tag, "add_function(main) failed");
            woort_IRCompiler_close(irc);
            return;
        }
        {
            const woort_IRValue* const container = _emit_container(
                f_main, tc->m_input, tc->m_count, c_box_item, c_map_key, c_map_val, c_str);
            if (container == NULL)
            {
                (void)_fail(tag, "emit container failed");
                woort_IRCompiler_close(irc);
                return;
            }

            /* 后压栈的是第 0 个实参 */
            bool ok = true;
            if (tc->m_source == SUPER_SOURCE_STATIC ||
                tc->m_source == SUPER_SOURCE_STATIC_REWRITTEN)
            {
                ok = woort_IR_STORE(f_main, s_slot, container) &&
                    woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_dummy0)) &&
                    woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_dummy1));
            }
            else if (tc->m_source == SUPER_SOURCE_REGISTER)
            {
                ok = woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_dummy1)) &&
                    woort_IR_PUSHCHK(f_main, container);
            }
            else
            {
                /* 常量槽由目标函数直接读，入口只放两个占位的实参 */
                ok = woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_dummy0)) &&
                    woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_dummy1));
            }

            woort_IRValue* const result = ok ? woort_IRFunction_new_vreg(f_main) : NULL;
            if (result == NULL || !woort_IR_CALLNWO(f_main, c_fn, 2, result) ||
                !woort_IR_ret(f_main, result))
            {
                (void)_fail(tag, "emit main failed");
                woort_IRCompiler_close(irc);
                return;
            }
        }

        woort_CodeEnv* cenv = NULL;
        if (!woort_IRCompiler_finish(irc, &cenv))
        {
            (void)_fail(tag, "IRCompiler_finish failed");
            woort_IRCompiler_close(irc);
            return;
        }

        const woort_Bytecode* target_addr = NULL;
        const woort_Bytecode* main_addr = NULL;
        (void)woort_CodeEnv_query_function(cenv, f_target, &target_addr);
        (void)woort_CodeEnv_query_function(cenv, f_main, &main_addr);

        static const char WOORT_UTF8_TEXT[] = {
            'a', (char)0xC3, (char)0xA9, (char)0xE4, (char)0xB8, (char)0xAD
        };

        bool locked = woort_GC_sync_marking_lock();
        {
            woort_CodeEnv_set_const_script_closure(cenv, c_entry, main_addr);
            woort_CodeEnv_set_const_script_function(cenv, c_fn, target_addr);
            woort_CodeEnv_set_const_int(cenv, c_dummy0, 0);
            woort_CodeEnv_set_const_int(cenv, c_dummy1, 1);
            woort_CodeEnv_set_const_box_int(cenv, c_box_item, 7);
            woort_CodeEnv_set_const_box_int(cenv, c_map_key, 1);
            woort_CodeEnv_set_const_box_int(cenv, c_map_val, 2);
            woort_CodeEnv_set_const_buffer(cenv, c_str, WOORT_UTF8_TEXT, sizeof(WOORT_UTF8_TEXT));
        }
        if (locked)
            woort_GC_sync_marking_unlock();

        /* 读静态槽与常量槽的用例在插槽打开时合并成 LDEX*，其余情形都是不读 G 的那条 */
        const bool fused = enabled != 0 &&
            (tc->m_source == SUPER_SOURCE_STATIC || tc->m_source == SUPER_SOURCE_CONST);
        const char* const plain = _len_name(tc->m_input, tc->m_empty, false);
        const char* const lex = _len_name(tc->m_input, tc->m_empty, true);

        _disassemble_function(target_addr, f_target->m_code_length);
        _check_disassembly(tag, fused ? lex : plain, fused ? plain : lex);

        const ExpectValue expected = { false, tc->m_expected, 0 };
        const int jit_linked = _run_interpreter_and_jit(cenv, c_entry, &expected, tag);

        _report(tag, failures_before, jit_linked);

        woort_CodeEnv_drop(cenv);
        woort_IRCompiler_close(irc);
    }
}

/* ========== LDIDSTEX 族：结构体索引并计算 ========== */

/* 结构体的字段数；只有用例指定的字段是测试值，其余都是填充值 7 */
#define LDIDSTEX_FIELD_COUNT 771

/* 加、减、乘 */
typedef enum LdidstexOp
{
    LDIDSTEX_OP_ADD,
    LDIDSTEX_OP_SUB,
    LDIDSTEX_OP_MUL,

} LdidstexOp;

/* 合并前的形状 */
typedef enum LdidstexShape
{
    LDIDSTEX_SHAPE_PLAIN,      /* 读字段，紧跟着算术 */
    LDIDSTEX_SHAPE_ACC,        /* 读完字段先写累加器（r op r），再把字段运算到累加器上：中间写的是右操作数的槽，照常合并 */
    LDIDSTEX_SHAPE_REWRITTEN,  /* 结构体放在寄存器里，读完字段后换成另一个结构体：读取不能挪过它，这一处不合并 */

    /* 读完字段先把这个字段写成右操作数（直接写，或经另一个寄存器里的同一个对象写）或者先调用一个写它的函数，
       再做算术：读取不能挪过去，不合并，结果是改动之前的字段值参与运算 */
    LDIDSTEX_SHAPE_STORE,
    LDIDSTEX_SHAPE_ALIAS_STORE,
    LDIDSTEX_SHAPE_CALL,

} LdidstexShape;

/* 一个用例：结构体里只有 m_field_index 这个字段是测试值，其余都是填充值 7；改写形状里的第二个结构体全是填充值 */
typedef struct LdidstexCase
{
    const char* m_tag;
    LdidstexShape m_shape;
    LdidstexOp m_op;
    bool m_is_real;
    size_t m_field_index;
    woort_Int m_field_int;
    woort_Int m_rhs_int;
    woort_Int m_expected_int;
    woort_Real m_field_real;
    woort_Real m_rhs_real;
    woort_Real m_expected_real;

} LdidstexCase;

/* 指令的名字：fused 为真时是合成后的 LDIDSTEX*，否则是合并前那条算术指令 */
WOORT_NODISCARD static const char* _ldidstex_name(LdidstexOp op, bool is_real, bool fused)
{
    switch (op)
    {
    case LDIDSTEX_OP_ADD:
        return is_real ? (fused ? "LDIDSTEXADDR" : "ADDR") : (fused ? "LDIDSTEXADDI" : "ADDI");

    case LDIDSTEX_OP_SUB:
        return is_real ? (fused ? "LDIDSTEXSUBR" : "SUBR") : (fused ? "LDIDSTEXSUBI" : "SUBI");

    default:
        return is_real ? (fused ? "LDIDSTEXMULR" : "MULR") : (fused ? "LDIDSTEXMULI" : "MULI");
    }
}

WOORT_NODISCARD static bool _emit_arith(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b,
    LdidstexOp op,
    bool is_real)
{
    switch (op)
    {
    case LDIDSTEX_OP_ADD:
        return is_real ? woort_IR_ADDR(f, dst, a, b) : woort_IR_ADDI(f, dst, a, b);

    case LDIDSTEX_OP_SUB:
        return is_real ? woort_IR_SUBR(f, dst, a, b) : woort_IR_SUBI(f, dst, a, b);

    default:
        return is_real ? woort_IR_MULR(f, dst, a, b) : woort_IR_MULI(f, dst, a, b);
    }
}

static void _run_ldidstex_case(const LdidstexCase* tc)
{
    for (int enabled = 1; enabled >= 0; --enabled)
    {
        const int failures_before = s_failures;
        char tag[64];
        (void)snprintf(tag, sizeof(tag), "%s [slot %s]", tc->m_tag, enabled ? "on" : "off");
        _set_super_slot(enabled != 0);

        woort_IRCompiler* const irc = woort_IRCompiler_create();
        if (irc == NULL)
        {
            (void)_fail(tag, "IRCompiler_create failed");
            return;
        }

        const woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);
        const woort_IRConstantIndex c_fn = woort_IRCompiler_add_constant(irc);
        const woort_IRConstantIndex c_struct = woort_IRCompiler_add_constant(irc);
        const woort_IRConstantIndex c_struct2 = woort_IRCompiler_add_constant(irc);
        const woort_IRConstantIndex c_field = woort_IRCompiler_add_constant(irc);
        const woort_IRConstantIndex c_fill = woort_IRCompiler_add_constant(irc);
        const woort_IRConstantIndex c_rhs = woort_IRCompiler_add_constant(irc);
        const woort_IRConstantIndex c_set = woort_IRCompiler_add_constant(irc);

        /* 写这个字段的函数（调用形状用）：f_set(st, v) 把 st.n 写成 v */
        woort_IRFunction* f_set = NULL;
        if (!woort_IRCompiler_add_function(irc, 2, 0, &f_set))
        {
            (void)_fail(tag, "add_function(set) failed");
            woort_IRCompiler_close(irc);
            return;
        }
        if (!woort_IR_STIDSTRUCT(f_set, woort_IRFunction_get_argument(f_set, 0),
                (uint32_t)tc->m_field_index, woort_IRFunction_get_argument(f_set, 1)) ||
            !woort_IR_ret_void(f_set))
        {
            (void)_fail(tag, "emit set failed");
            woort_IRCompiler_close(irc);
            return;
        }

        /* 目标函数：3 个参数（SB+3 结构体、SB+4 右操作数、SB+5 改写形状用的第二个结构体） */
        woort_IRFunction* f_target = NULL;
        if (!woort_IRCompiler_add_function(irc, 3, 0, &f_target))
        {
            (void)_fail(tag, "add_function(target) failed");
            woort_IRCompiler_close(irc);
            return;
        }
        {
            /* 合并前的形状 */
            const uint32_t index = (uint32_t)tc->m_field_index;
            const woort_IRValue* const st = woort_IRFunction_get_argument(f_target, 0);
            const woort_IRValue* const rhs = woort_IRFunction_get_argument(f_target, 1);
            const woort_IRValue* const st2 = woort_IRFunction_get_argument(f_target, 2);
            woort_IRValue* const box = woort_IRFunction_new_vreg(f_target);
            woort_IRValue* const old_field = woort_IRFunction_new_vreg(f_target);
            woort_IRValue* const new_field = woort_IRFunction_new_vreg(f_target);
            woort_IRValue* const result = woort_IRFunction_new_vreg(f_target);

            bool ok = box != NULL && old_field != NULL && new_field != NULL && result != NULL;
            switch (tc->m_shape)
            {
            case LDIDSTEX_SHAPE_PLAIN:
                /* old_field = st.n；result = old_field (op) rhs */
                ok = ok &&
                    woort_IR_LDIDSTRUCT(f_target, old_field, st, index) &&
                    _emit_arith(f_target, result, old_field, rhs, tc->m_op, tc->m_is_real);
                break;

            case LDIDSTEX_SHAPE_ACC:
                /* old_field = st.n；result = rhs (op) rhs；result = result (op) old_field（字段在右边） */
                ok = ok &&
                    woort_IR_LDIDSTRUCT(f_target, old_field, st, index) &&
                    _emit_arith(f_target, result, rhs, rhs, tc->m_op, tc->m_is_real) &&
                    _emit_arith(f_target, result, result, old_field, tc->m_op, tc->m_is_real);
                break;

            case LDIDSTEX_SHAPE_STORE:
                /* old_field = st.n；st.n = rhs；result = old_field (op) rhs；st.n 改回原值 */
                ok = ok &&
                    woort_IR_LDIDSTRUCT(f_target, old_field, st, index) &&
                    woort_IR_STIDSTRUCT(f_target, st, index, rhs) &&
                    _emit_arith(f_target, result, old_field, rhs, tc->m_op, tc->m_is_real) &&
                    woort_IR_STIDSTRUCT(f_target, st, index, woort_IRFunction_fetch_const(f_target, c_field));
                break;

            case LDIDSTEX_SHAPE_ALIAS_STORE:
                /* old_field = st.n；st2.n = rhs（入口给 st 与 st2 的是同一个对象）；result = old_field (op) rhs；
                   st.n 改回原值 */
                ok = ok &&
                    woort_IR_LDIDSTRUCT(f_target, old_field, st, index) &&
                    woort_IR_STIDSTRUCT(f_target, st2, index, rhs) &&
                    _emit_arith(f_target, result, old_field, rhs, tc->m_op, tc->m_is_real) &&
                    woort_IR_STIDSTRUCT(f_target, st, index, woort_IRFunction_fetch_const(f_target, c_field));
                break;

            case LDIDSTEX_SHAPE_CALL:
                /* old_field = st.n；f_set(st, rhs)；result = old_field (op) rhs；st.n 改回原值（后压栈的是第 0 个实参） */
                ok = ok &&
                    woort_IR_LDIDSTRUCT(f_target, old_field, st, index) &&
                    woort_IR_PUSHCHK(f_target, rhs) &&
                    woort_IR_PUSHCHK(f_target, st) &&
                    woort_IR_CALLNWO(f_target, c_set, 2, NULL) &&
                    _emit_arith(f_target, result, old_field, rhs, tc->m_op, tc->m_is_real) &&
                    woort_IR_STIDSTRUCT(f_target, st, index, woort_IRFunction_fetch_const(f_target, c_field));
                break;

            default:
                /* box = st；old_field = box.n；box = st2；new_field = box.n；
                   result = old_field (op) rhs；result = result (op) new_field。
                   box 之后还有人读，改写 box 的那条 MOV 留得下来 */
                ok = ok &&
                    woort_IR_MOV(f_target, box, st) &&
                    woort_IR_LDIDSTRUCT(f_target, old_field, box, index) &&
                    woort_IR_MOV(f_target, box, st2) &&
                    woort_IR_LDIDSTRUCT(f_target, new_field, box, index) &&
                    _emit_arith(f_target, result, old_field, rhs, tc->m_op, tc->m_is_real) &&
                    _emit_arith(f_target, result, result, new_field, tc->m_op, tc->m_is_real);
                break;
            }

            if (!ok || !woort_IR_ret(f_target, result))
            {
                (void)_fail(tag, "emit target failed");
                woort_IRCompiler_close(irc);
                return;
            }
        }

        /* 入口函数：依次压入第二个结构体、右操作数、结构体后调用目标函数（别名形状里两个结构体是同一个对象） */
        woort_IRFunction* f_main = NULL;
        if (!woort_IRCompiler_add_function(irc, 0, 0, &f_main))
        {
            (void)_fail(tag, "add_function(main) failed");
            woort_IRCompiler_close(irc);
            return;
        }
        {
            const woort_IRConstantIndex c_second =
                tc->m_shape == LDIDSTEX_SHAPE_ALIAS_STORE ? c_struct : c_struct2;
            woort_IRValue* const result = woort_IRFunction_new_vreg(f_main);
            if (result == NULL ||
                !woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_second)) ||
                !woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_rhs)) ||
                !woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_struct)) ||
                !woort_IR_CALLNWO(f_main, c_fn, 3, result) ||
                !woort_IR_ret(f_main, result))
            {
                (void)_fail(tag, "emit main failed");
                woort_IRCompiler_close(irc);
                return;
            }
        }

        woort_CodeEnv* cenv = NULL;
        if (!woort_IRCompiler_finish(irc, &cenv))
        {
            (void)_fail(tag, "IRCompiler_finish failed");
            woort_IRCompiler_close(irc);
            return;
        }

        const woort_Bytecode* target_addr = NULL;
        const woort_Bytecode* main_addr = NULL;
        const woort_Bytecode* set_addr = NULL;
        (void)woort_CodeEnv_query_function(cenv, f_target, &target_addr);
        (void)woort_CodeEnv_query_function(cenv, f_main, &main_addr);
        (void)woort_CodeEnv_query_function(cenv, f_set, &set_addr);

        /* 第一个结构体里只有用例指定的字段是测试值，其余都是填充值；第二个结构体全是填充值 */
        woort_IRConstantIndex members[LDIDSTEX_FIELD_COUNT];
        woort_IRConstantIndex fillers[LDIDSTEX_FIELD_COUNT];
        for (size_t i = 0; i < LDIDSTEX_FIELD_COUNT; ++i)
        {
            members[i] = i == tc->m_field_index ? c_field : c_fill;
            fillers[i] = c_fill;
        }

        bool locked = woort_GC_sync_marking_lock();
        {
            woort_CodeEnv_set_const_script_closure(cenv, c_entry, main_addr);
            woort_CodeEnv_set_const_script_function(cenv, c_fn, target_addr);
            woort_CodeEnv_set_const_script_function(cenv, c_set, set_addr);
            woort_CodeEnv_set_const_int(cenv, c_fill, 7);
            if (tc->m_is_real)
            {
                woort_CodeEnv_set_const_real(cenv, c_field, tc->m_field_real);
                woort_CodeEnv_set_const_real(cenv, c_rhs, tc->m_rhs_real);
            }
            else
            {
                woort_CodeEnv_set_const_int(cenv, c_field, tc->m_field_int);
                woort_CodeEnv_set_const_int(cenv, c_rhs, tc->m_rhs_int);
            }
            woort_CodeEnv_set_const_struct(cenv, c_struct, members, LDIDSTEX_FIELD_COUNT);
            woort_CodeEnv_set_const_struct(cenv, c_struct2, fillers, LDIDSTEX_FIELD_COUNT);
        }
        if (locked)
            woort_GC_sync_marking_unlock();

        /* 插槽打开时，紧跟着读它的算术把字段读取并进去；关掉时是 LDIDSTRUCT 加一条算术。
           读完字段先写它或者先调用的三种形状，读取挪不过去，打开时也不合并 */
        const bool blocked = tc->m_shape == LDIDSTEX_SHAPE_STORE ||
            tc->m_shape == LDIDSTEX_SHAPE_ALIAS_STORE ||
            tc->m_shape == LDIDSTEX_SHAPE_CALL;
        const char* const merged = _ldidstex_name(tc->m_op, tc->m_is_real, true);
        const char* const arith = _ldidstex_name(tc->m_op, tc->m_is_real, false);

        /* 函数里读取字段的次数：改写形状两次，其余一次 */
        const size_t reads = tc->m_shape == LDIDSTEX_SHAPE_REWRITTEN ? 2 : 1;

        /* 没有并进去的字段读取：关掉时全在；打开时只剩被挡住的——改写形状里栈被改写的那一次，
           写字段与调用形状里的那一次 */
        const size_t read_count = enabled == 0 ? reads : (blocked ? 1 : reads - 1);

        /* 留下的算术：每个没并进去的读取一条，累加器形状再加上不读字段的那一条 */
        const size_t arith_count = read_count + (tc->m_shape == LDIDSTEX_SHAPE_ACC ? 1 : 0);

        /* 写字段与调用留在目标函数里：写字段的两种形状各有「写成右操作数」与「改回原值」两条（结构体在
           常量池里，解释器与 JIT 各跑一遍，算完要改回去，下一遍才从原值开始），调用形状只有改回去的那一条 */
        const bool calls = tc->m_shape == LDIDSTEX_SHAPE_CALL;
        const size_t stores = blocked ? (calls ? 1 : 2) : 0;

        _disassemble_function(target_addr, f_target->m_code_length);
        _check_count(tag, merged, _count_lines(merged), (enabled != 0 && !blocked) ? 1 : 0);
        _check_count(tag, "LDIDSTRUCT", _count_lines("LDIDSTRUCT"), read_count);
        _check_count(tag, arith, _count_arith_lines(arith), arith_count);
        _check_count(tag, "STIDSTRUCT", _count_lines("STIDSTRUCT"), stores);
        _check_count(tag, "CALLNWO", _count_lines("CALLNWO"), calls ? 1 : 0);

        const ExpectValue expected = {
            tc->m_is_real, tc->m_expected_int, tc->m_expected_real
        };
        const int jit_linked = _run_interpreter_and_jit(cenv, c_entry, &expected, tag);

        _report(tag, failures_before, jit_linked);

        woort_CodeEnv_drop(cenv);
        woort_IRCompiler_close(irc);
    }
}

/* ========== 位运算 ========== */

/* 参数个数：远放置的三个操作数取下标 125 / 128 / 129 的参数（SB 相对 128 / 131 / 132，超过 S8） */
#define SUPER_BIT_ARG_COUNT 130

typedef enum SuperBitOp
{
    SUPER_BIT_OR,
    SUPER_BIT_AND,
    SUPER_BIT_XOR,
    SUPER_BIT_NOT,
    SUPER_BIT_SHL,
    SUPER_BIT_SHR,
    SUPER_BIT_ASHR,

} SuperBitOp;

typedef struct SuperBitCase
{
    const char* m_tag;
    SuperBitOp m_op;
    woort_Int m_a;
    woort_Int m_b;
    woort_Int m_expected;

} SuperBitCase;

WOORT_NODISCARD static const char* _bit_name(SuperBitOp op)
{
    switch (op)
    {
    case SUPER_BIT_OR:  return "BITOR";
    case SUPER_BIT_AND: return "BITAND";
    case SUPER_BIT_XOR: return "BITXOR";
    case SUPER_BIT_NOT: return "BITNOT";
    case SUPER_BIT_SHL: return "BITSHL";
    case SUPER_BIT_SHR: return "BITSHR";
    default:            return "BITASHR";
    }
}

WOORT_NODISCARD static bool _emit_bit(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b,
    SuperBitOp op)
{
    switch (op)
    {
    case SUPER_BIT_OR:  return woort_IR_BITOR(f, dst, a, b);
    case SUPER_BIT_AND: return woort_IR_BITAND(f, dst, a, b);
    case SUPER_BIT_XOR: return woort_IR_BITXOR(f, dst, a, b);
    case SUPER_BIT_NOT: return woort_IR_BITNOT(f, dst, a);
    case SUPER_BIT_SHL: return woort_IR_BITSHL(f, dst, a, b);
    case SUPER_BIT_SHR: return woort_IR_BITSHR(f, dst, a, b);
    default:            return woort_IR_BITASHR(f, dst, a, b);
    }
}

static void _run_bit_case(const SuperBitCase* tc, bool far)
{
    const int failures_before = s_failures;
    char tag[96];
    (void)snprintf(tag, sizeof(tag), "%s [%s]", tc->m_tag, far ? "far" : "near");

    const uint32_t index_a = far ? 125 : 0;
    const uint32_t index_b = far ? 128 : 1;
    const uint32_t index_dst = far ? 129 : 2;

    woort_IRCompiler* const irc = woort_IRCompiler_create();
    if (irc == NULL)
    {
        (void)_fail(tag, "IRCompiler_create failed");
        return;
    }

    const woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_fn = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_a = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_b = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_zero = woort_IRCompiler_add_constant(irc);

    /* 目标函数：SUPER_BIT_ARG_COUNT 个参数，三个操作数取其中的下标，结果写回第三个参数的槽 */
    woort_IRFunction* f_target = NULL;
    if (!woort_IRCompiler_add_function(irc, SUPER_BIT_ARG_COUNT, 0, &f_target))
    {
        (void)_fail(tag, "add_function(target) failed");
        woort_IRCompiler_close(irc);
        return;
    }
    {
        const woort_IRValue* const a = woort_IRFunction_get_argument(f_target, index_a);
        const woort_IRValue* const b = woort_IRFunction_get_argument(f_target, index_b);
        woort_IRValue* const dst = woort_IRFunction_get_argument(f_target, index_dst);
        if (a == NULL || b == NULL || dst == NULL ||
            !_emit_bit(f_target, dst, a, b, tc->m_op) ||
            !woort_IR_ret(f_target, dst))
        {
            (void)_fail(tag, "emit target failed");
            woort_IRCompiler_close(irc);
            return;
        }
    }

    /* 入口函数：压入参数（后压的是第 0 个）后调用目标函数 */
    woort_IRFunction* f_main = NULL;
    if (!woort_IRCompiler_add_function(irc, 0, 0, &f_main))
    {
        (void)_fail(tag, "add_function(main) failed");
        woort_IRCompiler_close(irc);
        return;
    }
    {
        bool ok = true;
        for (uint32_t i = SUPER_BIT_ARG_COUNT; ok && i-- > 0;)
        {
            const woort_IRConstantIndex c_arg = i == index_a ? c_a : (i == index_b ? c_b : c_zero);
            ok = woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_arg));
        }

        woort_IRValue* const result = ok ? woort_IRFunction_new_vreg(f_main) : NULL;
        if (result == NULL || !woort_IR_CALLNWO(f_main, c_fn, SUPER_BIT_ARG_COUNT, result) ||
            !woort_IR_ret(f_main, result))
        {
            (void)_fail(tag, "emit main failed");
            woort_IRCompiler_close(irc);
            return;
        }
    }

    woort_CodeEnv* cenv = NULL;
    if (!woort_IRCompiler_finish(irc, &cenv))
    {
        (void)_fail(tag, "IRCompiler_finish failed");
        woort_IRCompiler_close(irc);
        return;
    }

    const woort_Bytecode* target_addr = NULL;
    const woort_Bytecode* main_addr = NULL;
    (void)woort_CodeEnv_query_function(cenv, f_target, &target_addr);
    (void)woort_CodeEnv_query_function(cenv, f_main, &main_addr);

    bool locked = woort_GC_sync_marking_lock();
    {
        woort_CodeEnv_set_const_script_closure(cenv, c_entry, main_addr);
        woort_CodeEnv_set_const_script_function(cenv, c_fn, target_addr);
        woort_CodeEnv_set_const_int(cenv, c_a, tc->m_a);
        woort_CodeEnv_set_const_int(cenv, c_b, tc->m_b);
        woort_CodeEnv_set_const_int(cenv, c_zero, 0);
    }
    if (locked)
        woort_GC_sync_marking_unlock();

    /* 一条位运算指令，三个操作数直接落在 AB16 与 EX 字的 S16 上，不经临时槽 */
    _disassemble_function(target_addr, f_target->m_code_length);
    _check_count(tag, _bit_name(tc->m_op), _count_lines(_bit_name(tc->m_op)), 1);
    _check_count(tag, "temporary moves (MOVLD/MOVST)", _count_lines("MOVLD") + _count_lines("MOVST"), 0);

    char expected_a[32];
    char expected_b[32];
    char expected_dst[32];
    (void)snprintf(expected_a, sizeof(expected_a), "[SB +%u]", 3u + index_a);
    (void)snprintf(expected_b, sizeof(expected_b), "[SB +%u]", 3u + index_b);
    (void)snprintf(expected_dst, sizeof(expected_dst), "[SB +%u]", 3u + index_dst);
    if (strstr(s_dis_text, expected_a) == NULL ||
        (tc->m_op != SUPER_BIT_NOT && strstr(s_dis_text, expected_b) == NULL) ||
        strstr(s_dis_text, expected_dst) == NULL)
    {
        (void)_fail(tag, "disassembly operands are wrong:\n%s", s_dis_text);
    }

    const ExpectValue expected = { false, tc->m_expected, 0 };
    const int jit_linked = _run_interpreter_and_jit(cenv, c_entry, &expected, tag);

    _report(tag, failures_before, jit_linked);

    woort_CodeEnv_drop(cenv);
    woort_IRCompiler_close(irc);
}

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    woort_init(0, NULL);

    (void)printf("\n=== SUPER opcode family ===\n\n");

    /* 读 G 的用例：插槽打开时是 LDEX*，关掉时是 LOAD 加一条普通指令 */
    static const SuperCase WOORT_CASES[] = {
        { "veclen(3)",           SUPER_INPUT_VEC, SUPER_SOURCE_REGISTER, 3, false, 3 },
        { "maplen(2)",           SUPER_INPUT_MAP, SUPER_SOURCE_REGISTER, 2, false, 2 },
        { "strlen(3 chars)",     SUPER_INPUT_STR, SUPER_SOURCE_REGISTER, 0, false, 3 },
        { "ldexveclen(3)",       SUPER_INPUT_VEC, SUPER_SOURCE_STATIC,   3, false, 3 },
        { "ldexmaplen(2)",       SUPER_INPUT_MAP, SUPER_SOURCE_STATIC,   2, false, 2 },
        { "ldexstrlen(3 chars)", SUPER_INPUT_STR, SUPER_SOURCE_CONST,    0, false, 3 },
        { "vecempty(0)=1",       SUPER_INPUT_VEC, SUPER_SOURCE_REGISTER, 0, true,  1 },
        { "vecempty(2)=0",       SUPER_INPUT_VEC, SUPER_SOURCE_REGISTER, 2, true,  0 },
        { "mapempty(0)=1",       SUPER_INPUT_MAP, SUPER_SOURCE_REGISTER, 0, true,  1 },
        { "mapempty(1)=0",       SUPER_INPUT_MAP, SUPER_SOURCE_REGISTER, 1, true,  0 },
        { "ldexvecempty(0)=1",   SUPER_INPUT_VEC, SUPER_SOURCE_STATIC,   0, true,  1 },
        { "ldexvecempty(2)=0",   SUPER_INPUT_VEC, SUPER_SOURCE_STATIC,   2, true,  0 },
        { "ldexmapempty(0)=1",   SUPER_INPUT_MAP, SUPER_SOURCE_STATIC,   0, true,  1 },
        { "ldexmapempty(2)=0",   SUPER_INPUT_MAP, SUPER_SOURCE_STATIC,   2, true,  0 },

        /* 静态槽在读它之后被换成另一个向量：不合并，长度是换之前那个向量的 */
        { "static rewritten veclen(2)", SUPER_INPUT_VEC, SUPER_SOURCE_STATIC_REWRITTEN, 2, false, 2 },
    };

    for (size_t i = 0; i < sizeof(WOORT_CASES) / sizeof(WOORT_CASES[0]); ++i)
        _run_len_case(&WOORT_CASES[i]);

    /* 整数用例的值超过 32 位，运算须按 64 位进行；减法的期望值区分字段与右操作数的顺序 */
    static const LdidstexCase WOORT_LDIDSTEX_CASES[] = {
        { "addi[257]",           LDIDSTEX_SHAPE_PLAIN,     LDIDSTEX_OP_ADD, false, 257, 5000000000LL, 7000000000LL,  12000000000LL, 0.0,  0.0, 0.0  },
        { "subi[513]",           LDIDSTEX_SHAPE_PLAIN,     LDIDSTEX_OP_SUB, false, 513, 5000000000LL, 7000000000LL,  -2000000000LL, 0.0,  0.0, 0.0  },
        { "muli[769]",           LDIDSTEX_SHAPE_PLAIN,     LDIDSTEX_OP_MUL, false, 769, 3000000000LL, 5,            15000000000LL, 0.0,  0.0, 0.0  },
        { "addr[258]",           LDIDSTEX_SHAPE_PLAIN,     LDIDSTEX_OP_ADD, true,  258, 0,            0,            0,             2.5,  0.5, 3.0  },
        { "subr[514]",           LDIDSTEX_SHAPE_PLAIN,     LDIDSTEX_OP_SUB, true,  514, 0,            0,            0,             2.5,  0.5, 2.0  },
        { "mulr[770]",           LDIDSTEX_SHAPE_PLAIN,     LDIDSTEX_OP_MUL, true,  770, 0,            0,            0,             2.5,  0.5, 1.25 },

        /* 累加器形状：result = (r op r) op 字段 */
        { "acc addi[257]",       LDIDSTEX_SHAPE_ACC,       LDIDSTEX_OP_ADD, false, 257, 5000000000LL, 7000000000LL,  19000000000LL, 0.0,  0.0, 0.0  },
        { "acc addr[258]",       LDIDSTEX_SHAPE_ACC,       LDIDSTEX_OP_ADD, true,  258, 0,            0,            0,             2.5,  0.5, 3.5  },

        /* 改写形状：result = (字段 op r) op 7，第二个结构体的字段是填充值 */
        { "rewritten addi[257]", LDIDSTEX_SHAPE_REWRITTEN, LDIDSTEX_OP_ADD, false, 257, 5000000000LL, 7000000000LL,  12000000007LL, 0.0,  0.0, 0.0  },

        /* 读字段之后先把字段写成右操作数（直接写，或经同一个对象的另一个寄存器写）或者先调用写它的函数：
           不合并，result = 字段(改动之前) op r；合并了的话读到的是右操作数 */
        { "store addi[257]",       LDIDSTEX_SHAPE_STORE,       LDIDSTEX_OP_ADD, false, 257, 5000000000LL, 7000000000LL,  12000000000LL, 0.0,  0.0, 0.0  },
        { "alias store subi[513]", LDIDSTEX_SHAPE_ALIAS_STORE, LDIDSTEX_OP_SUB, false, 513, 5000000000LL, 7000000000LL,  -2000000000LL, 0.0,  0.0, 0.0  },
        { "call muli[769]",        LDIDSTEX_SHAPE_CALL,        LDIDSTEX_OP_MUL, false, 769, 3000000000LL, 5,            15000000000LL, 0.0,  0.0, 0.0  },
        { "store addr[258]",       LDIDSTEX_SHAPE_STORE,       LDIDSTEX_OP_ADD, true,  258, 0,            0,            0,             2.5,  0.5, 3.0  },
    };

    for (size_t i = 0; i < sizeof(WOORT_LDIDSTEX_CASES) / sizeof(WOORT_LDIDSTEX_CASES[0]); ++i)
        _run_ldidstex_case(&WOORT_LDIDSTEX_CASES[i]);

    /* 移位量取低 6 位；BITSHR 是逻辑右移（把左操作数当无符号数），BITASHR 是算术右移 */
    static const SuperBitCase WOORT_BIT_CASES[] = {
        { "or(0x0F0F, 0x00F0)",      SUPER_BIT_OR,   0x0F0F,              0x00F0,   0x0FFF },
        { "or(-1, 1)",               SUPER_BIT_OR,   -1,                  1,        -1 },
        { "and(0xFF00FF, 0x0FF00F)", SUPER_BIT_AND,  0xFF00FF,            0x0FF00F, 0x0F000F },
        { "and(-1, max)",            SUPER_BIT_AND,  -1,                  INT64_MAX, INT64_MAX },
        { "xor(0xFF00FF, 0x0FF00F)", SUPER_BIT_XOR,  0xFF00FF,            0x0FF00F, 0xF0F0F0 },
        { "xor(-1, -1)",             SUPER_BIT_XOR,  -1,                  -1,       0 },
        { "not(0)",                  SUPER_BIT_NOT,  0,                   0,        -1 },
        { "not(-1)",                 SUPER_BIT_NOT,  -1,                  0,        0 },
        { "not(0x0F0F0F0F0F0F0F0F)", SUPER_BIT_NOT,  (woort_Int)0x0F0F0F0F0F0F0F0FULL, 0,
                                                     (woort_Int)0xF0F0F0F0F0F0F0F0ULL },
        { "shl(1, 63)",              SUPER_BIT_SHL,  1,                   63,       (woort_Int)0x8000000000000000ULL },
        { "shl(1, 64)",              SUPER_BIT_SHL,  1,                   64,       1 },
        { "shl(1, 65)",              SUPER_BIT_SHL,  1,                   65,       2 },
        { "shl(1, -1)",              SUPER_BIT_SHL,  1,                   -1,       (woort_Int)0x8000000000000000ULL },
        { "shl(-1, 4)",              SUPER_BIT_SHL,  -1,                  4,        -16 },
        { "shr(-1, 60)",             SUPER_BIT_SHR,  -1,                  60,       15 },
        { "shr(min, 63)",            SUPER_BIT_SHR,  INT64_MIN,           63,       1 },
        { "shr(min, 64)",            SUPER_BIT_SHR,  INT64_MIN,           64,       INT64_MIN },
        { "shr(-1, -1)",             SUPER_BIT_SHR,  -1,                  -1,       1 },
        { "shr(0x0F0F, 4)",          SUPER_BIT_SHR,  0x0F0F,              4,        0xF0 },
        { "ashr(-16, 2)",            SUPER_BIT_ASHR, -16,                 2,        -4 },
        { "ashr(min, 63)",           SUPER_BIT_ASHR, INT64_MIN,           63,       -1 },
        { "ashr(-1, 64)",            SUPER_BIT_ASHR, -1,                  64,       -1 },
        { "ashr(min, 1)",            SUPER_BIT_ASHR, INT64_MIN,           1,        (woort_Int)0xC000000000000000ULL },
        { "ashr(0x0F0F, 4)",         SUPER_BIT_ASHR, 0x0F0F,              4,        0xF0 },
    };

    for (size_t i = 0; i < sizeof(WOORT_BIT_CASES) / sizeof(WOORT_BIT_CASES[0]); ++i)
    {
        _run_bit_case(&WOORT_BIT_CASES[i], false);
        _run_bit_case(&WOORT_BIT_CASES[i], true);
    }

    (void)printf("\n  %d failure(s).\n\n", s_failures);

    woort_shutdown();

    if (s_failures == 0)
    {
        (void)printf("test_super_opcode: ALL PASS\n");
        return 0;
    }
    (void)printf("test_super_opcode: %d FAILURES\n", s_failures);
    return 1;
}
