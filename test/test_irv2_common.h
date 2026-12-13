#pragma once

/*
 * IRv2 测试的公共部分：记失败、跑程序、建 IR 的小工具。
 *
 * 每个程序各跑两遍：解释器，以及 JIT（是否真的生成了 JIT 代码由 cenv->m_jit_linked
 * 报告，JIT 默认只在 Release 构建开启）。为此需要 CodeEnv 的完整定义，包含本头的
 * 翻译单元以 WOORT_IMPL 方式包含公共头（同 test_ir_ldidstbox.c）。
 */

#define WOORT_IMPL
#include "woort.h"
#include "woort_ir.h"

#include "woort_irv2.h"

#include "woort_codeenv.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ========== 检查 ========== */

static int s_failures = 0;

/* 可选的跟踪输出（设置环境变量 IRV2_TRACE 后才打印） */
static void _trace(const char* fmt, ...)
{
    if (getenv("IRV2_TRACE") == NULL)
        return;

    va_list ap;
    va_start(ap, fmt);
    (void)fprintf(stderr, "trace: ");
    (void)vfprintf(stderr, fmt, ap);
    (void)fprintf(stderr, "\n");
    va_end(ap);
}

static const char* WOORT_RUN_TAG = ""; /* 当前是哪个用例、哪一遍运行（解释器 / JIT） */
static int s_quiet;                /* 非零时失败只计数、不打印（缩小反例时反复试跑用） */

/* 记一次失败：先写明是哪一遍运行，再写具体检查 */
static void _fail(const char* fmt, ...)
{
    ++s_failures;

    if (s_quiet)
        return;

    va_list ap;
    va_start(ap, fmt);
    (void)printf("FAIL %s: ", WOORT_RUN_TAG);
    (void)vprintf(fmt, ap);
    (void)printf("\n");
    va_end(ap);
}

/* 核对一个整数结果 */
static void _check_int(const char* what, long long got, long long expected)
{
    if (got != expected)
        _fail("%s: got %lld, expected %lld", what, got, expected);
}

/* 用例结束后打印结果：期间没有记过失败才算通过 */
static void _report(const char* tag, int failures_before, int jit_linked)
{
    if (s_failures == failures_before)
        (void)printf("ok %s%s\n", tag, jit_linked ? " [jit linked]" : "");
}

/* ========== 运行 ========== */

/* 往编译器里建程序并设好入口 */
typedef void (*Build)(woort_IRv2Compiler* c);

/* finish 之后往常量池里填原生函数之类的槽 */
typedef void (*Fill)(woort_CodeEnv* cenv);

/* 入口跑完之后（VM 还在）做的额外检查 */
typedef void (*After)(woort_CodeEnv* cenv);

/* finish 之后把 CodeEnv 换成别的：接管传给它的那个，返回要运行的那个（s_refit 设置了才调用） */
typedef woort_CodeEnv* (*Refit)(woort_CodeEnv* cenv);

/* OPTIONAL: 设置之后每个程序 finish 之后都经过它（例如存档再读回来，见 test_irv2.c） */
static Refit s_refit;

/*
 * 建编译器用的调试等级（woort_IRv2_compiler）。这里的用例核对的都是带完整调试信息的 CodeEnv，
 * 所以是 FULL；试别的等级的用例在跑之前改它，跑完改回来（test_irv2.c 的调试等级用例）。
 */
static woort_IRv2DebugLevel s_debug_level = WOORT_IRv2_DEBUG_FULL;

/*
 * 建程序、finish、跑入口。expected 不为 NULL 时入口返回一个向量，
 * 逐个元素与它比较（都是装箱的整数）。返回是否真的生成了 JIT 代码（jit 为假时恒为假）。
 */
WOORT_NODISCARD static int _run_program(
    int jit,
    Build build,
    /* OPTIONAL */ Fill fill,
    /* OPTIONAL */ After after,
    /* OPTIONAL */ const long long* expected,
    int count)
{
    woort_IRv2Compiler* const c = woort_IRv2_compiler(s_debug_level);
    woort_CodeEnv* cenv = NULL;
    woort_VMRuntime* vm = NULL;
    int jit_linked = 0;

    if (c == NULL)
        _fail("compiler: out of memory");

    build(c);

    if (!woort_IRv2_finish(c, &cenv))
    {
        _fail("finish failed");
    }
    else
    {
        if (s_refit != NULL)
            cenv = s_refit(cenv);

        if (fill != NULL)
            fill(cenv);

        (void)woort_VMRuntime_create(&vm);
        (void)woort_VMRuntime_swap(vm);

        woort_StackValue sv;
        (void)woort_push_reserve(2, &sv); /* [0] 返回值 [1] 元素 */

        _trace("built, running (jit=%d)", jit);
        const woort_VmCallStatus status = woort_bootup(sv, cenv, jit != 0);
        if (status != WOORT_VM_CALL_STATUS_NORMAL)
        {
            _fail("bootup status %d", (int)status);
        }
        else
        {
            jit_linked = jit && cenv->m_jit_linked;

            if (expected != NULL)
            {
                if (woort_unbox_type(sv) != WOORT_BOX_VALUE_TYPE_VEC)
                    _fail("return value is not a vector (type %d)", (int)woort_unbox_type(sv));
                else
                {
                    const size_t length = woort_vec_len(sv);
                    if (length != (size_t)count)
                        _fail("vector length %u, expected %d", (unsigned)length, count);

                    for (int k = 0; (size_t)k < length && k < count; ++k)
                    {
                        if (!woort_vec_get(sv + 1, sv, (size_t)k))
                            _fail("woort_vec_get(%d) failed", k);
                        else if (woort_unbox_type(sv + 1) != WOORT_BOX_VALUE_TYPE_INT)
                            _fail("element %d is not a boxed int (type %d)", k, (int)woort_unbox_type(sv + 1));
                        else
                        {
                            char what[32];
                            (void)snprintf(what, sizeof(what), "element %d", k);
                            _check_int(what, (long long)woort_unbox_int(sv + 1), expected[k]);
                        }
                    }
                }
            }

            if (after != NULL)
                after(cenv);
        }

        woort_pop(2);
        (void)woort_VMRuntime_swap(NULL);
    }

    if (cenv != NULL)
        woort_CodeEnv_drop(cenv);
    if (vm != NULL)
        woort_VMRuntime_destroy(vm);
    if (c != NULL)
        woort_IRv2_close(c);

    return jit_linked;
}

/* 同一个程序跑解释器与 JIT 两遍；期间没有记过失败才算通过 */
static void _run_both(
    const char* tag,
    Build build,
    /* OPTIONAL */ Fill fill,
    /* OPTIONAL */ After after,
    /* OPTIONAL */ const long long* expected,
    int count)
{
    const int failures_before = s_failures;
    int jit_linked = 0;

    for (int jit = 0; jit < 2; ++jit)
    {
        char run_tag[64];
        (void)snprintf(run_tag, sizeof(run_tag), "%s(%s)", tag, jit ? "jit" : "interpreter");
        WOORT_RUN_TAG = run_tag;

        jit_linked = _run_program(jit, build, fill, after, expected, count) || jit_linked;
    }

    _report(tag, failures_before, jit_linked);
}

/* panic：记下原因与消息后中止 */
static int s_panic_reason;
static char s_panic_message[256];

WOORT_NODISCARD static woort_PanicHandler_Action _catch_panic(
    woort_VMRuntime* vm,
    const char* funcname,
    const char* location,
    int line,
    int reason,
    const char* message)
{
    (void)vm;
    (void)funcname;
    (void)location;
    (void)line;
    s_panic_reason = reason;
    (void)snprintf(s_panic_message, sizeof(s_panic_message), "%s", message != NULL ? message : "");
    return WOORT_PANIC_HANDLER_ACTION_ABORT;
}

/*
 * 跑一个应该 panic 的程序（只在解释器下）：状态是 ABORTED，原因与 reason 相符。
 */
static void _expect_panic(const char* tag, Build build, int reason)
{
    woort_IRv2Compiler* const c = woort_IRv2_compiler(s_debug_level);
    woort_CodeEnv* cenv = NULL;
    woort_VMRuntime* vm = NULL;

    WOORT_RUN_TAG = tag;
    const int failures_before = s_failures;

    bool finished = false;
    if (c != NULL)
    {
        build(c);
        finished = woort_IRv2_finish(c, &cenv);
    }

    if (!finished)
    {
        _fail("finish failed");
    }
    else
    {
        (void)woort_VMRuntime_create(&vm);
        (void)woort_VMRuntime_swap(vm);

        const woort_PanicHandlerFunction previous = woort_set_panic_callback(&_catch_panic);
        s_panic_reason = -1;
        s_panic_message[0] = '\0';

        const woort_VmCallStatus status = woort_bootup(WOORT_IGNORE, cenv, false);

        (void)woort_set_panic_callback(previous);

        if (status != WOORT_VM_CALL_STATUS_ABORTED)
            _fail("status %d, expected ABORTED", (int)status);
        else if (s_panic_reason != reason)
            _fail("panic reason 0x%x \"%s\", expected 0x%x",
                (unsigned)s_panic_reason, s_panic_message, (unsigned)reason);

        (void)woort_VMRuntime_swap(NULL);
    }

    if (cenv != NULL)
        woort_CodeEnv_drop(cenv);
    if (vm != NULL)
        woort_VMRuntime_destroy(vm);
    if (c != NULL)
        woort_IRv2_close(c);

    _report(tag, failures_before, 0);
}

/*
 * 从 C 这边带一个 INT 实参调用导出的函数，返回它的 INT 结果。
 * 被调函数的实参 i 在槽 sv + i 上（sv 是 push_reserve 给出的下标，函数值放在它后面的一格，
 * 调用结束后那一格收返回值）。
 */
WOORT_NODISCARD static long long _call_exported_int(woort_CodeEnv* cenv, const char* name, woort_Int argument)
{
    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv); /* [0] 实参 [1] 函数，之后是返回值 */

    long long result = -1;
    if (!woort_load_extern_const(sv + 1, cenv, name))
        _fail("extern constant \"%s\" not found", name);
    else
    {
        woort_set_int(sv, argument);
        const woort_VmCallStatus status = woort_invoke(sv + 1, sv + 1);
        if (status != WOORT_VM_CALL_STATUS_NORMAL)
            _fail("invoke(%s) status %d", name, (int)status);
        else
            result = (long long)woort_int(sv + 1);
    }

    woort_pop(2);
    return result;
}

/* ========== 建 IR 的小工具 ========== */

static const woort_IRv2Type WOORT_ONE_INT[1] = { WOORT_IRv2_TYPE_INT };
static const woort_IRv2Type WOORT_TWO_INTS[2] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT };
static const woort_IRv2Type WOORT_ONE_REAL[1] = { WOORT_IRv2_TYPE_REAL };

/* 可取地址的返回类型：直接调用 woort_IRv2_function() 时，返回类型经指针给出 */
static const woort_IRv2Type WOORT_TYPE_INT = WOORT_IRv2_TYPE_INT;
static const woort_IRv2Type WOORT_TYPE_REAL = WOORT_IRv2_TYPE_REAL;
static const woort_IRv2Type WOORT_TYPE_VEC = WOORT_IRv2_TYPE_VEC;
static const woort_IRv2Type WOORT_TYPE_DYN = WOORT_IRv2_TYPE_DYN;
static const woort_IRv2Type WOORT_TYPE_BOOL = WOORT_IRv2_TYPE_BOOL;
static const woort_IRv2Type WOORT_TYPE_STRING = WOORT_IRv2_TYPE_STRING;

/* 公共接口在内存不足时返回 NULL：记一次失败，调用方照常往下走 */
#define _NOT_NULL(pointer)                                                       \
    do {                                                                        \
        if (pointer == NULL)                                                    \
            _fail("%s: out of memory", #pointer);                               \
    } while (0)

WOORT_NODISCARD static woort_IRv2Value* _int(woort_IRv2Compiler* c, woort_Int value)
{
    return (woort_IRv2Value*)woort_IRv2_const_int(c, value);
}

WOORT_NODISCARD static woort_IRv2Value* _real(woort_IRv2Compiler* c, woort_Real value)
{
    return (woort_IRv2Value*)woort_IRv2_const_real(c, value);
}

WOORT_NODISCARD static woort_IRv2Value* _bool(woort_IRv2Compiler* c, bool value)
{
    return (woort_IRv2Value*)woort_IRv2_const_bool(c, value);
}

WOORT_NODISCARD static woort_IRv2Value* _nil(woort_IRv2Compiler* c)
{
    return (woort_IRv2Value*)woort_IRv2_const_nil(c);
}

WOORT_NODISCARD static woort_IRv2Value* _string(woort_IRv2Compiler* c, const char* text)
{
    return (woort_IRv2Value*)woort_IRv2_const_string(c, text, strlen(text));
}

/* 参数类型与返回类型自己定的函数（不是变参，没有捕获） */
WOORT_NODISCARD static woort_IRv2Function* _function(
    woort_IRv2Compiler* c,
    /* OPTIONAL */ const char* name,
    /* OPTIONAL */ const woort_IRv2Type* params,
    uint32_t param_count,
    woort_IRv2Type result,
    woort_IRv2Block** entry)
{
    /* 公共接口的返回类型经指针给出：NULL 表示不返回值 */
    woort_IRv2Function* const f = woort_IRv2_function(c, name, params, param_count, false,
        NULL, 0, &result, entry);
    _NOT_NULL(f);
    return f;
}

/* 同上，但不返回值 */
WOORT_NODISCARD static woort_IRv2Function* _function_void(
    woort_IRv2Compiler* c,
    /* OPTIONAL */ const char* name,
    /* OPTIONAL */ const woort_IRv2Type* params,
    uint32_t param_count,
    woort_IRv2Block** entry)
{
    woort_IRv2Function* const f = woort_IRv2_function(c, name, params, param_count, false,
        NULL, 0, NULL, entry);
    _NOT_NULL(f);
    return f;
}

/* 两个 INT 参数、一个 INT 结果的函数 */
WOORT_NODISCARD static woort_IRv2Function* _binary(
    woort_IRv2Compiler* c,
    const char* name,
    woort_IRv2Value* (*body)(woort_IRv2Block*, const woort_IRv2Value*, const woort_IRv2Value*))
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, name, WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &entry);
    if (f != NULL)
        (void)woort_IRv2_ret(entry, body(entry, woort_IRv2_param(f, 0), woort_IRv2_param(f, 1)));
    return f;
}

/* 一个 INT 参数、一个 INT 结果的函数 */
WOORT_NODISCARD static woort_IRv2Function* _unary(
    woort_IRv2Compiler* c,
    const char* name,
    woort_IRv2Value* (*body)(woort_IRv2Block*, const woort_IRv2Value*))
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, name, WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &entry);
    if (f != NULL)
        (void)woort_IRv2_ret(entry, body(entry, woort_IRv2_param(f, 0)));
    return f;
}

/* 没有参数、返回 VEC 的入口函数；entry 收到它的入口块 */
WOORT_NODISCARD static woort_IRv2Function* _entry(woort_IRv2Compiler* c, woort_IRv2Block** entry)
{
    woort_IRv2Function* const f = _function(c, "main", NULL, 0, WOORT_IRv2_TYPE_VEC, entry);
    if (f != NULL)
        (void)woort_IRv2_set_entry(c, f);
    return f;
}

/* 函数里不带参数的块 / 带一个 INT 参数的块 */
WOORT_NODISCARD static woort_IRv2Block* _block(woort_IRv2Function* f)
{
    woort_IRv2Block* const b = woort_IRv2_block(f, NULL, 0, NULL);
    _NOT_NULL(b);
    return b;
}

WOORT_NODISCARD static woort_IRv2Block* _int_block(woort_IRv2Function* f)
{
    woort_IRv2Block* const b = woort_IRv2_block(f, WOORT_ONE_INT, 1, NULL);
    _NOT_NULL(b);
    return b;
}

/* INT 变量；写变量；读变量 */
WOORT_NODISCARD static woort_IRv2Variable* _variable(woort_IRv2Function* f, /* OPTIONAL */ const char* name)
{
    woort_IRv2Variable* const v = woort_IRv2_variable(f, WOORT_IRv2_TYPE_INT, name);
    _NOT_NULL(v);
    return v;
}

static void _store(woort_IRv2Block* b, const woort_IRv2Variable* v, const woort_IRv2Value* value)
{
    if (!woort_IRv2_store_var(b, v, value))
        _fail("store_var: out of memory");
}

WOORT_NODISCARD static const woort_IRv2Value* _load(woort_IRv2Block* b, const woort_IRv2Variable* v)
{
    const woort_IRv2Value* const value = woort_IRv2_load_var(b, v);
    _NOT_NULL(value);
    return value;
}

/* 转成 INT（REAL 截断，BOOL 当整数；NIL 转不成 INT，判是不是 nil 用 cmp） */
WOORT_NODISCARD static woort_IRv2Value* _to_int(woort_IRv2Block* b, const woort_IRv2Value* value)
{
    return woort_IRv2_cast(b, value, WOORT_IRv2_TYPE_INT);
}

/* i < limit */
WOORT_NODISCARD static woort_IRv2Value* _less(woort_IRv2Block* b, const woort_IRv2Value* i, const woort_IRv2Value* limit)
{
    return woort_IRv2_cmp(b, WOORT_IRv2_PRED_LT, i, limit);
}

/*
 * 有返回值的调用。公共接口返回 bool，结果经出参给出；这里把结果作为值返回，
 * 内存不足时为 NULL。不返回值的调用直接用公共接口，出参传 NULL。
 */
WOORT_NODISCARD static woort_IRv2Value* _call(
    woort_IRv2Block* b, const woort_IRv2Function* f, const woort_IRv2Value* const* args, uint32_t count)
{
    woort_IRv2Value* result = NULL;
    return woort_IRv2_call(b, f, args, count, &result) ? result : NULL;
}

WOORT_NODISCARD static woort_IRv2Value* _call_value(
    woort_IRv2Block* b,
    const woort_IRv2Value* callee,
    woort_IRv2Type result_type,
    const woort_IRv2Value* const* args,
    uint32_t count)
{
    woort_IRv2Value* result = NULL;
    return woort_IRv2_call_value(b, callee, &result_type, args, count, &result) ? result : NULL;
}

WOORT_NODISCARD static woort_IRv2Value* _call_native(
    woort_IRv2Block* b, const woort_IRv2Native* f, const woort_IRv2Value* const* args, uint32_t count)
{
    woort_IRv2Value* result = NULL;
    return woort_IRv2_call_native(b, f, args, count, &result) ? result : NULL;
}

/* 不返回值的调用：出参传 NULL，内存不足记一次失败 */
static void _call_none(woort_IRv2Block* b, const woort_IRv2Function* f, const woort_IRv2Value* const* args, uint32_t count)
{
    if (!woort_IRv2_call(b, f, args, count, NULL))
        _fail("call: out of memory");
}

static void _call1_none(woort_IRv2Block* b, const woort_IRv2Function* f, const woort_IRv2Value* a)
{
    _call_none(b, f, &a, 1);
}

WOORT_NODISCARD static woort_IRv2Value* _call1(woort_IRv2Block* b, const woort_IRv2Function* f, const woort_IRv2Value* a)
{
    return _call(b, f, &a, 1);
}

WOORT_NODISCARD static woort_IRv2Value* _call2(
    woort_IRv2Block* b, const woort_IRv2Function* f, const woort_IRv2Value* a, const woort_IRv2Value* c)
{
    const woort_IRv2Value* args[2] = { a, c };
    return _call(b, f, args, 2);
}

WOORT_NODISCARD static woort_IRv2Value* _add2(woort_IRv2Block* b, const woort_IRv2Value* a, const woort_IRv2Value* c)
{
    return woort_IRv2_add(b, a, c);
}

WOORT_NODISCARD static woort_IRv2Value* _sub2(woort_IRv2Block* b, const woort_IRv2Value* a, const woort_IRv2Value* c)
{
    return woort_IRv2_sub(b, a, c);
}

WOORT_NODISCARD static woort_IRv2Value* _mul2(woort_IRv2Block* b, const woort_IRv2Value* a, const woort_IRv2Value* c)
{
    return woort_IRv2_mul(b, a, c);
}

WOORT_NODISCARD static woort_IRv2Value* _neg1(woort_IRv2Block* b, const woort_IRv2Value* a)
{
    return woort_IRv2_neg(b, a);
}

WOORT_NODISCARD static woort_IRv2Value* _double1(woort_IRv2Block* b, const woort_IRv2Value* a)
{
    return woort_IRv2_add(b, a, a);
}
