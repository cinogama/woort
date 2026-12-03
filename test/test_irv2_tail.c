/* IRv2 self-tail recursion: bytecode shape and interpreter/JIT results. */

#include "test_irv2_common.h"

#include "woort_disassembly.h"
#include "woort_ir_function.h"
#include "woort_irv2_core.h"
#include "woort_setting.h"

typedef struct _Shape
{
    const woort_IRv2Function* m_function;
    int m_calls_off;
    int m_calls_on;
} _Shape;

static _Shape g_shapes[8];
static size_t g_shape_count;
static int g_calls;
static int g_backedges;

static void _expect_shape(const woort_IRv2Function* f, int calls_off, int calls_on)
{
    if (g_shape_count == sizeof(g_shapes) / sizeof(g_shapes[0]))
    {
        _fail("too many functions to inspect");
        return;
    }
    g_shapes[g_shape_count++] = (_Shape){ f, calls_off, calls_on };
}

static int _count_opcode(const char* fmt, ...)
{
    /* The disassembler starts each instruction with its mnemonic. */
    g_calls += strncmp(fmt, "CALL", 4) == 0;
    g_backedges += strncmp(fmt, "JBCK", 4) == 0;
    return 0;
}

/* Use the common runner's pre-bootup hook, before JIT can rewrite CALL opcodes. */
static void _check_shapes(woort_CodeEnv* cenv)
{
    const bool enabled = g_woort_settings.m_optimize_tail_recursion;
    for (size_t i = 0; i < g_shape_count; ++i)
    {
        const _Shape* const s = &g_shapes[i];
        const woort_IRv2Function* const f = s->m_function;
        const woort_Bytecode* p = woort_IRv2_function_address(f);
        if (p == NULL || f->m_lir->m_code_length == 0)
        {
            _fail("%s: missing bytecode", f->m_name);
            continue;
        }

        const woort_Bytecode* const end = p + f->m_lir->m_code_length;
        g_calls = 0;
        g_backedges = 0;
        while (p < end)
        {
            const woort_Bytecode* const next = woort_disassembly(p, &_count_opcode);
            if (next <= p || next > end)
            {
                _fail("%s: invalid instruction range", f->m_name);
                break;
            }
            p = next;
        }

        const int calls = enabled ? s->m_calls_on : s->m_calls_off;
        const bool want_backedge = enabled && s->m_calls_on < s->m_calls_off;
        if (g_calls != calls || (g_backedges != 0) != want_backedge)
            _fail("%s: %d call(s), %d backedge(s); expected %d call(s) and %s backedge",
                f->m_name, g_calls, g_backedges, calls, want_backedge ? "a" : "no");
    }
    g_shape_count = 0;
    (void)cenv;
}

static void _split_zero(woort_IRv2Compiler* c, woort_IRv2Block* e, const woort_IRv2Value* n,
    woort_IRv2Block* base, woort_IRv2Block* step)
{
    (void)woort_IRv2_cond_br(e, woort_IRv2_cmp(e, WOORT_IRv2_PRED_EQ, n, _int(c, 0)),
        base, NULL, 0, step, NULL, 0);
}

/* sum(n, acc) = n == 0 ? acc : sum(n - 1, acc + n). */
static void _build_sum(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "sum", g_two_ints, 2, WOORT_IRv2_TYPE_INT, &e);
    _expect_shape(f, 1, 0);
    woort_IRv2Block* const base = _block(f);
    woort_IRv2Block* const step = _block(f);
    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const acc = woort_IRv2_param(f, 1);
    _split_zero(c, e, n, base, step);
    (void)woort_IRv2_ret(base, acc);
    const woort_IRv2Value* const next[2] = { _sub2(step, n, _int(c, 1)), _add2(step, acc, n) };
    (void)woort_IRv2_ret(step, woort_IRv2_call(step, f, next, 2));

    /* Exercise many more iterations once the recursive VM/JIT frames are gone. */
    const woort_Int depth = g_woort_settings.m_optimize_tail_recursion ? 200000 : 2000;
    (void)_entry(c, &e);
    const woort_IRv2Value* const result = _call2(e, f, _int(c, depth), _int(c, 7));
    (void)woort_IRv2_ret(e, woort_IRv2_mkvec(e, &result, 1));
}

/* swap(n, a, b) = n == 0 ? 10*a + b : swap(n - 1, b, a). */
static woort_IRv2Function* _make_swap(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT };
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "swap", params, 3, WOORT_IRv2_TYPE_INT, &e);
    _expect_shape(f, 1, 0);
    woort_IRv2Block* const base = _block(f);
    woort_IRv2Block* const step = _block(f);
    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const a = woort_IRv2_param(f, 1);
    const woort_IRv2Value* const b = woort_IRv2_param(f, 2);
    _split_zero(c, e, n, base, step);
    (void)woort_IRv2_ret(base, _add2(base, _mul2(base, _int(c, 10), a), b));
    const woort_IRv2Value* const next[3] = { _sub2(step, n, _int(c, 1)), b, a };
    (void)woort_IRv2_ret(step, woort_IRv2_call(step, f, next, 3));
    return f;
}

/* A fresh t is initialized on every entry. The tail arguments use old and new
 * reads of t and an alias of the original parameter (not an emitted CAST). */
static woort_IRv2Function* _make_locals(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "locals", g_two_ints, 2, WOORT_IRv2_TYPE_INT, &e);
    _expect_shape(f, 1, 0);
    woort_IRv2Variable* const t = _variable(f, "t");
    woort_IRv2Block* const base = _block(f);
    woort_IRv2Block* const step = _block(f);
    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const acc = _to_int(e, woort_IRv2_param(f, 1));
    _store(e, t, n);
    _split_zero(c, e, n, base, step);
    (void)woort_IRv2_ret(base, _add2(base, acc, _load(base, t)));

    const woort_IRv2Value* const old = _to_int(step, _load(step, t));
    _store(step, t, _int(c, -1));
    const woort_IRv2Value* const next_n = _sub2(step, n, _int(c, 1));
    const woort_IRv2Value* const next_acc = _add2(step, _add2(step, acc, old), _load(step, t));
    (void)woort_IRv2_ret(step, _call2(step, f, next_n, next_acc));
    return f;
}

static void _build_parameter_moves(woort_IRv2Compiler* c)
{
    const woort_IRv2Function* const swap = _make_swap(c);
    const woort_IRv2Function* const locals = _make_locals(c);
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    const woort_IRv2Value* const odd[3] = { _int(c, 7), _int(c, 2), _int(c, 3) };
    const woort_IRv2Value* const even[3] = { _int(c, 8), _int(c, 2), _int(c, 3) };
    const woort_IRv2Value* const results[3] = {
        woort_IRv2_call(e, swap, odd, 3), woort_IRv2_call(e, swap, even, 3),
        _call2(e, locals, _int(c, 5), _int(c, 3)),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mkvec(e, results, 3));
}

/* Two VOID tail sites, plus a site with observable code after the call.
 * mixed(5) visits 5 -> 3 -> 2 -> 1 -> 0, then appends 1 and 2 to the base's 7. */
static void _build_mixed(woort_IRv2Compiler* c)
{
    woort_IRv2Global* const out = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "out");
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "mixed", g_one_int, 1, WOORT_IRv2_TYPE_VOID, &e);
    _expect_shape(f, 3, 1);
    woort_IRv2Block* const base = _block(f);
    woort_IRv2Block* const step = _block(f);
    woort_IRv2Block* const unwind = _block(f);
    woort_IRv2Block* const tail = _block(f);
    woort_IRv2Block* const by_one = _block(f);
    woort_IRv2Block* const by_two = _block(f);
    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    _split_zero(c, e, n, base, step);
    (void)woort_IRv2_store(base, out, _int(c, 7));
    (void)woort_IRv2_ret(base, NULL);
    (void)woort_IRv2_cond_br(step, _less(step, n, _int(c, 3)), unwind, NULL, 0, tail, NULL, 0);
    (void)woort_IRv2_cond_br(tail, _less(tail, n, _int(c, 4)), by_one, NULL, 0, by_two, NULL, 0);

    (void)_call1(unwind, f, _sub2(unwind, n, _int(c, 1)));
    const woort_IRv2Value* const previous = woort_IRv2_load(unwind, out);
    const woort_IRv2Value* const digit = _add2(unwind, _mul2(unwind, previous, _int(c, 10)), n);
    (void)woort_IRv2_store(unwind, out, digit);
    (void)woort_IRv2_ret(unwind, NULL);
    (void)_call1(by_one, f, _sub2(by_one, n, _int(c, 1)));
    (void)woort_IRv2_ret(by_one, NULL);
    (void)_call1(by_two, f, _sub2(by_two, n, _int(c, 2)));
    (void)woort_IRv2_ret(by_two, NULL);

    (void)_entry(c, &e);
    (void)_call1(e, f, _int(c, 5));
    const woort_IRv2Value* const result = woort_IRv2_load(e, out);
    (void)woort_IRv2_ret(e, woort_IRv2_mkvec(e, &result, 1));
}

typedef enum _Guard
{
    VARIADIC, SPREAD, CALL_VALUE, DIFFERENT_RESULT, CAPTURED
} _Guard;

static woort_IRv2Function* _make_guard(woort_IRv2Compiler* c, const char* name, _Guard guard)
{
    woort_IRv2Block* e = NULL;
    const bool captured = guard == CAPTURED;
    woort_IRv2Function* const f = woort_IRv2_function(c, name, g_one_int, 1, guard == VARIADIC,
        captured ? g_one_int : NULL, captured ? 1 : 0, WOORT_IRv2_TYPE_INT, &e);
    _NOT_NULL(f);
    _expect_shape(f, 1, 1);
    woort_IRv2Block* const base = _block(f);
    woort_IRv2Block* const step = _block(f);
    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    _split_zero(c, e, n, base, step);
    (void)woort_IRv2_ret(base, _int(c, 11));

    const woort_IRv2Value* const next = _sub2(step, n, _int(c, 1));
    const woort_IRv2Value* result;
    if (guard == SPREAD)
    {
        const woort_IRv2Value* const vec = woort_IRv2_mkvec(step, &next, 1);
        result = _call1(step, f, woort_IRv2_spread(step, vec, 1, false));
    }
    else if (guard == CALL_VALUE)
        result = woort_IRv2_call_value(step, woort_IRv2_const_closure(c, f), WOORT_IRv2_TYPE_INT, &next, 1);
    else
        result = _call1(step, f, next);
    (void)woort_IRv2_ret(step, guard == DIFFERENT_RESULT ? n : result);
    return f;
}

static void _build_guards(woort_IRv2Compiler* c)
{
    const woort_IRv2Function* const variadic = _make_guard(c, "variadic", VARIADIC);
    const woort_IRv2Function* const spread = _make_guard(c, "spread", SPREAD);
    const woort_IRv2Function* const indirect = _make_guard(c, "call_value", CALL_VALUE);
    const woort_IRv2Function* const different = _make_guard(c, "different_result", DIFFERENT_RESULT);
    /* Direct calls to a captured function are only meaningful as a shape test. */
    (void)_make_guard(c, "captured", CAPTURED);
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    const woort_IRv2Value* const start = _int(c, 5);
    const woort_IRv2Value* const results[4] = {
        _call1(e, variadic, start), _call1(e, spread, start),
        _call1(e, indirect, start), _call1(e, different, start),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mkvec(e, results, 4));
}

static void _build_debug(woort_IRv2Compiler* c)
{
    woort_IRv2_set_debug_variables(c, true);
    _build_mixed(c);
    g_shapes[0].m_calls_on = g_shapes[0].m_calls_off;
}

static void _run_at(bool enabled)
{
    g_woort_settings.m_optimize_tail_recursion = enabled;
    (void)printf("\nTail recursion optimization %s:\n", enabled ? "on" : "off");
    const long long depth = enabled ? 200000 : 2000;
    const long long sum[] = { depth * (depth + 1) / 2 + 7 };
    static const long long moves[] = { 32, 23, 13 };
    static const long long mixed[] = { 712 };
    static const long long guards[] = { 11, 11, 11, 5 };
    _run_both("deep accumulator", &_build_sum, &_check_shapes, NULL, sum, 1);
    _run_both("swaps and locals", &_build_parameter_moves, &_check_shapes, NULL, moves, 3);
    _run_both("mixed tail and non-tail VOID sites", &_build_mixed, &_check_shapes, NULL, mixed, 1);
    _run_both("ineligible calls", &_build_guards, &_check_shapes, NULL, guards, 4);
    _run_both("debug variables", &_build_debug, &_check_shapes, NULL, mixed, 1);
}

int main(int argc, char** argv)
{
    woort_init(argc, argv);
    setvbuf(stdout, NULL, _IONBF, 0);
    g_run_tag = "tail recursion option";

#ifdef NDEBUG
    bool expected_setting = true;
#else
    bool expected_setting = false;
#endif
    for (int i = 1; i + 1 < argc; ++i)
        if (strcmp(argv[i], "--woort-optimize-tail-recursion") == 0)
            expected_setting = atoi(argv[++i]) != 0;
    const bool configured = g_woort_settings.m_optimize_tail_recursion;
    _check_int("default or runtime override", configured, expected_setting);

    /* Isolate the tail pass from the independently configurable inliner. */
    g_woort_settings.m_optimize_inline_call = WOORT_SETTING_INLINE_CALL_OFF;
    _run_at(configured);
    _run_at(!configured);

    woort_shutdown(NULL, NULL);
    (void)printf("\ntest_irv2_tail: %d failure(s)\n", g_failures);
    return g_failures != 0;
}
