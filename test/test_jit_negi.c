#include "woort.h"
#include "woort_ir.h"

#include <stdio.h>
#include <stdint.h>

WOORT_NODISCARD static int _run_negi(woort_Int value, woort_Int expect)
{
    int failures = 0;

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c_main = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_val = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f_main;
    (void)woort_IRCompiler_add_function(irc, 0, 0, &f_main);
    {
        woort_IRValue* neg = woort_IRFunction_new_vreg(f_main);
        (void)woort_IR_NEGI(f_main, neg, woort_IRFunction_fetch_const(f_main, c_val));
        (void)woort_IR_ret(f_main, neg);
    }

    woort_CodeEnv* cenv;
    (void)woort_IRCompiler_finish(irc, &cenv);

    const woort_Bytecode* main_addr;
    (void)woort_CodeEnv_query_function(cenv, f_main, &main_addr);

    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_script_closure(cenv, c_main, main_addr);
    woort_CodeEnv_set_const_int(cenv, c_val, value);
    if (locked) woort_GC_sync_marking_unlock();

    woort_CodeEnv_jit(cenv);

    woort_VMRuntime* vm;
    (void)woort_VMRuntime_create(&vm);
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_main);
    const woort_VmCallStatus st = woort_invoke(sv + 1, sv);
    if (st != WOORT_VM_CALL_STATUS_NORMAL)
    {
        printf("FAIL negi(%lld): status=%d\n", (long long)value, (int)st);
        ++failures;
    }
    else
    {
        const woort_Int got = woort_int(sv + 1);
        if (got != expect)
        {
            printf("FAIL negi(%lld): expected %lld got %lld\n", (long long)value, (long long)expect, (long long)got);
            ++failures;
        }
    }

    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    return failures;
}

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    woort_init(0, NULL);

    int failures = 0;

    failures += _run_negi(0, 0);
    failures += _run_negi(42, -42);
    failures += _run_negi(-7, 7);
    failures += _run_negi(1, -1);
    failures += _run_negi(-1, 1);
    failures += _run_negi(1LL << 40, -(1LL << 40));
    failures += _run_negi(-(1LL << 40), 1LL << 40);
    failures += _run_negi(1LL << 62, -(1LL << 62));

    woort_shutdown(NULL, NULL);

    if (failures == 0)
    {
        printf("test_jit_negi: ALL PASS\n");
        return 0;
    }
    printf("test_jit_negi: %d FAILURES\n", failures);
    return 1;
}
