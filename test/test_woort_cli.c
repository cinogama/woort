/*
 * test_woort_cli.c
 *
 * 运行期命令行选项（--woort-）的校验：
 *   1. 缺值、不是十进制整数、超出范围，以及不认识的 --woort- 选项，都向 stderr 报一条
 *      错误后忽略这一项：设置保持默认值，启动照常继续
 *   2. 同一组参数里合法的选项照常生效：出错前后的选项都继续解析
 *   3. 认得的选项一律消耗后一个参数：缺值的选项后面紧跟另一个选项时，后者被当成
 *      它的值，两个都不生效
 *
 * woort_init 每个进程只能做一次，所以所有情形放进同一次启动的命令行里。
 * 运行时会在 stderr 看到几条预期的报错，不是测试失败。
 */

#include "woort.h"
#include "woort_setting.h"

#include <stdio.h>
#include <stdbool.h>

/* ========== 测试基础设施 ========== */

static int s_tests_run = 0;
static int s_tests_passed = 0;

#define TEST_BEGIN(name)                                        \
    do {                                                        \
        const char* _test_name = (name);                        \
        s_tests_run++;                                          \
        (void)printf("  [TEST] %-50s ", _test_name);            \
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

/* 构建的默认值：与 src/woort_setting.c 保持一致 */
#ifdef NDEBUG
static const bool                     WOORT_DEFAULT_ENABLE_JIT    = true;
static const woort_SettingInlineCall_t WOORT_DEFAULT_INLINE_CALL   = WOORT_SETTING_INLINE_CALL_HEURISTIC;
static const uint32_t                 WOORT_DEFAULT_PASSES        = WOORT_IRV2_PASS_ALL;
static const woort_IRv2DebugLevel     WOORT_DEFAULT_DEBUG_LEVEL   = WOORT_IRv2_DEBUG_LOCATIONS;
#else
static const bool                     WOORT_DEFAULT_ENABLE_JIT    = false;
static const woort_SettingInlineCall_t WOORT_DEFAULT_INLINE_CALL   = WOORT_SETTING_INLINE_CALL_OFF;
static const uint32_t                 WOORT_DEFAULT_PASSES        = 0;
static const woort_IRv2DebugLevel     WOORT_DEFAULT_DEBUG_LEVEL   = WOORT_IRv2_DEBUG_FULL;
#endif

/* ========== 测试 1: 非法取值与不认识的选项都保持默认值 ========== */

static void _test_cli_invalid_keeps_defaults(void)
{
    TEST_BEGIN("cli_invalid_keeps_defaults");

    /* --woort-enable-ctrlc-debug 2：超出 [0, 1] */
    TEST_ASSERT(_woort_setting_get_hook_ctrl_c_bring_up_debugger());

    /* --woort-enable-jit yes：不是十进制整数 */
    TEST_ASSERT(_woort_setting_get_enable_jit() == WOORT_DEFAULT_ENABLE_JIT);

    /* --woort-halt-panic-vm 9：超出 [0, 3] */
    TEST_ASSERT(_woort_setting_get_halt_panic_vm_mode() == WOORT_HALT_PANIC_VM_MODE_DONOT_HALT);

    /* --woort-gc-max-reserved-memory -1 不生效，后面的合法值 512 生效 */
    TEST_ASSERT(_woort_setting_get_max_reserved_memory_in_mb() == 512);

    /* --woort-optimize-inline-call 3 不生效，后面的合法值 1 生效 */
    TEST_ASSERT(_woort_setting_get_optimize_inline_call() == WOORT_SETTING_INLINE_CALL_MARKED);

    /* --woort-debug-level 5 不生效，也不会把后面的合法值 2 冲掉 */
    TEST_ASSERT(_woort_setting_get_default_debug_level() == WOORT_IRv2_DEBUG_FUNCTIONS);

    /* --woort-optimize-simplify 2 不生效：化简保持默认 */
    TEST_ASSERT((_woort_setting_get_optimize_passes()
        & WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_SIMPLIFY))
        == (WOORT_DEFAULT_PASSES & WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_SIMPLIFY)));

    /* --woort-optimize-sinking 末尾缺值：忽略这一项，下沉保持默认 */
    TEST_ASSERT((_woort_setting_get_optimize_passes()
        & WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_SINKING))
        == (WOORT_DEFAULT_PASSES & WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_SINKING)));

    TEST_END();
}

/* ========== 测试 2: 缺值的选项消耗后一个参数；其余合法的选项照常生效 ========== */

static void _test_cli_valid_applies(void)
{
    TEST_BEGIN("cli_valid_applies");

    /* --woort-halt-panic-vm 缺值：后面紧跟的 --woort-optimize-dead-code 被当成它的值，
       它自己的值 0 就落单了，所以 dead-code 保持默认，两项都不生效 */
    TEST_ASSERT(_woort_setting_get_halt_panic_vm_mode() == WOORT_HALT_PANIC_VM_MODE_DONOT_HALT);
    TEST_ASSERT(_woort_setting_get_optimize_passes() == WOORT_DEFAULT_PASSES);

    /* 合法的选项照常生效 */
    TEST_ASSERT(_woort_setting_get_optimize_inline_call() == WOORT_SETTING_INLINE_CALL_MARKED);
    TEST_ASSERT(_woort_setting_get_max_reserved_memory_in_mb() == 512);
    TEST_ASSERT(_woort_setting_get_default_debug_level() == WOORT_IRv2_DEBUG_FUNCTIONS);

    TEST_END();
}

/* ========== 测试 3: 不认识的选项只是报错，不影响后面的选项 ========== */

static void _test_cli_unknown_option_ignored(void)
{
    TEST_BEGIN("cli_unknown_option_ignored");

    /* --woort-no-such-option 与 --woort-optimize-no-such-pass 都不消耗后一个参数：
       落单的 "1" 不以 --woort- 开头而被跳过，没有成为任何选项的值，后面合法的调试等级照常生效 */
    TEST_ASSERT(_woort_setting_get_default_debug_level() == WOORT_IRv2_DEBUG_FUNCTIONS);
    TEST_ASSERT(_woort_setting_get_enable_jit() == WOORT_DEFAULT_ENABLE_JIT);

    TEST_END();
}

/* ========== 主函数 ========== */

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    /*
     * 一次启动里覆盖所有情形：
     *   - 前一段全是非法取值 / 不认识的选项，必须保持默认值
     *   - 缺值的选项后面直接是另一个选项：后者被当成值消耗掉，两个都不生效
     *   - 合法的选项照常生效
     *   - 最后一项缺值，解析器不能越界
     */
    char* cli[] = {
        "test_woort_cli",

        /* 非法取值：报错、忽略，保持默认值 */
        "--woort-enable-ctrlc-debug", "2",
        "--woort-enable-jit", "yes",
        "--woort-gc-max-reserved-memory", "-1",
        "--woort-halt-panic-vm", "9",
        "--woort-optimize-inline-call", "3",
        "--woort-debug-level", "5",
        "--woort-optimize-simplify", "2",

        /* 不认识的选项：报错、忽略 */
        "--woort-optimize-no-such-pass", "1",
        "--woort-no-such-option",

        /* 缺值：后面的 --woort-optimize-dead-code 被当成值，连同它自己的值 0 都不生效 */
        "--woort-halt-panic-vm", "--woort-optimize-dead-code", "0",

        /* 合法取值：生效 */
        "--woort-optimize-inline-call", "1",
        "--woort-gc-max-reserved-memory", "512",
        "--woort-debug-level", "2",

        /* 末尾缺值 */
        "--woort-optimize-sinking",

        NULL
    };

    woort_init((int)(sizeof(cli) / sizeof(cli[0])) - 1, cli);

    (void)printf("\n=== Runtime Command Line Tests ===\n\n");
    (void)printf("  (stderr lines above are expected: bad options are reported and ignored)\n\n");

    _test_cli_invalid_keeps_defaults();
    _test_cli_valid_applies();
    _test_cli_unknown_option_ignored();

    (void)printf("\n=== Results: %d/%d passed ===\n\n",
        s_tests_passed, s_tests_run);

    woort_shutdown();

    return (s_tests_passed == s_tests_run) ? 0 : 1;
}
