/*
 * test_woort_optimize_level.c
 *
 * --woort-optimize <0|1|2|3> 总挡位的校验：
 *   1. 四个挡位各自映射到预期的插槽掩码与内联挡位
 *   2. 命令行里的 --woort-optimize 生效；后面的总挡位覆盖前面的，写在其后的
 *      逐项开关覆盖对应的设置
 *   3. 非法取值与末尾缺值报错后忽略，不改变已有设置
 *
 * woort_init 每个进程只能做一次，所以命令行里的情形放进同一次启动。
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

/* ========== 测试 1: 四个挡位的预设 ========== */

/* 挡位 1 开启除尾递归消除、循环旋转之外的全部插槽 */
static uint32_t _level1_passes(void)
{
    return WOORT_IRV2_PASS_ALL &
        ~(WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_TAIL_RECURSION) |
          WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_LOOP_ROTATION));
}

static void _test_level_presets(void)
{
    TEST_BEGIN("level_presets");

    const uint32_t saved_passes = _woort_setting_get_optimize_passes();
    const woort_SettingInlineCall_t saved_inline = _woort_setting_get_optimize_inline_call();

    _woort_setting_set_optimize_level(WOORT_SETTING_OPTIMIZE_LEVEL_0);
    TEST_ASSERT(_woort_setting_get_optimize_passes() == 0);
    TEST_ASSERT(_woort_setting_get_optimize_inline_call() == WOORT_SETTING_INLINE_CALL_OFF);

    _woort_setting_set_optimize_level(WOORT_SETTING_OPTIMIZE_LEVEL_1);
    TEST_ASSERT(_woort_setting_get_optimize_passes() == _level1_passes());
    TEST_ASSERT((_woort_setting_get_optimize_passes()
        & WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_SIMPLIFY)) != 0);
    TEST_ASSERT((_woort_setting_get_optimize_passes()
        & WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_TAIL_RECURSION)) == 0);
    TEST_ASSERT((_woort_setting_get_optimize_passes()
        & WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_LOOP_ROTATION)) == 0);
    TEST_ASSERT(_woort_setting_get_optimize_inline_call() == WOORT_SETTING_INLINE_CALL_OFF);

    _woort_setting_set_optimize_level(WOORT_SETTING_OPTIMIZE_LEVEL_2);
    TEST_ASSERT(_woort_setting_get_optimize_passes() == WOORT_IRV2_PASS_ALL);
    TEST_ASSERT(_woort_setting_get_optimize_inline_call() == WOORT_SETTING_INLINE_CALL_MARKED);

    _woort_setting_set_optimize_level(WOORT_SETTING_OPTIMIZE_LEVEL_3);
    TEST_ASSERT(_woort_setting_get_optimize_passes() == WOORT_IRV2_PASS_ALL);
    TEST_ASSERT(_woort_setting_get_optimize_inline_call() == WOORT_SETTING_INLINE_CALL_HEURISTIC);

    _woort_setting_set_optimize_passes(saved_passes);
    _woort_setting_set_optimize_inline_call(saved_inline);

    TEST_END();
}

/* ========== 测试 2: 命令行挡位与逐项覆盖 ========== */

static void _test_cli_level_and_overrides(void)
{
    TEST_BEGIN("cli_level_and_overrides");

    /* 先写 2、再写 1：后写的总挡位生效；再关掉化简、打开尾递归、改内联挡位，
       都覆盖挡位 1 的预设；最后的非法值与缺值都不改变这些设置 */
    const uint32_t expected_passes =
        (_level1_passes() & ~WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_SIMPLIFY)) |
        WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_TAIL_RECURSION);

    TEST_ASSERT(_woort_setting_get_optimize_passes() == expected_passes);
    TEST_ASSERT(_woort_setting_get_optimize_inline_call() == WOORT_SETTING_INLINE_CALL_HEURISTIC);
    TEST_ASSERT((_woort_setting_get_optimize_passes()
        & WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_SINKING)) != 0);
    TEST_ASSERT((_woort_setting_get_optimize_passes()
        & WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_LOOP_ROTATION)) == 0);

    TEST_END();
}

/* ========== 主函数 ========== */

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    char* cli[] = {
        "test_woort_optimize_level",

        "--woort-optimize", "2",
        "--woort-optimize", "1",
        "--woort-optimize-simplify", "0",
        "--woort-optimize-tail-recursion", "1",
        "--woort-optimize-inline-call", "2",

        /* 非法取值与末尾缺值：报错后忽略，已有设置不变 */
        "--woort-optimize", "4",
        "--woort-optimize",

        NULL
    };

    woort_init((int)(sizeof(cli) / sizeof(cli[0])) - 1, cli);

    (void)printf("\n=== Runtime Optimize Level Tests ===\n\n");
    (void)printf("  (stderr lines above are expected: bad options are reported and ignored)\n\n");

    _test_level_presets();
    _test_cli_level_and_overrides();

    (void)printf("\n=== Results: %d/%d passed ===\n\n",
        s_tests_passed, s_tests_run);

    woort_shutdown();

    return (s_tests_passed == s_tests_run) ? 0 : 1;
}
