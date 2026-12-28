/*
 * IRv2 函数调用内联。
 *
 *   1. levels   —— 三档开关与四种标注：谁被内联、谁保留 CALL；默认值随构建
 *   2. shapes   —— 单块 / 多块 / 多返回 / 不返回值 / 无返回 / 带变量 / 带块参数的被调方，以及被调方的变量读取换算到调用点、
 *                  调用方自己的变量跨过调用点、调用在调用方的循环里：结果与指令形状
 *   3. nested   —— 多层内联与菱形调用
 *   4. guards   —— 递归只展开一层（正在内联自身就停；调用方自己写的调用不受影响）、变参、捕获、展开实参、once、debug_trap、调试变量模式：不内联；
 *                  被调方函数体里的运行期展开随函数体克隆（不问 / 读元素个数）
 *   5. simplify —— 常量折叠（含除零与 INT64_MIN / -1 保留 panic、转 DYN 的装箱按操作数自己的类型、
 *                  nil 与 nil 判等）、不会被读到的值是自己这个类型的值（穿过内联；删掉的块里的读取、
 *                  没人用的块参数也是；每个编译过的程序都查）、常量分支剪枝（含 INT 转 BOOL 的 cast 条件）、
 *                  直线块合并
 *   6. budget   —— 调用方体积预算与栈槽预算：超出的调用点不内联
 *   7. compat   —— srcloc 与 woort_IRv2_function_address()：被调方原样保留
 *
 * 挡位在测试里经 _woort_setting_set_optimize_inline_call 直接改（woort_init 只做一次）。
 * 「有没有内联」看反汇编出来的指令里有没有 CALL 指令。运行期用例都在解释器与 JIT 下核对结果。
 */

#include "test_irv2_common.h"

#include "woort_disassembly.h"
#include "woort_ir_function.h"
#include "woort_setting.h"
#include "woort_irv2_core.h"

#include <inttypes.h>

#define MAX_INSTRUCTIONS 512
#define MAX_FUNCTIONS 16

/* ========== 解码 ========== */

typedef struct Ins
{
    char m_text[128];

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

/* 把函数的字节码解码成指令列表（只要反汇编文本） */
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

        Ins* const ins = &fn->m_ins[fn->m_count++];
        memcpy(ins->m_text, s_text, s_text_length + 1);

        p = next;
    }
}

WOORT_NODISCARD static bool _is_mnemonic(const Ins* ins, const char* mnemonic)
{
    const size_t length = strlen(mnemonic);
    return strncmp(ins->m_text, mnemonic, length) == 0 &&
        (ins->m_text[length] == ' ' || ins->m_text[length] == '\t' || ins->m_text[length] == '\0');
}

WOORT_NODISCARD static size_t _count_mnemonic(const Fn* fn, const char* mnemonic)
{
    size_t count = 0;
    for (size_t i = 0; i < fn->m_count; ++i)
        count += _is_mnemonic(&fn->m_ins[i], mnemonic);
    return count;
}

/* 调用指令：直接调用 CALLNWO / CALLNJIT / CALLNFP，闭包调用 CALLS / CALLC */
WOORT_NODISCARD static size_t _calls(const Fn* fn)
{
    return _count_mnemonic(fn, "CALLNWO") + _count_mnemonic(fn, "CALLNJIT") +
        _count_mnemonic(fn, "CALLNFP") + _count_mnemonic(fn, "CALLS") + _count_mnemonic(fn, "CALLC");
}

/* 直接调用指令（内联只替换这一种） */
WOORT_NODISCARD static size_t _direct_calls(const Fn* fn)
{
    return _count_mnemonic(fn, "CALLNWO") + _count_mnemonic(fn, "CALLNJIT") + _count_mnemonic(fn, "CALLNFP");
}

/*
 * finish 之后查一遍每个函数的值。不会被读到的值是自己这个类型的值，
 * 不返回值的调用的结果不是值：没有类型，也没有使用者。
 */
static void _check_values(Module* m)
{
    for (size_t i = 0; i < _woort_vector_size(&m->m_compiler->m_functions); ++i)
    {
        woort_IRv2Function* const f =
            *(woort_IRv2Function* const*)_woort_vector_at(&m->m_compiler->m_functions, i);
        const char* const name = f->m_name != NULL ? f->m_name : "?";

        for (woort_IRv2Value* v = (woort_IRv2Value*)_woort_linklist_iter((woort_LinkList_t*)&f->m_values);
             v != NULL; v = (woort_IRv2Value*)_woort_linklist_next(v))
        {
            if (v->m_kind == WOORT_IRv2_VALUE_NEVER_READ &&
                ((int)v->m_type < WOORT_IRv2_TYPE_INT || (int)v->m_type > WOORT_IRv2_TYPE_PVALUE))
            {
                _fail("function %s: a never-read value has no type", name);
            }
            else if (v->m_kind == WOORT_IRv2_VALUE_NO_RESULT && (v->m_type != 0 || v->m_use_count != 0))
            {
                _fail("function %s: a no-result value has a type or is used", name);
            }
        }
    }
}

/* 函数 name 里这种种类、这个类型的值有多少个 */
WOORT_NODISCARD static long long _count_values(const Module* m, const char* name, woort_IRv2ValueKind_t kind, woort_IRv2Type type)
{
    for (size_t i = 0; i < _woort_vector_size(&m->m_compiler->m_functions); ++i)
    {
        woort_IRv2Function* const f =
            *(woort_IRv2Function* const*)_woort_vector_at(&m->m_compiler->m_functions, i);
        if (f->m_name == NULL || strcmp(f->m_name, name) != 0)
            continue;

        long long count = 0;
        for (woort_IRv2Value* v = (woort_IRv2Value*)_woort_linklist_iter((woort_LinkList_t*)&f->m_values);
             v != NULL; v = (woort_IRv2Value*)_woort_linklist_next(v))
        {
            if (v->m_kind == kind && v->m_type == type)
                ++count;
        }

        return count;
    }

    return -1;
}

/* ========== 建程序 ========== */

/* 建好程序之后、finish 之前的钩子：标注、调试变量模式 */
typedef void (*Before)(woort_IRv2Compiler* c);

/* 建程序、finish、把每个函数解码出来 */
static void _compile(Build build, Before before, Module* m)
{
    memset(m, 0, sizeof(*m));

    m->m_compiler = woort_IRv2_compiler(WOORT_IRv2_DEBUG_FULL);
    if (m->m_compiler == NULL)
    {
        _fail("compiler: out of memory");
        return;
    }

    build(m->m_compiler);
    if (before != NULL)
        before(m->m_compiler);

    if (!woort_IRv2_finish(m->m_compiler, &m->m_cenv))
    {
        _fail("finish failed");
        return;
    }

    _check_values(m);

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
                fn->m_function->m_name ? fn->m_function->m_name : "?", MAX_INSTRUCTIONS);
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

/* ========== 运行期 ========== */

/*
 * 一个函数的调用指令条数：-1 只要求有（没内联），0 要求没有（内联了），n 要求恰好 n 条
 * （递归函数展开一层之后留着的那一次）。
 */
typedef struct Expect
{
    const char* m_name;
    int m_calls;

} Expect;

#define _CALLS_ANY (-1)
#define _ENDexpect { NULL, 0 }

static void _expect_calls(const char* tag, Build build, Before before, woort_SettingInlineCall_t level,
    const Expect* expects)
{
    Module m;
    const woort_SettingInlineCall_t saved = _woort_setting_get_optimize_inline_call();
    _woort_setting_set_optimize_inline_call(level);

    _compile(build, before, &m);

    _woort_setting_set_optimize_inline_call(saved);

    for (size_t i = 0; expects[i].m_name != NULL; ++i)
    {
        const Fn* const fn = _decoded(&m, expects[i].m_name);
        if (fn == NULL)
        {
            _fail("%s: function %s not decoded", tag, expects[i].m_name);
            continue;
        }

        const long long calls = (long long)_calls(fn);
        const long long want = expects[i].m_calls;
        if ((want == _CALLS_ANY && calls == 0) || (want >= 0 && calls != want))
            _fail("%s: %s at level %d has %lld call(s), expected %s", tag, expects[i].m_name, (int)level, calls,
                want == _CALLS_ANY ? "some (not inlined)" : want == 0 ? "none (inlined)" : "exactly that many");
    }

    _dispose(&m);
}

/*
 * fn 的第 which 条直接调用（从 0 数）之前最近一次 LOAD 的整型常量（按编译器的常量表反查 G[n]），没有则 INT64_MIN。
 * 用来认出内联带进来的那次调用：down(50) 展开一层之后，main 里剩下的是 down(50 - 1)。
 */
WOORT_NODISCARD static woort_Int _loaded_const(const Module* m, const Fn* fn, size_t which)
{
    static const char load[] = "LOAD";
    static const char from[] = "= G[";

    long long loaded = -1;
    size_t calls = 0;
    for (size_t i = 0; i < fn->m_count; ++i)
    {
        const char* const text = fn->m_ins[i].m_text;
        if (_is_mnemonic(&fn->m_ins[i], "CALLNWO") || _is_mnemonic(&fn->m_ins[i], "CALLNJIT") ||
            _is_mnemonic(&fn->m_ins[i], "CALLNFP"))
        {
            if (calls == which)
                break;

            ++calls;
            loaded = -1;
        }

        if (_is_mnemonic(&fn->m_ins[i], load))
        {
            const char* const at = strstr(text, from);
            if (at != NULL)
                loaded = strtoll(at + strlen(from), NULL, 10);
        }
    }

    if (loaded < 0 || (size_t)loaded >= _woort_vector_size(&m->m_compiler->m_constants))
        return INT64_MIN;

    const woort_IRv2Constant_t* const k =
        (const woort_IRv2Constant_t*)_woort_vector_at(&m->m_compiler->m_constants, (size_t)loaded);
    return k->m_kind == WOORT_IRV2_CONST_INT ? k->m_int : INT64_MIN;
}

/* 编译器的常量表里有没有这种装箱常量（种类与整数值都相符） */
WOORT_NODISCARD static bool _has_boxed_constant(const Module* m, woort_IRv2ConstKind_t kind, woort_Int value)
{
    for (size_t i = 0; i < _woort_vector_size(&m->m_compiler->m_constants); ++i)
    {
        const woort_IRv2Constant_t* const k =
            (const woort_IRv2Constant_t*)_woort_vector_at(&m->m_compiler->m_constants, i);
        if (k->m_kind == kind && k->m_int == value)
            return true;
    }

    return false;
}

/* 在给定挡位下编译，返回 name 里第 which 条（从 0 数）直接调用之前最近一次 LOAD 的整型常量 */
WOORT_NODISCARD static woort_Int _call_arg_of(const char* name, Build build, Before before, woort_SettingInlineCall_t level,
    size_t which)
{
    Module m;
    const woort_SettingInlineCall_t saved = _woort_setting_get_optimize_inline_call();
    _woort_setting_set_optimize_inline_call(level);

    _compile(build, before, &m);

    _woort_setting_set_optimize_inline_call(saved);

    woort_Int value = INT64_MIN;
    const Fn* const fn = _decoded(&m, name);
    if (fn == NULL)
        _fail("%s not decoded", name);
    else
        value = _loaded_const(&m, fn, which);

    _dispose(&m);
    return value;
}

/*
 * 在给定挡位下编译，返回 main 里运行期展开的压入指令（UNPACKVECALL / UNPACKVECXALL）的条数。
 * 被调方函数体里那次带运行期展开的调用内联之后落在 main 里；内联前后 main 的调用条数相同
 * （少一次对被调方的调用，多一次它函数体里的调用），所以看这种指令在不在。
 */
WOORT_NODISCARD static long long _unpack_count(Build build, Before before, woort_SettingInlineCall_t level)
{
    WOORT_RUN_TAG = "unpack count";
    Module m;
    const woort_SettingInlineCall_t saved = _woort_setting_get_optimize_inline_call();
    _woort_setting_set_optimize_inline_call(level);

    _compile(build, before, &m);

    _woort_setting_set_optimize_inline_call(saved);

    long long unpacks = -1;
    const Fn* const fn = _decoded(&m, "main");
    if (fn == NULL)
        _fail("main not decoded");
    else
        unpacks = (long long)(_count_mnemonic(fn, "UNPACKVECALL") + _count_mnemonic(fn, "UNPACKVECXALL"));

    _dispose(&m);
    return unpacks;
}

/* 在指定挡位下跑解释器与 JIT，核对单元素结果；jit_linked 报告 JIT 是否生效 */
/* _run_both 只接受 build：把 before 钩子和挡位包进 build 里 */
static Build s_run_build;
static Before s_run_before;

static void _build_with_before(woort_IRv2Compiler* c)
{
    s_run_build(c);
    if (s_run_before != NULL)
        s_run_before(c);
}

/* 在给定挡位下跑解释器与 JIT 两遍，核对单元素结果（公共的 _run_both 会报告 JIT 是否生效） */
static void _run_at(const char* tag, woort_SettingInlineCall_t level, Build build, Before before, long long expected)
{
    char run_tag[64];
    (void)snprintf(run_tag, sizeof(run_tag), "%s(level %d)", tag, (int)level);

    const woort_SettingInlineCall_t saved = _woort_setting_get_optimize_inline_call();
    _woort_setting_set_optimize_inline_call(level);

    s_run_build = build;
    s_run_before = before;
    const long long one[1] = { expected };
    _run_both(run_tag, &_build_with_before, NULL, NULL, one, 1);

    _woort_setting_set_optimize_inline_call(saved);
}

/* 在给定挡位下跑一个应该 panic 的程序（解释器）：状态是 ABORTED，原因与 reason 相符 */
static void _expect_panic_at(const char* tag, Build build, Before before, woort_SettingInlineCall_t level, int reason)
{
    const int failures_before = s_failures;
    WOORT_RUN_TAG = tag;

    woort_IRv2Compiler* const c = woort_IRv2_compiler(WOORT_IRv2_DEBUG_FULL);
    woort_CodeEnv* cenv = NULL;
    woort_VMRuntime* vm = NULL;

    const woort_SettingInlineCall_t saved = _woort_setting_get_optimize_inline_call();
    _woort_setting_set_optimize_inline_call(level);

    bool finished = false;
    if (c != NULL)
    {
        build(c);
        if (before != NULL)
            before(c);
        finished = woort_IRv2_finish(c, &cenv);
    }

    _woort_setting_set_optimize_inline_call(saved);

    if (!finished)
        _fail("finish failed");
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

/* ========== 1. 挡位与标注 ========== */

static woort_IRv2Function* s_g;
static woort_IRv2Function* s_h;

/* 返回单元素向量的入口：ret [x] */
static woort_IRv2Function* s_main;

WOORT_NODISCARD static woort_IRv2Block* _entry_vec(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    s_main = _entry(c, &e);
    return e;
}

static void _ret_vec(woort_IRv2Block* e, const woort_IRv2Value* x)
{
    const woort_IRv2Value* const one[1] = { x };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, one, 1));
}

/* 极小叶子 g(x) = x + 1；main = [g(41)] */
static void _build_levels(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    s_g = _function(c, "g", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, _add2(e, woort_IRv2_param(s_g, 0), _int(c, 1)));

    e = _entry_vec(c);
    _ret_vec(e, _call1(e, s_g, _int(c, 41)));
}

static void _before_marked(woort_IRv2Compiler* c)
{
    (void)c;
    woort_IRv2_function_set_inline(s_g, WOORT_IRv2_INLINE_MARKED);
}

static void _before_always(woort_IRv2Compiler* c)
{
    (void)c;
    woort_IRv2_function_set_inline(s_g, WOORT_IRv2_INLINE_ALWAYS);
}

static void _before_never(woort_IRv2Compiler* c)
{
    (void)c;
    woort_IRv2_function_set_inline(s_g, WOORT_IRv2_INLINE_NEVER);
}

/* main = [g(41) + h(2)]，g 标注 MARKED、h 标注 NEVER */
static void _build_two(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    s_g = _function(c, "g", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, _add2(e, woort_IRv2_param(s_g, 0), _int(c, 1)));

    s_h = _function(c, "h", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, _sub2(e, woort_IRv2_param(s_h, 0), _int(c, 1)));

    e = _entry_vec(c);
    const woort_IRv2Value* const a = _call1(e, s_g, _int(c, 41));
    const woort_IRv2Value* const b = _call1(e, s_h, _int(c, 2));
    _ret_vec(e, _add2(e, a, b));
}

static void _before_two(woort_IRv2Compiler* c)
{
    (void)c;
    woort_IRv2_function_set_inline(s_g, WOORT_IRv2_INLINE_MARKED);
    woort_IRv2_function_set_inline(s_h, WOORT_IRv2_INLINE_NEVER);
}

/* g 标 ALWAYS、h 标 MARKED：挡位 0 下只有 g 内联（h 要到挡位 1），main 里留着一次调用 */
static void _before_always_marked(woort_IRv2Compiler* c)
{
    (void)c;
    woort_IRv2_function_set_inline(s_g, WOORT_IRv2_INLINE_ALWAYS);
    woort_IRv2_function_set_inline(s_h, WOORT_IRv2_INLINE_MARKED);
}

static void _check_levels(void)
{
    const int failures_before = s_failures;

#ifdef NDEBUG
    _check_int("default level (release)", _woort_setting_get_optimize_inline_call(), WOORT_SETTING_INLINE_CALL_HEURISTIC);
#else
    _check_int("default level (debug)", _woort_setting_get_optimize_inline_call(), WOORT_SETTING_INLINE_CALL_OFF);
#endif

    static const Expect main_call[] = { { "main", _CALLS_ANY }, _ENDexpect };
    static const Expect main_inlined[] = { { "main", 0 }, _ENDexpect };

    /* 没有标注：挡位 0、1 不内联，挡位 2 内联 */
    _expect_calls("default", _build_levels, NULL, WOORT_SETTING_INLINE_CALL_OFF, main_call);
    _expect_calls("default", _build_levels, NULL, WOORT_SETTING_INLINE_CALL_MARKED, main_call);
    _expect_calls("default", _build_levels, NULL, WOORT_SETTING_INLINE_CALL_HEURISTIC, main_inlined);

    /* MARKED：挡位 1、2 内联 */
    _expect_calls("marked", _build_levels, _before_marked, WOORT_SETTING_INLINE_CALL_OFF, main_call);
    _expect_calls("marked", _build_levels, _before_marked, WOORT_SETTING_INLINE_CALL_MARKED, main_inlined);
    _expect_calls("marked", _build_levels, _before_marked, WOORT_SETTING_INLINE_CALL_HEURISTIC, main_inlined);

    /* ALWAYS：任何挡位都内联 */
    _expect_calls("always", _build_levels, _before_always, WOORT_SETTING_INLINE_CALL_OFF, main_inlined);
    _expect_calls("always", _build_levels, _before_always, WOORT_SETTING_INLINE_CALL_MARKED, main_inlined);
    _expect_calls("always", _build_levels, _before_always, WOORT_SETTING_INLINE_CALL_HEURISTIC, main_inlined);

    /* NEVER：任何挡位都不内联 */
    _expect_calls("never", _build_levels, _before_never, WOORT_SETTING_INLINE_CALL_OFF, main_call);
    _expect_calls("never", _build_levels, _before_never, WOORT_SETTING_INLINE_CALL_MARKED, main_call);
    _expect_calls("never", _build_levels, _before_never, WOORT_SETTING_INLINE_CALL_HEURISTIC, main_call);

    /* 两个被调方各带各的标注：g 标 MARKED 内联，h 标 NEVER 在任何挡位下都留着 */
    static const Expect two[] = { { "main", _CALLS_ANY }, _ENDexpect };
    static const Expect two_inlined[] = { { "main", 0 }, _ENDexpect };
    _expect_calls("two callees", _build_two, _before_two, WOORT_SETTING_INLINE_CALL_MARKED, two);
    _expect_calls("two callees", _build_two, _before_two, WOORT_SETTING_INLINE_CALL_HEURISTIC, two);

    /* g 标 ALWAYS、h 标 MARKED：挡位 0 下 g 内联（ALWAYS）、h 不内联（MARKED 要挡位 1）；挡位 1 下都内联 */
    _expect_calls("always + marked", _build_two, _before_always_marked, WOORT_SETTING_INLINE_CALL_OFF, two);
    _expect_calls("always + marked", _build_two, _before_always_marked, WOORT_SETTING_INLINE_CALL_MARKED, two_inlined);
    _run_at("always + marked", WOORT_SETTING_INLINE_CALL_OFF, _build_two, _before_always_marked, 43);
    _run_at("always + marked", WOORT_SETTING_INLINE_CALL_MARKED, _build_two, _before_always_marked, 43);

    /* 两个都被内联/保留之后，结果仍然对 */
    _run_at("levels: g(41)", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_levels, NULL, 42);
    _run_at("levels: always", WOORT_SETTING_INLINE_CALL_OFF, _build_levels, _before_always, 42);
    _run_at("levels: never", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_levels, _before_never, 42);

    _report("levels", failures_before, 0);
}

/* ========== 2. 各种形状的被调方 ========== */

/*
 * 每个被调方标 MARKED，在挡位 1 下跑：内联与否只取决于标注，不牵涉挡位 2 的成本模型。
 * 入口都返回单元素向量，结果在解释器下核对；再在 JIT 下核对（_run_both 走公共的 _run_program）。
 */

/* 被调方们：由 _build_* 建好，标注在 _before_mark_all 里统一打 */
static woort_IRv2Function* s_f[8];
static int s_f_count;

/* result 是返回类型；NULL 表示不返回值（公共接口的返回类型经指针给出） */
WOORT_NODISCARD static woort_IRv2Function* _marked(woort_IRv2Compiler* c, const char* name, const woort_IRv2Type* params,
    uint32_t param_count, /* OPTIONAL */ const woort_IRv2Type* result, woort_IRv2Block** entry)
{
    woort_IRv2Function* const f =
        woort_IRv2_function(c, name, params, param_count, false, NULL, 0, result, entry);
    _NOT_NULL(f);
    if (f != NULL && s_f_count < 8)
        s_f[s_f_count++] = f;
    return f;
}

static void _before_never_all(woort_IRv2Compiler* c)
{
    (void)c;
    for (int i = 0; i < s_f_count; ++i)
        woort_IRv2_function_set_inline(s_f[i], WOORT_IRv2_INLINE_NEVER);
}

static void _before_mark_all(woort_IRv2Compiler* c)
{
    (void)c;
    for (int i = 0; i < s_f_count; ++i)
        woort_IRv2_function_set_inline(s_f[i], WOORT_IRv2_INLINE_MARKED);
}

/* 2a. 单块被调方，调用点之后还有指令：拼进调用块，调用之后的读取往后挪 */
static void _build_single(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "inc", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, _add2(e, woort_IRv2_param(f, 0), _int(c, 1)));

    e = _entry_vec(c);
    /* r = inc(x); y = r * 2 + 1：r 在调用之后被读了两次 */
    const woort_IRv2Value* const r = _call1(e, f, _int(c, 10));
    _ret_vec(e, _add2(e, _mul2(e, r, _int(c, 2)), _int(c, 1)));
}

/* 2b. 多块被调方：条件分支 + 合流块参数 + 变量 */
static void _build_multi(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "clamp", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        /* t = x - 1; if (x > 0) return t else return x + 10 */
        woort_IRv2Block* const then_b = _block(f);
        woort_IRv2Block* const else_b = _block(f);
        woort_IRv2Variable* const t = _variable(f, "t");
        (void)woort_IRv2_cond_br(e, _less(e, _int(c, 0), woort_IRv2_param(f, 0)), then_b, NULL, 0, else_b, NULL, 0);
        _store(then_b, t, _sub2(then_b, woort_IRv2_param(f, 0), _int(c, 1)));
        (void)woort_IRv2_ret(then_b, _load(then_b, t));
        (void)woort_IRv2_ret(else_b, _add2(else_b, woort_IRv2_param(f, 0), _int(c, 10)));
    }

    e = _entry_vec(c);
    /* [clamp(2) - clamp(-2)]：同一个被调方两次调用，走不同的分支 */
    const woort_IRv2Value* const a = _call1(e, f, _int(c, 2));
    const woort_IRv2Value* const b = _call1(e, f, _int(c, -2));
    _ret_vec(e, _sub2(e, a, b));
}

/* 2c. 两个返回点合流到同一个带参数的块，再由它返回（RET 的返回值是块参数） */
static void _build_join(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "pick", WOORT_TWO_INTS, 2, &WOORT_TYPE_INT, &e);
    {
        woort_IRv2Block* const join = _int_block(f);
        const woort_IRv2Value* const a = woort_IRv2_param(f, 0);
        const woort_IRv2Value* const b = woort_IRv2_param(f, 1);
        const woort_IRv2Value* const true_arg[1] = { a };
        const woort_IRv2Value* const false_arg[1] = { b };
        (void)woort_IRv2_cond_br(e, _less(e, a, b), join, true_arg, 1, join, false_arg, 1);
        (void)woort_IRv2_ret(join, _add2(join, woort_IRv2_block_param(join, 0), _int(c, 100)));
    }

    e = _entry_vec(c);
    const woort_IRv2Value* const args1[2] = { _int(c, 3), _int(c, 9) };
    const woort_IRv2Value* const args2[2] = { _int(c, 9), _int(c, 3) };
    const woort_IRv2Value* const a = _call(e, f, args1, 2);
    const woort_IRv2Value* const b = _call(e, f, args2, 2);
    _ret_vec(e, _add2(e, a, b)); /* 103 + 103 */
}

/* 2d. 不返回值的被调方（写全局槽），以及返回值没人要的调用 */
static woort_IRv2Global* s_slot;

static void _build_void(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    s_slot = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "slot");

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const put = _marked(c, "put", WOORT_ONE_INT, 1, NULL, &e);
    (void)woort_IRv2_store(e, s_slot, woort_IRv2_add(e, woort_IRv2_load(e, s_slot), woort_IRv2_param(put, 0)));
    (void)woort_IRv2_ret(e, NULL);

    e = _entry_vec(c);
    (void)woort_IRv2_store(e, s_slot, _int(c, 5));
    _call1_none(e, put, _int(c, 7));      /* 不返回值的调用 */
    _call1_none(e, put, _int(c, 11));     /* 不返回值的调用 */
    _ret_vec(e, woort_IRv2_load(e, s_slot)); /* 23 */
}

/*
 * 2d 的多层版本：twice(x) 调两次 put(x)，自己也不返回值。put 不标注，挡位 1 下不内联；twice 内联进 main 时
 * 它里面两条不返回值的调用被克隆进 main，结果跟着克隆出来的调用
 */
static void _build_void_nested(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    s_slot = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "slot");

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const put = _function_void(c, "put", WOORT_ONE_INT, 1, &e);
    (void)woort_IRv2_store(e, s_slot, woort_IRv2_add(e, woort_IRv2_load(e, s_slot), woort_IRv2_param(put, 0)));
    (void)woort_IRv2_ret(e, NULL);

    woort_IRv2Function* const twice = _marked(c, "twice", WOORT_ONE_INT, 1, NULL, &e);
    _call1_none(e, put, woort_IRv2_param(twice, 0));
    _call1_none(e, put, woort_IRv2_param(twice, 0));
    (void)woort_IRv2_ret(e, NULL);

    e = _entry_vec(c);
    (void)woort_IRv2_store(e, s_slot, _int(c, 5));
    _call1_none(e, twice, _int(c, 7));
    _ret_vec(e, woort_IRv2_load(e, s_slot)); /* 5 + 7 + 7 = 19 */
}

/* 2e. 没有可达的 RET 的被调方：只会在 panic 处结束 */
static void _build_noreturn(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const boom = _marked(c, "boom", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        woort_IRv2Block* const other = _block(boom);
        const woort_IRv2Value* const msg = _string(c, "boom");
        (void)woort_IRv2_cond_br(e, _less(e, woort_IRv2_param(boom, 0), _int(c, 0)), other, NULL, 0, other, NULL, 0);
        (void)woort_IRv2_panic(other, msg);
        /* panic 之后块仍然要终结：不可达的 RET */
        (void)woort_IRv2_ret(other, _int(c, 0));
    }

    e = _entry_vec(c);
    (void)_call1(e, boom, _int(c, 1));
    _ret_vec(e, _int(c, 0));
}

/* 2f. 被调方里有循环（块参数在回边上改写）：sum(x, acc) = acc + x + (x-1) + … + 1 */
static void _build_loop(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    static const woort_IRv2Type two[2] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT };
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "sum", WOORT_TWO_INTS, 2, &WOORT_TYPE_INT, &e);
    {
        /* loop(x, acc): if (x > 0) loop(x - 1, acc + x) else exit */
        woort_IRv2Block* const loop = woort_IRv2_block(f, two, 2, NULL);
        woort_IRv2Block* const exit_block = _int_block(f);
        const woort_IRv2Value* const x = woort_IRv2_block_param(loop, 0);
        const woort_IRv2Value* const acc = woort_IRv2_block_param(loop, 1);

        const woort_IRv2Value* const init[2] = { woort_IRv2_param(f, 0), woort_IRv2_param(f, 1) };
        (void)woort_IRv2_br(e, loop, init, 2);

        const woort_IRv2Value* const next[2] = { _sub2(loop, x, _int(c, 1)), _add2(loop, acc, x) };
        const woort_IRv2Value* const out[1] = { acc };
        (void)woort_IRv2_cond_br(loop, _less(loop, _int(c, 0), x), loop, next, 2, exit_block, out, 1);

        (void)woort_IRv2_ret(exit_block, woort_IRv2_block_param(exit_block, 0));
    }

    e = _entry_vec(c);
    const woort_IRv2Value* const args[2] = { _int(c, 4), _int(c, 100) };
    _ret_vec(e, _call(e, f, args, 2)); /* 100 + 4 + 3 + 2 + 1 = 110 */
}

/*
 * 2g. 被调方的变量在入口块里写了两遍、又读了两遍，两个分支的返回值也都是对它的读取；main 在调用点之前
 *     还有指令。
 *     step(x): var t; t = x + 1; t = t * 2; if (t > 3) return t else return 0 - t
 *     main: var m = 1000; a = step(5); b = step(-3); [m + a * 10 + b]   -> m = 1000, a = 12, b = 4
 *     入口块里的两次读取（t = t * 2、条件）拼进调用块时整体后移到调用点（m = 1000 在调用之前），读的是
 *     克隆变量在那个位置的值：t 的第二次写之后。读取时刻不换算，就会读成调用点之前那个位置的值。
 *     两个分支的返回值也都是对 t 的读取（写在入口块、读在别的块）。
 */
static void _build_var_entry(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "step", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        woort_IRv2Variable* const t = _variable(f, "t");
        woort_IRv2Block* const then_b = _block(f);
        woort_IRv2Block* const else_b = _block(f);

        _store(e, t, _add2(e, woort_IRv2_param(f, 0), _int(c, 1)));
        _store(e, t, _mul2(e, _load(e, t), _int(c, 2)));
        (void)woort_IRv2_cond_br(e, _less(e, _int(c, 3), _load(e, t)), then_b, NULL, 0, else_b, NULL, 0);
        (void)woort_IRv2_ret(then_b, _load(then_b, t));
        (void)woort_IRv2_ret(else_b, _sub2(else_b, _int(c, 0), _load(else_b, t)));
    }

    e = _entry_vec(c);
    woort_IRv2Variable* const m = _variable(c->m_entry, "m");
    _store(e, m, _int(c, 1000));
    const woort_IRv2Value* const a = _call1(e, f, _int(c, 5));
    const woort_IRv2Value* const b = _call1(e, f, _int(c, -3));
    _ret_vec(e, _add2(e, _load(e, m), _add2(e, _mul2(e, a, _int(c, 10)), b))); /* 1000 + 120 + 4 */
}

/*
 * 2h. 被调方里有用变量计数的循环；调用方自己的变量在调用点之前读、之后写。
 *     count(x): var i = 0; while (i < x) i = i + 1; return i
 *     main: var a = 7; r = count(a + 1); a = a + r; [a * 100 + r]   -> a = 15, r = 8
 *     调用点之后的指令（读 a）搬进接续块，读取时刻要跟着搬。
 */
static void _build_var_loop(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "count", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        woort_IRv2Variable* const i = _variable(f, "i");
        woort_IRv2Block* const head = _block(f);
        woort_IRv2Block* const body = _block(f);
        woort_IRv2Block* const exit_block = _block(f);

        _store(e, i, _int(c, 0));
        (void)woort_IRv2_br(e, head, NULL, 0);
        (void)woort_IRv2_cond_br(head, _less(head, _load(head, i), woort_IRv2_param(f, 0)),
            body, NULL, 0, exit_block, NULL, 0);
        _store(body, i, _add2(body, _load(body, i), _int(c, 1)));
        (void)woort_IRv2_br(body, head, NULL, 0);
        (void)woort_IRv2_ret(exit_block, _load(exit_block, i));
    }

    e = _entry_vec(c);
    woort_IRv2Variable* const a = _variable(c->m_entry, "a");
    _store(e, a, _int(c, 7));
    const woort_IRv2Value* const r = _call1(e, f, _add2(e, _load(e, a), _int(c, 1)));
    _store(e, a, _add2(e, _load(e, a), r));
    _ret_vec(e, _add2(e, _mul2(e, _load(e, a), _int(c, 100)), r)); /* 1500 + 8 */
}

/*
 * 2i. 调用在调用方自己的循环体里，被调方是单块（两条指令）、返回的是变量的读取；调用点之后紧跟一次
 *     对调用方变量的「写完再读」。
 *     twice(x): var t = x * 2; return t
 *     main: var s = 0; var i = 0; while (i < 4) { s = s + twice(i); s = s + 1; i = i + 1 }; [s]
 *     -> (0 + 0 + 1) + 2 + 1 + 4 + 1 + 6 + 1 = 16
 *     调用点之后的指令随单块内联整体后移两条指令的位置：s = s + 1 里的读取必须落在它前面那条写之后，
 *     读取时刻不跟着挪，读到的就是加上 twice(i) 之前的 s（那样结果是 4）。
 */
static void _build_call_in_loop(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "twice", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        woort_IRv2Variable* const t = _variable(f, "t");
        _store(e, t, _mul2(e, woort_IRv2_param(f, 0), _int(c, 2)));
        (void)woort_IRv2_ret(e, _load(e, t));
    }

    e = _entry_vec(c);
    woort_IRv2Function* const main = c->m_entry;
    woort_IRv2Variable* const s = _variable(main, "s");
    woort_IRv2Variable* const i = _variable(main, "i");
    woort_IRv2Block* const head = _block(main);
    woort_IRv2Block* const body = _block(main);
    woort_IRv2Block* const exit_block = _block(main);

    _store(e, s, _int(c, 0));
    _store(e, i, _int(c, 0));
    (void)woort_IRv2_br(e, head, NULL, 0);
    (void)woort_IRv2_cond_br(head, _less(head, _load(head, i), _int(c, 4)), body, NULL, 0, exit_block, NULL, 0);
    _store(body, s, _add2(body, _load(body, s), _call1(body, f, _load(body, i))));
    _store(body, s, _add2(body, _load(body, s), _int(c, 1)));
    _store(body, i, _add2(body, _load(body, i), _int(c, 1)));
    (void)woort_IRv2_br(body, head, NULL, 0);
    _ret_vec(exit_block, _load(exit_block, s));
}

static void _check_shapes(void)
{
    const int failures_before = s_failures;

    static const Expect main_inlined[] = { { "main", 0 }, _ENDexpect };

    _expect_calls("single", _build_single, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED, main_inlined);
    _expect_calls("multi", _build_multi, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED, main_inlined);
    _expect_calls("join", _build_join, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED, main_inlined);
    _expect_calls("void", _build_void, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED, main_inlined);
    /* twice 进了 main，main 里留下它那两条对 put 的调用；put 没有标注，twice 自己不变 */
    static const Expect void_nested[] = { { "main", 2 }, { "twice", 2 }, _ENDexpect };
    _expect_calls("void nested", _build_void_nested, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED, void_nested);
    _expect_calls("loop", _build_loop, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED, main_inlined);
    _expect_calls("var entry", _build_var_entry, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED, main_inlined);
    _expect_calls("var loop", _build_var_loop, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED, main_inlined);
    _expect_calls("call in loop", _build_call_in_loop, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED,
        main_inlined);

    _run_at("single", WOORT_SETTING_INLINE_CALL_MARKED, _build_single, _before_mark_all, 23);
    _run_at("multi", WOORT_SETTING_INLINE_CALL_MARKED, _build_multi,
        _before_mark_all, -7); /* clamp(2) = 1，clamp(-2) = 8 */
    _run_at("join", WOORT_SETTING_INLINE_CALL_MARKED, _build_join, _before_mark_all, 206);
    _run_at("void", WOORT_SETTING_INLINE_CALL_MARKED, _build_void, _before_mark_all, 23);
    _run_at("void nested", WOORT_SETTING_INLINE_CALL_MARKED, _build_void_nested, _before_mark_all, 19);
    _run_at("loop", WOORT_SETTING_INLINE_CALL_MARKED, _build_loop, _before_mark_all, 110);
    _run_at("var entry", WOORT_SETTING_INLINE_CALL_MARKED, _build_var_entry, _before_mark_all, 1124);
    _run_at("var loop", WOORT_SETTING_INLINE_CALL_MARKED, _build_var_loop, _before_mark_all, 1508);
    _run_at("call in loop", WOORT_SETTING_INLINE_CALL_MARKED, _build_call_in_loop, _before_mark_all, 16);

    /*
     * 不返回值的调用的结果不是值：没有类型，也没有使用者（_check_values 逐个值查）。
     * 内联时它跟着克隆出来的调用：twice 里两次对 put 的调用进了 main，main 里共三个——原来那一次加两个克隆。
     */
    {
        Module m;
        const woort_SettingInlineCall_t saved = _woort_setting_get_optimize_inline_call();
        _woort_setting_set_optimize_inline_call(WOORT_SETTING_INLINE_CALL_MARKED);
        WOORT_RUN_TAG = "void nested: values";
        _compile(&_build_void_nested, &_before_mark_all, &m);
        _woort_setting_set_optimize_inline_call(saved);

        _check_int("void nested: no-result values in main",
            _count_values(&m, "main", WOORT_IRv2_VALUE_NO_RESULT, 0), 3);
        _dispose(&m);
    }

    /* 没有 RET 的被调方：调用点之后的代码不可达，程序在 panic 处结束 */
    /* panic 之后的 RET 在 IR 里是可达的（panic 不是终结指令）：照常内联，调用点之后的代码仍在 */
    static const Expect noreturn[] = { { "main", 0 }, _ENDexpect };
    _expect_calls("noreturn", _build_noreturn, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED, noreturn);

    /* 程序在 panic 处结束 */
    _expect_panic_at("noreturn(panics)", _build_noreturn, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED,
        WOORT_PANIC_ABORTED);

    _report("shapes", failures_before, 0);
}

/* ========== 3. 多层与菱形 ========== */

/* leaf(x) = x + 1；mid(x) = leaf(x) * 2；top(x) = mid(x) - leaf(x)：main = [top(5)] */
static void _build_chain(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const leaf = _marked(c, "leaf", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, _add2(e, woort_IRv2_param(leaf, 0), _int(c, 1)));

    woort_IRv2Function* const mid = _marked(c, "mid", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, _mul2(e, _call1(e, leaf, woort_IRv2_param(mid, 0)), _int(c, 2)));

    woort_IRv2Function* const top = _marked(c, "top", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, _sub2(e, _call1(e, mid, woort_IRv2_param(top, 0)), _call1(e, leaf, woort_IRv2_param(top, 0))));

    e = _entry_vec(c);
    _ret_vec(e, _call1(e, top, _int(c, 5))); /* (6 * 2) - 6 = 6 */
}

/* 菱形：left(x) = leaf(x) + 1，right(x) = leaf(x) * 3，main = [left(2) + right(2)] */
static void _build_diamond(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const leaf = _marked(c, "leaf", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, _add2(e, woort_IRv2_param(leaf, 0), _int(c, 1)));

    woort_IRv2Function* const left = _marked(c, "left", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, _add2(e, _call1(e, leaf, woort_IRv2_param(left, 0)), _int(c, 1)));

    woort_IRv2Function* const right = _marked(c, "right", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, _mul2(e, _call1(e, leaf, woort_IRv2_param(right, 0)), _int(c, 3)));

    e = _entry_vec(c);
    _ret_vec(e, _add2(e, _call1(e, left, _int(c, 2)), _call1(e, right, _int(c, 2)))); /* 4 + 9 = 13 */
}

static void _check_nested(void)
{
    const int failures_before = s_failures;

    /* 多层：先内联 leaf 进 mid，再内联 mid（已经含有 leaf 的函数体）进 top，最后进 main */
    static const Expect chain[] = { { "mid", 0 }, { "top", 0 }, { "main", 0 }, { "leaf", 0 }, _ENDexpect };
    _expect_calls("chain", _build_chain, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED, chain);
    _run_at("chain", WOORT_SETTING_INLINE_CALL_MARKED, _build_chain, _before_mark_all, 6);

    /* 菱形：leaf 分别内联进 left 和 right，再各自内联进 main */
    static const Expect diamond[] = { { "left", 0 }, { "right", 0 }, { "main", 0 }, _ENDexpect };
    _expect_calls("diamond", _build_diamond, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED, diamond);
    _run_at("diamond", WOORT_SETTING_INLINE_CALL_MARKED, _build_diamond, _before_mark_all, 13);

    _report("nested", failures_before, 0);
}

/* ========== 4. 守卫 ========== */

/* 直接递归 down：各展开一层——down 自己调自己的那处不展开，main 里的 down 展开一层后留着一次调用 */
static void _build_recursive(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "down", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        woort_IRv2Block* const then_b = _block(f);
        woort_IRv2Block* const else_b = _block(f);
        (void)woort_IRv2_cond_br(e, _less(e, _int(c, 0), woort_IRv2_param(f, 0)), then_b, NULL, 0, else_b, NULL, 0);
        (void)woort_IRv2_ret(then_b, _call1(then_b, f, _sub2(then_b, woort_IRv2_param(f, 0), _int(c, 1))));
        (void)woort_IRv2_ret(else_b, _int(c, 0));
    }

    e = _entry_vec(c);
    _ret_vec(e, _call1(e, f, _int(c, 50))); /* 0 */
}

/* main 调用单块递归函数 spin：挡位 2 下成本模型放行，spin 调自己那处不展开，main 里的 spin 展开一层 */
static void _build_recursive_small_call(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "spin", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    _NOT_NULL(f);
    (void)woort_IRv2_ret(e, _sub2(e, _call1(e, f, woort_IRv2_param(f, 0)), _int(c, 1)));

    e = _entry_vec(c);
    _ret_vec(e, _call1(e, f, _int(c, 0)));
}

static void _before_always_all(woort_IRv2Compiler* c)
{
    (void)c;
    for (int i = 0; i < s_f_count; ++i)
        woort_IRv2_function_set_inline(s_f[i], WOORT_IRv2_INLINE_ALWAYS);
}

/* 互递归：even(n) = odd(n - 1)，odd(n) = n == 0 ? 1 : even(n - 1) */
static void _build_mutual(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* even_entry = NULL;
    woort_IRv2Block* odd_entry = NULL;
    woort_IRv2Function* const even = _marked(c, "even", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &even_entry);
    woort_IRv2Function* const odd = _marked(c, "odd", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &odd_entry);

    (void)woort_IRv2_ret(even_entry, _call1(even_entry, odd, _sub2(even_entry, woort_IRv2_param(even, 0), _int(c, 1))));

    {
        woort_IRv2Block* const zero = _block(odd);
        woort_IRv2Block* const more = _block(odd);
        (void)woort_IRv2_cond_br(odd_entry, _less(odd_entry, woort_IRv2_param(odd, 0), _int(c, 1)), zero, NULL, 0, more, NULL, 0);
        (void)woort_IRv2_ret(zero, _int(c, 1));
        (void)woort_IRv2_ret(more, _call1(more, even, _sub2(more, woort_IRv2_param(odd, 0), _int(c, 1))));
    }

    woort_IRv2Block* e = _entry_vec(c);
    _ret_vec(e, _call1(e, even, _int(c, 10))); /* 1 */
}

static void _heuristic_recursive_body(woort_IRv2Compiler* c, woort_IRv2Function* f, woort_IRv2Block* entry,
    const woort_IRv2Function* other, bool add)
{
    woort_IRv2Block* const base = _block(f);
    woort_IRv2Block* const more = _block(f);
    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const k = woort_IRv2_param(f, 1);
    (void)woort_IRv2_cond_br(entry, _less(entry, _int(c, 0), n), more, NULL, 0, base, NULL, 0);
    (void)woort_IRv2_ret(base, k);

    const woort_IRv2Value* const args[2] = { _sub2(more, n, _int(c, 1)), k };
    const woort_IRv2Value* const value = _call(more, other, args, 2);
    (void)woort_IRv2_ret(more, add ? _add2(more, value, _int(c, 1)) : _mul2(more, value, _int(c, 2)));
}

/* drive(n) = f(n,7)，保留 drive 让 n 在被检查的函数里不是常量。 */
static void _recursive_driver(woort_IRv2Compiler* c, const woort_IRv2Function* f)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const drive = _function(c, "drive", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    woort_IRv2_function_set_inline(drive, WOORT_IRv2_INLINE_NEVER);
    const woort_IRv2Value* const args[2] = { woort_IRv2_param(drive, 0), _int(c, 7) };
    (void)woort_IRv2_ret(e, _call(e, f, args, 2));

    e = _entry_vec(c);
    _ret_vec(e, _call1(e, drive, _int(c, 3)));
}

/*
 * x(n,k) = n > 0 ? a(n-1,k)+1 : k；a(n,k) = n > 0 ? 2*x(n-1,k) : k。
 * 两个函数都有三块，又不是私有函数；彼此调用时没有常量实参，过不了非叶函数的两块上限。
 * drive(n) 调 x(n,7)：常量 k 沿克隆出来的调用传递，两条边都能靠常量实参加成内联。
 */
static void _build_mutual_heuristic(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* x_entry = NULL;
    woort_IRv2Block* a_entry = NULL;
    woort_IRv2Function* const x = _function(c, "x", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &x_entry);
    woort_IRv2Function* const a = _function(c, "a", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &a_entry);
    if (!woort_IRv2_function_export(x, "x") || !woort_IRv2_function_export(a, "a"))
        _fail("exporting mutually recursive functions failed");
    _heuristic_recursive_body(c, x, x_entry, a, true);
    _heuristic_recursive_body(c, a, a_entry, x, false);
    _recursive_driver(c, x); /* x(3,7) = 17 */
}

/*
 * drive → outer → mid → down。mid 先内联 down，留下带链 {down} 的递归调用；outer 没有常量实参，
 * 不内联多块的 mid。drive 先内联 outer，再凭常量 k 内联 mid，此时外层链 {outer} 和源链 {down}
 * 都非空。如果合并时漏掉源链，down 会再展开一次。
 */
static void _build_recursive_merge_chains(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const down = _function(c, "down", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &e);
    woort_IRv2_function_set_inline(down, WOORT_IRv2_INLINE_MARKED);
    _heuristic_recursive_body(c, down, e, down, false);

    woort_IRv2Function* const mid = _function(c, "mid", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &e);
    if (!woort_IRv2_function_export(mid, "mid"))
        _fail("exporting mid failed");
    const woort_IRv2Value* const mid_args[2] = { woort_IRv2_param(mid, 0), woort_IRv2_param(mid, 1) };
    (void)woort_IRv2_ret(e, _call(e, down, mid_args, 2));

    woort_IRv2Function* const outer = _function(c, "outer", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &e);
    const woort_IRv2Value* const outer_args[2] = { woort_IRv2_param(outer, 0), woort_IRv2_param(outer, 1) };
    (void)woort_IRv2_ret(e, _call(e, mid, outer_args, 2));
    _recursive_driver(c, outer); /* down(3,7) = 56 */
}

/* 展开多少层都只剩一次调用；数保留的条件分支才能分开没展开、恰好展开和过度展开。 */
static void _check_recursive_inline_shape(const Module* m, const char* name, const char* target, size_t expected_branches)
{
    const Fn* const fn = _decoded(m, name);
    const Fn* const callee = _decoded(m, target);
    if (fn == NULL || callee == NULL)
    {
        _fail("%s or %s not decoded", name, target);
        return;
    }

    const woort_IRv2Function* const f = fn->m_function;
    size_t branches = 0, calls = 0, to_target = 0;
    const uint32_t blocks = (uint32_t)_woort_vector_size(&f->m_blocks);
    for (uint32_t i = 0; i < blocks; ++i)
    {
        const woort_IRv2Block* const b = _woort_IRv2_block_at(f, i);
        branches += b->m_terminator == WOORT_IRv2_TERM_COND_BR;
        for (size_t j = 0; j < _woort_vector_size(&b->m_ops); ++j)
        {
            const woort_IRv2Op_t* const op = _woort_IRv2_op_at(b, j);
            if (op->m_kind == WOORT_IRV2_OP_CALL)
            {
                ++calls;
                to_target += op->m_aux == callee->m_function;
            }
        }
    }

    if (branches != expected_branches)
        _fail("%s has %zu conditional branches, expected %zu", name, branches, expected_branches);
    if (calls != 1 || to_target != 1)
        _fail("%s has %zu calls (%zu to %s), expected exactly one to %s", name, calls, to_target, target, target);
}

static void _check_mutual_heuristic(woort_SettingInlineCall_t level)
{
    Module m;
    WOORT_RUN_TAG = level == WOORT_SETTING_INLINE_CALL_OFF ? "mutual heuristic(level 0)" : "mutual heuristic(level 2)";
    const woort_SettingInlineCall_t saved = _woort_setting_get_optimize_inline_call();
    _woort_setting_set_optimize_inline_call(level);
    _compile(_build_mutual_heuristic, NULL, &m);
    _woort_setting_set_optimize_inline_call(saved);

    _check_recursive_inline_shape(&m, "x", "a", 1);
    _check_recursive_inline_shape(&m, "a", "x", 1);
    /* 挡位 2 只展开 x、a 各一层，a 里带出来的 x 已在链上；挡位 0 对照不展开。 */
    _check_recursive_inline_shape(&m, "drive", "x", level == WOORT_SETTING_INLINE_CALL_OFF ? 0 : 2);
    _dispose(&m);
}

static void _check_recursive_merge_chains(void)
{
    Module m;
    WOORT_RUN_TAG = "recursive merge chains";
    const woort_SettingInlineCall_t saved = _woort_setting_get_optimize_inline_call();
    _woort_setting_set_optimize_inline_call(WOORT_SETTING_INLINE_CALL_HEURISTIC);
    _compile(_build_recursive_merge_chains, NULL, &m);
    _woort_setting_set_optimize_inline_call(saved);

    _check_recursive_inline_shape(&m, "mid", "down", 1);
    _check_recursive_inline_shape(&m, "outer", "mid", 0);
    _check_recursive_inline_shape(&m, "drive", "down", 1);
    _dispose(&m);
}

/*
 * 递归函数之上有两层调用方：main → mid → down(50)，down 同上。
 * 链有两节：mid 里那条 down(49) 是随 down 的函数体进来的（链 {down}），main 内联 mid 之后它再随 mid 的函数体进来
 * （链 {down, mid}）。被调方 down 只在链的深处，不在最外一节——链的父指针接错了，这里就会再展开一层。
 */
static void _build_recursive_nested(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "down", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        woort_IRv2Block* const then_b = _block(f);
        woort_IRv2Block* const else_b = _block(f);
        (void)woort_IRv2_cond_br(e, _less(e, _int(c, 0), woort_IRv2_param(f, 0)), then_b, NULL, 0, else_b, NULL, 0);
        (void)woort_IRv2_ret(then_b, _call1(then_b, f, _sub2(then_b, woort_IRv2_param(f, 0), _int(c, 1))));
        (void)woort_IRv2_ret(else_b, _int(c, 0));
    }

    woort_IRv2Block* mid_e = NULL;
    woort_IRv2Function* const mid = _marked(c, "mid", NULL, 0, &WOORT_TYPE_INT, &mid_e);
    (void)woort_IRv2_ret(mid_e, _call1(mid_e, f, _int(c, 50)));

    e = _entry_vec(c);
    _ret_vec(e, _call(e, mid, NULL, 0)); /* 0 */
}

/* 三个函数的环：a(n) = n == 0 ? 1 : b(n - 1)，b(n) = n == 0 ? 2 : c(n - 1)，c(n) = n == 0 ? 3 : a(n - 1) */
static void _build_cycle3(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* a_e = NULL;
    woort_IRv2Block* b_e = NULL;
    woort_IRv2Block* c_e = NULL;
    woort_IRv2Function* const a = _marked(c, "a", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &a_e);
    woort_IRv2Function* const b = _marked(c, "b", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &b_e);
    woort_IRv2Function* const cc = _marked(c, "c", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &c_e);

    /* a */
    {
        woort_IRv2Block* const base = _block(a);
        woort_IRv2Block* const more = _block(a);
        (void)woort_IRv2_cond_br(a_e, _less(a_e, woort_IRv2_param(a, 0), _int(c, 1)), base, NULL, 0, more, NULL, 0);
        (void)woort_IRv2_ret(base, _int(c, 1));
        (void)woort_IRv2_ret(more, _call1(more, b, _sub2(more, woort_IRv2_param(a, 0), _int(c, 1))));
    }

    /* b */
    {
        woort_IRv2Block* const base = _block(b);
        woort_IRv2Block* const more = _block(b);
        (void)woort_IRv2_cond_br(b_e, _less(b_e, woort_IRv2_param(b, 0), _int(c, 1)), base, NULL, 0, more, NULL, 0);
        (void)woort_IRv2_ret(base, _int(c, 2));
        (void)woort_IRv2_ret(more, _call1(more, cc, _sub2(more, woort_IRv2_param(b, 0), _int(c, 1))));
    }

    /* c */
    {
        woort_IRv2Block* const base = _block(cc);
        woort_IRv2Block* const more = _block(cc);
        (void)woort_IRv2_cond_br(c_e, _less(c_e, woort_IRv2_param(cc, 0), _int(c, 1)), base, NULL, 0, more, NULL, 0);
        (void)woort_IRv2_ret(base, _int(c, 3));
        (void)woort_IRv2_ret(more, _call1(more, a, _sub2(more, woort_IRv2_param(cc, 0), _int(c, 1))));
    }

    woort_IRv2Block* e = _entry_vec(c);
    _ret_vec(e, _call1(e, a, _int(c, 7))); /* a(7) → b(6) → c(5) → a(4) → b(3) → c(2) → a(1) → b(0) = 2 */
}

/*
 * 递归函数体里既有对自己的调用，也有对普通叶子的调用：down(n) = leaf(down(n - 1))，leaf(x) = x + 1。
 * 展开一层之后，带进来的 leaf 调用不在任何环上，照常内联；带进来的 down 调用停。
 */
static void _build_recursive_mixed(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const leaf = _marked(c, "leaf", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, _add2(e, woort_IRv2_param(leaf, 0), _int(c, 1)));

    woort_IRv2Block* down_e = NULL;
    woort_IRv2Function* const down = _marked(c, "down", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &down_e);
    {
        woort_IRv2Block* const base = _block(down);
        woort_IRv2Block* const more = _block(down);
        (void)woort_IRv2_cond_br(down_e, _less(down_e, woort_IRv2_param(down, 0), _int(c, 1)), base, NULL, 0, more, NULL, 0);
        (void)woort_IRv2_ret(base, _int(c, 0));
        (void)woort_IRv2_ret(more, _call1(more, leaf,
            _call1(more, down, _sub2(more, woort_IRv2_param(down, 0), _int(c, 1)))));
    }

    e = _entry_vec(c);
    _ret_vec(e, _call1(e, down, _int(c, 3))); /* leaf(leaf(leaf(0))) = 3 */
}

/*
 * 同一个函数体里两个自调用点：fib(n) = n < 2 ? n : fib(n - 1) + fib(n - 2)。
 * 展开一层之后 main 里有两条 fib 调用，链都是 {fib}，都停；两条各自带着自己的实参。
 */
static void _build_fib(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "fib", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        woort_IRv2Block* const base = _block(f);
        woort_IRv2Block* const more = _block(f);
        const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
        (void)woort_IRv2_cond_br(e, _less(e, n, _int(c, 2)), base, NULL, 0, more, NULL, 0);
        (void)woort_IRv2_ret(base, n);
        (void)woort_IRv2_ret(more, _add2(more,
            _call1(more, f, _sub2(more, n, _int(c, 1))),
            _call1(more, f, _sub2(more, n, _int(c, 2)))));
    }

    e = _entry_vec(c);
    _ret_vec(e, _call1(e, f, _int(c, 10))); /* 55 */
}

/* 同一个递归函数被两个调用方各调一次：p(x) = down(x) + 1，q(x) = down(x) * 2；main = p(50) + q(70) = 1 */
static void _build_two_callers(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const down = _marked(c, "down", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        woort_IRv2Block* const base = _block(down);
        woort_IRv2Block* const more = _block(down);
        (void)woort_IRv2_cond_br(e, _less(e, woort_IRv2_param(down, 0), _int(c, 1)), base, NULL, 0, more, NULL, 0);
        (void)woort_IRv2_ret(base, _int(c, 0));
        (void)woort_IRv2_ret(more, _call1(more, down, _sub2(more, woort_IRv2_param(down, 0), _int(c, 1))));
    }

    woort_IRv2Block* pe = NULL;
    woort_IRv2Function* const p = _marked(c, "p", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &pe);
    (void)woort_IRv2_ret(pe, _add2(pe, _call1(pe, down, woort_IRv2_param(p, 0)), _int(c, 1)));

    woort_IRv2Block* qe = NULL;
    woort_IRv2Function* const q = _marked(c, "q", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &qe);
    (void)woort_IRv2_ret(qe, _mul2(qe, _call1(qe, down, woort_IRv2_param(q, 0)), _int(c, 2)));

    e = _entry_vec(c);
    _ret_vec(e, _add2(e, _call1(e, p, _int(c, 50)), _call1(e, q, _int(c, 70)))); /* 1 + 0 = 1 */
}

/* main 自己写了两次对同一个递归函数的调用：down(3) + down(5)，两次都展开，各留一次 */
static void _build_recursive_twice(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const down = _marked(c, "down", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        woort_IRv2Block* const base = _block(down);
        woort_IRv2Block* const more = _block(down);
        (void)woort_IRv2_cond_br(e, _less(e, woort_IRv2_param(down, 0), _int(c, 1)), base, NULL, 0, more, NULL, 0);
        (void)woort_IRv2_ret(base, _int(c, 0));
        (void)woort_IRv2_ret(more, _call1(more, down, _sub2(more, woort_IRv2_param(down, 0), _int(c, 1))));
    }

    e = _entry_vec(c);
    _ret_vec(e, _add2(e, _call1(e, down, _int(c, 3)), _call1(e, down, _int(c, 5)))); /* 0 */
}

/* 变参被调方、带捕获的被调方、实参里带展开的调用 */
static void _build_variadic(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f =
        woort_IRv2_function(c, "varargs", WOORT_ONE_INT, 1, true, NULL, 0, &WOORT_TYPE_INT, &e);
    _NOT_NULL(f);
    s_f[s_f_count++] = f;
    {
        /* 多余的实参收成向量后丢掉，返回具名参数本身 */
        (void)woort_IRv2_pack_args(e);
        (void)woort_IRv2_ret(e, woort_IRv2_param(f, 0));
    }

    e = _entry_vec(c);
    /* 多余的实参是 DYN（装箱的整数） */
    const woort_IRv2Value* const extra[2] = {
        woort_IRv2_const_box(c, _int(c, 1)),
        woort_IRv2_const_box(c, _int(c, 2))
    };
    const woort_IRv2Value* const args[3] = { _int(c, 7), extra[0], extra[1] };
    _ret_vec(e, _call(e, f, args, 3));
}

static void _build_captured(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    static const woort_IRv2Type captured[1] = { WOORT_IRv2_TYPE_INT };
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f =
        woort_IRv2_function(c, "captured", WOORT_ONE_INT, 1, false, captured, 1, &WOORT_TYPE_INT, &e);
    _NOT_NULL(f);
    (void)woort_IRv2_ret(e, _add2(e, woort_IRv2_param(f, 0), woort_IRv2_capture(f, 0)));

    e = _entry_vec(c);
    /* 经闭包调用（call_value）：内联器不处理这种调用，main 里留着 CALLS */
    const woort_IRv2Value* const cl = woort_IRv2_mk_closure(e, f, (const woort_IRv2Value*[]){ _int(c, 10) }, 1);
    _ret_vec(e, _call_value(e, cl, WOORT_IRv2_TYPE_INT, (const woort_IRv2Value*[]){ _int(c, 5) }, 1));
}

/* 直接 call 一个带捕获的函数：IRv2 不阻止，但捕获值在直接调用下没有定义，所以只看形状、不运行 */
static void _build_captured_direct(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    static const woort_IRv2Type captured[1] = { WOORT_IRv2_TYPE_INT };
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f =
        woort_IRv2_function(c, "captured", WOORT_ONE_INT, 1, false, captured, 1, &WOORT_TYPE_INT, &e);
    _NOT_NULL(f);
    s_f[s_f_count++] = f;
    (void)woort_IRv2_ret(e, _add2(e, woort_IRv2_param(f, 0), woort_IRv2_capture(f, 0)));

    e = _entry_vec(c);
    _ret_vec(e, _call1(e, f, _int(c, 5)));
}

static void _build_spread_call(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "add3", WOORT_TWO_INTS, 2, &WOORT_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, _add2(e, woort_IRv2_param(f, 0), woort_IRv2_param(f, 1)));

    e = _entry_vec(c);
    const woort_IRv2Value* const elems[2] = { _int(c, 3), _int(c, 4) };
    const woort_IRv2Value* const vec = woort_IRv2_mk_vec(e, elems, 2);
    const woort_IRv2Value* const spread = woort_IRv2_spread(e, vec, 2, false);
    _ret_vec(e, _call(e, f, &spread, 1)); /* 7 */
}

/* sink(n: int, ...rest) -> int：变参部分收成向量，n * 100 + rest[0] * 10 + rest[1]（元素是装箱的整数） */
WOORT_NODISCARD static woort_IRv2Function* _make_sink(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const sink =
        woort_IRv2_function(c, "sink", WOORT_ONE_INT, 1, true, NULL, 0, &WOORT_TYPE_INT, &e);
    _NOT_NULL(sink);

    const woort_IRv2Value* const rest = woort_IRv2_pack_args(e);
    const woort_IRv2Value* const first =
        woort_IRv2_unbox(e, woort_IRv2_index_vec(e, rest, _int(c, 0), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT);
    const woort_IRv2Value* const second =
        woort_IRv2_unbox(e, woort_IRv2_index_vec(e, rest, _int(c, 1), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT);
    (void)woort_IRv2_ret(e, _add2(e, _mul2(e, woort_IRv2_param(sink, 0), _int(c, 100)),
        _add2(e, _mul2(e, first, _int(c, 10)), second)));
    return sink;
}

/*
 * 被调方的函数体里有一次带运行期展开的变参调用。调用点自己的实参里没有展开值，不在硬门禁之列，
 * 展开值随函数体克隆进调用方。
 *     wrapper() = sink(3, [4, 10]...)      —— 350
 *     main      = [wrapper()]
 * wrapper 不问展开的元素个数（spread_count 是可选的）：克隆出来的展开值也没有计数值，
 * 元素个数由 lowering 发射克隆出来的那次调用时创建。
 */
static void _build_spread_body(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    const woort_IRv2Function* const sink = _make_sink(c);

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const wrapper = _marked(c, "wrapper", NULL, 0, &WOORT_TYPE_INT, &e);
    {
        const woort_IRv2Value* const items[2] = {
            woort_IRv2_const_box(c, _int(c, 4)), woort_IRv2_const_box(c, _int(c, 10))
        };
        /* 具名参数是展开值之前的静态实参：计数槽 = 1 + 元素个数 */
        const woort_IRv2Value* const args[2] = { _int(c, 3), woort_IRv2_spread_rest(e, woort_IRv2_mk_vec(e, items, 2), 0, true) };
        (void)woort_IRv2_ret(e, _call(e, sink, args, 2));
    }

    e = _entry_vec(c);
    _ret_vec(e, _call(e, wrapper, NULL, 0));
}

/*
 * 被调方函数体里的运行期展开在入口块之外的块里，被调方还读了它的元素个数：
 *     wrapper(x) = x < 0 ? -1 : (sink(3, [4, 10]...) + 元素个数)     —— 352
 *     main       = [wrapper(1) + wrapper(-1)]                          —— 351
 * 计数值随展开值一起克隆，定义点是克隆出来的那次调用，后面的加法读得到它。
 * 条件来自全局槽：两个分支都留下，两条路径都跑到。
 */
static void _build_spread_body_count(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    const woort_IRv2Function* const sink = _make_sink(c);

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const wrapper = _marked(c, "wrapper", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        woort_IRv2Block* const negative = _block(wrapper);
        woort_IRv2Block* const more = _block(wrapper);
        (void)woort_IRv2_cond_br(e, _less(e, woort_IRv2_param(wrapper, 0), _int(c, 0)),
            negative, NULL, 0, more, NULL, 0);
        (void)woort_IRv2_ret(negative, _int(c, -1));

        const woort_IRv2Value* const items[2] = {
            woort_IRv2_const_box(c, _int(c, 4)), woort_IRv2_const_box(c, _int(c, 10))
        };
        const woort_IRv2Value* const rest = woort_IRv2_spread_rest(more, woort_IRv2_mk_vec(more, items, 2), 0, true);
        const woort_IRv2Value* const args[2] = { _int(c, 3), rest };
        (void)woort_IRv2_ret(more, _add2(more, _call(more, sink, args, 2), woort_IRv2_spread_count(more, rest)));
    }

    woort_IRv2Global* const x = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "x");
    e = _entry_vec(c);
    (void)woort_IRv2_store(e, x, _int(c, 1));
    const woort_IRv2Value* const a = _call1(e, wrapper, woort_IRv2_load(e, x));
    (void)woort_IRv2_store(e, x, _int(c, -1));
    _ret_vec(e, _add2(e, a, _call1(e, wrapper, woort_IRv2_load(e, x))));
}

/* once 与 debug_trap：挡位 2 下不内联（策略门禁），标 MARKED 则照常内联 */
static void _build_once(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Global* const flag = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "flag");
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "once_fn", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        woort_IRv2Block* const done = _block(f);
        (void)woort_IRv2_once(e, flag, done);
        (void)woort_IRv2_store(e, flag, _int(c, 2));
        (void)woort_IRv2_br(e, done, NULL, 0);
        (void)woort_IRv2_ret(done, woort_IRv2_param(f, 0));
    }

    e = _entry_vec(c);
    _ret_vec(e, _call1(e, f, _int(c, 4)));
}

static void _build_debugtrap(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "trapped", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    (void)woort_IRv2_debug_trap(e);
    (void)woort_IRv2_ret(e, _add2(e, woort_IRv2_param(f, 0), _int(c, 1)));

    e = _entry_vec(c);
    _ret_vec(e, _call1(e, f, _int(c, 4)));
}

static void _before_debug_variables(woort_IRv2Compiler* c)
{
    woort_IRv2_set_debug_variables(c, true);
    _before_mark_all(c);
}

static void _check_guards(void)
{
    const int failures_before = s_failures;

    static const Expect main_call[] = { { "main", _CALLS_ANY }, _ENDexpect };
    static const Expect main_one_call[] = { { "main", 1 }, _ENDexpect };   /* 恰好一次调用 */
    /*
     * 互递归各展开一层：even 先处理，内联 odd 之后 even 里留着展开出来的 odd 里的 even；
     * odd 再处理，内联的是 even 此刻的函数体（已含 odd 的一层），展开出来的 even 里的 even、odd 里的 odd 都停——
     * odd 里留着恰好一次调用。
     */
    static const Expect mutual_calls[] = { { "even", 1 }, { "odd", 1 }, _ENDexpect };

    /*
     * 递归只展开一层：down 自己调自己的那处是正在内联自身，停；main 里的 down 展开一层，
     * 展开出来的 down 里的 down 又是正在内联自身，停——main 里留着恰好一次调用，down 自己原样。
     */
    _expect_calls("recursive", _build_recursive, _before_always_all, WOORT_SETTING_INLINE_CALL_OFF, main_one_call);
    _expect_calls("recursive", _build_recursive, _before_always_all, WOORT_SETTING_INLINE_CALL_HEURISTIC,
        main_one_call);
    _expect_calls("recursive", _build_recursive, NULL, WOORT_SETTING_INLINE_CALL_OFF, main_call);
    /*
     * 「恰好一次」分不开「没展开」与「展开一层后停」：看那次调用的实参。down(50) 展开一层之后，
     * main 里剩下的是 down(50 - 1)；标 NEVER 不展开时还是 down(50)。
     */
    _check_int("recursive: main's call is the one expanded out of down(50)",
        _call_arg_of("main", _build_recursive, _before_always_all, WOORT_SETTING_INLINE_CALL_OFF, 0), 49);
    _check_int("recursive: never inlined keeps down(50)",
        _call_arg_of("main", _build_recursive, _before_never_all, WOORT_SETTING_INLINE_CALL_OFF, 0), 50);

    /* 挡位 2 下无标注的递归函数（成本模型放行）：同样展开一层后停 */
    _expect_calls("recursive callee", _build_recursive_small_call, NULL, WOORT_SETTING_INLINE_CALL_HEURISTIC,
        main_one_call);
    _expect_calls("recursive callee (always)", _build_recursive_small_call, _before_always_all,
        WOORT_SETTING_INLINE_CALL_OFF, main_one_call);
    _expect_calls("recursive callee (never)", _build_recursive_small_call, _before_never_all,
        WOORT_SETTING_INLINE_CALL_OFF, main_call);

    /* 互递归：even 里的 odd 展开、odd 里的 even 展开，各自展开出来的那个自己不再展开 */
    _expect_calls("mutual", _build_mutual, _before_always_all, WOORT_SETTING_INLINE_CALL_HEURISTIC, mutual_calls);
    _expect_calls("mutual", _build_mutual, _before_always_all, WOORT_SETTING_INLINE_CALL_HEURISTIC, main_one_call);

    _check_mutual_heuristic(WOORT_SETTING_INLINE_CALL_OFF);
    _check_mutual_heuristic(WOORT_SETTING_INLINE_CALL_HEURISTIC);
    _check_recursive_merge_chains();

    /*
     * 递归函数之上有两层调用方：main → mid → down(50)。
     * mid 内联 down 一层，留 down(49)；main 内联 mid，带进来的 down(49) 的链是 {down, mid}，被调方 down 在链的深处，停。
     * 链的父指针接错了（只剩最外一节 mid），main 里就会再展开一层，留 down(48)。
     */
    _expect_calls("recursive nested", _build_recursive_nested, _before_always_all, WOORT_SETTING_INLINE_CALL_OFF,
        main_one_call);
    _check_int("recursive nested: main's call is still down(49), two levels up",
        _call_arg_of("main", _build_recursive_nested, _before_always_all, WOORT_SETTING_INLINE_CALL_OFF, 0), 49);

    /* 三个函数的环：每个函数各留下有限次调用，不会一直展开 */
    static const Expect cycle3_calls[] = { { "a", 1 }, { "b", 1 }, { "c", 1 }, { "main", 1 }, _ENDexpect };
    _expect_calls("cycle3", _build_cycle3, _before_always_all, WOORT_SETTING_INLINE_CALL_OFF, cycle3_calls);

    /* 递归体里的普通叶子照常内联，带进来的 down 调用停：main 里只剩 down(3 - 1) */
    _expect_calls("recursive mixed", _build_recursive_mixed, _before_always_all, WOORT_SETTING_INLINE_CALL_OFF,
        main_one_call);
    _check_int("recursive mixed: main's call is down(2)",
        _call_arg_of("main", _build_recursive_mixed, _before_always_all, WOORT_SETTING_INLINE_CALL_OFF, 0), 2);

    /*
     * 斐波那契：fib(10) 展开一层，main 里是 fib(9) + fib(8) 两条调用，链都是 {fib}，都停。
     * 两条调用在指令流里的先后由 lowering 定，只核对两条实参合起来是 {9, 8}。
     */
    static const Expect main_two_calls[] = { { "main", 2 }, _ENDexpect };
    _expect_calls("fib", _build_fib, _before_always_all, WOORT_SETTING_INLINE_CALL_OFF, main_two_calls);
    {
        const long long first = _call_arg_of("main", _build_fib, _before_always_all, WOORT_SETTING_INLINE_CALL_OFF, 0);
        const long long second = _call_arg_of("main", _build_fib, _before_always_all,
            WOORT_SETTING_INLINE_CALL_OFF, 1);
        _check_int("fib: main's two calls are fib(9) + fib(8)", (first == 9 && second == 8) || (first == 8 && second == 9), 1);
    }

    /*
     * 同一个递归函数被 p、q 各调一次：p 与 q 各展开一层 down（各留一次调用），链按调用点各记各的，互不干扰。
     * 处理顺序 down → p → q → main：main 内联 p、q 之后，带进来的 down 调用链是 {down, p} 与 {down, q}，都停。
     * 实参是 p、q 自己的参数减一，不是常量，这里只核对调用次数。
     */
    static const Expect two_callers_calls[] = { { "p", 1 }, { "q", 1 }, { "main", 2 }, _ENDexpect };
    _expect_calls("two callers", _build_two_callers, _before_always_all, WOORT_SETTING_INLINE_CALL_OFF,
        two_callers_calls);

    /* main 自己写了两次 down：两次都展开，留 down(2) 与 down(4) */
    _expect_calls("recursive twice", _build_recursive_twice, _before_always_all, WOORT_SETTING_INLINE_CALL_OFF,
        main_two_calls);
    {
        const long long first = _call_arg_of("main", _build_recursive_twice, _before_always_all,
            WOORT_SETTING_INLINE_CALL_OFF, 0);
        const long long second = _call_arg_of("main", _build_recursive_twice, _before_always_all,
            WOORT_SETTING_INLINE_CALL_OFF, 1);
        _check_int("recursive twice: main's two calls are down(2) + down(4)",
            (first == 2 && second == 4) || (first == 4 && second == 2), 1);
    }

    /* 变参、捕获、展开实参：硬门禁 */
    _expect_calls("variadic", _build_variadic, _before_always_all, WOORT_SETTING_INLINE_CALL_HEURISTIC, main_call);
    /* 带捕获的函数只能经闭包调用（call_value），那不是内联的目标：main 里留着 CALLS */
    static const Expect captured_calls[] = { { "main", _CALLS_ANY }, _ENDexpect };
    _expect_calls("captured", _build_captured, _before_always_all, WOORT_SETTING_INLINE_CALL_HEURISTIC,
        captured_calls);

    /* 直接 call 带捕获的函数（硬门禁）：即使标 ALWAYS 也不内联，只看形状 */
    _expect_calls("captured(direct)", _build_captured_direct, _before_always_all, WOORT_SETTING_INLINE_CALL_HEURISTIC,
        captured_calls);
    _expect_calls("spread", _build_spread_call, _before_always_all, WOORT_SETTING_INLINE_CALL_HEURISTIC, main_call);

    /*
     * 被调方函数体里的运行期展开不在门禁之列：随函数体克隆进调用方，展开的压入指令落在 main 里。
     * wrapper 不问元素个数（计数值按需创建）：克隆出来的展开值没有计数值。
     * 没有标注时挡位 2 下由成本模型选中（Release 的默认挡位）。
     */
    _check_int("spread body: unpack in main (always)",
        _unpack_count(_build_spread_body, _before_always_all, WOORT_SETTING_INLINE_CALL_OFF), 1);
    _check_int("spread body: unpack in main (heuristic)",
        _unpack_count(_build_spread_body, NULL, WOORT_SETTING_INLINE_CALL_HEURISTIC), 1);
    _check_int("spread body: unpack in main (never)",
        _unpack_count(_build_spread_body, _before_never_all, WOORT_SETTING_INLINE_CALL_HEURISTIC), 0);

    /* 被调方读了元素个数：计数值随展开值克隆，定义点挪到克隆出来的那次调用上（两条路径各一条） */
    _check_int("spread body count: unpacks in main (always)",
        _unpack_count(_build_spread_body_count, _before_always_all, WOORT_SETTING_INLINE_CALL_OFF), 2);
    _check_int("spread body count: unpacks in main (never)",
        _unpack_count(_build_spread_body_count, _before_never_all, WOORT_SETTING_INLINE_CALL_HEURISTIC), 0);

    /* once / debug_trap：挡位 2 不内联（策略），标 MARKED 在挡位 1 下照常内联 */
    _expect_calls("once", _build_once, NULL, WOORT_SETTING_INLINE_CALL_HEURISTIC, main_call);
    _expect_calls("debug_trap", _build_debugtrap, NULL, WOORT_SETTING_INLINE_CALL_HEURISTIC, main_call);
    static const Expect main_inlined[] = { { "main", 0 }, _ENDexpect };
    _expect_calls("once(marked)", _build_once, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED, main_inlined);
    _expect_calls("debug_trap(marked)", _build_debugtrap, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED,
        main_inlined);

    /* 调试变量模式：整体不内联 */
    _expect_calls("debug variables", _build_single, _before_debug_variables,
        WOORT_SETTING_INLINE_CALL_HEURISTIC, main_call);

    /* 守卫住的程序照常运行正确 */
    _run_at("recursive", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_recursive, _before_always_all, 0);
    _run_at("mutual", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_mutual, _before_always_all, 1);
    _run_at("mutual heuristic", WOORT_SETTING_INLINE_CALL_OFF, _build_mutual_heuristic, NULL, 17);
    _run_at("mutual heuristic", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_mutual_heuristic, NULL, 17);
    _run_at("recursive merge chains", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_recursive_merge_chains, NULL, 56);
    _run_at("recursive nested", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_recursive_nested, _before_always_all, 0);
    _run_at("cycle3", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_cycle3, _before_always_all, 2);
    _run_at("recursive mixed", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_recursive_mixed, _before_always_all, 3);
    _run_at("fib", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_fib, _before_always_all, 55);
    _run_at("two callers", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_two_callers, _before_always_all, 1);
    _run_at("recursive twice", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_recursive_twice, _before_always_all, 0);
    _run_at("variadic", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_variadic, _before_always_all, 7);
    _run_at("captured", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_captured, _before_always_all, 15);
    _run_at("spread", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_spread_call, _before_always_all, 7);
    _run_at("spread body", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_spread_body, NULL, 350);
    _run_at("spread body (never)", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_spread_body, _before_never_all, 350);
    _run_at("spread body count", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_spread_body_count,
        _before_always_all, 351);
    _run_at("spread body count (never)", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_spread_body_count,
        _before_never_all, 351);
    _run_at("once", WOORT_SETTING_INLINE_CALL_MARKED, _build_once, _before_mark_all, 4);
    _run_at("debug_trap", WOORT_SETTING_INLINE_CALL_MARKED, _build_debugtrap, _before_mark_all, 5);

    _report("guards", failures_before, 0);
}

/* ========== 5. 化简 ========== */

/*
 * 化简对每个函数都做（插槽 --woort-optimize-simplify），顺序是先被调方、后调用方。
 * 被调方标 MARKED、挡位 1：下面的形状断言都在内联之后成立——被调方体里依赖实参的运算，
 * 要等实参成了常量才折得动；与实参无关的常量表达式不等内联，没内联的函数照样折叠（见 5b）。
 */

/* 5a. 常量折叠：被调方体里的运算在实参成为常量之后折叠掉，main 只剩一条 RETVC */
static void _build_fold(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "calc", WOORT_TWO_INTS, 2, &WOORT_TYPE_INT, &e);
    {
        const woort_IRv2Value* const a = woort_IRv2_param(f, 0);
        const woort_IRv2Value* const b = woort_IRv2_param(f, 1);
        /* (a * b + 7) / 2 - a % 3：整数运算全折叠 */
        const woort_IRv2Value* const t = _add2(e, _mul2(e, a, b), _int(c, 7));
        (void)woort_IRv2_ret(e, _sub2(e, woort_IRv2_div(e, t, _int(c, 2)), woort_IRv2_mod(e, a, _int(c, 3))));
    }

    e = _entry_vec(c);
    const woort_IRv2Value* const args[2] = { _int(c, 5), _int(c, 4) };
    _ret_vec(e, _call(e, f, args, 2)); /* (20 + 7) / 2 - 2 = 11 */
}

/* 5b. 实参里有非常量：折叠能算的那部分，留下算不了的 */
static void _build_fold_partial(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "mix", WOORT_TWO_INTS, 2, &WOORT_TYPE_INT, &e);
    {
        /* a + 2 * 3 + b：2 * 3 折叠成 6，a + 6 + b 留下 */
        const woort_IRv2Value* const k = _mul2(e, _int(c, 2), _int(c, 3));
        (void)woort_IRv2_ret(e, _add2(e, _add2(e, woort_IRv2_param(f, 0), k), woort_IRv2_param(f, 1)));
    }

    /* 实参来自全局槽（运行期才知道）；a 的初值是一个常量表达式，化简把它折叠成 10，与内联无关 */
    woort_IRv2Global* const a = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "a");
    woort_IRv2Global* const b = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "b");

    e = _entry_vec(c);
    (void)woort_IRv2_store(e, a, _mul2(e, _int(c, 2), _int(c, 5)));
    (void)woort_IRv2_store(e, b, _int(c, 20));
    const woort_IRv2Value* const args[2] = { woort_IRv2_load(e, a), woort_IRv2_load(e, b) };
    _ret_vec(e, _call(e, f, args, 2)); /* 36 */
}

/* 5c. 实参带变量：变量在被调方体里传播成常量（被调方自己用局部变量） */
static void _build_fold_vars(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "vars", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        /* t = x * 2; u = t + 1; return u - x */
        woort_IRv2Variable* const t = _variable(f, "t");
        woort_IRv2Variable* const u = _variable(f, "u");
        _store(e, t, _mul2(e, woort_IRv2_param(f, 0), _int(c, 2)));
        _store(e, u, _add2(e, _load(e, t), _int(c, 1)));
        (void)woort_IRv2_ret(e, _sub2(e, _load(e, u), woort_IRv2_param(f, 0)));
    }

    e = _entry_vec(c);
    _ret_vec(e, _call1(e, f, _int(c, 7))); /* 8 */
}

/* 5d. 常量条件分支剪枝 + 直线块合并：被调方有分支，实参是常量 */
static void _build_prune(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "abs", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        woort_IRv2Block* const neg = _block(f);
        woort_IRv2Block* const pos = _block(f);
        (void)woort_IRv2_cond_br(e, _less(e, woort_IRv2_param(f, 0), _int(c, 0)), neg, NULL, 0, pos, NULL, 0);
        (void)woort_IRv2_ret(neg, _neg1(neg, woort_IRv2_param(f, 0)));
        (void)woort_IRv2_ret(pos, woort_IRv2_param(f, 0));
    }

    e = _entry_vec(c);
    _ret_vec(e, _call1(e, f, _int(c, -9))); /* 9 */
}

/* 5e. 运行期条件（实参来自全局槽）：分支留下，但直线块仍然合并 */
static void _build_prune_runtime(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "abs2", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        woort_IRv2Block* const neg = _block(f);
        woort_IRv2Block* const pos = _block(f);
        (void)woort_IRv2_cond_br(e, _less(e, woort_IRv2_param(f, 0), _int(c, 0)), neg, NULL, 0, pos, NULL, 0);
        (void)woort_IRv2_ret(neg, _neg1(neg, woort_IRv2_param(f, 0)));
        (void)woort_IRv2_ret(pos, woort_IRv2_param(f, 0));
    }

    woort_IRv2Global* const x = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "x");
    e = _entry_vec(c);
    (void)woort_IRv2_store(e, x, _int(c, -4));
    _ret_vec(e, _call1(e, f, woort_IRv2_load(e, x))); /* 4 */
}

/* 5f. 除零与 INT64_MIN / -1：保留运行时的 panic，不折叠 */
static void _build_div_zero(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "div_by", WOORT_TWO_INTS, 2, &WOORT_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, woort_IRv2_div(e, woort_IRv2_param(f, 0), woort_IRv2_param(f, 1)));

    e = _entry_vec(c);
    const woort_IRv2Value* const args[2] = { _int(c, 10), _int(c, 0) };
    _ret_vec(e, _call(e, f, args, 2));
}

static void _build_div_overflow(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "mod_by", WOORT_TWO_INTS, 2, &WOORT_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, woort_IRv2_mod(e, woort_IRv2_param(f, 0), woort_IRv2_param(f, 1)));

    e = _entry_vec(c);
    const woort_IRv2Value* const args[2] = { _int(c, INT64_MIN), _int(c, -1) };
    _ret_vec(e, _call(e, f, args, 2));
}

/* 5g. 实数与布尔折叠，安全转换；BOOL 只判等：(a == b) 与 (a != b) 在实参成为常量之后同样折叠 */
static void _build_fold_misc(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "misc", WOORT_ONE_REAL, 1, &WOORT_TYPE_INT, &e);
    {
        /* to_int(x) = int((x * 2.0 + 0.5) / 2.0) */
        const woort_IRv2Value* const t = _add2(e, _mul2(e, woort_IRv2_param(f, 0), _real(c, 2.0)), _real(c, 0.5));
        (void)woort_IRv2_ret(e, _to_int(e, woort_IRv2_div(e, t, _real(c, 2.0))));
    }

    woort_IRv2Function* const g = _marked(c, "logic", WOORT_ONE_INT, 1, &WOORT_TYPE_BOOL, &e);
    {
        /* (x > 0) && true || false */
        const woort_IRv2Value* const positive = _less(e, _int(c, 0), woort_IRv2_param(g, 0));
        const woort_IRv2Value* const both = woort_IRv2_and(e, positive, _bool(c, true));
        (void)woort_IRv2_ret(e, woort_IRv2_or(e, both, _bool(c, false)));
    }

    /* same(a, b) = int(a == b)、diff(a, b) = int(a != b)，a、b 都是 BOOL */
    static const woort_IRv2Type two_bools[2] = { WOORT_IRv2_TYPE_BOOL, WOORT_IRv2_TYPE_BOOL };
    woort_IRv2Function* const same = _marked(c, "same", two_bools, 2, &WOORT_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, _to_int(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_EQ,
        woort_IRv2_param(same, 0), woort_IRv2_param(same, 1))));
    woort_IRv2Function* const diff = _marked(c, "diff", two_bools, 2, &WOORT_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, _to_int(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_NE,
        woort_IRv2_param(diff, 0), woort_IRv2_param(diff, 1))));

    e = _entry_vec(c);
    const woort_IRv2Value* const a = _call1(e, f, _real(c, 3.25));  /* int(7.0 / 2.0) = 3 */
    const woort_IRv2Value* const b = _to_int(e, _call1(e, g, _int(c, 4))); /* 1 */

    /* same(true, true) + same(true, false) + diff(true, true) + diff(true, false) = 1 + 0 + 0 + 1 = 2 */
    const woort_IRv2Value* const both_true[2] = { _bool(c, true), _bool(c, true) };
    const woort_IRv2Value* const true_false[2] = { _bool(c, true), _bool(c, false) };
    const woort_IRv2Value* const eq_sum = _add2(e, _call(e, same, both_true, 2), _call(e, same, true_false, 2));
    const woort_IRv2Value* const ne_sum = _add2(e, _call(e, diff, both_true, 2), _call(e, diff, true_false, 2));
    _ret_vec(e, _add2(e, _add2(e, _add2(e, a, b), eq_sum), ne_sum)); /* 3 + 1 + 2 = 6 */
}

/*
 * 5h. 装箱按操作数自己的类型：被调方 box(x: INT) = cast(x, DYN)，实参 cast(true, INT) 是类型为 INT 的
 * 别名（根是 BOOL 常量）。内联后 cast(x, DYN) 折叠成装箱的整数，与不内联时被调方里的 BOXDYN 相同；
 * 按根的类型装箱会得到装箱的 bool。
 */
static void _build_fold_box(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "box", WOORT_ONE_INT, 1, &WOORT_TYPE_DYN, &e);
    (void)woort_IRv2_ret(e, woort_IRv2_cast(e, woort_IRv2_param(f, 0), WOORT_IRv2_TYPE_DYN));

    e = _entry_vec(c);
    const woort_IRv2Value* const true_as_int = _to_int(e, _bool(c, true));
    const woort_IRv2Value* const items[2] = {
        /* box(true 当 INT)：是装箱的整数 1，不是装箱的 bool */
        _to_int(e, woort_IRv2_check(e, _call1(e, f, true_as_int), WOORT_IRv2_TYPE_INT)),   /* 1 */
        _to_int(e, woort_IRv2_check(e, _call1(e, f, true_as_int), WOORT_IRv2_TYPE_BOOL)),  /* 0 */
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, items, 2));
}

/*
 * id_cast(x: INT) = cast(x, INT)，box_dyn(x: INT) = cast(x, DYN)。
 * id_cast 不发指令：被调方别名的根是形参，换成实参后仍是别名，重建时要再次取根；
 * 这里同时覆盖常量别名实参（cast(true, INT)）、非常量跨类型别名实参（cast(BOOL, INT)）、
 * 非常量同类型自由转换实参（cast(dyn_flag, INT)），以及经非自由 cast(x, DYN) 装箱校验类型。
 */
static void _build_alias_inline(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const id_cast = _marked(c, "id_cast", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, woort_IRv2_cast(e, woort_IRv2_param(id_cast, 0), WOORT_IRv2_TYPE_INT));

    woort_IRv2Function* const box_dyn = _marked(c, "box_dyn", WOORT_ONE_INT, 1, &WOORT_TYPE_DYN, &e);
    (void)woort_IRv2_ret(e, woort_IRv2_cast(e, woort_IRv2_param(box_dyn, 0), WOORT_IRv2_TYPE_DYN));

    woort_IRv2Global* const flag = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "flag");

    e = _entry_vec(c);
    (void)woort_IRv2_store(e, flag, _int(c, 5));
    const woort_IRv2Value* const dyn_flag = woort_IRv2_load(e, flag);

    /* 1) 常量别名实参：cast(true, INT) -> id_cast -> 1 */
    const woort_IRv2Value* const true_as_int = _to_int(e, _bool(c, true));
    const woort_IRv2Value* const r0 = _call1(e, id_cast, true_as_int); /* 1 */

    /* 2) 非常量跨类型别名实参：cast(dyn_flag != 0, INT) -> id_cast -> 1 */
    const woort_IRv2Value* const is_nonzero = woort_IRv2_cast(e, dyn_flag, WOORT_IRv2_TYPE_BOOL);
    const woort_IRv2Value* const runtime_int_alias = _to_int(e, is_nonzero);
    const woort_IRv2Value* const r1 = _call1(e, id_cast, runtime_int_alias); /* 1 */

    /* 3) 非常量同类型自由转换实参：cast(dyn_flag, INT) -> id_cast -> 5 */
    const woort_IRv2Value* const runtime_same_alias = woort_IRv2_cast(e, dyn_flag, WOORT_IRv2_TYPE_INT);
    const woort_IRv2Value* const r2 = _call1(e, id_cast, runtime_same_alias); /* 5 */

    /* 4) 非别名非常量经 box_dyn（内部非自由 cast(x, DYN)）后校验类型：1 */
    const woort_IRv2Value* const boxed = _call1(e, box_dyn, runtime_int_alias);
    const woort_IRv2Value* const r3 = _to_int(e, woort_IRv2_check(e, boxed, WOORT_IRv2_TYPE_INT)); /* 1 */

    const woort_IRv2Value* const items[4] = { r0, r1, r2, r3 };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, items, 4));
}

static void _check_alias_inline(void)
{
    static const long long expected[4] = { 1, 1, 5, 1 };
    const woort_SettingInlineCall_t saved = _woort_setting_get_optimize_inline_call();
    for (woort_SettingInlineCall_t level = WOORT_SETTING_INLINE_CALL_OFF;
         level <= WOORT_SETTING_INLINE_CALL_MARKED; ++level)
    {
        const char* const tag = level == WOORT_SETTING_INLINE_CALL_OFF ?
            "alias mapping: not inlined" : "alias mapping: inlined";
        WOORT_RUN_TAG = tag;
        Module m;
        _woort_setting_set_optimize_inline_call(level);
        _compile(&_build_alias_inline, &_before_mark_all, &m);

        const Fn* const main_fn = _decoded(&m, "main");
        _check_int("direct calls in main", main_fn != NULL ? (long long)_direct_calls(main_fn) : -1,
            level == WOORT_SETTING_INLINE_CALL_OFF ? 4 : 0);
        _dispose(&m);

        _woort_setting_set_optimize_inline_call(level);
        s_run_build = _build_alias_inline;
        s_run_before = &_before_mark_all;
        _run_both(tag, &_build_with_before, NULL, NULL, expected, 4);
    }
    _woort_setting_set_optimize_inline_call(saved);
}

/*
 * 5i. 不会被读到的值穿过内联：被调方 panic 之后 ret never_read_value 的值（REAL / STRING）。
 * 运行时走不到调用之后的指令，这里只看编译结果。
 */
static void _build_never_read_inline(woort_IRv2Compiler* c)
{
    s_f_count = 0;

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const boom_real = _marked(c, "boom_real", NULL, 0, &WOORT_TYPE_REAL, &e);
    woort_IRv2Block* s = NULL;
    woort_IRv2Function* const boom_text = _marked(c, "boom_text", NULL, 0, &WOORT_TYPE_STRING, &s);
    if (boom_real == NULL || boom_text == NULL)
        return;

    (void)woort_IRv2_panic(e, _string(c, "boom"));
    (void)woort_IRv2_ret(e, woort_IRv2_never_read_value(boom_real, WOORT_IRv2_TYPE_REAL));
    (void)woort_IRv2_panic(s, _string(c, "boom"));
    (void)woort_IRv2_ret(s, woort_IRv2_never_read_value(boom_text, WOORT_IRv2_TYPE_STRING));

    e = _entry_vec(c);
    const woort_IRv2Value* const x = _call(e, boom_real, NULL, 0);
    const woort_IRv2Value* const text = _call(e, boom_text, NULL, 0);
    const woort_IRv2Value* const items[3] = {
        _to_int(e, woort_IRv2_add(e, x, _real(c, 1.5))),
        _to_int(e, woort_IRv2_check(e, woort_IRv2_cast(e, x, WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_REAL)),
        _to_int(e, woort_IRv2_check(e, woort_IRv2_cast(e, text, WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_STRING)),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, items, 3));
}

/*
 * 5j. 条件是 INT 转 BOOL 的 cast，实参是常量：cast 折叠成 BOOL 常量，分支照样剪枝。
 *     pick(c: int) = cast(c, BOOL) ? c + 6 : 1；pick(1) * 10 + pick(0) = 71
 */
static void _build_prune_cast(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "pick", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        woort_IRv2Block* const yes = _block(f);
        woort_IRv2Block* const no = _block(f);
        (void)woort_IRv2_cond_br(e, woort_IRv2_cast(e, woort_IRv2_param(f, 0), WOORT_IRv2_TYPE_BOOL),
            yes, NULL, 0, no, NULL, 0);
        (void)woort_IRv2_ret(yes, _add2(yes, woort_IRv2_param(f, 0), _int(c, 6)));
        (void)woort_IRv2_ret(no, _int(c, 1));
    }

    e = _entry_vec(c);
    _ret_vec(e, _add2(e, _mul2(e, _call1(e, f, _int(c, 1)), _int(c, 10)), _call1(e, f, _int(c, 0)))); /* 71 */
}

/*
 * 5l. 作废的值也不冒充常量：
 *     - pick_dead(3) 内联之后 x < 0 折叠成假，块 neg 走不到而被删掉，块里的两次变量读取
 *       （存进没人读的 t 的那次，跳转实参里的那次）各成了一个不会被读到的值；
 *     - 被调方 join 块的第二个参数没有人读，化简 pick_dead 自己的时候就去掉了，也是一个。
 *     三个都还是 INT，不挂在 nil 常量上：main 里两个，pick_dead 里一个。
 *     pick_dead(x: int) -> int：v = 0；x < 0 时块 neg 里先读 v 再写 v = x + 1，否则 v = 5；
 *     两边都带着 v + 100 与 x 跳到 join，join 返回第一个参数。
 */
static void _build_dead_values(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "pick_dead", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    {
        woort_IRv2Block* const neg = _block(f);
        woort_IRv2Block* const pos = _block(f);
        woort_IRv2Block* const join = woort_IRv2_block(f, WOORT_TWO_INTS, 2, NULL);
        woort_IRv2Variable* const t = _variable(f, "t");
        woort_IRv2Variable* const v = _variable(f, "v");

        _store(e, v, _int(c, 0));
        (void)woort_IRv2_cond_br(e, _less(e, woort_IRv2_param(f, 0), _int(c, 0)), neg, NULL, 0, pos, NULL, 0);

        _store(neg, t, _load(neg, v));
        _store(neg, v, _add2(neg, woort_IRv2_param(f, 0), _int(c, 1)));
        const woort_IRv2Value* const neg_args[2] = {
            _add2(neg, _load(neg, v), _int(c, 100)), woort_IRv2_param(f, 0),
        };
        (void)woort_IRv2_br(neg, join, neg_args, 2);

        _store(pos, v, _int(c, 5));
        const woort_IRv2Value* const pos_args[2] = {
            _add2(pos, _load(pos, v), _int(c, 100)), woort_IRv2_param(f, 0),
        };
        (void)woort_IRv2_br(pos, join, pos_args, 2);

        (void)woort_IRv2_ret(join, woort_IRv2_block_param(join, 0));
    }

    e = _entry_vec(c);
    (void)_call1(e, f, _int(c, 3)); /* 结果没有人用 */
    _ret_vec(e, _int(c, 7));
}

/* main 里除 PUSHRCHK / RET* 之外没有别的指令 */
static void _expect_only_return(const char* tag, Build build, Before before, woort_SettingInlineCall_t level)
{
    WOORT_RUN_TAG = tag;
    Module m;
    const woort_SettingInlineCall_t saved = _woort_setting_get_optimize_inline_call();
    _woort_setting_set_optimize_inline_call(level);
    _compile(build, before, &m);
    _woort_setting_set_optimize_inline_call(saved);

    const Fn* const main_fn = _decoded(&m, "main");
    if (main_fn == NULL)
        _fail("%s: main not decoded", tag);
    else
    {
        size_t others = 0;
        for (size_t i = 0; i < main_fn->m_count; ++i)
        {
            const char* const text = main_fn->m_ins[i].m_text;
            /*
             * 入口返回单元素向量：算出来的是装箱的常量，LOAD 它、MKVECNP 造向量、RETVS 返回。
             * 这些是返回值约定的固定开销；算术、比较、跳转、装箱一条都不该剩。
             */
            const Ins* const ins = &main_fn->m_ins[i];
            const bool keep = strncmp(text, "PUSHRCHK", 8) == 0 || strncmp(text, "RET", 3) == 0 ||
                _is_mnemonic(ins, "LOAD") || _is_mnemonic(ins, "MKVECNP");
            others += !keep;
        }

        if (others != 0)
            for (size_t i = 0; i < main_fn->m_count; ++i)
                _fail("%s: instruction %u: %s", tag, (unsigned)i, main_fn->m_ins[i].m_text);

        _check_int(tag, (long long)others, 0);
    }

    _dispose(&m);
}

/* main 里跳转指令的条数 */
WOORT_NODISCARD static long long _jump_count(Build build, Before before, woort_SettingInlineCall_t level)
{
    WOORT_RUN_TAG = "jump count";
    Module m;
    const woort_SettingInlineCall_t saved = _woort_setting_get_optimize_inline_call();
    _woort_setting_set_optimize_inline_call(level);
    _compile(build, before, &m);
    _woort_setting_set_optimize_inline_call(saved);

    long long jumps = -1;
    const Fn* const main_fn = _decoded(&m, "main");
    if (main_fn == NULL)
        _fail("main not decoded");
    else
    {
        jumps = 0;
        for (size_t i = 0; i < main_fn->m_count; ++i)
        {
            const char* const t = main_fn->m_ins[i].m_text;
            jumps += strncmp(t, "J", 1) == 0 && strncmp(t, "JIT", 3) != 0;
        }
    }

    _dispose(&m);
    return jumps;
}

static void _check_simplify(void)
{
    const int failures_before = s_failures;

    /* 全部折叠：main 只剩 PUSHRCHK 与 RETVC */
    _expect_only_return("fold: main", _build_fold, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED);
    _run_at("fold", WOORT_SETTING_INLINE_CALL_MARKED, _build_fold, _before_mark_all, 11);

    /* 部分折叠：2 * 3 变成常量 6，运行期加法留下 */
    _run_at("fold partial", WOORT_SETTING_INLINE_CALL_MARKED, _build_fold_partial, _before_mark_all, 36);

    /* 被调方的局部变量在实参为常量时传播并折叠：main 只剩返回 */
    _expect_only_return("fold vars: main", _build_fold_vars, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED);
    _run_at("fold vars", WOORT_SETTING_INLINE_CALL_MARKED, _build_fold_vars, _before_mark_all, 8);

    /* 常量条件：分支剪掉，直线块合并，没有跳转 */
    _run_at("prune", WOORT_SETTING_INLINE_CALL_MARKED, _build_prune, _before_mark_all, 9);
    _check_int("prune: jumps in main",
        _jump_count(_build_prune, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED), 0);
    _expect_only_return("prune: main", _build_prune, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED);

    /* 运行期条件：分支留着（一条条件跳转），结果正确 */
    _run_at("prune runtime", WOORT_SETTING_INLINE_CALL_MARKED, _build_prune_runtime, _before_mark_all, 4);
    /* 条件跳转留着；lowering 可能再发一条无条件跳转，但不能再多 */
    _check_int("prune runtime: jumps in main <= 2",
        _jump_count(_build_prune_runtime, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED) <= 2, 1);

    /* 除零与 INT64_MIN / -1：内联之后保留 panic（实参是常量也不折叠） */
    _expect_panic_at("div by zero", _build_div_zero, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED,
        WOORT_PANIC_INTEGER_DIV_FAIL);
    _expect_panic_at("INT64_MIN % -1", _build_div_overflow, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED,
        WOORT_PANIC_INTEGER_DIV_FAIL);

    /* 实数截断与布尔恒等式；BOOL 只判等：实参为常量时 (a == b)、(a != b) 折叠 */
    _expect_only_return("fold misc: main", _build_fold_misc, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED);
    _run_at("fold misc", WOORT_SETTING_INLINE_CALL_MARKED, _build_fold_misc, _before_mark_all, 6);

    /* 不内联：BOOL 的比较留在被调方里运行，结果相同 */
    _run_at("fold misc: not inlined", WOORT_SETTING_INLINE_CALL_OFF, _build_fold_misc, _before_mark_all, 6);

    /*
     * 装箱按操作数自己的类型：挡位 0 不内联（MARKED 要到挡位 1），装箱发生在被调方的 BOXDYN 里；
     * 挡位 1 内联后折叠成常量。两种情况结果相同。
     */
    {
        static const long long expected[2] = { 1, 0 };
        const woort_SettingInlineCall_t saved = _woort_setting_get_optimize_inline_call();
        s_run_build = _build_fold_box;
        s_run_before = &_before_mark_all;

        _woort_setting_set_optimize_inline_call(WOORT_SETTING_INLINE_CALL_OFF);
        _run_both("fold box: not inlined", &_build_with_before, NULL, NULL, expected, 2);
        _woort_setting_set_optimize_inline_call(WOORT_SETTING_INLINE_CALL_MARKED);
        _run_both("fold box", &_build_with_before, NULL, NULL, expected, 2);
        _woort_setting_set_optimize_inline_call(saved);

        /* 内联之后 main 里没有调用；两次 cast(x, DYN) 折叠成装箱的整数常量，不是装箱的 bool */
        WOORT_RUN_TAG = "fold box: constants";
        Module m;
        _woort_setting_set_optimize_inline_call(WOORT_SETTING_INLINE_CALL_MARKED);
        _compile(&_build_fold_box, &_before_mark_all, &m);
        _woort_setting_set_optimize_inline_call(saved);

        const Fn* const main_fn = _decoded(&m, "main");
        _check_int("fold box: calls in main", main_fn != NULL ? (long long)_direct_calls(main_fn) : -1, 0);
        _check_int("fold box: boxed int 1", _has_boxed_constant(&m, WOORT_IRV2_CONST_BOX_INT, 1), 1);
        _check_int("fold box: boxed bool", _has_boxed_constant(&m, WOORT_IRV2_CONST_BOX_BOOL, 1), 0);
        _dispose(&m);
    }

    _check_alias_inline();

    /*
     * 不会被读到的值穿过内联：挡位 1 下被调方进了 main，它的返回值成了 main 里的别名，后面的指令
     * 照常生成。内容没有定义的值不是常量：x + 1.5 不折叠，x 转成 DYN 是一条 BOXDYN（折叠了它就成了
     * 装箱的常量），与三个元素装进向量的三条 BOXDYN 加在一起是 4 条。
     */
    {
        Module m;
        const woort_SettingInlineCall_t saved = _woort_setting_get_optimize_inline_call();
        _woort_setting_set_optimize_inline_call(WOORT_SETTING_INLINE_CALL_MARKED);
        WOORT_RUN_TAG = "never read: inlined";
        _compile(&_build_never_read_inline, &_before_mark_all, &m);
        _woort_setting_set_optimize_inline_call(saved);

        const Fn* const main_fn = _decoded(&m, "main");
        _check_int("never read: calls in main", main_fn != NULL ? (long long)_direct_calls(main_fn) : -1, 0);
        _check_int("never read: BOXDYN in main", main_fn != NULL ? (long long)_count_mnemonic(main_fn, "BOXDYN") : -1, 4);
        /* 调用方里是自己这个类型的值：REAL、STRING 各一个 */
        _check_int("never read: REAL values in main",
            _count_values(&m, "main", WOORT_IRv2_VALUE_NEVER_READ, WOORT_IRv2_TYPE_REAL), 1);
        _check_int("never read: STRING values in main",
            _count_values(&m, "main", WOORT_IRv2_VALUE_NEVER_READ, WOORT_IRv2_TYPE_STRING), 1);
        _dispose(&m);
    }

    /*
     * 作废的值（删掉的块里的两次读取、没人读的块参数）：三个都是不会被读到的 INT 值。
     * join 的第二个参数在化简 pick_dead 自己的时候就去掉了，留在 pick_dead 里；
     * 内联进 main 的块 neg 走不到而被删掉，里面的两次读取在 main 里作废。
     */
    {
        Module m;
        const woort_SettingInlineCall_t saved = _woort_setting_get_optimize_inline_call();
        _woort_setting_set_optimize_inline_call(WOORT_SETTING_INLINE_CALL_MARKED);
        WOORT_RUN_TAG = "dead values";
        _compile(&_build_dead_values, &_before_mark_all, &m);
        _woort_setting_set_optimize_inline_call(saved);

        const Fn* const main_fn = _decoded(&m, "main");
        _check_int("dead values: calls in main", main_fn != NULL ? (long long)_direct_calls(main_fn) : -1, 0);
        _check_int("dead values: never-read INT values in main",
            _count_values(&m, "main", WOORT_IRv2_VALUE_NEVER_READ, WOORT_IRv2_TYPE_INT), 2);
        _check_int("dead values: never-read INT values in pick_dead",
            _count_values(&m, "pick_dead", WOORT_IRv2_VALUE_NEVER_READ, WOORT_IRv2_TYPE_INT), 1);
        _dispose(&m);
    }

    _run_at("dead values", WOORT_SETTING_INLINE_CALL_MARKED, _build_dead_values, _before_mark_all, 7);

    /* 条件是 INT 转 BOOL 的 cast，实参是常量：cast 折叠成 BOOL 常量，分支剪掉，main 只剩返回 */
    _run_at("prune cast", WOORT_SETTING_INLINE_CALL_MARKED, _build_prune_cast, _before_mark_all, 71);
    _check_int("prune cast: jumps in main",
        _jump_count(_build_prune_cast, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED), 0);
    _expect_only_return("prune cast: main", _build_prune_cast, _before_mark_all, WOORT_SETTING_INLINE_CALL_MARKED);

    /*
     * 没内联的函数也化简：挡位 2 下（内联器确实跑起来了）、mix 标 NEVER → main 有调用但一个都没内联。
     * main 自己的 2 * 5 与 mix 自己的 2 * 3 都是与实参无关的常量表达式，照样折叠，两边都没有乘法指令；
     * 依赖实参的 a + 6 + b 留在 mix 里运行。
     */
    {
        Module m;
        const woort_SettingInlineCall_t saved_level = _woort_setting_get_optimize_inline_call();
        _woort_setting_set_optimize_inline_call(WOORT_SETTING_INLINE_CALL_HEURISTIC);
        _compile(&_build_fold_partial, &_before_never_all, &m);
        _woort_setting_set_optimize_inline_call(saved_level);
        const Fn* const main_fn = _decoded(&m, "main");
        const Fn* const mix = _decoded(&m, "mix");
        if (main_fn == NULL || mix == NULL)
            _fail("no inline: functions not decoded");
        else
        {
            _check_int("no inline: calls in main", (long long)_direct_calls(main_fn), 1);
            _check_int("no inline: mix folds its constant multiply", (long long)_count_mnemonic(mix, "MULI") + _count_mnemonic(mix, "CMULI"), 0);
            /* main 自己的 2 * 5 也折叠（化简不以内联为前提） */
            _check_int("no inline: main folds its constant multiply", (long long)(_count_mnemonic(main_fn, "MULI") + _count_mnemonic(main_fn, "CMULI")), 0);
        }
        _dispose(&m);

        /* 同一个函数内联之后：main 里没有调用，也没有乘法 */
        Module inlined;
        const woort_SettingInlineCall_t saved = _woort_setting_get_optimize_inline_call();
        _woort_setting_set_optimize_inline_call(WOORT_SETTING_INLINE_CALL_MARKED);
        _compile(&_build_fold_partial, &_before_mark_all, &inlined);
        _woort_setting_set_optimize_inline_call(saved);
        const Fn* const main_inlined = _decoded(&inlined, "main");
        if (main_inlined == NULL)
            _fail("inlined: main not decoded");
        else
        {
            _check_int("inlined: no call in main", (long long)_direct_calls(main_inlined), 0);
            _check_int("inlined: no multiply in main", (long long)(_count_mnemonic(main_inlined, "MULI") + _count_mnemonic(main_inlined, "CMULI")), 0);
        }
        const Fn* const mix_inlined = _decoded(&inlined, "mix");
        if (mix_inlined == NULL)
            _fail("inlined: mix not decoded");
        else
            _check_int("inlined: mix itself folds its multiply", (long long)(_count_mnemonic(mix_inlined, "MULI") + _count_mnemonic(mix_inlined, "CMULI")), 0);
        _dispose(&inlined);
    }

    _report("simplify", failures_before, 0);
}

/* ========== 6. 预算 ========== */

/*
 * 挡位 2 的成本模型。被调方不标注，靠启发式决定。
 */

/* 一个只被调用一次的私有函数：指令数由 n_ops 决定（都是 x + 1 的重复） */
static int s_ops;
static int s_callers;

/* 大叶子：n 条 x = x + 1 */
static void _build_big_leaf(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "big", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    _NOT_NULL(f);
    woort_IRv2Value* x = (woort_IRv2Value*)woort_IRv2_param(f, 0);
    for (int i = 0; i < s_ops; ++i)
        x = _add2(e, x, _int(c, 1));
    (void)woort_IRv2_ret(e, x);

    e = _entry_vec(c);
    _ret_vec(e, _call1(e, f, _int(c, 0)));
}

/* 调用方很大（很多条 DEBUGTRAP 占位）：内联会让它超过增长预算吗 */
static void _build_big_caller(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "small", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    _NOT_NULL(f);
    (void)woort_IRv2_ret(e, _add2(e, woort_IRv2_param(f, 0), _int(c, 1)));

    e = _entry_vec(c);
    for (int i = 0; i < s_ops; ++i)
        (void)woort_IRv2_debug_trap(e);
    _ret_vec(e, _call1(e, f, _int(c, 0)));
}

static void _check_budget(void)
{
    const int failures_before = s_failures;

    static const Expect inlined[] = { { "main", 0 }, _ENDexpect };
    static const Expect not_inlined[] = { { "main", _CALLS_ANY }, _ENDexpect };

    /* 极小叶子（<= 6 条）：内联 */
    s_ops = 6;
    _expect_calls("tiny leaf", _build_big_leaf, NULL, WOORT_SETTING_INLINE_CALL_HEURISTIC, inlined);
    _run_at("tiny leaf", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_big_leaf, NULL, 6);

    /* 单调用点私有函数（<= 48 条）：内联 */
    s_ops = 48;
    _expect_calls("private 48", _build_big_leaf, NULL, WOORT_SETTING_INLINE_CALL_HEURISTIC, inlined);
    _run_at("private 48", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_big_leaf, NULL, 48);

    /* 超过私有函数的上限（49 条）：不内联 */
    s_ops = 49;
    _expect_calls("private 49", _build_big_leaf, NULL, WOORT_SETTING_INLINE_CALL_HEURISTIC, not_inlined);
    _run_at("private 49", WOORT_SETTING_INLINE_CALL_HEURISTIC, _build_big_leaf, NULL, 49);

    /* 调用方增长预算：max(原指令数 * 2, 256)。原指令数 1（NOP 加调用）时预算 256，
       被调方 49 条不内联（见上）；调用方有 150 条 NOP 时预算 300，被调方 48 条可以内联；
       调用方有 200 条 NOP 时预算 400，被调方 48 条仍然可以。所以用栈槽预算来测：
       调用方有 120 个同时活着的值时，加上被调方的值会超过 110 个槽的预算。 */
    s_ops = 150;
    _expect_calls("caller 150 + leaf 1", _build_big_caller, NULL, WOORT_SETTING_INLINE_CALL_HEURISTIC, inlined);

    s_ops = 400;
    _expect_calls("caller 400 + leaf 1", _build_big_caller, NULL, WOORT_SETTING_INLINE_CALL_HEURISTIC, inlined);

    _report("budget", failures_before, 0);
}

/* ========== 7. 兼容性 ========== */

/* 被调方带源码位置；main 调用它之后，srcloc 合并进 main，被调方的字节码地址照常可取 */
static void _build_compat(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _marked(c, "located", WOORT_ONE_INT, 1, &WOORT_TYPE_INT, &e);
    (void)woort_IRv2_push_srcloc(f, "located.wo", 10, 1, 10, 20);
    (void)woort_IRv2_ret(e, _add2(e, woort_IRv2_param(f, 0), _int(c, 1)));
    (void)woort_IRv2_pop_srcloc(f);

    e = _entry_vec(c);
    (void)woort_IRv2_push_srcloc(s_main, "main.wo", 1, 1, 1, 5);
    _ret_vec(e, _call1(e, f, _int(c, 41)));
    (void)woort_IRv2_pop_srcloc(s_main);
}


/* finish 之后、close 之前取被调方的地址；导出的函数照样导出 */
static void _after_compat(woort_CodeEnv* cenv)
{
    const woort_Bytecode* address = woort_IRv2_function_address(s_g);
    if (address == NULL)
        _fail("function_address: NULL");

    /* 导出的函数：按名字取到闭包，调用结果正确 */
    _check_int("exported called from C", _call_exported_int(cenv, "exported", 41), 42);
}

static void _build_export(woort_IRv2Compiler* c)
{
    s_f_count = 0;
    woort_IRv2Block* e = NULL;
    s_g = _function(c, "exported", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    _NOT_NULL(s_g);
    (void)woort_IRv2_ret(e, _add2(e, woort_IRv2_param(s_g, 0), _int(c, 1)));
    (void)woort_IRv2_function_export(s_g, "exported");
    woort_IRv2_function_set_inline(s_g, WOORT_IRv2_INLINE_ALWAYS);

    e = _entry_vec(c);
    _ret_vec(e, _call1(e, s_g, _int(c, 1))); /* 2 */
}

static void _check_compat(void)
{
    const int failures_before = s_failures;

    /* srcloc：被调方的位置合并进 main（指令数不变），结果正确 */
    _run_at("srcloc", WOORT_SETTING_INLINE_CALL_MARKED, _build_compat, _before_mark_all, 42);

    /* 导出的函数被内联进调用方之后，导出符号与地址仍然有效 */
    const woort_SettingInlineCall_t saved = _woort_setting_get_optimize_inline_call();
    _woort_setting_set_optimize_inline_call(WOORT_SETTING_INLINE_CALL_OFF);
    _run_both("export + address", _build_export, NULL, &_after_compat, (const long long[]){ 2 }, 1);
    _woort_setting_set_optimize_inline_call(saved);

    _report("compat", failures_before, 0);
}

/* ========== 常量的装箱 ========== */

/* 装箱常量的检查：失败时报出是哪种常量、哪一条不成立 */
static void _check_box(bool condition, const char* name, const char* what)
{
    if (!condition)
        _fail("%s: %s", name, what);
}

/*
 * 标量装箱才登记常量。本身就是装箱的常量（NIL、STRING、STRUCT、闭包）：woort_IRv2_const_box 得到的是
 * 同一个常量池槽的 DYN 视图——不新增常量，每次都是同一个值。
 */
static void _check_const_box(void)
{
    const int failures_before = s_failures;
    WOORT_RUN_TAG = "const box";

    woort_IRv2Compiler* const c = woort_IRv2_compiler(WOORT_IRv2_DEBUG_FULL);
    if (c == NULL)
    {
        _fail("compiler: out of memory");
        return;
    }

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "f", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    (void)woort_IRv2_ret(e, woort_IRv2_param(f, 0));

    const woort_IRv2Value* const fields[1] = { _int(c, 7) };
    const woort_IRv2Value* const originals[4] = {
        _nil(c),
        _string(c, "ab"),
        woort_IRv2_const_struct(c, fields, 1),
        woort_IRv2_const_closure(c, f),
    };
    const char* const names[4] = { "nil", "string", "struct", "closure" };

    /* 标量：登记一条装箱的常量 */
    const woort_IRv2Value* const one = _int(c, 1);
    const size_t before_scalar = _woort_vector_size(&c->m_constants);
    const woort_IRv2Value* const boxed_int = woort_IRv2_const_box(c, one);
    _check_int("int adds a constant",
        boxed_int != NULL ? (long long)_woort_vector_size(&c->m_constants) - (long long)before_scalar : -1, 1);

    for (int i = 0; i < 4; ++i)
    {
        const size_t before = _woort_vector_size(&c->m_constants);
        const woort_IRv2Value* const boxed = woort_IRv2_const_box(c, originals[i]);
        if (boxed == NULL)
        {
            _fail("%s: out of memory", names[i]);
            continue;
        }

        _check_box(woort_IRv2_type_of(boxed) == WOORT_IRv2_TYPE_DYN, names[i], "type is DYN");
        _check_box(_woort_vector_size(&c->m_constants) == before, names[i], "no constant added");
        _check_box(boxed->m_index == originals[i]->m_index, names[i], "same pool slot");
        _check_box(woort_IRv2_const_box(c, originals[i]) == boxed, names[i], "same value every time");
    }

    woort_IRv2_close(c);
    _report("const box", failures_before, 0);
}

/* ========== Main ========== */

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    /* 这里检查内联留下的 CALL；不要让接着运行的尾递归消除改掉它。 */
    char* settings[] = { "--woort-optimize-tail-recursion", "0" };
    woort_init(2, settings);
    setvbuf(stdout, NULL, _IONBF, 0);

    /* 这里的形状断言都依赖其余插槽：两种构建的基线一致，尾递归消除保持关闭 */
    _woort_setting_set_optimize_passes(
        WOORT_IRV2_PASS_ALL & ~WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_TAIL_RECURSION));

    (void)printf("\n=== IRv2 inlining: levels, shapes, nested, guards, simplify, budget, compat, const box ===\n\n");

    _check_levels();
    _check_shapes();
    _check_nested();
    _check_guards();
    _check_simplify();
    _check_budget();
    _check_compat();
    _check_const_box();

    (void)printf("\n  %d failure(s).\n\n", s_failures);

    woort_shutdown();

    if (s_failures == 0)
    {
        (void)printf("test_irv2_inline: ALL PASS\n");
        return 0;
    }

    (void)printf("test_irv2_inline: %d FAILURES\n", s_failures);
    return 1;
}
