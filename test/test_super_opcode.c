/*
 * test_super_opcode.c
 *
 * SUPER 超级指令族：WOORT_OPCODE_SUPER 主指令 + C8 中的超指令编码。
 * 覆盖 19 条超指令（VECLEN/MAPLEN/STRLEN/STRUCTLEN、LDEX*、VECEMPTY/MAPEMPTY、
 * LDEX*EMPTY、VECADD、LDIDSTEX*）在解释器与 JIT 下的执行结果，并核对反汇编输出。
 *
 * 低层 IR 还没有发射超指令的接口，因此这里的做法是：用 IR 编译出带参数的
 * 目标函数和调用它的入口函数，把目标函数里的 LOAD 占位指令原地改写成超指令，
 * 然后分别走解释器和 JIT 运行。LDEX 族用静态存储槽（vec/map）与常量槽
 * （string/struct）覆盖 C32 的两条来源。LDIDSTEX 族的目标函数有结构体、右操作数、
 * 结果槽三个参数，字段下标取 257 / 513 / 769，让 N10 的高两位落在 M2 上。
 */
#define WOORT_IMPL
#include "woort.h"
#include "woort_ir.h"

#include "woort_codeenv.h"
#include "woort_disassembly.h"
#include "woort_ir_compiler.h"
#include "woort_ir_function.h"
#include "woort_opcode.h"
#include "woort_opcode_builder.h"
#include "woort_opcode_dispatcher.h"
#include "woort_opcode_formal.h"
#include "woort_vm.h"

#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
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

static char s_dis_text[256];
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

/* ========== 超级指令测试用例 ========== */

typedef enum SuperInputKind
{
    SUPER_INPUT_VEC,
    SUPER_INPUT_MAP,
    SUPER_INPUT_STR,
    SUPER_INPUT_STRUCT,

} SuperInputKind;

typedef struct SuperCase
{
    const char* m_tag;
    woort_Opcode_SuperCode_t m_code;
    SuperInputKind m_input;
    size_t m_count;
    int m_ldex;
    int m_vecadd;
    woort_Int m_expected;

} SuperCase;

/* 13 条超指令的构造宏入口 */
WOORT_NODISCARD static woort_Bytecode _make_super1(
    woort_Opcode_SuperCode_t code, int8_t a, int8_t b)
{
    switch (code)
    {
    case WOORT_OPCODE_SUPER_VECLEN:    return _woort_OpCode_SUPER_VECLEN(a, b);
    case WOORT_OPCODE_SUPER_MAPLEN:    return _woort_OpCode_SUPER_MAPLEN(a, b);
    case WOORT_OPCODE_SUPER_STRLEN:    return _woort_OpCode_SUPER_STRLEN(a, b);
    case WOORT_OPCODE_SUPER_STRUCTLEN: return _woort_OpCode_SUPER_STRUCTLEN(a, b);
    case WOORT_OPCODE_SUPER_VECEMPTY:  return _woort_OpCode_SUPER_VECEMPTY(a, b);
    case WOORT_OPCODE_SUPER_MAPEMPTY:  return _woort_OpCode_SUPER_MAPEMPTY(a, b);
    case WOORT_OPCODE_SUPER_VECADD:    return _woort_OpCode_SUPER_VECADD(a, b);
    default:
        assert(false);
        return 0;
    }
}

WOORT_NODISCARD static woort_Bytecode _make_super_ldex(
    woort_Opcode_SuperCode_t code, int16_t ab16)
{
    switch (code)
    {
    case WOORT_OPCODE_SUPER_LDEXVECLEN:
        return _woort_OpCode_SUPER_LDEXVECLEN(ab16);
    case WOORT_OPCODE_SUPER_LDEXMAPLEN:
        return _woort_OpCode_SUPER_LDEXMAPLEN(ab16);
    case WOORT_OPCODE_SUPER_LDEXSTRLEN:
        return _woort_OpCode_SUPER_LDEXSTRLEN(ab16);
    case WOORT_OPCODE_SUPER_LDEXSTRUCTLEN:
        return _woort_OpCode_SUPER_LDEXSTRUCTLEN(ab16);
    case WOORT_OPCODE_SUPER_LDEXVECEMPTY:
        return _woort_OpCode_SUPER_LDEXVECEMPTY(ab16);
    case WOORT_OPCODE_SUPER_LDEXMAPEMPTY:
        return _woort_OpCode_SUPER_LDEXMAPEMPTY(ab16);
    default:
        assert(false);
        return 0;
    }
}

WOORT_NODISCARD static const char* _super_mnemonic(
    woort_Opcode_SuperCode_t code)
{
    switch (code)
    {
    case WOORT_OPCODE_SUPER_VECLEN:        return "VECLEN";
    case WOORT_OPCODE_SUPER_MAPLEN:        return "MAPLEN";
    case WOORT_OPCODE_SUPER_STRLEN:        return "STRLEN";
    case WOORT_OPCODE_SUPER_STRUCTLEN:     return "STRUCTLEN";
    case WOORT_OPCODE_SUPER_LDEXVECLEN:    return "LDEXVECLEN";
    case WOORT_OPCODE_SUPER_LDEXMAPLEN:    return "LDEXMAPLEN";
    case WOORT_OPCODE_SUPER_LDEXSTRLEN:    return "LDEXSTRLEN";
    case WOORT_OPCODE_SUPER_LDEXSTRUCTLEN: return "LDEXSTRUCTLEN";
    case WOORT_OPCODE_SUPER_VECEMPTY:      return "VECEMPTY";
    case WOORT_OPCODE_SUPER_MAPEMPTY:      return "MAPEMPTY";
    case WOORT_OPCODE_SUPER_LDEXVECEMPTY:  return "LDEXVECEMPTY";
    case WOORT_OPCODE_SUPER_LDEXMAPEMPTY:  return "LDEXMAPEMPTY";
    case WOORT_OPCODE_SUPER_VECADD:        return "VECADD";
    case WOORT_OPCODE_SUPER_LDIDSTEXADDI:  return "LDIDSTEXADDI";
    case WOORT_OPCODE_SUPER_LDIDSTEXSUBI:  return "LDIDSTEXSUBI";
    case WOORT_OPCODE_SUPER_LDIDSTEXMULI:  return "LDIDSTEXMULI";
    case WOORT_OPCODE_SUPER_LDIDSTEXADDR:  return "LDIDSTEXADDR";
    case WOORT_OPCODE_SUPER_LDIDSTEXSUBR:  return "LDIDSTEXSUBR";
    case WOORT_OPCODE_SUPER_LDIDSTEXMULR:  return "LDIDSTEXMULR";
    default:
        return "?";
    }
}

/* 在函数字节码里找一条以 cidx 为常量索引的 LOAD（IR 生成的占位指令） */
WOORT_NODISCARD static const woort_Bytecode* _find_marker(
    const woort_Bytecode* begin,
    const woort_Bytecode* end,
    woort_IRConstantIndex cidx)
{
    for (const woort_Bytecode* p = begin; p < end;)
    {
        const woort_Bytecode bc = p[0];
        if ((uint8_t)WOORT_BYTECODE(OP6, bc) == WOORT_OPCODE_LOAD
            && (uint32_t)WOORT_BYTECODE(MAB18, bc) == (uint32_t)cidx)
        {
            return p;
        }
        p = _woort_OpcodeDispatcher_decode(p, NULL, NULL);
    }
    return NULL;
}

/* 按容器种类把容器值压栈后构造出来 */
WOORT_NODISCARD static woort_IRValue* _emit_container(
    woort_IRFunction* f,
    SuperInputKind input,
    size_t count,
    woort_IRConstantIndex c_box_item,
    woort_IRConstantIndex c_raw_item,
    woort_IRConstantIndex c_map_key,
    woort_IRConstantIndex c_map_val,
    woort_IRConstantIndex c_str)
{
    if (input == SUPER_INPUT_STR)
        return (woort_IRValue*)woort_IRFunction_fetch_const(f, c_str);

    woort_IRValue* const result = woort_IRFunction_new_vreg(f);
    assert(result != NULL);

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

    case SUPER_INPUT_STRUCT:
        for (size_t i = 0; i < count; ++i)
            (void)woort_IR_PUSHCHK(f, woort_IRFunction_fetch_const(f, c_raw_item));
        (void)woort_IR_MKSTRUCT(f, result, (uint32_t)count);
        break;

    case SUPER_INPUT_STR:
        assert(false);
        break;
    }
    return result;
}

static void _run_and_check(
    woort_CodeEnv* cenv,
    woort_IRConstantIndex c_entry,
    const SuperCase* tc,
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
    (void)woort_push_reserve(3, &sv); /* [0] 入口闭包 [1] 返回值 [2] 元素 */
    woort_CodeEnv_load_const(sv, cenv, c_entry);

    const woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    if (status != WOORT_VM_CALL_STATUS_NORMAL)
    {
        (void)_fail(tag, "%s: invoke status %d", phase, (int)status);
    }
    else if (tc->m_vecadd)
    {
        if (woort_vec_len(sv + 1) != 1)
        {
            (void)_fail(tag, "%s: vec length %llu, expected 1",
                phase, (unsigned long long)woort_vec_len(sv + 1));
        }
        else if (!woort_vec_get(sv + 2, sv + 1, 0))
        {
            (void)_fail(tag, "%s: vec_get(0) failed", phase);
        }
        else if (woort_unbox_int(sv + 2) != 777)
        {
            (void)_fail(tag, "%s: element %lld, expected 777",
                phase, (long long)woort_unbox_int(sv + 2));
        }
    }
    else
    {
        const woort_Int got = woort_int(sv + 1);
        if (got != tc->m_expected)
        {
            (void)_fail(tag, "%s: got %lld, expected %lld",
                phase, (long long)got, (long long)tc->m_expected);
        }
    }

    woort_pop(3);

    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);
}

static void _run_super_case(const SuperCase* tc)
{
    const char* const tag = tc->m_tag;
    const int failures_before = s_failures;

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
    const woort_IRConstantIndex c_raw_item = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_map_key = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_map_val = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_str = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_struct = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_marker1 = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_marker2 = woort_IRCompiler_add_constant(irc);
    const woort_IRStaticIndex s_slot = woort_IRCompiler_add_static(irc);

    /* 目标函数：2 个参数（SB+3 为容器、SB+4 为结果/元素槽），先放占位 LOAD */
    woort_IRFunction* f_target = NULL;
    if (!woort_IRCompiler_add_function(irc, 2, 0, &f_target))
    {
        (void)_fail(tag, "add_function(target) failed");
        woort_IRCompiler_close(irc);
        return;
    }
    {
        woort_IRValue* const m1 = woort_IRFunction_new_vreg(f_target);
        (void)woort_IR_MOV(f_target, m1, woort_IRFunction_fetch_const(f_target, c_marker1));
        if (tc->m_ldex)
        {
            woort_IRValue* const m2 = woort_IRFunction_new_vreg(f_target);
            (void)woort_IR_MOV(f_target, m2, woort_IRFunction_fetch_const(f_target, c_marker2));
        }

        (void)woort_IR_ret(f_target,
            tc->m_vecadd
                ? woort_IRFunction_get_argument(f_target, 0)
                : woort_IRFunction_get_argument(f_target, 1));
    }

    /* 入口函数：构造参数（必要时写入静态槽）后调用目标函数 */
    woort_IRFunction* f_main = NULL;
    if (!woort_IRCompiler_add_function(irc, 0, 0, &f_main))
    {
        (void)_fail(tag, "add_function(main) failed");
        woort_IRCompiler_close(irc);
        return;
    }
    {
        if (tc->m_ldex)
        {
            if (tc->m_input == SUPER_INPUT_VEC || tc->m_input == SUPER_INPUT_MAP)
            {
                woort_IRValue* const container = _emit_container(
                    f_main, tc->m_input, tc->m_count,
                    c_box_item, c_raw_item, c_map_key, c_map_val, c_str);
                (void)woort_IR_STORE(f_main, s_slot, container);
            }

            (void)woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_dummy1));
            (void)woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_dummy0));
        }
        else
        {
            woort_IRValue* const container = _emit_container(
                f_main, tc->m_input, tc->m_count,
                c_box_item, c_raw_item, c_map_key, c_map_val, c_str);

            const woort_IRConstantIndex c_arg1 = tc->m_vecadd ? c_box_item : c_dummy1;
            (void)woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_arg1));
            (void)woort_IR_PUSHCHK(f_main, container);
        }

        woort_IRValue* const result = woort_IRFunction_new_vreg(f_main);
        (void)woort_IR_CALLNWO(f_main, c_fn, 2, result);
        (void)woort_IR_ret(f_main, result);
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
    const size_t const_count = _woort_vector_size(&cenv->m_const_records);

    static const char WOORT_UTF8_TEXT[] = {
        'a', (char)0xC3, (char)0xA9, (char)0xE4, (char)0xB8, (char)0xAD
    };

    bool locked = woort_GC_sync_marking_lock();
    {
        woort_CodeEnv_set_const_script_closure(cenv, c_entry, main_addr);
        woort_CodeEnv_set_const_script_function(cenv, c_fn, target_addr);
        woort_CodeEnv_set_const_int(cenv, c_dummy0, 0);
        woort_CodeEnv_set_const_int(cenv, c_dummy1, 1);
        woort_CodeEnv_set_const_int(cenv, c_raw_item, 7);
        woort_CodeEnv_set_const_box_int(cenv, c_box_item, tc->m_vecadd ? 777 : 7);
        woort_CodeEnv_set_const_box_int(cenv, c_map_key, 1);
        woort_CodeEnv_set_const_box_int(cenv, c_map_val, 2);
        woort_CodeEnv_set_const_buffer(cenv, c_str, WOORT_UTF8_TEXT, sizeof(WOORT_UTF8_TEXT));

        if (tc->m_ldex && tc->m_input == SUPER_INPUT_STRUCT)
        {
            assert(tc->m_count == 3);
            const woort_IRConstantIndex members[3] = {
                c_raw_item, c_raw_item, c_raw_item
            };
            woort_CodeEnv_set_const_struct(cenv, c_struct, members, 3);
        }
    }
    if (locked)
        woort_GC_sync_marking_unlock();

    /* 原地把占位 LOAD 改写成超指令 */
    const woort_Bytecode* const fn_begin = target_addr;
    const woort_Bytecode* const fn_end = target_addr + f_target->m_code_length;
    const woort_Bytecode* const marker = _find_marker(fn_begin, fn_end, c_marker1);
    int patched = 0;

    if (marker == NULL)
    {
        (void)_fail(tag, "marker LOAD not found");
    }
    else if (tc->m_ldex)
    {
        const woort_Bytecode second = marker[1];
        if ((uint8_t)WOORT_BYTECODE(OP6, second) != WOORT_OPCODE_LOAD
            || (uint32_t)WOORT_BYTECODE(MAB18, second) != (uint32_t)c_marker2)
        {
            (void)_fail(tag, "second marker is not immediately after the first");
        }
        else
        {
            const woort_OpcodeGlobal_t ex =
                tc->m_input == SUPER_INPUT_STR ? (woort_OpcodeGlobal_t)c_str
                : tc->m_input == SUPER_INPUT_STRUCT ? (woort_OpcodeGlobal_t)c_struct
                : (woort_OpcodeGlobal_t)(const_count + s_slot);

            *(woort_Bytecode*)marker = _make_super_ldex(tc->m_code, 4);
            *(woort_Bytecode*)(marker + 1) = ex;
            patched = 1;
        }
    }
    else
    {
        *(woort_Bytecode*)marker = _make_super1(tc->m_code, 3, 4);
        patched = 1;
    }

    if (patched)
    {
        s_dis_len = 0;
        s_dis_text[0] = '\0';
        const woort_Bytecode* next = _woort_disassembly(marker, &_dis_callback);
        const char* const expected_mnemonic = _super_mnemonic(tc->m_code);
        const size_t expected_next = tc->m_ldex ? 2 : 1;

        if (next != marker + expected_next)
        {
            (void)_fail(tag, "disassembly advanced %d words, expected %llu",
                (int)(next - marker), (unsigned long long)expected_next);
        }
        else if (strncmp(s_dis_text, expected_mnemonic, strlen(expected_mnemonic)) != 0)
        {
            (void)_fail(tag, "disassembly \"%s\" does not start with %s",
                s_dis_text, expected_mnemonic);
        }
    }

    /* 解释器 */
    _run_and_check(cenv, c_entry, tc, tag, "interpreter");

    /* JIT */
    woort_CodeEnv_jit(cenv);
    const int jit_linked = cenv->m_jit_linked;
    _run_and_check(cenv, c_entry, tc, tag, "jit");

    if (s_failures == failures_before)
    {
        (void)printf("ok %s%s\n", tag, jit_linked ? " [jit linked]" : " [jit not linked]");
    }

    woort_CodeEnv_drop(cenv);
    woort_IRCompiler_close(irc);
}

/* ========== LDIDSTEX 族：结构体索引并计算 ========== */

/* 结构体的字段数；只有用例指定的字段是测试值，其余都是填充值 7 */
#define LDIDSTEX_FIELD_COUNT 771

typedef struct LdidstexCase
{
    const char* m_tag;
    woort_Opcode_SuperCode_t m_code;
    size_t m_field_index;
    int m_is_real;
    woort_Int m_field_int;
    woort_Int m_rhs_int;
    woort_Int m_expected_int;
    woort_Real m_field_real;
    woort_Real m_rhs_real;
    woort_Real m_expected_real;

} LdidstexCase;

WOORT_NODISCARD static woort_Bytecode _make_super_ldidstex(
    woort_Opcode_SuperCode_t code, uint16_t n10, int8_t rhs8)
{
    switch (code)
    {
    case WOORT_OPCODE_SUPER_LDIDSTEXADDI: return _woort_OpCode_SUPER_LDIDSTEXADDI(n10, rhs8);
    case WOORT_OPCODE_SUPER_LDIDSTEXSUBI: return _woort_OpCode_SUPER_LDIDSTEXSUBI(n10, rhs8);
    case WOORT_OPCODE_SUPER_LDIDSTEXMULI: return _woort_OpCode_SUPER_LDIDSTEXMULI(n10, rhs8);
    case WOORT_OPCODE_SUPER_LDIDSTEXADDR: return _woort_OpCode_SUPER_LDIDSTEXADDR(n10, rhs8);
    case WOORT_OPCODE_SUPER_LDIDSTEXSUBR: return _woort_OpCode_SUPER_LDIDSTEXSUBR(n10, rhs8);
    case WOORT_OPCODE_SUPER_LDIDSTEXMULR: return _woort_OpCode_SUPER_LDIDSTEXMULR(n10, rhs8);
    default:
        assert(false);
        return 0;
    }
}

static void _run_ldidstex(
    woort_CodeEnv* cenv,
    woort_IRConstantIndex c_entry,
    const LdidstexCase* tc,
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
    else if (tc->m_is_real)
    {
        const woort_Real got = woort_real(sv + 1);
        if (got != tc->m_expected_real)
        {
            (void)_fail(tag, "%s: got %g, expected %g",
                phase, (double)got, (double)tc->m_expected_real);
        }
    }
    else
    {
        const woort_Int got = woort_int(sv + 1);
        if (got != tc->m_expected_int)
        {
            (void)_fail(tag, "%s: got %lld, expected %lld",
                phase, (long long)got, (long long)tc->m_expected_int);
        }
    }

    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);
}

static void _run_ldidstex_case(const LdidstexCase* tc)
{
    const char* const tag = tc->m_tag;
    const int failures_before = s_failures;

    woort_IRCompiler* const irc = woort_IRCompiler_create();
    if (irc == NULL)
    {
        (void)_fail(tag, "IRCompiler_create failed");
        return;
    }

    const woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_fn = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_marker1 = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_marker2 = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_struct = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_field = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_fill = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_rhs = woort_IRCompiler_add_constant(irc);
    const woort_IRConstantIndex c_dummy = woort_IRCompiler_add_constant(irc);

    /* 目标函数：3 个参数（SB+3 为结构体、SB+4 为右操作数、SB+5 为结果槽），先放两条占位 LOAD */
    woort_IRFunction* f_target = NULL;
    if (!woort_IRCompiler_add_function(irc, 3, 0, &f_target))
    {
        (void)_fail(tag, "add_function(target) failed");
        woort_IRCompiler_close(irc);
        return;
    }
    {
        woort_IRValue* const m1 = woort_IRFunction_new_vreg(f_target);
        (void)woort_IR_MOV(f_target, m1, woort_IRFunction_fetch_const(f_target, c_marker1));
        woort_IRValue* const m2 = woort_IRFunction_new_vreg(f_target);
        (void)woort_IR_MOV(f_target, m2, woort_IRFunction_fetch_const(f_target, c_marker2));

        (void)woort_IR_ret(f_target, woort_IRFunction_get_argument(f_target, 2));
    }

    /* 入口函数：依次压入结果槽、右操作数、结构体后调用目标函数 */
    woort_IRFunction* f_main = NULL;
    if (!woort_IRCompiler_add_function(irc, 0, 0, &f_main))
    {
        (void)_fail(tag, "add_function(main) failed");
        woort_IRCompiler_close(irc);
        return;
    }
    {
        (void)woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_dummy));
        (void)woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_rhs));
        (void)woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_struct));

        woort_IRValue* const result = woort_IRFunction_new_vreg(f_main);
        (void)woort_IR_CALLNWO(f_main, c_fn, 3, result);
        (void)woort_IR_ret(f_main, result);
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

    woort_IRConstantIndex members[LDIDSTEX_FIELD_COUNT];
    for (size_t i = 0; i < LDIDSTEX_FIELD_COUNT; ++i)
        members[i] = i == tc->m_field_index ? c_field : c_fill;

    bool locked = woort_GC_sync_marking_lock();
    {
        woort_CodeEnv_set_const_script_closure(cenv, c_entry, main_addr);
        woort_CodeEnv_set_const_script_function(cenv, c_fn, target_addr);
        woort_CodeEnv_set_const_int(cenv, c_fill, 7);
        woort_CodeEnv_set_const_int(cenv, c_dummy, 0);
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
    }
    if (locked)
        woort_GC_sync_marking_unlock();

    /* 原地把两条占位 LOAD 改写成两字的超指令：[SB+5] = [SB+3].n (op) [SB+4] */
    const woort_Bytecode* const fn_begin = target_addr;
    const woort_Bytecode* const fn_end = target_addr + f_target->m_code_length;
    const woort_Bytecode* const marker = _find_marker(fn_begin, fn_end, c_marker1);
    int patched = 0;

    if (marker == NULL)
    {
        (void)_fail(tag, "marker LOAD not found");
    }
    else
    {
        const woort_Bytecode second = marker[1];
        if ((uint8_t)WOORT_BYTECODE(OP6, second) != WOORT_OPCODE_LOAD
            || (uint32_t)WOORT_BYTECODE(MAB18, second) != (uint32_t)c_marker2)
        {
            (void)_fail(tag, "second marker is not immediately after the first");
        }
        else
        {
            *(woort_Bytecode*)marker =
                _make_super_ldidstex(tc->m_code, (uint16_t)tc->m_field_index, 4);
            *(woort_Bytecode*)(marker + 1) = ((uint32_t)(uint16_t)3 << 16) | (uint16_t)5;
            patched = 1;
        }
    }

    if (patched)
    {
        s_dis_len = 0;
        s_dis_text[0] = '\0';
        const woort_Bytecode* next = _woort_disassembly(marker, &_dis_callback);
        const char* const expected_mnemonic = _super_mnemonic(tc->m_code);

        if (next != marker + 2)
        {
            (void)_fail(tag, "disassembly advanced %d words, expected 2",
                (int)(next - marker));
        }
        else if (strncmp(s_dis_text, expected_mnemonic, strlen(expected_mnemonic)) != 0)
        {
            (void)_fail(tag, "disassembly \"%s\" does not start with %s",
                s_dis_text, expected_mnemonic);
        }

        /* 解释器 */
        _run_ldidstex(cenv, c_entry, tc, tag, "interpreter");

        /* JIT */
        woort_CodeEnv_jit(cenv);
        const int jit_linked = cenv->m_jit_linked;
        _run_ldidstex(cenv, c_entry, tc, tag, "jit");

        if (s_failures == failures_before)
        {
            (void)printf("ok %s%s\n", tag, jit_linked ? " [jit linked]" : " [jit not linked]");
        }
    }

    woort_CodeEnv_drop(cenv);
    woort_IRCompiler_close(irc);
}

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    woort_init(0, NULL);

    (void)printf("\n=== SUPER opcode family ===\n\n");

    static const SuperCase WOORT_CASES[] = {
        { "veclen(3)",          WOORT_OPCODE_SUPER_VECLEN,        SUPER_INPUT_VEC,    3, 0, 0, 3 },
        { "maplen(2)",          WOORT_OPCODE_SUPER_MAPLEN,        SUPER_INPUT_MAP,    2, 0, 0, 2 },
        { "strlen(3 chars)",    WOORT_OPCODE_SUPER_STRLEN,        SUPER_INPUT_STR,    0, 0, 0, 3 },
        { "structlen(4)",       WOORT_OPCODE_SUPER_STRUCTLEN,     SUPER_INPUT_STRUCT, 4, 0, 0, 4 },
        { "ldexveclen(3)",      WOORT_OPCODE_SUPER_LDEXVECLEN,    SUPER_INPUT_VEC,    3, 1, 0, 3 },
        { "ldexmaplen(2)",      WOORT_OPCODE_SUPER_LDEXMAPLEN,    SUPER_INPUT_MAP,    2, 1, 0, 2 },
        { "ldexstrlen(3 chars)",WOORT_OPCODE_SUPER_LDEXSTRLEN,    SUPER_INPUT_STR,    0, 1, 0, 3 },
        { "ldexstructlen(3)",   WOORT_OPCODE_SUPER_LDEXSTRUCTLEN, SUPER_INPUT_STRUCT, 3, 1, 0, 3 },
        { "vecempty(0)=1",      WOORT_OPCODE_SUPER_VECEMPTY,      SUPER_INPUT_VEC,    0, 0, 0, 1 },
        { "vecempty(2)=0",      WOORT_OPCODE_SUPER_VECEMPTY,      SUPER_INPUT_VEC,    2, 0, 0, 0 },
        { "mapempty(0)=1",      WOORT_OPCODE_SUPER_MAPEMPTY,      SUPER_INPUT_MAP,    0, 0, 0, 1 },
        { "mapempty(1)=0",      WOORT_OPCODE_SUPER_MAPEMPTY,      SUPER_INPUT_MAP,    1, 0, 0, 0 },
        { "ldexvecempty(0)=1",  WOORT_OPCODE_SUPER_LDEXVECEMPTY,  SUPER_INPUT_VEC,    0, 1, 0, 1 },
        { "ldexvecempty(2)=0",  WOORT_OPCODE_SUPER_LDEXVECEMPTY,  SUPER_INPUT_VEC,    2, 1, 0, 0 },
        { "ldexmapempty(0)=1",  WOORT_OPCODE_SUPER_LDEXMAPEMPTY,  SUPER_INPUT_MAP,    0, 1, 0, 1 },
        { "ldexmapempty(2)=0",  WOORT_OPCODE_SUPER_LDEXMAPEMPTY,  SUPER_INPUT_MAP,    2, 1, 0, 0 },
        { "vecadd(777)",        WOORT_OPCODE_SUPER_VECADD,        SUPER_INPUT_VEC,    0, 0, 1, 0 },
    };

    for (size_t i = 0; i < sizeof(WOORT_CASES) / sizeof(WOORT_CASES[0]); ++i)
        _run_super_case(&WOORT_CASES[i]);

    /* 整数用例的值超过 32 位，运算须按 64 位进行；减法的期望值区分字段与右操作数的顺序 */
    static const LdidstexCase WOORT_LDIDSTEX_CASES[] = {
        { "addi[257]", WOORT_OPCODE_SUPER_LDIDSTEXADDI, 257, 0, 5000000000LL, 7000000000LL, 12000000000LL, 0.0, 0.0, 0.0 },
        { "subi[513]", WOORT_OPCODE_SUPER_LDIDSTEXSUBI, 513, 0, 5000000000LL, 7000000000LL, -2000000000LL, 0.0, 0.0, 0.0 },
        { "muli[769]", WOORT_OPCODE_SUPER_LDIDSTEXMULI, 769, 0, 3000000000LL, 5, 15000000000LL, 0.0, 0.0, 0.0 },
        { "addr[258]", WOORT_OPCODE_SUPER_LDIDSTEXADDR, 258, 1, 0, 0, 0, 2.5, 0.5, 3.0 },
        { "subr[514]", WOORT_OPCODE_SUPER_LDIDSTEXSUBR, 514, 1, 0, 0, 0, 2.5, 0.5, 2.0 },
        { "mulr[770]", WOORT_OPCODE_SUPER_LDIDSTEXMULR, 770, 1, 0, 0, 0, 2.5, 0.5, 1.25 },
    };

    for (size_t i = 0; i < sizeof(WOORT_LDIDSTEX_CASES) / sizeof(WOORT_LDIDSTEX_CASES[0]); ++i)
        _run_ldidstex_case(&WOORT_LDIDSTEX_CASES[i]);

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
