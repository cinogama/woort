/*
 * 容器构造指令的目的槽可以与源槽重叠：MKVEC / MKMAP / MKSTRUCT / MKCLOSURE / MKUNION
 * 及其 EXT、NP 变体和 PACKARG 都先把栈上的元素读完，最后才写目的槽。
 *
 * 字节码全部手工装配（src/woort_opcode_builder.h 的宏），写进用 IR 建好的占位函数
 * （只含 DEBUGTRAP 占位指令）的代码区。需要访问 CodeEnv 的代码区与 IR 函数的代码偏移，内部头会引入
 * 完整版 woort_Value 定义，因此本翻译单元以 WOORT_IMPL 方式包含公共头（同
 * test_ir_ldidstbox.c）。
 *
 * 每个用例各跑两遍：解释器，以及 woort_CodeEnv_jit 之后（JIT 默认只在 Release 构建
 * 开启，是否真的走了 JIT 由 cenv->m_jit_linked 报告）。目的槽依次取每一个元素槽：
 * 指令若先写目的槽再读元素，读到的就是刚写入的容器自己。各变体的读法：
 *   1. MKVEC / MKSTRUCT 一族 —— 3 个元素，目的槽依次取 3 个元素槽；
 *   2. MKMAP 一族 —— 2 对键值（值、键、值、键），目的槽依次取 4 个槽；
 *   3. MKCLOSURE 一族 —— 捕获 3 个值，目的槽依次取 3 个捕获槽；
 *   4. MKUNION 一族 —— 负载读进一个槽，目的槽就取这个槽；
 *   5. PACKARG —— 变参函数把 3 个剩余参数收成向量，目的槽依次取这 3 个参数槽，
 *      跳过计数分别取 0 与 1。
 */
#define WOORT_IMPL
#include "woort.h"

#include "woort_codeenv.h"
#include "woort_gc_closure_types.h"
#include "woort_ir_compiler.h"
#include "woort_ir_function.h"
#include "woort_opcode.h"
#include "woort_opcode_builder.h"
#include "woort_vm.h"

#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ========== 用例表 ========== */

typedef enum Kind
{
    WOORT_KIND_MKVEC, WOORT_KIND_MKVECEXT, WOORT_KIND_MKVECNP,
    WOORT_KIND_MKMAP, WOORT_KIND_MKMAPEXT, WOORT_KIND_MKMAPNP,
    WOORT_KIND_MKSTRUCT, WOORT_KIND_MKSTRUCTEXT, WOORT_KIND_MKSTRUCTNP,
    WOORT_KIND_MKCLOSURE, WOORT_KIND_MKCLOSURENP,
    WOORT_KIND_MKUNION, WOORT_KIND_MKUNIONEXT,
    WOORT_KIND_PACKARG,
    WOORT_KIND_COUNT

} Kind;

static const char* const WOORT_KIND_NAME[WOORT_KIND_COUNT] = {
    "MKVEC", "MKVECEXT", "MKVECNP",
    "MKMAP", "MKMAPEXT", "MKMAPNP",
    "MKSTRUCT", "MKSTRUCTEXT", "MKSTRUCTNP",
    "MKCLOSURE", "MKCLOSURENP",
    "MKUNION", "MKUNIONEXT",
    "PACKARG",
};

/* 每种指令目的槽可选的位置个数 */
static const int WOORT_KIND_POSITIONS[WOORT_KIND_COUNT] = {
    3, 3, 3,
    4, 4, 4,
    3, 3, 3,
    3, 3,
    1, 1,
    3,
};

#define PACWOORT_KIND_REST_COUNT 3
#define PACWOORT_KIND_SKIP_COUNT 2
#define UNION_ID 9
#define UNION_PAYLOAD 1

/* 装箱整数常量：0..2 是向量元素 / map 的值 / 剩余参数，3..4 是 map 的键 */
#define BOX_N 5
static const woort_Int WOORT_BOX_VALUE[BOX_N] = { 1000, 1001, 1002, 10, 20 };

/* 普通整数常量：下标即数值（结构体字段、捕获值、联合的负载、实参个数） */
#define INT_N 8

static int s_failures = 0;
static int s_jit_linked_runs = 0;
static int s_jit_requested_runs = 0;

WOORT_NODISCARD static int _fail(const char* tag, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    (void)printf("FAIL %s: ", tag);
    (void)vprintf(fmt, ap);
    (void)printf("\n");
    va_end(ap);
    ++s_failures;
    return 1;
}

/* ========== 手工装配的字节码 ========== */

#define CODE_MAX_WORDS 32

typedef struct Code
{
    woort_Bytecode m_words[CODE_MAX_WORDS];
    size_t m_count;

} Code;

static void _w(Code* c, woort_Bytecode bc)
{
    assert(c->m_count < CODE_MAX_WORDS);
    c->m_words[c->m_count++] = bc;
}

/* 带扩展字的指令的第二个字 */
static void _ex(Code* c, uint32_t ex)
{
    _w(c, (woort_Bytecode)ex);
}

/* LOAD [SB + slot] = G[k] */
static void _load(Code* c, woort_IRConstantIndex k, int slot)
{
    _w(c, _woort_OpCode_LOAD((uint32_t)k, (int8_t)slot));
}

/* 返回 [SB + slot] */
static void _ret_slot(Code* c, int slot)
{
    _w(c, _woort_OpCode_RETVS((int16_t)slot));
}

/*
 * main：把元素放进 sp 之上的槽，执行一条构造指令，目的槽取第 p 个元素槽，返回结果。
 */
static void _build_main(Code* c, Kind kind, int p, int skip, woort_IRConstantIndex c_callee,
    const woort_IRConstantIndex* c_box, const woort_IRConstantIndex* c_int)
{
    switch (kind)
    {
    case WOORT_KIND_MKVEC:
    case WOORT_KIND_MKVECEXT:
    case WOORT_KIND_MKVECNP:
    case WOORT_KIND_MKSTRUCT:
    case WOORT_KIND_MKSTRUCTEXT:
    case WOORT_KIND_MKSTRUCTNP:
    {
        /*
         * PUSHRCHK 4：sp = SB-4。MKVEC / MKSTRUCT 读 sp[1..3] = SB-3..SB-1，第 e 个元素
         * 落在 datas[e]，放在 SB-1-e；第 p 个元素槽即 SB-1-p。
         */
        const int is_vec = (kind <= WOORT_KIND_MKVECNP);
        const woort_IRConstantIndex* const elem = is_vec ? c_box : (c_int + 1);
        const int dst = -1 - p;

        _w(c, _woort_OpCode_PUSHRCHK(4));
        for (int e = 0; e < 3; ++e)
            _load(c, elem[e], -1 - e);

        switch (kind)
        {
        case WOORT_KIND_MKVEC:      _w(c, _woort_OpCode_MKVEC(3, (int16_t)dst)); break;
        case WOORT_KIND_MKVECEXT:   _w(c, _woort_OpCode_MKVECEXT((int16_t)dst)); _ex(c, 3); break;
        case WOORT_KIND_MKVECNP:    _w(c, _woort_OpCode_MKVECNP(3, (int16_t)dst)); break;
        case WOORT_KIND_MKSTRUCT:   _w(c, _woort_OpCode_MKSTRUCT(3, (int16_t)dst)); break;
        case WOORT_KIND_MKSTRUCTEXT:_w(c, _woort_OpCode_MKSTRUCTEXT((int16_t)dst)); _ex(c, 3); break;
        default:           _w(c, _woort_OpCode_MKSTRUCTNP(3, (int16_t)dst)); break;
        }

        _ret_slot(c, dst);
        break;
    }
    case WOORT_KIND_MKMAP:
    case WOORT_KIND_MKMAPEXT:
    case WOORT_KIND_MKMAPNP:
    {
        /*
         * PUSHRCHK 5：sp = SB-5。第 i 对的值在 sp[1 + 2i]、键在 sp[2 + 2i]，
         * 即 SB-4 起依次是 值0、键0、值1、键1；第 p 个槽即 SB-4+p。
         */
        const int dst = -4 + p;

        _w(c, _woort_OpCode_PUSHRCHK(5));
        _load(c, c_box[0], -4);
        _load(c, c_box[3], -3);
        _load(c, c_box[1], -2);
        _load(c, c_box[4], -1);

        if (kind == WOORT_KIND_MKMAP)
            _w(c, _woort_OpCode_MKMAP(2, (int16_t)dst));
        else if (kind == WOORT_KIND_MKMAPEXT)
        {
            _w(c, _woort_OpCode_MKMAPEXT((int16_t)dst));
            _ex(c, 2);
        }
        else
            _w(c, _woort_OpCode_MKMAPNP(2, (int16_t)dst));

        _ret_slot(c, dst);
        break;
    }
    case WOORT_KIND_MKCLOSURE:
    case WOORT_KIND_MKCLOSURENP:
    {
        /*
         * PUSHRCHK 4：sp = SB-4。捕获按 sp[1..3] = SB-3..SB-1 的顺序进 m_datas，
         * 第 k 个捕获放在 SB-3+k；第 p 个捕获槽即 SB-3+p。
         */
        const int dst = -3 + p;

        _w(c, _woort_OpCode_PUSHRCHK(4));
        for (int k = 0; k < 3; ++k)
            _load(c, c_int[1 + k], -3 + k);

        _w(c, kind == WOORT_KIND_MKCLOSURE
            ? _woort_OpCode_MKCLOSURE(3, (int16_t)dst)
            : _woort_OpCode_MKCLOSURENP(3, (int16_t)dst));
        _ex(c, (uint32_t)c_callee);

        _ret_slot(c, dst);
        break;
    }
    case WOORT_KIND_MKUNION:
    case WOORT_KIND_MKUNIONEXT:
    {
        _w(c, _woort_OpCode_PUSHRCHK(2));
        _load(c, c_int[UNION_PAYLOAD], -1);

        /* 负载槽就是目的槽 */
        if (kind == WOORT_KIND_MKUNION)
            _w(c, _woort_OpCode_MKUNION(UNION_ID, -1, -1));
        else
        {
            _w(c, _woort_OpCode_MKUNIONEXT(-1, -1));
            _ex(c, UNION_ID);
        }

        _ret_slot(c, -1);
        break;
    }
    case WOORT_KIND_PACKARG:
    {
        /*
         * 调用变参函数：PUSHRCHK (skip + n + 2)，sp = SB-(skip+n+2)，sp[1] 是实参个数
         * （固定参数 + 剩余参数），sp[2..] 依次是固定参数与剩余参数，然后 CALLC。
         */
        const int total = skip + PACWOORT_KIND_REST_COUNT;

        _w(c, _woort_OpCode_PUSHRCHK((uint32_t)(total + 2)));
        _load(c, c_int[total], -(total + 1));
        for (int a = 0; a < total; ++a)
        {
            /* 固定参数是普通整数，剩余参数是装箱整数 */
            if (a < skip)
                _load(c, c_int[0], -total + a);
            else
                _load(c, c_box[a - skip], -total + a);
        }
        _w(c, _woort_OpCode_CALLC((uint32_t)c_callee));
        _w(c, _woort_OpCode_RESULTNP(2)); /* 被调函数的结果直接写进 main 的返回值槽 */
        _w(c, _woort_OpCode_RET());
        break;
    }
    default:
        break;
    }
}

/* 变参函数：PACKARG skip -> 第 j 个剩余参数所在的槽，并返回它 */
static void _build_callee(Code* c, int skip, int j)
{
    const int slot = 4 + skip + j;

    _w(c, _woort_OpCode_PACKARG((uint16_t)skip, (int16_t)slot));
    _ret_slot(c, slot);
}

/* 占位函数的代码区里原本全是 DEBUGTRAP 占位指令；改写成 code，其余保持原样 */
static void _install(const woort_CodeEnv* cenv, const woort_IRFunction* f, const Code* code)
{
    woort_Bytecode* const words = (woort_Bytecode*)cenv->m_code_begin + f->m_code_offset;

    if (f->m_code_length < code->m_count)
    {
        (void)_fail("install", "code region of a placeholder function is too short (%llu < %llu)",
            (unsigned long long)f->m_code_length, (unsigned long long)code->m_count);
        return;
    }

    for (size_t i = 0; i < f->m_code_length; ++i)
    {
        if (words[i] != _woort_OpCode_DEBUGTRAP())
        {
            (void)_fail("install", "placeholder function is not all DEBUGTRAP at word %llu", (unsigned long long)i);
            return;
        }
    }

    for (size_t i = 0; i < code->m_count; ++i)
        words[i] = code->m_words[i];
}

/* ========== 环境 ========== */

typedef struct Ctx
{
    woort_IRCompiler* m_irc;
    woort_CodeEnv* m_cenv;
    woort_VMRuntime* m_vm;
    woort_IRFunction* m_main;
    woort_IRFunction* m_callee;

    woort_IRConstantIndex m_c_entry;
    woort_IRConstantIndex m_c_callee;
    woort_IRConstantIndex m_c_box[BOX_N];
    woort_IRConstantIndex m_c_int[INT_N];

} Ctx;

/* 占位函数：trap_count 条 DEBUGTRAP 占位指令 */
static void _add_placeholder(woort_IRCompiler* irc, size_t trap_count, woort_IRFunction** out_f)
{
    (void)woort_IRCompiler_add_function(irc, 0, 0, out_f);
    for (size_t i = 0; i < trap_count; ++i)
        (void)woort_IR_debugtrap(*out_f);
}

static void _ctx_new(Ctx* ctx)
{
    ctx->m_vm = NULL;

    ctx->m_irc = woort_IRCompiler_create();
    ctx->m_c_entry = woort_IRCompiler_add_constant(ctx->m_irc);
    ctx->m_c_callee = woort_IRCompiler_add_constant(ctx->m_irc);
    for (int i = 0; i < BOX_N; ++i)
        ctx->m_c_box[i] = woort_IRCompiler_add_constant(ctx->m_irc);
    for (int i = 0; i < INT_N; ++i)
        ctx->m_c_int[i] = woort_IRCompiler_add_constant(ctx->m_irc);

    _add_placeholder(ctx->m_irc, CODE_MAX_WORDS, &ctx->m_main);
    _add_placeholder(ctx->m_irc, 8, &ctx->m_callee);

    (void)woort_IRCompiler_finish(ctx->m_irc, &ctx->m_cenv);

    const woort_Bytecode* main_addr;
    const woort_Bytecode* callee_addr;
    (void)woort_CodeEnv_query_function(ctx->m_cenv, ctx->m_main, &main_addr);
    (void)woort_CodeEnv_query_function(ctx->m_cenv, ctx->m_callee, &callee_addr);

    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_script_closure(ctx->m_cenv, ctx->m_c_entry, main_addr);
    woort_CodeEnv_set_const_script_closure(ctx->m_cenv, ctx->m_c_callee, callee_addr);
    for (int i = 0; i < BOX_N; ++i)
        woort_CodeEnv_set_const_box_int(ctx->m_cenv, ctx->m_c_box[i], WOORT_BOX_VALUE[i]);
    for (int i = 0; i < INT_N; ++i)
        woort_CodeEnv_set_const_int(ctx->m_cenv, ctx->m_c_int[i], (woort_Int)i);
    if (locked) woort_GC_sync_marking_unlock();
}

static void _ctx_del(Ctx* ctx)
{
    if (ctx->m_vm != NULL)
    {
        (void)woort_VMRuntime_swap(NULL);
        woort_VMRuntime_destroy(ctx->m_vm);
    }
    woort_CodeEnv_drop(ctx->m_cenv);
    woort_IRCompiler_close(ctx->m_irc);
}

/* ========== 检查 ========== */

/* 向量的 3 个元素依次是装箱整数 base+0..base+2 */
static void _check_boxed_vector(const char* tag, woort_StackValue vec, woort_Int base)
{
    if (woort_unbox_type(vec) != WOORT_BOX_VALUE_TYPE_VEC)
    {
        (void)_fail(tag, "return value is not a vector (type %d)", (int)woort_unbox_type(vec));
        return;
    }

    if (woort_vec_len(vec) != 3)
    {
        (void)_fail(tag, "vector length %llu, expected 3", (unsigned long long)woort_vec_len(vec));
        return;
    }

    woort_StackValue elem;
    (void)woort_push_reserve(1, &elem);
    for (int i = 0; i < 3; ++i)
    {
        const bool got = woort_vec_get(elem, vec, (size_t)i);
        const woort_Int val = got ? woort_unbox_int(elem) : 0;

        if (!got || val != base + i)
        {
            (void)_fail(tag, "vec[%d] is %s%lld, expected %lld", i,
                got ? "" : "<missing>", (long long)val, (long long)(base + i));
        }
    }
    woort_pop(1);
}

/* 结构体的 n 个字段依次是 expect[0..n-1] */
static void _check_int_struct(const char* tag, woort_StackValue st, const woort_Int* expect, int n)
{
    if ((size_t)n != woort_struct_len(st))
    {
        (void)_fail(tag, "struct length %llu, expected %d", (unsigned long long)woort_struct_len(st), n);
        return;
    }

    woort_StackValue field;
    (void)woort_push_reserve(1, &field);
    for (int i = 0; i < n; ++i)
    {
        woort_struct_get(field, st, (size_t)i);
        const woort_Int val = woort_int(field);
        if (val != expect[i])
            (void)_fail(tag, "field[%d] is %lld, expected %lld", i, (long long)val, (long long)expect[i]);
    }
    woort_pop(1);
}

/* map：10 -> 1000，20 -> 1001 */
static void _check_map(const char* tag, woort_StackValue map)
{
    static const woort_Int keys[2] = { 10, 20 };
    static const woort_Int values[2] = { 1000, 1001 };

    if (woort_map_len(map) != 2)
    {
        (void)_fail(tag, "map length %llu, expected 2", (unsigned long long)woort_map_len(map));
        return;
    }

    woort_StackValue val;
    (void)woort_push_reserve(1, &val);
    for (int i = 0; i < 2; ++i)
    {
        const bool got = woort_map_get_by_int(val, map, keys[i]);
        const woort_Int got_val = got ? woort_unbox_int(val) : 0;
        if (!got || got_val != values[i])
        {
            (void)_fail(tag, "map[%lld] is %s%lld, expected %lld", (long long)keys[i],
                got ? "" : "<missing>", (long long)got_val, (long long)values[i]);
        }
    }
    woort_pop(1);
}

/* 闭包：捕获依次是 1、2、3，函数是常量里的脚本函数 */
static void _check_closure(const char* tag, const Ctx* ctx, woort_StackValue ret)
{
    /* woort_StackValue 是相对 sb 的下标，闭包实例只能从栈槽里取 */
    const woort_GCClosure_t* const closure = ctx->m_vm->m_sb[3 + ret].m_closure;

    if (closure == NULL)
    {
        (void)_fail(tag, "return value is not a closure");
        return;
    }

    if (closure->m_size != 3)
    {
        (void)_fail(tag, "closure captures %llu values, expected 3", (unsigned long long)closure->m_size);
        return;
    }

    if (closure->m_script_function == NULL)
        (void)_fail(tag, "closure has no script function");

    for (int i = 0; i < 3; ++i)
    {
        const woort_Int val = closure->m_datas[i].m_integer;
        if (val != (woort_Int)(1 + i))
            (void)_fail(tag, "capture[%d] is %lld, expected %d", i, (long long)val, 1 + i);
    }
}

/* ========== 运行 ========== */

static void _run_case(Kind kind, int p, int skip, int jit)
{
    char tag[96];
    const int failures_before = s_failures;

    if (kind == WOORT_KIND_PACKARG)
        (void)snprintf(tag, sizeof(tag), "%s skip=%d dst=arg[%d](%s)", WOORT_KIND_NAME[kind], skip, p,
            jit ? "jit" : "interpreter");
    else
        (void)snprintf(tag, sizeof(tag), "%s dst=slot[%d](%s)", WOORT_KIND_NAME[kind], p,
            jit ? "jit" : "interpreter");

    Ctx ctx;
    _ctx_new(&ctx);

    Code main_code;
    memset(&main_code, 0, sizeof(main_code));
    _build_main(&main_code, kind, p, skip, ctx.m_c_callee, ctx.m_c_box, ctx.m_c_int);

    Code callee_code;
    memset(&callee_code, 0, sizeof(callee_code));
    if (kind == WOORT_KIND_PACKARG)
        _build_callee(&callee_code, skip, p);
    else
        _w(&callee_code, _woort_OpCode_RET());

    _install(ctx.m_cenv, ctx.m_main, &main_code);
    _install(ctx.m_cenv, ctx.m_callee, &callee_code);

    if (jit)
    {
        ++s_jit_requested_runs;
        woort_CodeEnv_jit(ctx.m_cenv);
        if (ctx.m_cenv->m_jit_linked)
            ++s_jit_linked_runs;
    }

    (void)woort_VMRuntime_create(&ctx.m_vm);
    (void)woort_VMRuntime_swap(ctx.m_vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, ctx.m_cenv, ctx.m_c_entry);

    const woort_VmCallStatus st = woort_invoke(sv + 1, sv);
    if (st != WOORT_VM_CALL_STATUS_NORMAL)
    {
        (void)_fail(tag, "invoke status %d", (int)st);
    }
    else
    {
        switch (kind)
        {
        case WOORT_KIND_MKVEC:
        case WOORT_KIND_MKVECEXT:
        case WOORT_KIND_MKVECNP:
        case WOORT_KIND_PACKARG:
            _check_boxed_vector(tag, sv + 1, 1000);
            break;
        case WOORT_KIND_MKMAP:
        case WOORT_KIND_MKMAPEXT:
        case WOORT_KIND_MKMAPNP:
            _check_map(tag, sv + 1);
            break;
        case WOORT_KIND_MKSTRUCT:
        case WOORT_KIND_MKSTRUCTEXT:
        case WOORT_KIND_MKSTRUCTNP:
        {
            static const woort_Int fields[3] = { 1, 2, 3 };
            _check_int_struct(tag, sv + 1, fields, 3);
            break;
        }
        case WOORT_KIND_MKCLOSURE:
        case WOORT_KIND_MKCLOSURENP:
            _check_closure(tag, &ctx, sv + 1);
            break;
        case WOORT_KIND_MKUNION:
        case WOORT_KIND_MKUNIONEXT:
        {
            /* { id, 负载 } */
            const woort_Int fields[2] = { UNION_ID, UNION_PAYLOAD };
            _check_int_struct(tag, sv + 1, fields, 2);
            break;
        }
        default:
            break;
        }
    }

    woort_pop(2);

    if (s_failures == failures_before)
    {
        (void)printf("ok %s%s\n", tag,
            !jit ? "" : ctx.m_cenv->m_jit_linked ? " [jit linked]" : " [jit not linked]");
    }

    _ctx_del(&ctx);
}

/* ========== Main ========== */

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    woort_init(0, NULL);

    (void)printf("\n=== construct instructions: destination may overlap the elements ===\n\n");

    for (int jit = 0; jit < 2; ++jit)
    {
        for (int kind = 0; kind < WOORT_KIND_COUNT; ++kind)
        {
            if (kind == WOORT_KIND_PACKARG)
            {
                for (int skip = 0; skip < PACWOORT_KIND_SKIP_COUNT; ++skip)
                    for (int p = 0; p < PACWOORT_KIND_REST_COUNT; ++p)
                        _run_case((Kind)kind, p, skip, jit);
            }
            else
            {
                for (int p = 0; p < WOORT_KIND_POSITIONS[kind]; ++p)
                    _run_case((Kind)kind, p, 0, jit);
            }
        }
    }

    (void)printf("\n  %d failure(s). JIT linked in %d of %d requested runs.\n\n",
        s_failures, s_jit_linked_runs, s_jit_requested_runs);

    woort_shutdown();

    if (s_failures == 0)
    {
        (void)printf("test_cons_overlap: ALL PASS\n");
        return 0;
    }
    (void)printf("test_cons_overlap: %d FAILURES\n", s_failures);
    return 1;
}
