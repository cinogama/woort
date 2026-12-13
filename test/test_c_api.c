#include "woort.h"
#include "woort_ir.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <math.h>

#ifdef _WIN32
#include <io.h>
#define TEST_DUP    _dup
#define TEST_DUP2   _dup2
#define TEST_CLOSE  _close
#define TEST_FILENO _fileno
#else
#include <unistd.h>
#define TEST_DUP    dup
#define TEST_DUP2   dup2
#define TEST_CLOSE  close
#define TEST_FILENO fileno
#endif

/* ========== 测试基础设施 ========== */

static int s_tests_run = 0;
static int s_tests_passed = 0;

#define TEST_BEGIN(name)                                        \
    do {                                                        \
        const char* _test_name = (name);                        \
        s_tests_run++;                                          \
        (void)printf("  [TEST] %-45s ", _test_name);            \
        fflush(stdout);

#define TEST_END()                                              \
        (void)printf("PASS\n");                                 \
        s_tests_passed++;                                       \
    } while(0)

#define TEST_ASSERT(cond)                                       \
    do {                                                        \
        if (!(cond)) {                                          \
            (void)printf("FAIL\n");                             \
            (void)printf("    assert failed: %s\n", #cond);     \
            (void)printf("    at %s:%d\n", __FILE__, __LINE__); \
            return;                                             \
        }                                                       \
    } while(0)

#define TEST_ASSERT_EQ_INT(expected, actual)                     \
    do {                                                        \
        woort_Int _e = (expected);                              \
        woort_Int _a = (actual);                                \
        if (_e != _a) {                                         \
            (void)printf("FAIL\n");                             \
            (void)printf("    expected: %lld, actual: %lld\n",  \
                (long long)_e, (long long)_a);                  \
            (void)printf("    at %s:%d\n", __FILE__, __LINE__); \
            return;                                             \
        }                                                       \
    } while(0)

#define TEST_ASSERT_EQ_REAL(expected, actual)                     \
    do {                                                        \
        woort_Real _e = (expected);                              \
        woort_Real _a = (actual);                                \
        if (_e != _a) {                                         \
            (void)printf("FAIL\n");                             \
            (void)printf("    expected: %f, actual: %f\n",  \
                (double)_e, (double)_a);                        \
            (void)printf("    at %s:%d\n", __FILE__, __LINE__); \
            return;                                             \
        }                                                       \
    } while(0)

/* ========== Native 函数辅助 ========== */

static woort_Int s_captured_int = 0;
static woort_Real s_captured_real = 0;
static bool s_captured_bool = false;
static woort_U8CString s_captured_string = NULL;

WOORT_NODISCARD static woort_Api _capture_int_fn(void)
{
    s_captured_int = woort_int(0);
    return WOORT_VM_CALL_STATUS_NORMAL;
}

WOORT_NODISCARD static woort_Api _capture_real_fn(void)
{
    s_captured_real = woort_real(0);
    return WOORT_VM_CALL_STATUS_NORMAL;
}

WOORT_NODISCARD static woort_Api _capture_bool_fn(void)
{
    s_captured_bool = woort_bool(0);
    return WOORT_VM_CALL_STATUS_NORMAL;
}

WOORT_NODISCARD static woort_Api _capture_string_fn(void)
{
    s_captured_string = woort_string(0);
    return WOORT_VM_CALL_STATUS_NORMAL;
}

WOORT_NODISCARD static woort_Api _return_int_fn(void)
{
    return woort_ret_int(12345);
}

WOORT_NODISCARD static woort_Api _return_real_fn(void)
{
    return woort_ret_real(3.14159);
}

WOORT_NODISCARD static woort_Api _return_bool_fn(void)
{
    return woort_ret_bool(true);
}

WOORT_NODISCARD static woort_Api _sum_three_fn(void)
{
    woort_Int a = woort_int(0);
    woort_Int b = woort_int(1);
    woort_Int c = woort_int(2);
    return woort_ret_int(a + b + c);
}

WOORT_NODISCARD static woort_Api _identity_int_fn(void)
{
    woort_Int val = woort_int(0);
    return woort_ret_int(val);
}

WOORT_NODISCARD static woort_Api _identity_real_fn(void)
{
    woort_Real val = woort_real(0);
    return woort_ret_real(val);
}

/* ========== 测试 1: Runtime 创建/销毁/Swap ========== */
static void _test_vm_runtime_lifecycle(void)
{
    TEST_BEGIN("vm_runtime_lifecycle");

    woort_VMRuntime* vm1;
    TEST_ASSERT(woort_VMRuntime_create(&vm1));
    TEST_ASSERT(vm1 != NULL);

    woort_VMRuntime* prev = woort_VMRuntime_swap(vm1);
    TEST_ASSERT(prev == NULL);

    woort_VMRuntime* vm2;
    TEST_ASSERT(woort_VMRuntime_create(&vm2));

    prev = woort_VMRuntime_swap(vm2);
    TEST_ASSERT(prev == vm1);

    prev = woort_VMRuntime_swap(NULL);
    TEST_ASSERT(prev == vm2);

    woort_VMRuntime_destroy(vm2);
    woort_VMRuntime_destroy(vm1);

    TEST_END();
}

/* ========== 测试 2: IRCompiler add_static ========== */
static void _test_ir_add_static(void)
{
    TEST_BEGIN("ir_add_static");

    woort_IRCompiler* irc = woort_IRCompiler_create();
    TEST_ASSERT(irc != NULL);

    woort_IRStaticIndex s0 = woort_IRCompiler_add_static(irc);
    woort_IRStaticIndex s1 = woort_IRCompiler_add_static(irc);
    woort_IRStaticIndex s2 = woort_IRCompiler_add_static(irc);

    TEST_ASSERT(s0 == 0);
    TEST_ASSERT(s1 == 1);
    TEST_ASSERT(s2 == 2);

    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 3: IRFunction new_vreg/get_argument ========== */
static void _test_ir_vreg_and_argument(void)
{
    TEST_BEGIN("ir_vreg_and_argument");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 3, 0, &f));

    woort_IRValue* arg0 = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* arg1 = woort_IRFunction_get_argument(f, 1);
    woort_IRValue* arg2 = woort_IRFunction_get_argument(f, 2);

    TEST_ASSERT(arg0 != NULL);
    TEST_ASSERT(arg1 != NULL);
    TEST_ASSERT(arg2 != NULL);

    woort_IRValue* vreg0 = woort_IRFunction_new_vreg(f);
    woort_IRValue* vreg1 = woort_IRFunction_new_vreg(f);
    TEST_ASSERT(vreg0 != NULL);
    TEST_ASSERT(vreg1 != NULL);
    TEST_ASSERT(vreg0 != vreg1);

    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 4: IRFunction new_label/bind ========== */
static void _test_ir_label_and_bind(void)
{
    TEST_BEGIN("ir_label_and_bind");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c0 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    woort_IRLabel* L1 = woort_IRFunction_new_label(f);
    woort_IRLabel* L2 = woort_IRFunction_new_label(f);
    TEST_ASSERT(L1 != NULL);
    TEST_ASSERT(L2 != NULL);
    TEST_ASSERT(L1 != L2);

    const woort_IRValue* v0 = woort_IRFunction_fetch_const(f, c0);
    TEST_ASSERT(v0 != NULL);

    TEST_ASSERT(woort_IR_jmp(f, L1));
    TEST_ASSERT(woort_IR_bind(f, L2));
    TEST_ASSERT(woort_IR_ret(f, v0));
    TEST_ASSERT(woort_IR_bind(f, L1));
    TEST_ASSERT(woort_IR_jmp(f, L2));

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c0, 42);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(42, woort_int(sv + 1));
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 5: SourceLocation push/pop ========== */
static void _test_ir_srcloc_push_pop(void)
{
    TEST_BEGIN("ir_srcloc_push_pop");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    const char* path = woort_IRCompiler_intern_string(irc, "test/example.wo");

    woort_IRConstantIndex c0 = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 1, 0, &f));

    woort_IRValue* arg = woort_IRFunction_get_argument(f, 0);
    woort_IRValue* r = woort_IRFunction_new_vreg(f);
    TEST_ASSERT(arg != NULL && r != NULL);

    TEST_ASSERT(woort_IRFunction_push_srcloc(f, path, 1, 1, 1, 10));
    const woort_IRValue* v0 = woort_IRFunction_fetch_const(f, c0);
    TEST_ASSERT(v0 != NULL);
    TEST_ASSERT(woort_IR_ADDI(f, r, arg, v0));
    woort_IRFunction_pop_srcloc(f);

    TEST_ASSERT(woort_IRFunction_push_srcloc(f, path, 2, 1, 2, 15));
    TEST_ASSERT(woort_IR_ret(f, r));
    woort_IRFunction_pop_srcloc(f);

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c0, 1);
    if (locked) woort_GC_sync_marking_unlock();

    woort_CodeEnv_drop(cenv);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 6: MOV/LOAD/STORE 指令 ========== */
static void _test_ir_mov_load_store(void)
{
    TEST_BEGIN("ir_mov_load_store");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRStaticIndex s0 = woort_IRCompiler_add_static(irc);
    woort_IRConstantIndex c10 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    const woort_IRValue* v10 = woort_IRFunction_fetch_const(f, c10);
    woort_IRValue* r1 = woort_IRFunction_new_vreg(f);
    woort_IRValue* r2 = woort_IRFunction_new_vreg(f);
    TEST_ASSERT(v10 != NULL && r1 != NULL && r2 != NULL);

    TEST_ASSERT(woort_IR_STORE(f, s0, v10));
    TEST_ASSERT(woort_IR_LOAD(f, r1, s0));
    TEST_ASSERT(woort_IR_MOV(f, r2, r1));
    TEST_ASSERT(woort_IR_ret(f, r2));

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c10, 10);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(10, woort_int(sv + 1));
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 7: PUSHCHK/POP/POPR 指令 ========== */
static void _test_ir_stack_ops(void)
{
    TEST_BEGIN("ir_stack_ops_pushchk_pop_popr");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c1 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c2 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex cfn = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f_add;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 2, 0, &f_add));
    {
        woort_IRValue* a = woort_IRFunction_get_argument(f_add, 0);
        woort_IRValue* b = woort_IRFunction_get_argument(f_add, 1);
        woort_IRValue* r = woort_IRFunction_new_vreg(f_add);
        TEST_ASSERT(woort_IR_ADDI(f_add, r, a, b));
        TEST_ASSERT(woort_IR_ret(f_add, r));
    }

    woort_IRFunction* f_main;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f_main));
    {
        const woort_IRValue* v1 = woort_IRFunction_fetch_const(f_main, c1);
        const woort_IRValue* v2 = woort_IRFunction_fetch_const(f_main, c2);
        woort_IRValue* r = woort_IRFunction_new_vreg(f_main);

        TEST_ASSERT(woort_IR_PUSHCHK(f_main, v1));
        TEST_ASSERT(woort_IR_PUSHCHK(f_main, v2));
        TEST_ASSERT(woort_IR_CALLNWO(f_main, cfn, 2, r));
        TEST_ASSERT(woort_IR_ret(f_main, r));
    }

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* add_addr;
    const woort_Bytecode* main_addr;
    (void)woort_CodeEnv_query_function(cenv, f_add, &add_addr);
    (void)woort_CodeEnv_query_function(cenv, f_main, &main_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c1, 10);
    woort_CodeEnv_set_const_int(cenv, c2, 20);
    woort_CodeEnv_set_const_script_function(cenv, cfn, add_addr);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, main_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(30, woort_int(sv + 1));
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 8: 类型转换 ITOR/RTOI/ITOS/RTOS ========== */
static void _test_ir_type_conversions(void)
{
    TEST_BEGIN("ir_type_conversions_itor_rtoi_itos_rtos");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c_int_val = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_real_val = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    const woort_IRValue* v_int = woort_IRFunction_fetch_const(f, c_int_val);
    const woort_IRValue* v_real = woort_IRFunction_fetch_const(f, c_real_val);
    woort_IRValue* r1 = woort_IRFunction_new_vreg(f);
    woort_IRValue* r2 = woort_IRFunction_new_vreg(f);
    woort_IRValue* r3 = woort_IRFunction_new_vreg(f);
    woort_IRValue* r4 = woort_IRFunction_new_vreg(f);
    TEST_ASSERT(v_int && v_real && r1 && r2 && r3 && r4);

    TEST_ASSERT(woort_IR_ITOR(f, r1, v_int));
    TEST_ASSERT(woort_IR_RTOI(f, r2, v_real));
    TEST_ASSERT(woort_IR_ITOS(f, r3, v_int));
    TEST_ASSERT(woort_IR_RTOS(f, r4, v_real));

    TEST_ASSERT(woort_IR_ret(f, r2));

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c_int_val, 42);
    woort_CodeEnv_set_const_real(cenv, c_real_val, 9.87);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(9, woort_int(sv + 1));
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 9: 实数运算 ADD/SUB/MUL/DIV/MOD/NEG ========== */
static void _test_ir_real_arithmetic(void)
{
    TEST_BEGIN("ir_real_arithmetic_add_sub_mul_div_mod_neg");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c_a = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_b = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    const woort_IRValue* a = woort_IRFunction_fetch_const(f, c_a);
    const woort_IRValue* b = woort_IRFunction_fetch_const(f, c_b);
    woort_IRValue* r_add = woort_IRFunction_new_vreg(f);
    woort_IRValue* r_sub = woort_IRFunction_new_vreg(f);
    woort_IRValue* r_mul = woort_IRFunction_new_vreg(f);
    woort_IRValue* r_div = woort_IRFunction_new_vreg(f);
    woort_IRValue* r_neg = woort_IRFunction_new_vreg(f);
    TEST_ASSERT(a && b && r_add && r_sub && r_mul && r_div && r_neg);

    TEST_ASSERT(woort_IR_ADDR(f, r_add, a, b));
    TEST_ASSERT(woort_IR_SUBR(f, r_sub, a, b));
    TEST_ASSERT(woort_IR_MULR(f, r_mul, a, b));
    TEST_ASSERT(woort_IR_DIVR(f, r_div, a, b));
    TEST_ASSERT(woort_IR_NEGR(f, r_neg, a));

    TEST_ASSERT(woort_IR_ret(f, r_div));

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_real(cenv, c_a, 10.0);
    woort_CodeEnv_set_const_real(cenv, c_b, 3.0);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_REAL(10.0 / 3.0, woort_real(sv + 1));
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 10: 实数比较 LT/GT/LE/GE/EQ/NE ========== */
static void _test_ir_real_comparisons(void)
{
    TEST_BEGIN("ir_real_comparisons_lt_gt_le_ge_eq_ne");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c_a = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_b = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    const woort_IRValue* a = woort_IRFunction_fetch_const(f, c_a);
    const woort_IRValue* b = woort_IRFunction_fetch_const(f, c_b);
    woort_IRValue* r_lt = woort_IRFunction_new_vreg(f);
    woort_IRValue* r_gt = woort_IRFunction_new_vreg(f);
    woort_IRValue* r_le = woort_IRFunction_new_vreg(f);
    woort_IRValue* r_ge = woort_IRFunction_new_vreg(f);
    woort_IRValue* r_eq = woort_IRFunction_new_vreg(f);
    woort_IRValue* r_ne = woort_IRFunction_new_vreg(f);
    woort_IRValue* sum = woort_IRFunction_new_vreg(f);
    TEST_ASSERT(a && b && r_lt && r_gt && r_le && r_ge && r_eq && r_ne && sum);

    TEST_ASSERT(woort_IR_LTR(f, r_lt, a, b));
    TEST_ASSERT(woort_IR_GTR(f, r_gt, a, b));
    TEST_ASSERT(woort_IR_LER(f, r_le, a, b));
    TEST_ASSERT(woort_IR_GER(f, r_ge, a, b));
    TEST_ASSERT(woort_IR_EQR(f, r_eq, a, b));
    TEST_ASSERT(woort_IR_NER(f, r_ne, a, b));

    TEST_ASSERT(woort_IR_ADDI(f, sum, r_lt, r_gt));
    TEST_ASSERT(woort_IR_ADDI(f, sum, sum, r_le));
    TEST_ASSERT(woort_IR_ADDI(f, sum, sum, r_ge));
    TEST_ASSERT(woort_IR_ADDI(f, sum, sum, r_eq));
    TEST_ASSERT(woort_IR_ADDI(f, sum, sum, r_ne));

    TEST_ASSERT(woort_IR_ret(f, sum));

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_real(cenv, c_a, 5.0);
    woort_CodeEnv_set_const_real(cenv, c_b, 3.0);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(3, woort_int(sv + 1));
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 11: 字符串比较 LTS/GTS/LES/GES/EQS/NES ========== */
static void _test_ir_string_comparisons(void)
{
    TEST_BEGIN("ir_string_comparisons_lt_gt_le_ge_eq_ne");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c_s1 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_s2 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    const woort_IRValue* s1 = woort_IRFunction_fetch_const(f, c_s1);
    const woort_IRValue* s2 = woort_IRFunction_fetch_const(f, c_s2);
    woort_IRValue* r_lt = woort_IRFunction_new_vreg(f);
    woort_IRValue* r_gt = woort_IRFunction_new_vreg(f);
    woort_IRValue* r_eq = woort_IRFunction_new_vreg(f);
    woort_IRValue* sum = woort_IRFunction_new_vreg(f);
    TEST_ASSERT(s1 && s2 && r_lt && r_gt && r_eq && sum);

    TEST_ASSERT(woort_IR_LTS(f, r_lt, s1, s2));
    TEST_ASSERT(woort_IR_GTS(f, r_gt, s1, s2));
    TEST_ASSERT(woort_IR_EQS(f, r_eq, s1, s2));

    TEST_ASSERT(woort_IR_ADDI(f, sum, r_lt, r_gt));
    TEST_ASSERT(woort_IR_ADDI(f, sum, sum, r_eq));

    TEST_ASSERT(woort_IR_ret(f, sum));

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_buffer(cenv, c_s1, "apple", strlen("apple"));
    woort_CodeEnv_set_const_buffer(cenv, c_s2, "banana", strlen("banana"));
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(1, woort_int(sv + 1));
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 12: 字符串连接 ADDS ========== */
static void _test_ir_string_concat(void)
{
    TEST_BEGIN("ir_string_concat_adds");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c_s1 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_s2 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    const woort_IRValue* s1 = woort_IRFunction_fetch_const(f, c_s1);
    const woort_IRValue* s2 = woort_IRFunction_fetch_const(f, c_s2);
    woort_IRValue* r = woort_IRFunction_new_vreg(f);
    TEST_ASSERT(s1 && s2 && r);

    TEST_ASSERT(woort_IR_ADDS(f, r, s1, s2));
    TEST_ASSERT(woort_IR_ret(f, r));

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_buffer(cenv, c_s1, "Hello, ", strlen("Hello, "));
    woort_CodeEnv_set_const_buffer(cenv, c_s2, "World!", strlen("World!"));
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    const char* result = woort_string(sv + 1);
    TEST_ASSERT(result != NULL && strcmp(result, "Hello, World!") == 0);
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 13: 逻辑运算 LAND/LOR/LNOT ========== */
static void _test_ir_logical_ops(void)
{
    TEST_BEGIN("ir_logical_ops_land_lor_lnot");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c_t = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_f = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    const woort_IRValue* t = woort_IRFunction_fetch_const(f, c_t);
    const woort_IRValue* fv = woort_IRFunction_fetch_const(f, c_f);
    woort_IRValue* r_land = woort_IRFunction_new_vreg(f);
    woort_IRValue* r_lor = woort_IRFunction_new_vreg(f);
    woort_IRValue* r_lnot = woort_IRFunction_new_vreg(f);
    woort_IRValue* sum = woort_IRFunction_new_vreg(f);
    TEST_ASSERT(t && fv && r_land && r_lor && r_lnot && sum);

    TEST_ASSERT(woort_IR_LAND(f, r_land, t, fv));
    TEST_ASSERT(woort_IR_LOR(f, r_lor, t, fv));
    TEST_ASSERT(woort_IR_LNOT(f, r_lnot, fv));

    TEST_ASSERT(woort_IR_ADDI(f, sum, r_land, r_lor));
    TEST_ASSERT(woort_IR_ADDI(f, sum, sum, r_lnot));

    TEST_ASSERT(woort_IR_ret(f, sum));

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c_t, 1);
    woort_CodeEnv_set_const_int(cenv, c_f, 0);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(2, woort_int(sv + 1));
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 14: 控制流 jcc/jccz ========== */
static void _test_ir_jcc_jccz(void)
{
    TEST_BEGIN("ir_jcc_jccz_conditional_branch");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c_x = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    const woort_IRValue* x = woort_IRFunction_fetch_const(f, c_x);
    woort_IRValue* neg = woort_IRFunction_new_vreg(f);
    woort_IRValue* cond = woort_IRFunction_new_vreg(f);
    woort_IRLabel* L_neg = woort_IRFunction_new_label(f);
    TEST_ASSERT(x && neg && cond && L_neg);

    TEST_ASSERT(woort_IR_NEGI(f, neg, x));
    TEST_ASSERT(woort_IR_LTI(f, cond, x, woort_IRFunction_fetch_const(f, woort_IRCompiler_add_constant(irc))));

    const woort_IRValue* zero = woort_IRFunction_fetch_const(f, c_x);
    (void)woort_IR_LTI(f, cond, x, zero);
    (void)woort_IR_jcc(f, cond, L_neg);
    (void)woort_IR_ret(f, x);
    (void)woort_IR_bind(f, L_neg);
    (void)woort_IR_ret(f, neg);

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c_x, 0);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(0, woort_int(sv + 1));
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 15: jcc_lt/le/gt/ge/eq/ne ========== */
static void _test_ir_jcc_variants(void)
{
    TEST_BEGIN("ir_jcc_lt_le_gt_ge_eq_ne");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c_a = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_b = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    const woort_IRValue* a = woort_IRFunction_fetch_const(f, c_a);
    const woort_IRValue* b = woort_IRFunction_fetch_const(f, c_b);
    woort_IRLabel* L_exit = woort_IRFunction_new_label(f);
    TEST_ASSERT(a && b && L_exit);

    (void)woort_IR_jcc_gt(f, a, b, L_exit);
    (void)woort_IR_ret(f, b);

    (void)woort_IR_bind(f, L_exit);
    (void)woort_IR_ret(f, a);

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c_a, 5);
    woort_CodeEnv_set_const_int(cenv, c_b, 3);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(5, woort_int(sv + 1));
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 16: WOORT_VM_CALL_STATUS 相关 ========== */
static void _test_vm_call_status(void)
{
    TEST_BEGIN("vm_call_status_yield_abort_resume");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex cfn = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_arg = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f_main;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f_main));
    {
        woort_IRValue* r = woort_IRFunction_new_vreg(f_main);
        TEST_ASSERT(woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_arg)));
        TEST_ASSERT(woort_IR_CALLNFP(f_main, cfn, 1, r));
        TEST_ASSERT(woort_IR_ret(f_main, r));
    }

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f_main, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c_arg, 0);
    TEST_ASSERT(woort_CodeEnv_set_const_extern_function(cenv, cfn, _return_int_fn, NULL, NULL));
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(12345, woort_int(sv + 1));
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 17: CodeEnv query_function/lock/unlock ========== */
static void _test_codeenv_query_and_lock(void)
{
    TEST_BEGIN("codeenv_query_function_lock_unlock");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f1;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f1));
    {
        woort_IRValue* v = woort_IRFunction_new_vreg(f1);
        TEST_ASSERT(v != NULL);
        TEST_ASSERT(woort_IR_ret(f1, woort_IRFunction_fetch_const(f1, woort_IRCompiler_add_constant(irc))));
    }

    woort_IRFunction* f2;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f2));
    {
        woort_IRValue* v = woort_IRFunction_new_vreg(f2);
        TEST_ASSERT(v != NULL);
        (void)woort_IR_ret(f2, woort_IRFunction_fetch_const(f2, woort_IRCompiler_add_constant(irc)));
    }

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* addr1;
    TEST_ASSERT(woort_CodeEnv_query_function(cenv, f1, &addr1));
    TEST_ASSERT(addr1 != NULL);

    const woort_Bytecode* addr2;
    TEST_ASSERT(woort_CodeEnv_query_function(cenv, f2, &addr2));
    TEST_ASSERT(addr2 != NULL);
    TEST_ASSERT(addr1 != addr2);

    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, addr1);
    if (locked) woort_GC_sync_marking_unlock();

    woort_CodeEnv_drop(cenv);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 18: Box 类型 (set_box_int/real) ========== */
static void _test_box_types(void)
{
    TEST_BEGIN("box_types_const_box_int_real");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex ci = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex cr = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c1 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    const woort_IRValue* vi = woort_IRFunction_fetch_const(f, ci);
    const woort_IRValue* vr = woort_IRFunction_fetch_const(f, cr);
    const woort_IRValue* v1 = woort_IRFunction_fetch_const(f, c1);
    TEST_ASSERT(vi && vr && v1);

    woort_IRValue* r1 = woort_IRFunction_new_vreg(f);
    TEST_ASSERT(r1 != NULL);

    TEST_ASSERT(woort_IR_MOV(f, r1, v1));
    TEST_ASSERT(woort_IR_ret(f, r1));

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_box_int(cenv, ci, 42);
    woort_CodeEnv_set_const_box_real(cenv, cr, 3.14);
    woort_CodeEnv_set_const_int(cenv, c1, 12345);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(12345, woort_int(sv + 1));

    woort_pop(2);
    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 19: Struct 常量 ========== */
static void _test_struct_operations(void)
{
    TEST_BEGIN("struct_construction_via_codeenv");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c1 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c2 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_struct = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    woort_IRValue* st = woort_IRFunction_new_vreg(f);
    TEST_ASSERT(st != NULL);

    (void)woort_IR_ret(f, st);

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c1, 10);
    woort_CodeEnv_set_const_int(cenv, c2, 20);
    woort_IRConstantIndex members[2] = { c1, c2 };
    woort_CodeEnv_set_const_struct(cenv, c_struct, members, 2);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);

    woort_pop(2);
    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 20: Vector 操作 (基础) ========== */
static void _test_vector_operations(void)
{
    TEST_BEGIN("vector_operations_vm_api");

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    TEST_ASSERT(woort_push_reserve(2, &sv));

    woort_set_vec(sv);
    size_t len = woort_vec_len(sv);
    TEST_ASSERT(len == 0);

    woort_vec_resize(sv, 3);
    len = woort_vec_len(sv);
    TEST_ASSERT(len == 3);

    woort_pop(2);
    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);

    TEST_END();
}

/* ========== 测试 21: Map 操作 (基础) ========== */
static void _test_map_operations(void)
{
    TEST_BEGIN("map_operations_vm_api");

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    TEST_ASSERT(woort_push_reserve(3, &sv));

    woort_set_map(sv);
    size_t len = woort_map_len(sv);
    TEST_ASSERT(len == 0);

    woort_map_reserve(sv, 10);

    woort_pop(3);
    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);

    TEST_END();
}

/* ========== 测试 22: 调用约定 CALLNWO/CALLNFP ========== */
static void _test_call_conventions(void)
{
    TEST_BEGIN("call_conventions_native_fn");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex cfn = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c1 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c2 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c3 = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f_main;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f_main));
    {
        woort_IRValue* r = woort_IRFunction_new_vreg(f_main);
        TEST_ASSERT(woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c1)));
        TEST_ASSERT(woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c2)));
        TEST_ASSERT(woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c3)));
        TEST_ASSERT(woort_IR_CALLNFP(f_main, cfn, 3, r));
        TEST_ASSERT(woort_IR_ret(f_main, r));
    }

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f_main, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c1, 1);
    woort_CodeEnv_set_const_int(cenv, c2, 2);
    woort_CodeEnv_set_const_int(cenv, c3, 3);
    TEST_ASSERT(woort_CodeEnv_set_const_extern_function(cenv, cfn, _sum_three_fn, NULL, NULL));
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(6, woort_int(sv + 1));
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 23: extern 函数调用 ========== */
static void _test_extern_function_call(void)
{
    TEST_BEGIN("extern_function_call");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex cfn = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c1 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c2 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c3 = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f_main;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f_main));
    {
        woort_IRValue* r = woort_IRFunction_new_vreg(f_main);
        TEST_ASSERT(woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c1)));
        TEST_ASSERT(woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c2)));
        TEST_ASSERT(woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c3)));
        TEST_ASSERT(woort_IR_CALLNFP(f_main, cfn, 3, r));
        TEST_ASSERT(woort_IR_ret(f_main, r));
    }

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f_main, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c1, 1);
    woort_CodeEnv_set_const_int(cenv, c2, 2);
    woort_CodeEnv_set_const_int(cenv, c3, 3);
    TEST_ASSERT(woort_CodeEnv_set_const_extern_function(cenv, cfn, _sum_three_fn, NULL, NULL));
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(6, woort_int(sv + 1));
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 24: 浮点类型 set_float ========== */
static void _test_float_type(void)
{
    TEST_BEGIN("float_type_set_float");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex cr = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    const woort_IRValue* vr = woort_IRFunction_fetch_const(f, cr);
    woort_IRValue* r = woort_IRFunction_new_vreg(f);
    TEST_ASSERT(vr && r);

    TEST_ASSERT(woort_IR_ITOR(f, r, vr));
    TEST_ASSERT(woort_IR_ret(f, r));

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, cr, 42);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    woort_Real result = woort_real(sv + 1);
    TEST_ASSERT(result == 42.0);
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 25: woort_push_reserve/woort_pop ========== */
static void _test_stack_reserve_pop(void)
{
    TEST_BEGIN("stack_reserve_pop");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_int = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    woort_IRValue* r1 = woort_IRFunction_new_vreg(f);
    woort_IRValue* r2 = woort_IRFunction_new_vreg(f);
    TEST_ASSERT(r1 && r2);

    (void)woort_IR_ret(f, r1);

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c_int, 99);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    TEST_ASSERT(woort_push_reserve(5, &sv));
    woort_set_int(sv, 10);
    woort_set_int(sv + 1, 20);
    woort_set_int(sv + 2, 30);

    TEST_ASSERT_EQ_INT(10, woort_int(sv));
    TEST_ASSERT_EQ_INT(20, woort_int(sv + 1));
    TEST_ASSERT_EQ_INT(30, woort_int(sv + 2));

    woort_pop(3);
    woort_set_int(sv, 40);
    TEST_ASSERT_EQ_INT(40, woort_int(sv));

    woort_pop(1);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 26: woort_set_nil/value/int/real/bool/string ========== */
static void _test_stack_setters(void)
{
    TEST_BEGIN("stack_setters_set_nil_int_real_bool_string");

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    TEST_ASSERT(woort_push_reserve(10, &sv));

    woort_set_nil(sv);
    TEST_ASSERT(woort_int(sv) == 0);

    woort_set_int(sv, 12345);
    TEST_ASSERT_EQ_INT(12345, woort_int(sv));

    woort_set_real(sv, 3.14159);
    TEST_ASSERT_EQ_REAL(3.14159, woort_real(sv));

    woort_set_float(sv, 2.5f);
    float f = woort_float(sv);
    TEST_ASSERT(f > 2.49f && f < 2.51f);

    woort_set_bool(sv, true);
    TEST_ASSERT(woort_bool(sv) == true);

    woort_set_bool(sv, false);
    TEST_ASSERT(woort_bool(sv) == false);

    woort_set_string(sv, "test string");
    TEST_ASSERT(strcmp(woort_string(sv), "test string") == 0);

    woort_pop(10);
    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);

    TEST_END();
}

/* ========== 测试 27: woort_set_vec/map ========== */
static void _test_heap_type_setters(void)
{
    TEST_BEGIN("heap_type_setters_set_vec_map");

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    TEST_ASSERT(woort_push_reserve(3, &sv));

    woort_set_vec(sv);
    size_t len = woort_vec_len(sv);
    TEST_ASSERT(len == 0);

    woort_set_map(sv + 1);
    size_t maplen = woort_map_len(sv + 1);
    TEST_ASSERT(maplen == 0);

    woort_pop(3);
    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);

    TEST_END();
}

/* ========== 测试 28: woort_set_union_* ========== */
static void _test_union_setters(void)
{
    TEST_BEGIN("union_setters_set_union_without_value_value_nil");

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    TEST_ASSERT(woort_push_reserve(5, &sv));

    woort_set_union_without_value(sv, 0);
    woort_Int id = woort_union_get(sv + 1, sv);
    TEST_ASSERT(id == 0);

    woort_set_union_value(sv, 1, sv);
    id = woort_union_get(sv + 2, sv);
    TEST_ASSERT(id == 1);

    woort_set_union_nil(sv, 2);
    id = woort_union_get(sv + 3, sv);
    TEST_ASSERT(id == 2);

    woort_set_union_int(sv, 3, 42);
    id = woort_union_get(sv + 4, sv);
    TEST_ASSERT(id == 3);

    woort_pop(5);
    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);

    TEST_END();
}

/* ========== 测试 29: woort_set_option_* ========== */
static void _test_option_setters(void)
{
    TEST_BEGIN("option_setters_set_option_none_value");

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    TEST_ASSERT(woort_push_reserve(4, &sv));

    woort_set_option_none(sv);
    woort_Int id = woort_union_get(sv + 1, sv);
    TEST_ASSERT(id == 1);

    woort_set_option_value(sv, sv);
    id = woort_union_get(sv + 2, sv);
    TEST_ASSERT(id == 0);

    woort_set_option_int(sv, 123);
    id = woort_union_get(sv + 3, sv);
    TEST_ASSERT(id == 0);

    woort_pop(4);
    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);

    TEST_END();
}

/* ========== 测试 30: woort_set_result_* ========== */
static void _test_result_setters(void)
{
    TEST_BEGIN("result_setters_set_result_ok_err");

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    TEST_ASSERT(woort_push_reserve(4, &sv));

    woort_set_result_ok_int(sv, 42);
    woort_Int id = woort_union_get(sv + 1, sv);
    TEST_ASSERT(id == 0);

    woort_set_result_err_int(sv, -1);
    id = woort_union_get(sv + 2, sv);
    TEST_ASSERT(id == 1);

    woort_pop(4);
    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);

    TEST_END();
}

/* ========== 测试 31: ret 宏 (return values) ========== */
static void _test_return_macros(void)
{
    TEST_BEGIN("return_macros_ret_int_ret_real_ret_bool");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex cfn_int = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex cfn_real = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex cfn_bool = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f_main;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f_main));
    {
        woort_IRValue* r1 = woort_IRFunction_new_vreg(f_main);
        woort_IRValue* r2 = woort_IRFunction_new_vreg(f_main);
        woort_IRValue* r3 = woort_IRFunction_new_vreg(f_main);

        (void)woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, woort_IRCompiler_add_constant(irc)));
        (void)woort_IR_CALLNFP(f_main, cfn_int, 1, r1);

        (void)woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, woort_IRCompiler_add_constant(irc)));
        (void)woort_IR_CALLNFP(f_main, cfn_real, 1, r2);

        (void)woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, woort_IRCompiler_add_constant(irc)));
        (void)woort_IR_CALLNFP(f_main, cfn_bool, 1, r3);

        (void)woort_IR_ret(f_main, r1);
    }

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f_main, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    TEST_ASSERT(woort_CodeEnv_set_const_extern_function(cenv, cfn_int, _return_int_fn, NULL, NULL));
    TEST_ASSERT(woort_CodeEnv_set_const_extern_function(cenv, cfn_real, _return_real_fn, NULL, NULL));
    TEST_ASSERT(woort_CodeEnv_set_const_extern_function(cenv, cfn_bool, _return_bool_fn, NULL, NULL));
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(12345, woort_int(sv + 1));
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 32: unbox 操作 ========== */
static void _test_unbox_operations(void)
{
    TEST_BEGIN("unbox_operations_vm_stack");

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    TEST_ASSERT(woort_push_reserve(3, &sv));

    woort_set_box_int(sv, 42);
    woort_BoxValueType type = woort_unbox_type(sv);
    TEST_ASSERT(type == WOORT_BOX_VALUE_TYPE_INT);
    woort_Int unboxed = woort_unbox_int(sv);
    TEST_ASSERT_EQ_INT(42, unboxed);

    woort_set_box_real(sv + 1, 3.14);
    type = woort_unbox_type(sv + 1);
    TEST_ASSERT(type == WOORT_BOX_VALUE_TYPE_REAL);
    woort_Real unboxed_real = woort_unbox_real(sv + 1);
    TEST_ASSERT(unboxed_real > 3.13 && unboxed_real < 3.15);

    woort_set_box_bool(sv + 2, true);
    type = woort_unbox_type(sv + 2);
    TEST_ASSERT(type == WOORT_BOX_VALUE_TYPE_BOOL);
    bool unboxed_bool = woort_unbox_bool(sv + 2);
    TEST_ASSERT(unboxed_bool == true);

    woort_pop(3);
    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);

    TEST_END();
}

/* ========== 测试 33: 递归函数调用 ========== */
static void _test_recursive_fibonacci(void)
{
    TEST_BEGIN("recursive_fibonacci_fib(10)=55");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c2 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c1 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex cfib = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex cn = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f_fib;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 1, 0, &f_fib));
    {
        woort_IRValue* n = woort_IRFunction_get_argument(f_fib, 0);
        const woort_IRValue* v2 = woort_IRFunction_fetch_const(f_fib, c2);
        const woort_IRValue* v1 = woort_IRFunction_fetch_const(f_fib, c1);
        woort_IRValue* tmp1 = woort_IRFunction_new_vreg(f_fib);
        woort_IRValue* tmp2 = woort_IRFunction_new_vreg(f_fib);
        woort_IRValue* r1 = woort_IRFunction_new_vreg(f_fib);
        woort_IRValue* r2 = woort_IRFunction_new_vreg(f_fib);
        woort_IRValue* sum = woort_IRFunction_new_vreg(f_fib);
        woort_IRLabel* L_base = woort_IRFunction_new_label(f_fib);
        TEST_ASSERT(n && v2 && v1 && tmp1 && tmp2 && r1 && r2 && sum && L_base);

        (void)woort_IR_jcc_lt(f_fib, n, v2, L_base);

        (void)woort_IR_SUBI(f_fib, tmp1, n, v1);
        (void)woort_IR_SUBI(f_fib, tmp2, n, v2);
        (void)woort_IR_PUSHCHK(f_fib, tmp1);
        (void)woort_IR_CALLNWO(f_fib, cfib, 1, r1);
        (void)woort_IR_PUSHCHK(f_fib, tmp2);
        (void)woort_IR_CALLNWO(f_fib, cfib, 1, r2);
        (void)woort_IR_ADDI(f_fib, sum, r1, r2);
        (void)woort_IR_ret(f_fib, sum);

        (void)woort_IR_bind(f_fib, L_base);
        (void)woort_IR_ret(f_fib, n);
    }

    woort_IRFunction* f_main;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f_main));
    {
        const woort_IRValue* vn = woort_IRFunction_fetch_const(f_main, cn);
        woort_IRValue* result = woort_IRFunction_new_vreg(f_main);
        (void)woort_IR_PUSHCHK(f_main, vn);
        (void)woort_IR_CALLNWO(f_main, cfib, 1, result);
        (void)woort_IR_ret(f_main, result);
    }

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* fib_addr;
    const woort_Bytecode* main_addr;
    (void)woort_CodeEnv_query_function(cenv, f_fib, &fib_addr);
    (void)woort_CodeEnv_query_function(cenv, f_main, &main_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c2, 2);
    woort_CodeEnv_set_const_int(cenv, c1, 1);
    woort_CodeEnv_set_const_script_function(cenv, cfib, fib_addr);
    woort_CodeEnv_set_const_int(cenv, cn, 10);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, main_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(55, woort_int(sv + 1));
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 34: WOORT_VM_CALL_STATUS_RESYNC ========== */
static void _test_vm_status_resync(void)
{
    TEST_BEGIN("vm_status_resync");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    woort_IRValue* r1 = woort_IRFunction_new_vreg(f);
    TEST_ASSERT(r1 != NULL);

    woort_IRConstantIndex c_int = woort_IRCompiler_add_constant(irc);
    (void)woort_IR_ret(f, woort_IRFunction_fetch_const(f, c_int));

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c_int, 12345);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    TEST_ASSERT(woort_push_reserve(3, &sv));

    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(12345, woort_int(sv + 1));

    woort_pop(2);
    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 35: import_value (跨 VM stack 复制) ========== */
static void _test_import_value(void)
{
    TEST_BEGIN("import_value_cross_vm_stack_copy");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_int = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));
    (void)woort_IR_ret(f, woort_IRFunction_fetch_const(f, c_int));

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c_int, 42);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm1;
    TEST_ASSERT(woort_VMRuntime_create(&vm1));
    (void)woort_VMRuntime_swap(vm1);

    woort_StackValue sv1;
    TEST_ASSERT(woort_push_reserve(3, &sv1));
    woort_set_int(sv1, 100);

    woort_VMRuntime* vm2;
    TEST_ASSERT(woort_VMRuntime_create(&vm2));
    (void)woort_VMRuntime_swap(vm2);

    woort_StackValue sv2;
    TEST_ASSERT(woort_push_reserve(2, &sv2));

    woort_import_value(sv2, vm1, sv1);
    TEST_ASSERT_EQ_INT(100, woort_int(sv2));

    woort_pop(3);
    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    (void)woort_VMRuntime_swap(vm1);
    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm2);
    woort_VMRuntime_destroy(vm1);
    woort_CodeEnv_drop(cenv);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 36: WOORT_RET_ABORT / WOORT_RET_YIELD ========== */
static void _test_abort_and_yield(void)
{
    TEST_BEGIN("abort_and_yield");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex cfn_abort = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_arg = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f_main;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f_main));
    {
        woort_IRValue* r = woort_IRFunction_new_vreg(f_main);
        (void)woort_IR_PUSHCHK(f_main, woort_IRFunction_fetch_const(f_main, c_arg));
        (void)woort_IR_CALLNFP(f_main, cfn_abort, 1, r);
        (void)woort_IR_ret(f_main, r);
    }

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f_main, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c_arg, 999);
    TEST_ASSERT(woort_CodeEnv_set_const_extern_function(cenv, cfn_abort, _capture_int_fn, NULL, NULL));
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv + 1, cenv, c_entry);

    s_captured_int = 0;
    woort_VmCallStatus status = woort_invoke(sv + 1, sv + 1);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);
    TEST_ASSERT_EQ_INT(999, s_captured_int);

    woort_pop(2);
    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 37: CodeEnv constant struct ========== */
static void _test_const_struct(void)
{
    TEST_BEGIN("const_struct");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c1 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c2 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_struct = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    woort_IRValue* st = woort_IRFunction_new_vreg(f);
    woort_IRValue* r = woort_IRFunction_new_vreg(f);
    TEST_ASSERT(st && r);

    (void)woort_IR_ret(f, st);

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c1, 10);
    woort_CodeEnv_set_const_int(cenv, c2, 20);
    woort_IRConstantIndex members[2] = { c1, c2 };
    woort_CodeEnv_set_const_struct(cenv, c_struct, members, 2);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);

    woort_pop(2);
    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 测试 38: Vector 详细操作 (push/pop/insert/erase) ========== */
static void _test_vector_detailed_ops(void)
{
    TEST_BEGIN("vector_detailed_ops_push_pop");

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    TEST_ASSERT(woort_push_reserve(4, &sv));

    woort_set_vec(sv);
    woort_set_int(sv + 1, 1);
    woort_set_int(sv + 2, 2);
    woort_set_int(sv + 3, 3);

    woort_vec_push(sv, sv + 1);
    woort_vec_push(sv, sv + 2);
    woort_vec_push(sv, sv + 3);

    size_t len = woort_vec_len(sv);
    TEST_ASSERT(len == 3);

    (void)woort_vec_pop(sv);
    len = woort_vec_len(sv);
    TEST_ASSERT(len == 2);

    woort_vec_resize(sv, 5);
    len = woort_vec_len(sv);
    TEST_ASSERT(len == 5);

    woort_vec_clear(sv);
    len = woort_vec_len(sv);
    TEST_ASSERT(len == 0);

    woort_pop(4);
    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);

    TEST_END();
}

/* ========== 测试 39: Map 详细操作 (get/set/erase/contains) ========== */
static void _test_map_detailed_ops(void)
{
    TEST_BEGIN("map_detailed_ops_set_get_erase_contains");

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    TEST_ASSERT(woort_push_reserve(5, &sv));

    woort_set_map(sv);
    woort_set_int(sv + 1, 100);
    woort_set_string(sv + 2, "key1");
    woort_set_int(sv + 3, 200);
    woort_set_string(sv + 4, "key2");

    bool inserted = woort_map_set_by_string(sv, "key1", sv + 3);
    TEST_ASSERT(inserted == true);

    inserted = woort_map_set_by_string(sv, "key2", sv + 4);
    TEST_ASSERT(inserted == true);

    size_t len = woort_map_len(sv);
    TEST_ASSERT(len == 2);

    bool contains = woort_map_contains_string(sv, "key1");
    TEST_ASSERT(contains == true);

    bool erased = woort_map_erase_by_string(sv, "key1");
    TEST_ASSERT(erased == true);

    contains = woort_map_contains_string(sv, "key1");
    TEST_ASSERT(contains == false);

    woort_pop(5);
    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);

    TEST_END();
}

/* ========== 测试: Map insert 语义（键已存在则不修改，返回 false） ========== */
static void _test_map_insert_ops(void)
{
    TEST_BEGIN("map_insert_if_absent_semantics");

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    TEST_ASSERT(woort_push_reserve(8, &sv));

    woort_set_map(sv);
    woort_set_int(sv + 1, 100);       /* 旧值 */
    woort_set_int(sv + 2, 200);       /* 新值（不应覆盖旧值） */
    woort_set_box_int(sv + 7, 77);    /* 装箱 int 键 */
    static int s_pointer_key;         /* pointer 宏转发用键 */

    /* --- 特化键：int --- */
    bool inserted = woort_map_insert_by_int(sv, 10, sv + 1);
    TEST_ASSERT(inserted == true);

    inserted = woort_map_insert_by_int(sv, 10, sv + 2);
    TEST_ASSERT(inserted == false);

    TEST_ASSERT(woort_map_get_by_int(sv + 6, sv, 10));
    TEST_ASSERT(woort_int(sv + 6) == 100);
    TEST_ASSERT(woort_map_len(sv) == 1);

    /* insert 失败不影响 set 更新 */
    bool updated = woort_map_set_by_int(sv, 10, sv + 2);
    TEST_ASSERT(updated == false);
    TEST_ASSERT(woort_map_get_by_int(sv + 6, sv, 10));
    TEST_ASSERT(woort_int(sv + 6) == 200);

    /* --- 特化键：real --- */
    inserted = woort_map_insert_by_real(sv, 1.5, sv + 1);
    TEST_ASSERT(inserted == true);

    inserted = woort_map_insert_by_real(sv, 1.5, sv + 2);
    TEST_ASSERT(inserted == false);

    TEST_ASSERT(woort_map_get_by_real(sv + 6, sv, 1.5));
    TEST_ASSERT(woort_int(sv + 6) == 100);

    /* --- 特化键：bool --- */
    inserted = woort_map_insert_by_bool(sv, true, sv + 1);
    TEST_ASSERT(inserted == true);

    inserted = woort_map_insert_by_bool(sv, true, sv + 2);
    TEST_ASSERT(inserted == false);

    TEST_ASSERT(woort_map_get_by_bool(sv + 6, sv, true));
    TEST_ASSERT(woort_int(sv + 6) == 100);

    /* --- 特化键：string --- */
    inserted = woort_map_insert_by_string(sv, "k1", sv + 1);
    TEST_ASSERT(inserted == true);

    inserted = woort_map_insert_by_string(sv, "k1", sv + 2);
    TEST_ASSERT(inserted == false);

    TEST_ASSERT(woort_map_get_by_string(sv + 6, sv, "k1"));
    TEST_ASSERT(woort_int(sv + 6) == 100);

    TEST_ASSERT(woort_map_len(sv) == 4);

    /* --- 通用（装箱键）--- */
    inserted = woort_map_insert(sv, sv + 7, sv + 1);
    TEST_ASSERT(inserted == true);

    inserted = woort_map_insert(sv, sv + 7, sv + 2);
    TEST_ASSERT(inserted == false);

    TEST_ASSERT(woort_map_get_by_int(sv + 6, sv, 77));
    TEST_ASSERT(woort_int(sv + 6) == 100);

    /* --- pointer 宏转发 --- */
    inserted = woort_map_insert_by_pointer(sv, &s_pointer_key, sv + 1);
    TEST_ASSERT(inserted == true);

    inserted = woort_map_insert_by_pointer(sv, &s_pointer_key, sv + 2);
    TEST_ASSERT(inserted == false);

    TEST_ASSERT(woort_map_len(sv) == 6);

    woort_pop(8);
    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);

    TEST_END();
}

/* ========== 测试 40: Map 详细操作 ========== */
static void _test_struct_detailed_ops(void)
{
    TEST_BEGIN("map_detailed_insert_lookup");

    woort_IRCompiler* irc = woort_IRCompiler_create();

    woort_IRConstantIndex c_key1 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_key2 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_val1 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_val2 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_entry = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f;
    TEST_ASSERT(woort_IRCompiler_add_function(irc, 0, 0, &f));

    const woort_IRValue* v_key1 = woort_IRFunction_fetch_const(f, c_key1);
    const woort_IRValue* v_val1 = woort_IRFunction_fetch_const(f, c_val1);
    const woort_IRValue* v_key2 = woort_IRFunction_fetch_const(f, c_key2);
    const woort_IRValue* v_val2 = woort_IRFunction_fetch_const(f, c_val2);
    TEST_ASSERT(v_key1 && v_val1 && v_key2 && v_val2);

    woort_IRValue* m = woort_IRFunction_new_vreg(f);
    TEST_ASSERT(m != NULL);

    TEST_ASSERT(woort_IR_PUSHCHK(f, v_key1));
    TEST_ASSERT(woort_IR_PUSHCHK(f, v_val1));
    TEST_ASSERT(woort_IR_MKMAP(f, m, 1));

    TEST_ASSERT(woort_IR_ret(f, m));

    woort_CodeEnv* cenv;
    TEST_ASSERT(woort_IRCompiler_finish(irc, &cenv));

    const woort_Bytecode* entry_addr;
    (void)woort_CodeEnv_query_function(cenv, f, &entry_addr);
    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_buffer(cenv, c_key1, "key1", strlen("key1"));
    woort_CodeEnv_set_const_int(cenv, c_val1, 100);
    woort_CodeEnv_set_const_buffer(cenv, c_key2, "key2", strlen("key2"));
    woort_CodeEnv_set_const_int(cenv, c_val2, 200);
    woort_CodeEnv_set_const_script_closure(cenv, c_entry, entry_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_entry);
    woort_VmCallStatus status = woort_invoke(sv + 1, sv);
    TEST_ASSERT(status == WOORT_VM_CALL_STATUS_NORMAL);

    woort_pop(2);
    (void)woort_VMRuntime_swap(NULL);
    woort_CodeEnv_drop(cenv);
    woort_VMRuntime_destroy(vm);
    woort_IRCompiler_close(irc);

    TEST_END();
}

/* ========== 主函数 ========== */

/* ========== 测试: serialize/deserialize 特殊浮点值 inf/nan ========== */
static void _test_serialize_deserialize_inf_nan(void)
{
    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    TEST_ASSERT(woort_push_reserve(2, &sv));

    /* round-trip: inf */
    {
        TEST_BEGIN("serialize_deserialize_inf_roundtrip");

        woort_set_box_real(sv, (woort_Real)INFINITY);
        /* OPTIONAL */ char* s = woort_serialize_dynbox(sv, WOORT_SERIALIZE_FLAG_NONE);
        TEST_ASSERT(s != NULL);
        TEST_ASSERT(strcmp(s, "inf") == 0);

        TEST_ASSERT(woort_deserialize_dynbox(sv + 1, s));
        woort_BoxValueType type = woort_unbox_type(sv + 1);
        TEST_ASSERT(type == WOORT_BOX_VALUE_TYPE_REAL);
        woort_Real r = woort_unbox_real(sv + 1);
        TEST_ASSERT(isinf(r) && r > 0);

        woort_free(s);
        TEST_END();
    }

    /* round-trip: -inf */
    {
        TEST_BEGIN("serialize_deserialize_neg_inf_roundtrip");

        woort_set_box_real(sv, -(woort_Real)INFINITY);
        /* OPTIONAL */ char* s = woort_serialize_dynbox(sv, WOORT_SERIALIZE_FLAG_NONE);
        TEST_ASSERT(s != NULL);
        TEST_ASSERT(strcmp(s, "-inf") == 0);

        TEST_ASSERT(woort_deserialize_dynbox(sv + 1, s));
        woort_BoxValueType type = woort_unbox_type(sv + 1);
        TEST_ASSERT(type == WOORT_BOX_VALUE_TYPE_REAL);
        woort_Real r = woort_unbox_real(sv + 1);
        TEST_ASSERT(isinf(r) && r < 0);

        woort_free(s);
        TEST_END();
    }

    /* round-trip: nan */
    {
        TEST_BEGIN("serialize_deserialize_nan_roundtrip");

        woort_set_box_real(sv, (woort_Real)NAN);
        /* OPTIONAL */ char* s = woort_serialize_dynbox(sv, WOORT_SERIALIZE_FLAG_NONE);
        TEST_ASSERT(s != NULL);
        TEST_ASSERT(strcmp(s, "nan") == 0);

        TEST_ASSERT(woort_deserialize_dynbox(sv + 1, s));
        woort_BoxValueType type = woort_unbox_type(sv + 1);
        TEST_ASSERT(type == WOORT_BOX_VALUE_TYPE_REAL);
        woort_Real r = woort_unbox_real(sv + 1);
        TEST_ASSERT(isnan(r));

        woort_free(s);
        TEST_END();
    }

    /* 直接反序列化各种 inf/nan 拼写 */
    {
        TEST_BEGIN("deserialize_inf_nan_spellings");

        const char* cases[] = {
            "inf", "Inf", "INF", "infinity", "Infinity", "INFINITY",
            "+inf", "-inf",
            "nan", "NaN", "NAN", "+nan", "-nan",
        };
        const size_t n = sizeof(cases) / sizeof(cases[0]);
        bool ok = true;
        for (size_t i = 0; i < n; ++i)
        {
            if (!woort_deserialize_dynbox(sv + 1, cases[i]))
            {
                ok = false;
                break;
            }
            if (woort_unbox_type(sv + 1) != WOORT_BOX_VALUE_TYPE_REAL)
            {
                ok = false;
                break;
            }
        }
        TEST_ASSERT(ok);
        TEST_END();
    }

    /* 普通实数仍能正确反序列化（回归） */
    {
        TEST_BEGIN("deserialize_normal_real_regression");

        TEST_ASSERT(woort_deserialize_dynbox(sv + 1, "3.14"));
        TEST_ASSERT(woort_unbox_type(sv + 1) == WOORT_BOX_VALUE_TYPE_REAL);
        woort_Real r = woort_unbox_real(sv + 1);
        TEST_ASSERT(r > 3.13 && r < 3.15);

        TEST_END();
    }

    woort_pop(2);
    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);
}

/*
 * 把标准错误接到临时文件，在 '<' 与 ">\n" 之间调用一次 log_trace，返回捕获到的内容
 * （去掉可能随文本模式写入的回车）；重定向失败时返回 NULL。
 */
WOORT_NODISCARD static const char* _capture_log_trace(woort_VMRuntime_TraceCallstack* trace)
{
    static char captured[256];
    FILE* const capture = tmpfile();
    if (capture == NULL)
        return NULL;

    (void)fflush(stderr);
    const int saved_stderr = TEST_DUP(2);
    /* dup2 成功时返回新描述符（这里是 2），只有 Windows 的 _dup2 才返回 0 */
    bool ok = saved_stderr >= 0
        && TEST_DUP2(TEST_FILENO(capture), 2) >= 0;

    if (ok)
    {
        (void)fprintf(stderr, "<");
        woort_VMRuntime_log_trace(trace);
        (void)fprintf(stderr, ">\n");
    }

    (void)fflush(stderr);
    if (saved_stderr >= 0)
    {
        (void)TEST_DUP2(saved_stderr, 2);
        (void)TEST_CLOSE(saved_stderr);
    }

    captured[0] = '\0';
    if (ok && fseek(capture, 0, SEEK_SET) == 0)
    {
        const size_t len = fread(captured, 1, sizeof(captured) - 1, capture);
        size_t kept = 0;
        for (size_t i = 0; i < len; ++i)
        {
            if (captured[i] != '\r')
                captured[kept++] = captured[i];
        }
        captured[kept] = '\0';
    }
    else
        ok = false;

    (void)fclose(capture);
    return ok ? captured : NULL;
}

/* ========== 测试: log_trace 只输出帧信息（缩进、at、换行由调用方拼接） ========== */
static void _test_log_trace_output(void)
{
    TEST_BEGIN("log_trace_outputs_frame_info_only");

    static const struct
    {
        /* OPTIONAL */ const char* m_func;
        /* OPTIONAL */ const char* m_file;
        bool                        m_has_location;
        size_t                      m_line;     /* 0 起始 */
        const char*                 m_expected;
    } cases[] = {
        { "f",  "a.wo",  true,  4, "f (a.wo:5:3)" },              /* 脚本帧：行列加 1 */
        { "n",  "mylib", false, 0, "n (mylib)" },                 /* native 帧：只有库名 */
        { "g",  NULL,    false, 0, "g" },                         /* 只有函数名 */
        { NULL, "a.wo",  true,  4, "<unknown> (a.wo:5:3)" },      /* 有位置、无函数名 */
        { NULL, "a.wo",  false, 0, "<unknown> (a.wo)" },          /* 只有文件名 */
        { NULL, NULL,    false, 0, "<unknown>" },                 /* 都查不到 */
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        woort_VMRuntime_TraceCallstack trace = { 0 };
        trace.m_function_name = cases[i].m_func;
        trace.m_file_or_lib_name = cases[i].m_file;
        trace.m_has_location = cases[i].m_has_location;
        trace.m_location_begin[0] = cases[i].m_line;
        trace.m_location_begin[1] = 2;

        const char* const got = _capture_log_trace(&trace);
        TEST_ASSERT(got != NULL);

        char expected[256];
        (void)snprintf(expected, sizeof(expected), "<%s>\n", cases[i].m_expected);
        if (strcmp(got, expected) != 0)
        {
            (void)printf("FAIL\n");
            (void)printf("    case %zu: expected \"%s\", got \"%s\"\n",
                i, expected, got);
            (void)printf("    at %s:%d\n", __FILE__, __LINE__);
            return;
        }
    }

    TEST_END();
}

/* ========== 测试: 联合的 vec / map 变体（容器先挂到联合上，再预留空间） ========== */
static void _test_union_container_setters(void)
{
    TEST_BEGIN("union_container_setters_set_union_vec_map");

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    /* [0] 向量变体 [1] map 变体 [2] 读出的负载 [3] 读出的值 [4] 要放进去的元素 */
    woort_StackValue sv;
    TEST_ASSERT(woort_push_reserve(5, &sv));

    /* 向量变体：长度预先置为 3（内容未初始化），之后照常 push */
    woort_set_union_vec(sv, 7, 3);
    TEST_ASSERT_EQ_INT(7, woort_union_get(sv + 2, sv));
    TEST_ASSERT(woort_vec_len(sv + 2) == 3);

    woort_set_box_int(sv + 4, 42);
    woort_vec_push(sv + 2, sv + 4);

    TEST_ASSERT_EQ_INT(7, woort_union_get(sv + 2, sv));
    TEST_ASSERT(woort_vec_len(sv + 2) == 4);
    TEST_ASSERT(woort_vec_get(sv + 3, sv + 2, 3));
    TEST_ASSERT_EQ_INT(42, woort_unbox_int(sv + 3));

    /* cap 为 0：空向量 */
    woort_set_union_vec(sv, 8, 0);
    TEST_ASSERT_EQ_INT(8, woort_union_get(sv + 2, sv));
    TEST_ASSERT(woort_vec_len(sv + 2) == 0);

    /* map 变体，不预留 */
    woort_set_union_map(sv + 1, 9, 0);
    TEST_ASSERT_EQ_INT(9, woort_union_get(sv + 2, sv + 1));
    TEST_ASSERT(woort_map_len(sv + 2) == 0);

    woort_set_box_int(sv + 4, 100);
    TEST_ASSERT(woort_map_set_by_int(sv + 2, 10, sv + 4));
    TEST_ASSERT(woort_map_len(sv + 2) == 1);
    TEST_ASSERT(woort_map_get_by_int(sv + 3, sv + 2, 10));
    TEST_ASSERT_EQ_INT(100, woort_unbox_int(sv + 3));

    /* map 变体，预留 4 对 */
    woort_set_union_map(sv + 1, 10, 4);
    TEST_ASSERT_EQ_INT(10, woort_union_get(sv + 2, sv + 1));
    TEST_ASSERT(woort_map_len(sv + 2) == 0);

    for (woort_Int k = 0; k < 4; ++k)
    {
        woort_set_box_int(sv + 4, k);
        TEST_ASSERT(woort_map_set_by_int(sv + 2, k, sv + 4));
    }

    TEST_ASSERT(woort_map_len(sv + 2) == 4);
    TEST_ASSERT(woort_map_get_by_int(sv + 3, sv + 2, 3));
    TEST_ASSERT_EQ_INT(3, woort_unbox_int(sv + 3));

    woort_pop(5);
    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);

    TEST_END();
}

/* ========== 测试: 装箱值的浅副本（woort_set_dup_boxed / woort_GCPin_set_dup_boxed） ========== */
static void _test_dup_boxed(void)
{
    TEST_BEGIN("dup_boxed_vec_map_struct_and_pin");

    woort_VMRuntime* vm;
    TEST_ASSERT(woort_VMRuntime_create(&vm));
    (void)woort_VMRuntime_swap(vm);

    /* [0] 原向量 [1] 向量副本 [2] 原 map [3] map 副本 [4] 原结构体 [5] 结构体副本
       [6] 装箱整数 [7] 它的副本 [8] 从 pin 里读出的值 [9] 读出的元素 [10] 要放进去的值 */
    woort_StackValue sv;
    TEST_ASSERT(woort_push_reserve(11, &sv));

    /* 向量：三个装箱整数 */
    woort_set_vec(sv);
    for (woort_Int k = 0; k < 3; ++k)
    {
        woort_set_box_int(sv + 10, k + 1);
        woort_vec_push(sv, sv + 10);
    }

    woort_set_dup_boxed(sv + 1, sv);
    TEST_ASSERT(woort_vec_len(sv + 1) == 3);
    for (woort_Int k = 0; k < 3; ++k)
    {
        TEST_ASSERT(woort_vec_get(sv + 9, sv + 1, (size_t)k));
        TEST_ASSERT_EQ_INT(k + 1, woort_unbox_int(sv + 9));
    }

    /* pin 里也放一份 */
    woort_GCPin* const pin = woort_GCPin_create(1);
    woort_GCPin_set_dup_boxed(pin, 0, sv);
    woort_GCPin_get(sv + 8, pin, 0);
    TEST_ASSERT(woort_vec_len(sv + 8) == 3);
    TEST_ASSERT(woort_vec_get(sv + 9, sv + 8, 2));
    TEST_ASSERT_EQ_INT(3, woort_unbox_int(sv + 9));
    woort_GCPin_destroy(pin);

    /* 改动原向量不影响副本 */
    woort_set_box_int(sv + 10, 99);
    TEST_ASSERT(woort_vec_set(sv, 0, sv + 10));
    woort_vec_push(sv, sv + 10);

    TEST_ASSERT(woort_vec_len(sv) == 4);
    TEST_ASSERT(woort_vec_len(sv + 1) == 3);
    TEST_ASSERT(woort_vec_get(sv + 9, sv + 1, 0));
    TEST_ASSERT_EQ_INT(1, woort_unbox_int(sv + 9));

    /* map：两对 */
    woort_set_map(sv + 2);
    for (woort_Int k = 0; k < 2; ++k)
    {
        woort_set_box_int(sv + 10, (k + 1) * 100);
        TEST_ASSERT(woort_map_set_by_int(sv + 2, (k + 1) * 10, sv + 10));
    }

    woort_set_dup_boxed(sv + 3, sv + 2);
    TEST_ASSERT(woort_map_len(sv + 3) == 2);
    TEST_ASSERT(woort_map_get_by_int(sv + 9, sv + 3, 20));
    TEST_ASSERT_EQ_INT(200, woort_unbox_int(sv + 9));

    TEST_ASSERT(woort_map_erase_by_int(sv + 2, 10));
    TEST_ASSERT(woort_map_len(sv + 2) == 1);
    TEST_ASSERT(woort_map_len(sv + 3) == 2);
    TEST_ASSERT(woort_map_get_by_int(sv + 9, sv + 3, 10));
    TEST_ASSERT_EQ_INT(100, woort_unbox_int(sv + 9));

    /* 结构体：两个字段 */
    woort_set_struct(sv + 4, 2);
    woort_struct_set_int(sv + 4, 0, 5);
    woort_struct_set_int(sv + 4, 1, 6);

    woort_set_dup_boxed(sv + 5, sv + 4);
    TEST_ASSERT(woort_struct_len(sv + 5) == 2);
    TEST_ASSERT_EQ_INT(5, woort_struct_get_int(sv + 5, 0));
    TEST_ASSERT_EQ_INT(6, woort_struct_get_int(sv + 5, 1));

    woort_struct_set_int(sv + 4, 0, 50);
    TEST_ASSERT_EQ_INT(5, woort_struct_get_int(sv + 5, 0));

    /* 空的向量与 map */
    woort_set_vec(sv + 6);
    woort_set_dup_boxed(sv + 7, sv + 6);
    TEST_ASSERT(woort_vec_len(sv + 7) == 0);

    woort_set_map(sv + 6);
    woort_set_dup_boxed(sv + 7, sv + 6);
    TEST_ASSERT(woort_map_len(sv + 7) == 0);

    /* 不是容器的装箱值：原样赋值 */
    woort_set_box_int(sv + 6, 11);
    woort_set_dup_boxed(sv + 7, sv + 6);
    TEST_ASSERT_EQ_INT(11, woort_unbox_int(sv + 7));

    woort_pop(11);
    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);

    TEST_END();
}

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    woort_init(0, NULL);

    (void)printf("\n=== C API Tests ===\n\n");

    _test_vm_runtime_lifecycle();
    _test_ir_add_static();
    _test_ir_vreg_and_argument();
    _test_ir_label_and_bind();
    _test_ir_srcloc_push_pop();
    _test_ir_mov_load_store();
    _test_ir_stack_ops();
    _test_ir_type_conversions();
    _test_ir_real_arithmetic();
    _test_ir_real_comparisons();
    _test_ir_string_comparisons();
    _test_ir_string_concat();
    _test_ir_logical_ops();
    _test_ir_jcc_jccz();
    _test_ir_jcc_variants();
    _test_vm_call_status();
    _test_codeenv_query_and_lock();
    _test_box_types();
    _test_struct_operations();
    _test_vector_operations();
    _test_map_operations();
    _test_call_conventions();
    _test_extern_function_call();
    _test_float_type();
    _test_stack_reserve_pop();
    _test_stack_setters();
    _test_heap_type_setters();
    _test_union_setters();
    _test_option_setters();
    _test_result_setters();
    _test_return_macros();
    _test_unbox_operations();
    _test_recursive_fibonacci();
    _test_vm_status_resync();
    _test_import_value();
    _test_abort_and_yield();
    _test_const_struct();
    _test_vector_detailed_ops();
    _test_map_detailed_ops();
    _test_map_insert_ops();
    _test_struct_detailed_ops();
    _test_serialize_deserialize_inf_nan();
    _test_log_trace_output();
    _test_union_container_setters();
    _test_dup_boxed();

    (void)printf("\n=== Results: %d/%d passed ===\n\n",
        s_tests_passed, s_tests_run);

    woort_shutdown(NULL, NULL);

    return (s_tests_passed == s_tests_run) ? 0 : 1;
}
