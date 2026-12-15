/* IRv2 self-tail recursion: bytecode shape and interpreter/JIT results. */

#include "test_irv2_common.h"

#include "woort_disassembly.h"
#include "woort_ir_function.h"
#include "woort_irv2_core.h"
#include "woort_setting.h"

typedef struct Shape
{
    const woort_IRv2Function* m_function;
    int m_calls_off;
    int m_calls_on;
    const woort_IRv2Function* m_target; /* if set, all remaining calls must target this function */
} Shape;

static Shape s_shapes[8];
static size_t s_shape_count;
static int s_calls;
static int s_backedges;
static int s_wrong_target;
static const woort_IRv2Function* WOORT_TARGET;

/* The tail-recursion pass is one switchable slot: one bit of the pass mask. */
WOORT_NODISCARD static bool _tail_enabled(void)
{
    return (_woort_setting_get_optimize_passes() & WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_TAIL_RECURSION)) != 0;
}

static void _set_tail(bool enabled)
{
    const uint32_t bit = WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_TAIL_RECURSION);
    _woort_setting_set_optimize_passes(enabled ? (_woort_setting_get_optimize_passes() | bit)
                                                : (_woort_setting_get_optimize_passes() & ~bit));
}

static void _expect_calls_to(const woort_IRv2Function* f, int calls_off, int calls_on,
    /* OPTIONAL */ const woort_IRv2Function* target)
{
    if (s_shape_count == sizeof(s_shapes) / sizeof(s_shapes[0]))
    {
        _fail("too many functions to inspect");
        return;
    }
    s_shapes[s_shape_count++] = (Shape){ f, calls_off, calls_on, target };
}

static void _expect_shape(const woort_IRv2Function* f, int calls_off, int calls_on)
{
    _expect_calls_to(f, calls_off, calls_on, NULL);
}

WOORT_NODISCARD static int _count_opcode(const char* fmt, ...)
{
    /* The disassembler starts each instruction with its mnemonic. */
    if (strncmp(fmt, "CALL", 4) == 0)
    {
        ++s_calls;
        if (WOORT_TARGET != NULL)
        {
            if (strncmp(fmt, "CALLNWO ", 8) != 0)
                ++s_wrong_target;
            else
            {
                va_list ap;
                va_start(ap, fmt);
                s_wrong_target += va_arg(ap, uint32_t) != WOORT_TARGET->m_raw_const;
                va_end(ap);
            }
        }
    }
    s_backedges += strncmp(fmt, "JBCK", 4) == 0;
    return 0;
}

/* Use the common runner's pre-bootup hook, before JIT can rewrite CALL opcodes. */
static void _check_shapes(woort_CodeEnv* cenv)
{
    const bool enabled = _tail_enabled();
    for (size_t i = 0; i < s_shape_count; ++i)
    {
        const Shape* const s = &s_shapes[i];
        const woort_IRv2Function* const f = s->m_function;
        const woort_Bytecode* p = woort_IRv2_function_address(f);
        if (p == NULL || f->m_lir->m_code_length == 0)
        {
            _fail("%s: missing bytecode", f->m_name);
            continue;
        }

        const woort_Bytecode* const end = p + f->m_lir->m_code_length;
        s_calls = 0;
        s_backedges = 0;
        s_wrong_target = 0;
        WOORT_TARGET = s->m_target;
        while (p < end)
        {
            const woort_Bytecode* const next = _woort_disassembly(p, &_count_opcode);
            if (next <= p || next > end)
            {
                _fail("%s: invalid instruction range", f->m_name);
                break;
            }
            p = next;
        }

        const int calls = enabled ? s->m_calls_on : s->m_calls_off;
        const bool want_backedge = enabled && s->m_calls_on < s->m_calls_off;
        if (s_calls != calls || (s_backedges != 0) != want_backedge)
            _fail("%s: %d call(s), %d backedge(s); expected %d call(s) and %s backedge",
                f->m_name, s_calls, s_backedges, calls, want_backedge ? "a" : "no");
        if (s_wrong_target != 0)
            _fail("%s: %d call(s) did not target %s", f->m_name, s_wrong_target, s->m_target->m_name);
    }
    WOORT_TARGET = NULL;
    s_shape_count = 0;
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
    woort_IRv2Function* const f = _function(c, "sum", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &e);
    _expect_shape(f, 1, 0);
    woort_IRv2Block* const base = _block(f);
    woort_IRv2Block* const step = _block(f);
    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const acc = woort_IRv2_param(f, 1);
    _split_zero(c, e, n, base, step);
    (void)woort_IRv2_ret(base, acc);
    const woort_IRv2Value* const next[2] = { _sub2(step, n, _int(c, 1)), _add2(step, acc, n) };
    (void)woort_IRv2_ret(step, _call(step, f, next, 2));

    /* Exercise many more iterations once the recursive VM/JIT frames are gone. */
    const woort_Int depth = _tail_enabled() ? 200000 : 2000;
    (void)_entry(c, &e);
    const woort_IRv2Value* const result = _call2(e, f, _int(c, depth), _int(c, 7));
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, &result, 1));
}

/* swap(n, a, b) = n == 0 ? 10*a + b : swap(n - 1, b, a). */
WOORT_NODISCARD static woort_IRv2Function* _make_swap(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT };
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "swap", params, 3, WOORT_IRv2_TYPE_INT, &e);
    woort_IRv2Block* const base = _block(f);
    woort_IRv2Block* const step = _block(f);
    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const a = woort_IRv2_param(f, 1);
    const woort_IRv2Value* const b = woort_IRv2_param(f, 2);
    _split_zero(c, e, n, base, step);
    (void)woort_IRv2_ret(base, _add2(base, _mul2(base, _int(c, 10), a), b));
    const woort_IRv2Value* const next[3] = { _sub2(step, n, _int(c, 1)), b, a };
    (void)woort_IRv2_ret(step, _call(step, f, next, 3));
    return f;
}

/* A fresh t is initialized on every entry. The tail arguments use old and new
 * reads of t and an alias of the original parameter (not an emitted CAST). */
WOORT_NODISCARD static woort_IRv2Function* _make_locals(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "locals", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &e);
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
    _expect_calls_to(swap, 1, 0, swap);
    const woort_IRv2Function* const locals = _make_locals(c);
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    const woort_IRv2Value* const odd[3] = { _int(c, 7), _int(c, 2), _int(c, 3) };
    const woort_IRv2Value* const even[3] = { _int(c, 8), _int(c, 2), _int(c, 3) };
    const woort_IRv2Value* const results[3] = {
        _call(e, swap, odd, 3), _call(e, swap, even, 3),
        _call2(e, locals, _int(c, 5), _int(c, 3)),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 3));
}

/* Two tail sites of a function that returns nothing, plus a site with observable code after the call.
 * mixed(5) visits 5 -> 3 -> 2 -> 1 -> 0, then appends 1 and 2 to the base's 7. */
static void _build_mixed(woort_IRv2Compiler* c)
{
    woort_IRv2Global* const out = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "out");
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function_void(c, "mixed", WOORT_ONE_INT, 1, &e);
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

    _call1_none(unwind, f, _sub2(unwind, n, _int(c, 1)));
    const woort_IRv2Value* const previous = woort_IRv2_load(unwind, out);
    const woort_IRv2Value* const digit = _add2(unwind, _mul2(unwind, previous, _int(c, 10)), n);
    (void)woort_IRv2_store(unwind, out, digit);
    (void)woort_IRv2_ret(unwind, NULL);
    _call1_none(by_one, f, _sub2(by_one, n, _int(c, 1)));
    (void)woort_IRv2_ret(by_one, NULL);
    _call1_none(by_two, f, _sub2(by_two, n, _int(c, 2)));
    (void)woort_IRv2_ret(by_two, NULL);

    (void)_entry(c, &e);
    _call1_none(e, f, _int(c, 5));
    const woort_IRv2Value* const result = woort_IRv2_load(e, out);
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, &result, 1));
}

typedef enum Guard
{
    WOORT_GUARD_VARIADIC, WOORT_GUARD_SPREAD, WOORT_GUARD_CALL_VALUE, WOORT_GUARD_DIFFERENT_RESULT, WOORT_GUARD_CAPTURED
} Guard;

WOORT_NODISCARD static woort_IRv2Function* _make_guard(woort_IRv2Compiler* c, const char* name, Guard guard)
{
    woort_IRv2Block* e = NULL;
    const bool captured = guard == WOORT_GUARD_CAPTURED;
    woort_IRv2Function* const f = woort_IRv2_function(c, name, WOORT_ONE_INT, 1, guard == WOORT_GUARD_VARIADIC,
        captured ? WOORT_ONE_INT : NULL, captured ? 1 : 0, &WOORT_TYPE_INT, &e);
    _NOT_NULL(f);
    _expect_shape(f, 1, 1);
    woort_IRv2Block* const base = _block(f);
    woort_IRv2Block* const step = _block(f);
    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    _split_zero(c, e, n, base, step);
    (void)woort_IRv2_ret(base, _int(c, 11));

    const woort_IRv2Value* const next = _sub2(step, n, _int(c, 1));
    const woort_IRv2Value* result;
    if (guard == WOORT_GUARD_SPREAD)
    {
        const woort_IRv2Value* const vec = woort_IRv2_mk_vec(step, &next, 1);
        result = _call1(step, f, woort_IRv2_spread(step, vec, 1, false));
    }
    else if (guard == WOORT_GUARD_CALL_VALUE)
        result = _call_value(step, woort_IRv2_const_closure(c, f), WOORT_IRv2_TYPE_INT, &next, 1);
    else
        result = _call1(step, f, next);
    (void)woort_IRv2_ret(step, guard == WOORT_GUARD_DIFFERENT_RESULT ? n : result);
    return f;
}

static void _build_guards(woort_IRv2Compiler* c)
{
    const woort_IRv2Function* const variadic = _make_guard(c, "variadic", WOORT_GUARD_VARIADIC);
    const woort_IRv2Function* const spread = _make_guard(c, "spread", WOORT_GUARD_SPREAD);
    const woort_IRv2Function* const indirect = _make_guard(c, "call_value", WOORT_GUARD_CALL_VALUE);
    const woort_IRv2Function* const different = _make_guard(c, "different_result", WOORT_GUARD_DIFFERENT_RESULT);
    /* Direct calls to a captured function are only meaningful as a shape test. */
    (void)_make_guard(c, "captured", WOORT_GUARD_CAPTURED);
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    const woort_IRv2Value* const start = _int(c, 5);
    const woort_IRv2Value* const results[4] = {
        _call1(e, variadic, start), _call1(e, spread, start),
        _call1(e, indirect, start), _call1(e, different, start),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 4));
}

static void _build_debug(woort_IRv2Compiler* c)
{
    woort_IRv2_set_debug_variables(c, true);
    _build_mixed(c);
    s_shapes[0].m_calls_on = s_shapes[0].m_calls_off;
}

static void _run_at(bool enabled)
{
    _set_tail(enabled);
    (void)printf("\nTail recursion optimization %s:\n", enabled ? "on" : "off");
    const long long depth = enabled ? 200000 : 2000;
    const long long sum[] = { depth * (depth + 1) / 2 + 7 };
    static const long long moves[] = { 32, 23, 13 };
    static const long long mixed[] = { 712 };
    static const long long guards[] = { 11, 11, 11, 5 };
    _run_both("deep accumulator", &_build_sum, &_check_shapes, NULL, sum, 1);
    _run_both("swaps and locals", &_build_parameter_moves, &_check_shapes, NULL, moves, 3);
    _run_both("mixed tail and non-tail no-result sites", &_build_mixed, &_check_shapes, NULL, mixed, 1);
    _run_both("ineligible calls", &_build_guards, &_check_shapes, NULL, guards, 4);
    _run_both("debug variables", &_build_debug, &_check_shapes, NULL, mixed, 1);
}

/* A recursive body can be inlined into an outer caller once. The residual
 * calls still target the original function, not the outer caller's entry. */
static void _build_swap_calls(woort_IRv2Compiler* c, woort_IRv2InlineMode mode, bool inlined, bool debug)
{
    woort_IRv2_set_debug_variables(c, debug);
    woort_IRv2Function* const f = _make_swap(c);
    woort_IRv2_function_set_inline(f, mode);
    _expect_calls_to(f, 1, debug ? 1 : 0, f);

    woort_IRv2Block* e = NULL;
    const woort_IRv2Function* const main = _entry(c, &e);
    const int calls = inlined ? 2 : 3;
    _expect_calls_to(main, calls, calls, f);

    /* The zero-depth call disappears when the inliner folds the base case.
     * The other two sites each leave a call to swap with updated arguments. */
    const woort_IRv2Value* const a[3] = { _int(c, 7), _int(c, 2), _int(c, 3) };
    const woort_IRv2Value* const b[3] = { _int(c, 8), _int(c, 5), _int(c, 6) };
    const woort_IRv2Value* const z[3] = { _int(c, 0), _int(c, 4), _int(c, 9) };
    const woort_IRv2Value* const results[] = {
        _call(e, f, a, 3), _call(e, f, b, 3), _call(e, f, z, 3),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 3));
}

static void _build_inlined_swap(woort_IRv2Compiler* c)
{
    const woort_SettingInlineCall_t level = _woort_setting_get_optimize_inline_call();
    _build_swap_calls(c, level == WOORT_SETTING_INLINE_CALL_HEURISTIC ? WOORT_IRv2_INLINE_DEFAULT :
        WOORT_IRv2_INLINE_MARKED, level != WOORT_SETTING_INLINE_CALL_OFF, false);
}

static void _build_debug_swap(woort_IRv2Compiler* c)
{
    _build_swap_calls(c, WOORT_IRv2_INLINE_ALWAYS, false, true);
}

/* Inlining the forwarding half of a mutual cycle and simplifying its
 * continuation exposes a direct self call. Running tail elimination before
 * either step would miss it. */
static void _build_inlined_cycle(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type relay_types[] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT };
    woort_IRv2Block* e = NULL;
    woort_IRv2Block* relay_entry = NULL;
    woort_IRv2Function* const f = _function(c, "count", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &e);
    woort_IRv2Function* const relay = _function(c, "relay", relay_types, 3, WOORT_IRv2_TYPE_INT, &relay_entry);
    woort_IRv2_function_set_inline(f, WOORT_IRv2_INLINE_NEVER);
    woort_IRv2_function_set_inline(relay, WOORT_IRv2_INLINE_MARKED);
    const bool inlined = _woort_setting_get_optimize_inline_call() != WOORT_SETTING_INLINE_CALL_OFF;
    _expect_calls_to(f, 1, inlined ? 0 : 1, inlined ? f : relay);
    _expect_calls_to(relay, 1, 1, f);

    woort_IRv2Block* const relay_base = _block(relay);
    woort_IRv2Block* const relay_step = _block(relay);
    const woort_IRv2Value* const relay_acc = woort_IRv2_param(relay, 1);
    _split_zero(c, relay_entry, woort_IRv2_param(relay, 2), relay_base, relay_step);
    (void)woort_IRv2_ret(relay_base, relay_acc);
    (void)woort_IRv2_ret(relay_step, _call2(relay_step, f, woort_IRv2_param(relay, 0), relay_acc));

    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const acc = woort_IRv2_param(f, 1);
    woort_IRv2Block* const base = _block(f);
    woort_IRv2Block* const step = _block(f);
    _split_zero(c, e, n, base, step);
    (void)woort_IRv2_ret(base, acc);
    const woort_IRv2Value* const args[] = { _sub2(step, n, _int(c, 1)), _add2(step, acc, n), _int(c, 1) };
    (void)woort_IRv2_ret(step, _call(step, relay, args, 3));

    (void)_entry(c, &e);
    const woort_IRv2Value* const result = _call2(e, f, _int(c, 100), _int(c, 7));
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, &result, 1));
}

/* An inlined identity leaves an alias of the recursive result. This exposes
 * a tail site for the direct return, but not for the shared return block. */
WOORT_NODISCARD static woort_IRv2Function* _make_forwarded(woort_IRv2Compiler* c, woort_IRv2Function* identity,
    bool shared, bool inlined)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, shared ? "shared_return" : "direct_return",
        WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    woort_IRv2_function_set_inline(f, WOORT_IRv2_INLINE_NEVER);
    const int calls = inlined ? 1 : 2;
    _expect_calls_to(f, calls, inlined && !shared ? 0 : calls, inlined ? f : NULL);

    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    woort_IRv2Block* const base = _block(f);
    woort_IRv2Block* const step = _block(f);
    _split_zero(c, e, n, base, step);
    const woort_IRv2Value* const zero_result = _int(c, 17);
    const woort_IRv2Value* const recur = _call1(step, f, _sub2(step, n, _int(c, 1)));
    const woort_IRv2Value* const result = _call1(step, identity, recur);
    if (shared)
    {
        woort_IRv2Block* const join = woort_IRv2_block(f, WOORT_ONE_INT, 1, NULL);
        (void)woort_IRv2_br(base, join, &zero_result, 1);
        (void)woort_IRv2_br(step, join, &result, 1);
        (void)woort_IRv2_ret(join, woort_IRv2_block_param(join, 0));
    }
    else
    {
        (void)woort_IRv2_ret(base, zero_result);
        (void)woort_IRv2_ret(step, result);
    }
    return f;
}

static void _build_forwarded(woort_IRv2Compiler* c, woort_IRv2InlineMode mode, bool inlined)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const identity = _function(c, "identity", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    woort_IRv2_function_set_inline(identity, mode);
    (void)woort_IRv2_ret(e, woort_IRv2_param(identity, 0));
    const woort_IRv2Function* const direct = _make_forwarded(c, identity, false, inlined);
    const woort_IRv2Function* const shared = _make_forwarded(c, identity, true, inlined);
    (void)_entry(c, &e);
    const woort_IRv2Value* const results[] = { _call1(e, direct, _int(c, 9)), _call1(e, shared, _int(c, 9)) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

static void _build_forwarded_returns(woort_IRv2Compiler* c)
{
    _build_forwarded(c, WOORT_IRv2_INLINE_MARKED,
        _woort_setting_get_optimize_inline_call() != WOORT_SETTING_INLINE_CALL_OFF);
}

static void _build_forced_returns(woort_IRv2Compiler* c)
{
    _build_forwarded(c, WOORT_IRv2_INLINE_ALWAYS, true);
}

static void _run_inline_matrix(void)
{
    for (woort_SettingInlineCall_t level = WOORT_SETTING_INLINE_CALL_OFF;
         level <= WOORT_SETTING_INLINE_CALL_HEURISTIC; ++level)
    {
        _woort_setting_set_optimize_inline_call(level);
        for (int tail = 0; tail <= 1; ++tail)
        {
            _set_tail(tail != 0);
            (void)printf("\nInlining level %d, tail recursion %s:\n", (int)level, tail ? "on" : "off");
            _run_both("inlined recursive callee", &_build_inlined_swap, &_check_shapes, NULL,
                (const long long[]){ 32, 56, 49 }, 3);
            _run_both("inlining exposes self recursion", &_build_inlined_cycle, &_check_shapes, NULL,
                (const long long[]){ 5057 }, 1);
            _run_both("inlined direct and shared returns", &_build_forwarded_returns, &_check_shapes, NULL,
                (const long long[]){ 17, 17 }, 2);
            if (level == WOORT_SETTING_INLINE_CALL_OFF)
                _run_both("forced inline at level 0", &_build_forced_returns, &_check_shapes, NULL,
                    (const long long[]){ 17, 17 }, 2);
            if (level == WOORT_SETTING_INLINE_CALL_HEURISTIC)
                _run_both("debug variables block both optimizations", &_build_debug_swap,
                    &_check_shapes, NULL, (const long long[]){ 32, 56, 49 }, 3);
        }
    }
}

/*
 * Regression for the module-layer runner. The CFG analysis is one object shared by every function of the
 * module, and its buffers only grow: for the biggest function seen so far they are exactly full. Tail
 * elimination adds an entry block to that function, so the runner must point the analysis at the function
 * again (which resizes the buffers); only invalidating the results would recompute them past the end of
 * the buffers, which the Debug heap does not report once a later function grows them again.
 * _woort_IRv2_cfg_ensure asserts on a function with more blocks than the buffers hold, so without the
 * runner's reset this case asserts in Debug builds. A bigger function elsewhere in the module and inlining
 * the body into its caller both raise the capacity and hide the condition: main is one block, and the
 * function is never inlined, at every inlining level.
 */
static void _build_largest_function(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const f = _make_swap(c);
    woort_IRv2_function_set_inline(f, WOORT_IRv2_INLINE_NEVER);
    _expect_calls_to(f, 1, 0, f);

    /* swap(4, 2, 3) visits 4 -> 3 -> 2 -> 1 -> 0 and returns 10 * 2 + 3. */
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    const woort_IRv2Value* const args[3] = { _int(c, 4), _int(c, 2), _int(c, 3) };
    const woort_IRv2Value* const result = _call(e, f, args, 3);
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, &result, 1));
}

static void _run_largest_function(void)
{
    _set_tail(true);
    for (woort_SettingInlineCall_t level = WOORT_SETTING_INLINE_CALL_OFF;
         level <= WOORT_SETTING_INLINE_CALL_HEURISTIC; ++level)
    {
        _woort_setting_set_optimize_inline_call(level);
        (void)printf("\nTail recursion on the largest function, inlining level %d:\n", (int)level);
        _run_both("tail recursion on the largest function", &_build_largest_function, &_check_shapes, NULL,
            (const long long[]){ 23 }, 1);
    }
}

int main(int argc, char** argv)
{
    woort_init(argc, argv);
    setvbuf(stdout, NULL, _IONBF, 0);
    WOORT_RUN_TAG = "tail recursion option";

    /* 只测尾递归这一项：其余优化显式打开，两种构建的基线一致 */
    const uint32_t tail_bit = WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_TAIL_RECURSION);
    _woort_setting_set_optimize_passes(
        (WOORT_IRV2_PASS_ALL & ~tail_bit) | (_woort_setting_get_optimize_passes() & tail_bit));

#ifdef NDEBUG
    bool expected_setting = true;
#else
    bool expected_setting = false;
#endif
    for (int i = 1; i + 1 < argc; ++i)
        if (strcmp(argv[i], "--woort-optimize-tail-recursion") == 0)
            expected_setting = atoi(argv[++i]) != 0;
    const bool configured = _tail_enabled();
    _check_int("default or runtime override", configured, expected_setting);

    /* Isolate the tail pass from the independently configurable inliner. */
    _woort_setting_set_optimize_inline_call(WOORT_SETTING_INLINE_CALL_OFF);
    _run_at(configured);
    _run_at(!configured);
    _run_inline_matrix();
    _run_largest_function();

    woort_shutdown();
    (void)printf("\ntest_irv2_tail: %d failure(s)\n", s_failures);
    return s_failures != 0;
}
