#include "woort.h"
#include "woort_ir.h"

#include <stdio.h>

#define FUNC_COUNT 16

WOORT_NODISCARD static int _run_multi_function_jumps(void)
{
    int failures = 0;

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c0 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c1 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_limit[FUNC_COUNT];
    woort_IRConstantIndex c_entry[FUNC_COUNT];
    woort_IRFunction* funcs[FUNC_COUNT];

    for (int k = 0; k < FUNC_COUNT; ++k)
    {
        c_limit[k] = woort_IRCompiler_add_constant(irc);
        c_entry[k] = woort_IRCompiler_add_constant(irc);

        woort_IRFunction* f;
        if (!woort_IRCompiler_add_function(irc, 0, 0, &f))
        {
            printf("FAIL multi_function_jumps: add_function %d\n", k);
            ++failures;
            woort_IRCompiler_close(irc);
            return failures;
        }
        funcs[k] = f;

        woort_IRValue* i = woort_IRFunction_new_vreg(f);
        woort_IRValue* acc = woort_IRFunction_new_vreg(f);
        woort_IRLabel* L_header = woort_IRFunction_new_label(f);
        woort_IRLabel* L_exit = woort_IRFunction_new_label(f);

        const woort_IRValue* vlimit = woort_IRFunction_fetch_const(f, c_limit[k]);
        const woort_IRValue* v0 = woort_IRFunction_fetch_const(f, c0);
        const woort_IRValue* v1 = woort_IRFunction_fetch_const(f, c1);

        (void)woort_IR_MOV(f, i, v1);
        (void)woort_IR_MOV(f, acc, v0);

        (void)woort_IR_bind(f, L_header);
        (void)woort_IR_jcc_gt(f, i, vlimit, L_exit);
        (void)woort_IR_ADDI(f, acc, acc, i);
        (void)woort_IR_ADDI(f, i, i, v1);
        (void)woort_IR_jmp(f, L_header);

        (void)woort_IR_bind(f, L_exit);
        (void)woort_IR_ret(f, acc);
    }

    woort_CodeEnv* cenv;
    if (!woort_IRCompiler_finish(irc, &cenv))
    {
        printf("FAIL multi_function_jumps: finish\n");
        woort_IRCompiler_close(irc);
        return failures + 1;
    }

    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c0, 0);
    woort_CodeEnv_set_const_int(cenv, c1, 1);
    for (int k = 0; k < FUNC_COUNT; ++k)
    {
        const woort_Bytecode* entry_addr;
        (void)woort_CodeEnv_query_function(cenv, funcs[k], &entry_addr);
        woort_CodeEnv_set_const_int(cenv, c_limit[k], k + 1);
        woort_CodeEnv_set_const_script_closure(cenv, c_entry[k], entry_addr);
    }
    if (locked)
        woort_GC_sync_marking_unlock();

    woort_CodeEnv_jit(cenv);

    woort_VMRuntime* vm;
    (void)woort_VMRuntime_create(&vm);
    (void)woort_VMRuntime_swap(vm);

    for (int k = 0; k < FUNC_COUNT; ++k)
    {
        woort_StackValue sv;
        (void)woort_push_reserve(2, &sv);
        woort_CodeEnv_load_const(sv, cenv, c_entry[k]);
        const woort_VmCallStatus st = woort_invoke(sv + 1, sv);
        const woort_Int limit = (woort_Int)(k + 1);
        const woort_Int expected = limit * (limit + 1) / 2;
        if (st != WOORT_VM_CALL_STATUS_NORMAL)
        {
            printf("FAIL multi_function_jumps: func %d status=%d\n", k, (int)st);
            ++failures;
        }
        else if (woort_int(sv + 1) != expected)
        {
            printf("FAIL multi_function_jumps: func %d expected %lld got %lld\n",
                k, (long long)expected, (long long)woort_int(sv + 1));
            ++failures;
        }
        woort_pop(2);
    }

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

    const int failures = _run_multi_function_jumps();

    woort_shutdown();

    if (failures == 0)
    {
        printf("test_jit_multifunc_jumps: ALL PASS\n");
        return 0;
    }
    printf("test_jit_multifunc_jumps: %d FAILURES\n", failures);
    return 1;
}
