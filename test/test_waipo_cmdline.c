/*
 * test_waipo_cmdline.c
 *
 * 端到端验证命令行调试器（_woort_WAIPO_Debugger_process_cmdline）围绕 bt / frame 的
 * 调用栈展示：
 *   1. bt 为每一帧输出层号：自栈顶 #0 起向外递增，与 frame 命令的 frameid 同一套编号；
 *   2. frame 按层号选中一帧后，输出同一格式的帧行并展示该帧源码，bt 以 '>' 标出该帧；
 *   3. frame 不带层号时重新显示当前帧；层号越界 / 非数字时给出提示，选中帧不变；
 *   4. bt <depth> 截断调用栈时说明剩余帧数；选中帧被截掉时另行提示；
 *   5. vm 列表里各 VM 的调用栈同样按层号输出（不标记选中帧）；
 *   6. stack 输出选中帧自它自己的 SP 到 SB 的栈槽（含 SP），带偏移时输出单个
 *      [SB+offset]；可访问范围自该帧自己的 SP 到栈尾：栈顶帧取 VM 当前的 SP，
 *      外层帧取它发起调用时的 SP（不是 VM 当前栈顶帧的 SP），越界 / 非数字时
 *      给出提示，偏移的正负方向按栈的生长方向判定。
 *
 * 在陷阱回调里驱动 REPL：把标准输入接到按运行期栈位置生成的命令脚本、标准输出接到
 * 临时文件，会话结束后读回输出按序断言。源码经 VFS 提供（woovf:// 虚拟文件），使
 * frame 命令能展示真实的源码行。
 *
 * 程序（各函数的全部指令共享该函数的 srcloc，覆盖该行起 200 列，source 命令整行高亮）：
 *   f3  （行 14）  v = ADDI(a, b); ret v
 *   f2  （行 9）   r = CALLNWO(f3); v = ADDI(r, a); ret v
 *   main（行 4）   r = CALLNWO(f2); v = ADDI(r, a); ret v
 * 行号为 srcloc 行号（0 起始），source 命令显示时加 1。断点设在 f3 所在行，命中时
 * 调用栈由内向外为 f3、f2、main，共 3 层：第 0 层的位置是当前指令，其余各层的位置
 * 是发起调用的指令，均落在各自函数的 srcloc 上。
 */

#ifdef WOORT_STATIC_LIB

/* 混含内部头（woort_waipo_debugger.h 等）需要完整版 woort_Value，
   与库内编译单元一致地声明 WOORT_IMPL；静态库下 WOORT_API 为空，链接不受影响 */
#define WOORT_IMPL 1

#include "woort.h"
#include "woort_waipo_debugger.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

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

/* ===================================================================== */

static int s_failures = 0;

#define CHECK(cond)                                                     \
    do                                                                  \
    {                                                                   \
        if (!(cond))                                                    \
        {                                                               \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            ++s_failures;                                               \
        }                                                               \
    } while (0)

#define TEST_FILE "test_waipo_cmdline.wo"
#define TEST_FILE_URI "woovf://" TEST_FILE

#define LINE_MAIN 4u  /* main，source 命令显示为第 5 行 */
#define LINE_F2 9u    /* f2，显示为第 10 行 */
#define LINE_F3 14u   /* f3，显示为第 15 行 */

/*
 * 虚拟源码：每行以自身的行号开头，便于与 source 命令输出的行号列对照。
 * 行 5 为 main，行 10 为 f2，行 15 为 f3。
 */
static const char WOORT_TEST_SOURCE[] =
    " 1| // fake source, provided through the VFS\n"
    " 2| var a = 30\n"
    " 3| var b = 12\n"
    " 4| \n"
    " 5| fn main() { r = f2(); return r + a }\n"
    " 6| \n"
    " 7| \n"
    " 8| \n"
    " 9| \n"
    "10| fn f2() { r = f3(); return r + a }\n"
    "11| \n"
    "12| \n"
    "13| \n"
    "14| \n"
    "15| fn f3() { return a + b }\n"
    "16| \n"
    "17| // end\n";

/*
 * 喂给 REPL 的命令脚本（空行会重复上一条命令，脚本中不能留空行）：
 *   bt             三层调用栈，选中栈顶帧
 *   f 1            选中 f2，展示其源码
 *   bt             f2 所在帧带 '>'
 *   f              不带层号：重新显示当前帧
 *   f 9            越界
 *   f abc          非数字
 *   bt 2           只留最内两层；前两条失败的 frame 不得改变选中帧
 *   f 2            选中 main，展示其源码
 *   bt 1           选中帧被截掉
 *   vm             列表中的调用栈同样带层号
 *   stack          main 帧：自 main 自己的 SP（它调用 f2 时的 SP）到它的 SB
 *   stack <sp>     main 自己的 SP 本身（包含 SP），与 dump 第一行同值
 *   stack <sp-1>   main 自己的 SP 之下一格，越界（内层帧的地盘）
 *   stack 0 / +3 / -1   单个槽
 *   stack 100000 / -100000  越界
 *   stack abc / -  非数字
 *   st 0           别名
 *   f 0            选中 f3，展示其源码
 *   stack          f3 帧：自 f3 自己的 SP（栈顶帧，即 VM 当前的 SP）到它的 SB
 *   stack <sp>     SP 本身（包含 SP）
 *   stack <sp-1>   SP 之下一格，越界
 *   stack <tail>   栈尾（最高地址槽）
 *   stack <tail+1> 栈尾之上一格，越界
 *   stack 0
 *   c              结束会话
 *
 * 六个按运行期栈位置填进去的偏移依次是 main 自己的 SP、main 自己的 SP-1、
 * 第 0 帧自己的 SP、SP-1、栈尾与栈尾+1 的 SB 相对偏移。
 */
static const char WOORT_TEST_COMMANDS_FORMAT[] =
    "bt\n"
    "f 1\n"
    "bt\n"
    "f\n"
    "f 9\n"
    "f abc\n"
    "bt 2\n"
    "f 2\n"
    "bt 1\n"
    "vm\n"
    "stack\n"
    "stack %lld\n"
    "stack %lld\n"
    "stack 0\n"
    "stack +3\n"
    "stack -1\n"
    "stack 100000\n"
    "stack -100000\n"
    "stack abc\n"
    "stack -\n"
    "st 0\n"
    "f 0\n"
    "stack\n"
    "stack %lld\n"
    "stack %lld\n"
    "stack %lld\n"
    "stack %lld\n"
    "stack 0\n"
    "c\n";

static char s_commands[4096];

static char s_output[65536];

/* 会话开始时各帧自己的 SP / VM 当前的 SP / 栈尾相对该帧 SB 的偏移（0..2 层） */
static long long s_frame_sp_offset[3];
static long long s_vm_sp_offset[3];
static long long s_tail_offset[3];

static bool s_session_attempted = false;
static bool s_session_ok = false;
static woort_WAIPO_TrapEndBehavior s_session_behavior = WOORT_WAIPO_TRAP_CONTINUE;

/* ===================================================================== */

/* 断言 expected 自 *cursor 起按序出现，并把 *cursor 推进到其后 */
WOORT_NODISCARD static bool _expect_text(const char** cursor, const char* expected)
{
    const size_t len = strlen(expected);
    if (strncmp(*cursor, expected, len) == 0)
    {
        *cursor += len;
        return true;
    }

    printf("FAIL: expected \"%s\"\n"
           "     got      \"%.200s\"\n", expected, *cursor);
    return false;
}

/* 断言 marker 出现（忽略 *cursor 与它之间的输出），并把 *cursor 推进到其后 */
WOORT_NODISCARD static bool _expect_marker(const char** cursor, const char* marker)
{
    const char* const found = strstr(*cursor, marker);
    if (found != NULL)
    {
        *cursor = found + strlen(marker);
        return true;
    }

    printf("FAIL: expected ...\"%s\"\n"
           "     got      \"%.200s\"\n", marker, *cursor);
    return false;
}

/* 断言一帧行，selected 决定层号前是否带 '>'（各帧缩进相同、层号对齐） */
WOORT_NODISCARD static bool _expect_frame(
    const char** cursor, bool selected, const char* id, const char* func, unsigned line)
{
    char expected[256];
    (void)snprintf(expected, sizeof(expected), "%s#%s  %s (%s:%u:1)\n",
        selected ? "  > " : "    ", id, func, TEST_FILE_URI, line);
    return _expect_text(cursor, expected);
}

/* 断言 source 命令高亮显示了第 line 行（内容为 content），其余行不关心 */
WOORT_NODISCARD static bool _expect_source_line(const char** cursor, unsigned line, const char* content)
{
    char expected[512];
    (void)snprintf(expected, sizeof(expected),
        "> %5u | " WOORT_ANSI_INV "%s" WOORT_ANSI_RST " \n", line, content);
    return _expect_marker(cursor, expected);
}

/*
 * 断言一整行栈槽输出 "[SB<offset>] = <value>\n" 的前缀，*cursor 移到行尾换行之后；
 * out_value/out_value_len（可为 NULL）取值的文本，用于比对不同命令读到的同一槽。
 */
WOORT_NODISCARD static bool _expect_stack_slot(
    const char** cursor, long long offset,
    /* OPTIONAL */ const char** out_value,
    /* OPTIONAL */ size_t* out_value_len)
{
    char prefix[64];
    (void)snprintf(prefix, sizeof(prefix), "[SB%+lld] = ", offset);

    const size_t prefix_len = strlen(prefix);
    if (strncmp(*cursor, prefix, prefix_len) != 0)
    {
        printf("FAIL: expected \"%s\"\n"
               "     got      \"%.200s\"\n", prefix, *cursor);
        return false;
    }

    const char* const value_begin = *cursor + prefix_len;
    const char* const newline = strchr(value_begin, '\n');
    if (newline == NULL)
    {
        printf("FAIL: no newline after \"%s\"\n", prefix);
        return false;
    }

    if (out_value != NULL)
        *out_value = value_begin;
    if (out_value_len != NULL)
        *out_value_len = (size_t)(newline - value_begin);

    *cursor = newline + 1;
    return true;
}

/*
 * 断言 stack 命令输出的一整帧（自 lo 到 0 每个偏移一行），
 * out_first_* 取 [SB<lo>] 的值文本，out_last_* 取 [SB+0] 的值文本。
 */
WOORT_NODISCARD static bool _expect_stack_dump(
    const char** cursor, long long lo,
    /* OPTIONAL */ const char** out_first_value,
    /* OPTIONAL */ size_t* out_first_value_len,
    /* OPTIONAL */ const char** out_last_value,
    /* OPTIONAL */ size_t* out_last_value_len)
{
    const char* first_value = NULL;
    size_t first_value_len = 0;
    const char* last_value = NULL;
    size_t last_value_len = 0;

    for (long long offset = lo; offset <= 0; ++offset)
    {
        const char* value = NULL;
        size_t value_len = 0;

        if (!_expect_stack_slot(cursor, offset, &value, &value_len))
            return false;

        if (offset == lo)
        {
            first_value = value;
            first_value_len = value_len;
        }
        if (offset == 0)
        {
            last_value = value;
            last_value_len = value_len;
        }
    }

    if (out_first_value != NULL)
        *out_first_value = first_value;
    if (out_first_value_len != NULL)
        *out_first_value_len = first_value_len;
    if (out_last_value != NULL)
        *out_last_value = last_value;
    if (out_last_value_len != NULL)
        *out_last_value_len = last_value_len;
    return true;
}

/* 断言 stack 命令的帧头（含 REPL 提示符） */
WOORT_NODISCARD static bool _expect_stack_header(
    const char** cursor, unsigned frame, const char* func, long long lo)
{
    char expected[256];
    (void)snprintf(expected, sizeof(expected),
        "> Frame #%u (%s): [SB%+lld]..[SB+0]\n", frame, func, lo);
    return _expect_text(cursor, expected);
}

/*
 * 把标准输入接到命令脚本、标准输出接到临时文件，驱动一次 REPL 会话。
 * 返回会话的结束行为，会话输出读入 s_output；重定向失败时返回 false。
 */
WOORT_NODISCARD static bool _run_session(
    woort_WAIPO_Debugger* debugger,
    woort_VMRuntime* vm,
    const char* commands,
    woort_WAIPO_TrapEndBehavior* out_behavior)
{
    FILE* const input = tmpfile();
    FILE* const capture = tmpfile();
    if (input == NULL || capture == NULL)
    {
        if (input != NULL)
            (void)fclose(input);
        if (capture != NULL)
            (void)fclose(capture);
        return false;
    }

    bool ok = fputs(commands, input) != EOF
        && fseek(input, 0, SEEK_SET) == 0;

    /* 重定向期间不得向 stdout 打印，否则会混入会话输出 */
    (void)fflush(stdout);
    const int saved_stdin = ok ? TEST_DUP(0) : -1;
    const int saved_stdout = saved_stdin >= 0 ? TEST_DUP(1) : -1;
    /* dup2 成功时返回新描述符（这里是 0 与 1），只有 Windows 的 _dup2 才返回 0 */
    ok = saved_stdout >= 0
        && TEST_DUP2(TEST_FILENO(input), 0) >= 0
        && TEST_DUP2(TEST_FILENO(capture), 1) >= 0;

    *out_behavior = WOORT_WAIPO_TRAP_CONTINUE;
    if (ok)
        *out_behavior = _woort_WAIPO_Debugger_process_cmdline(debugger, vm);

    (void)fflush(stdout);
    if (saved_stdout >= 0)
    {
        (void)TEST_DUP2(saved_stdout, 1);
        (void)TEST_CLOSE(saved_stdout);
    }
    if (saved_stdin >= 0)
    {
        (void)TEST_DUP2(saved_stdin, 0);
        (void)TEST_CLOSE(saved_stdin);
    }

    s_output[0] = '\0';
    if (ok && fseek(capture, 0, SEEK_SET) == 0)
    {
        /* 期望输出按 '\n' 比对，去掉可能随文本模式写入的回车 */
        const size_t len = fread(s_output, 1, sizeof(s_output) - 1, capture);
        size_t kept = 0;
        for (size_t i = 0; i < len; ++i)
        {
            if (s_output[i] != '\r')
                s_output[kept++] = s_output[i];
        }
        s_output[kept] = '\0';
    }
    else
    {
        ok = false;
    }

    (void)fclose(input);
    (void)fclose(capture);
    return ok;
}

/* ===================================================================== */

/*
 * 记录各帧自己的 SP / SB 与栈尾的偏移，并据此生成命令脚本：
 * stack 的边界用例（SP 本身、SP 之下一格、栈尾、栈尾之上一格）需要运行期才知道的偏移。
 * 栈顶帧的 SP 就是 VM 当前的 SP；外层帧停在它发起调用的那一刻，它的 SP 槽是被调帧
 * SB 上方第二格（SB+2，返回信息占掉 SP 槽与其下一格），与 VM 当前的 SP 不同。
 */
WOORT_NODISCARD static bool _build_commands(woort_VMRuntime* vm)
{
    const woort_Value* frame_sb[3];

    for (size_t depth = 0; depth < 3; ++depth)
    {
        woort_VMRuntime_TraceCallstack trace;
        if (!_woort_WAIPO_trace_to_depth(vm, depth, &trace))
            return false;

        frame_sb[depth] = vm->m_stack_end - trace.m_callstack_offset_of_base;
        s_vm_sp_offset[depth] = (long long)(vm->m_sp - frame_sb[depth]);
        s_tail_offset[depth] =
            (long long)((vm->m_stack_end - 1) - frame_sb[depth]);
    }

    s_frame_sp_offset[0] = s_vm_sp_offset[0];
    for (size_t depth = 1; depth < 3; ++depth)
        s_frame_sp_offset[depth] =
            (long long)((frame_sb[depth - 1] + 2) - frame_sb[depth]);

    const int written = snprintf(s_commands, sizeof(s_commands),
        WOORT_TEST_COMMANDS_FORMAT,
        s_frame_sp_offset[2],
        s_frame_sp_offset[2] - 1,
        s_frame_sp_offset[0],
        s_frame_sp_offset[0] - 1,
        s_tail_offset[0],
        s_tail_offset[0] + 1);

    return written > 0 && (size_t)written < sizeof(s_commands);
}

/* 只在首次停下（f3 入口）时驱动会话，其后（f3 的 RET 再次命中断点）直接放行 */
WOORT_NODISCARD static woort_WAIPO_TrapEndBehavior _cmdline_cb(
    woort_WAIPO_Debugger* debugger, woort_VMRuntime* vm)
{
    if (s_session_attempted)
        return WOORT_WAIPO_TRAP_CONTINUE;

    s_session_attempted = true;
    s_session_ok = _build_commands(vm)
        && _run_session(debugger, vm, s_commands, &s_session_behavior);
    return s_session_ok ? s_session_behavior : WOORT_WAIPO_TRAP_CONTINUE;
}

/* 运行一次 main 闭包，返回执行结果（调用失败时为 -1） */
WOORT_NODISCARD static woort_Int _run_main_once(
    woort_CodeEnv* cenv, woort_IRConstantIndex c_main, woort_VmCallStatus* out_status)
{
    woort_VMRuntime* vm;
    (void)woort_VMRuntime_create(&vm);
    (void)woort_VMRuntime_swap(vm);

    woort_StackValue sv;
    (void)woort_push_reserve(2, &sv);
    woort_CodeEnv_load_const(sv, cenv, c_main);
    const woort_VmCallStatus st = woort_invoke(sv + 1, sv);

    const woort_Int result =
        (st == WOORT_VM_CALL_STATUS_NORMAL) ? woort_int(sv + 1) : (woort_Int)-1;

    woort_pop(2);

    (void)woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);

    if (out_status != NULL)
        *out_status = st;
    return result;
}

/* ===================================================================== */

static void _check_session_output(void)
{
    const char* p = s_output;

    /* 跳过停顿横幅（含 VM 地址与字节码偏移）及其后的源码展示 */
    static const char note[] = "Note: You can input '?' for more informations.\n";
    const char* const found = strstr(p, note);
    CHECK(found != NULL);
    if (found == NULL)
        return;
    p = found + sizeof(note) - 1;

    /* ===== 1. bt：三层，层号自栈顶起；当前选中的栈顶帧带 '>' ===== */
    CHECK(_expect_text(&p, "> Backtrace:\n"));
    CHECK(_expect_frame(&p, true, "0", "f3", LINE_F3 + 1));
    CHECK(_expect_frame(&p, false, "1", "f2", LINE_F2 + 1));
    CHECK(_expect_frame(&p, false, "2", "main", LINE_MAIN + 1));

    /* ===== 2. f 1：帧行与 bt 同格式，随后展示 f2 的源码（第 10 行高亮） ===== */
    CHECK(_expect_text(&p, "> "));
    CHECK(_expect_frame(&p, true, "1", "f2", LINE_F2 + 1));
    CHECK(_expect_text(&p, TEST_FILE_URI " from line 8 to line 12:\n"));
    CHECK(_expect_source_line(&p, LINE_F2 + 1, "10| fn f2() { r = f3(); return r + a }"));
    CHECK(_expect_marker(&p, "\n\n")); /* source 命令以空行收尾 */

    /* bt：f2 所在帧带 '>' */
    CHECK(_expect_text(&p, "> Backtrace:\n"));
    CHECK(_expect_frame(&p, false, "0", "f3", LINE_F3 + 1));
    CHECK(_expect_frame(&p, true, "1", "f2", LINE_F2 + 1));
    CHECK(_expect_frame(&p, false, "2", "main", LINE_MAIN + 1));

    /* ===== 3. f：不带层号，重新显示当前帧 ===== */
    CHECK(_expect_text(&p, "> "));
    CHECK(_expect_frame(&p, true, "1", "f2", LINE_F2 + 1));
    CHECK(_expect_text(&p, TEST_FILE_URI " from line 8 to line 12:\n"));
    CHECK(_expect_source_line(&p, LINE_F2 + 1, "10| fn f2() { r = f3(); return r + a }"));
    CHECK(_expect_marker(&p, "\n\n"));

    /* f 9 / f abc：给出提示 */
    CHECK(_expect_text(&p, "> No such frame: 9 (valid frame ids: 0-2)\n"));
    CHECK(_expect_text(&p, "> Invalid frame id: abc\n"));

    /* bt 2：只留最内两层；两条失败的 frame 之后 f2 所在帧仍被选中 */
    CHECK(_expect_text(&p, "> Backtrace:\n"));
    CHECK(_expect_frame(&p, false, "0", "f3", LINE_F3 + 1));
    CHECK(_expect_frame(&p, true, "1", "f2", LINE_F2 + 1));
    CHECK(_expect_text(&p, "    ... (1 more frame, 'bt 3' shows all)\n"));

    /* f 2：选中 main，展示其源码（第 5 行高亮） */
    CHECK(_expect_text(&p, "> "));
    CHECK(_expect_frame(&p, true, "2", "main", LINE_MAIN + 1));
    CHECK(_expect_text(&p, TEST_FILE_URI " from line 3 to line 7:\n"));
    CHECK(_expect_source_line(&p, LINE_MAIN + 1, " 5| fn main() { r = f2(); return r + a }"));
    CHECK(_expect_marker(&p, "\n\n"));

    /* ===== 4. bt 1：选中帧被截掉 ===== */
    CHECK(_expect_text(&p, "> Backtrace:\n"));
    CHECK(_expect_frame(&p, false, "0", "f3", LINE_F3 + 1));
    CHECK(_expect_text(&p,
        "    ... (2 more frames, 'bt 3' shows all; current frame #2 is not shown)\n"));

    /* ===== 5. vm：列表里当前 VM（行首 '*'）的调用栈同样按层号输出 ===== */
    CHECK(_expect_text(&p, "> *["));
    CHECK(_expect_marker(&p, "usage="));
    CHECK(_expect_marker(&p, "\nBacktrace:\n"));
    CHECK(_expect_frame(&p, false, "0", "f3", LINE_F3 + 1));
    CHECK(_expect_frame(&p, false, "1", "f2", LINE_F2 + 1));
    CHECK(_expect_frame(&p, false, "2", "main", LINE_MAIN + 1));

    /* ===== 6. stack（选中帧 #2 = main）：自 main 自己的 SP 到该帧 SB，含 SP ===== */
    {
        const char* first_value = NULL;
        size_t first_value_len = 0;
        const char* last_value = NULL;
        size_t last_value_len = 0;

        /* main 的 SP 停在它调用 f2 的那一刻，不是 VM 当前栈顶帧的 SP */
        CHECK(s_frame_sp_offset[2] != s_vm_sp_offset[2]);

        CHECK(_expect_stack_header(&p, 2, "main", s_frame_sp_offset[2]));
        CHECK(_expect_stack_dump(&p, s_frame_sp_offset[2],
            &first_value, &first_value_len, &last_value, &last_value_len));

        /* main 自己的 SP 本身可读：与 dump 第一行同值 */
        {
            const char* value = NULL;
            size_t value_len = 0;

            CHECK(_expect_text(&p, "> "));
            CHECK(_expect_stack_slot(&p, s_frame_sp_offset[2], &value, &value_len));
            CHECK(value_len == first_value_len
                && memcmp(value, first_value, value_len) == 0);
        }

        /* main 自己的 SP 之下一格是内层帧的槽，越界 */
        {
            char expected[256];

            CHECK(_expect_text(&p, "> "));
            (void)snprintf(expected, sizeof(expected),
                "Offset %+lld out of range [%+lld, %+lld]"
                " (SB-relative, selected frame's SP to stack tail).\n",
                s_frame_sp_offset[2] - 1, s_frame_sp_offset[2], s_tail_offset[2]);
            CHECK(_expect_text(&p, expected));
        }

        /* stack 0：与 dump 的最后一行（[SB+0]）同值 */
        {
            const char* value = NULL;
            size_t value_len = 0;

            CHECK(_expect_text(&p, "> "));
            CHECK(_expect_stack_slot(&p, 0, &value, &value_len));
            CHECK(value_len == last_value_len
                && memcmp(value, last_value, value_len) == 0);
        }

        /* stack +3：SB 之上（参数方向）的槽照样可读 */
        {
            const char* value = NULL;
            size_t value_len = 0;

            CHECK(_expect_text(&p, "> "));
            CHECK(_expect_stack_slot(&p, 3, &value, &value_len));
            CHECK(value_len > 0);
        }

        /* stack -1 */
        CHECK(_expect_text(&p, "> "));
        CHECK(_expect_stack_slot(&p, -1, NULL, NULL));

        /* 越界：可访问范围是选中帧自己的 SP 到栈尾 */
        {
            char expected[256];

            CHECK(_expect_text(&p, "> "));
            (void)snprintf(expected, sizeof(expected),
                "Offset +100000 out of range [%+lld, %+lld]"
                " (SB-relative, selected frame's SP to stack tail).\n",
                s_frame_sp_offset[2], s_tail_offset[2]);
            CHECK(_expect_text(&p, expected));

            CHECK(_expect_text(&p, "> "));
            (void)snprintf(expected, sizeof(expected),
                "Offset -100000 out of range [%+lld, %+lld]"
                " (SB-relative, selected frame's SP to stack tail).\n",
                s_frame_sp_offset[2], s_tail_offset[2]);
            CHECK(_expect_text(&p, expected));
        }

        /* 非数字、只有符号 */
        CHECK(_expect_text(&p, "> Invalid offset: abc\n"));
        CHECK(_expect_text(&p, "> Invalid offset: -\n"));

        /* st：别名，读同一槽得到同一值 */
        {
            const char* value = NULL;
            size_t value_len = 0;

            CHECK(_expect_text(&p, "> "));
            CHECK(_expect_stack_slot(&p, 0, &value, &value_len));
            CHECK(value_len == last_value_len
                && memcmp(value, last_value, value_len) == 0);
        }
    }

    /* ===== 7. f 0 选中 f3 后，stack 按第 0 帧自己的 SP 与 SB 重新取范围 ===== */
    CHECK(_expect_marker(&p, "> Frame #0 (f3): "));
    {
        char expected[64];
        (void)snprintf(expected, sizeof(expected),
            "[SB%+lld]..[SB+0]\n", s_frame_sp_offset[0]);
        CHECK(_expect_text(&p, expected));
    }
    {
        const char* first_value = NULL;
        size_t first_value_len = 0;
        const char* last_value = NULL;
        size_t last_value_len = 0;

        CHECK(_expect_stack_dump(&p, s_frame_sp_offset[0],
            &first_value, &first_value_len, &last_value, &last_value_len));

        /* SP 本身可读（包含 SP）：与 dump 第一行同值 */
        {
            const char* value = NULL;
            size_t value_len = 0;

            CHECK(_expect_text(&p, "> "));
            CHECK(_expect_stack_slot(&p, s_frame_sp_offset[0], &value, &value_len));
            CHECK(value_len == first_value_len
                && memcmp(value, first_value, value_len) == 0);
        }

        /* SP 之下一格越界 */
        {
            char expected[256];

            CHECK(_expect_text(&p, "> "));
            (void)snprintf(expected, sizeof(expected),
                "Offset %+lld out of range [%+lld, %+lld]"
                " (SB-relative, selected frame's SP to stack tail).\n",
                s_frame_sp_offset[0] - 1, s_frame_sp_offset[0], s_tail_offset[0]);
            CHECK(_expect_text(&p, expected));
        }

        /* 栈尾（最高地址槽）可读，其上一格越界 */
        CHECK(_expect_text(&p, "> "));
        CHECK(_expect_stack_slot(&p, s_tail_offset[0], NULL, NULL));
        {
            char expected[256];

            CHECK(_expect_text(&p, "> "));
            (void)snprintf(expected, sizeof(expected),
                "Offset %+lld out of range [%+lld, %+lld]"
                " (SB-relative, selected frame's SP to stack tail).\n",
                s_tail_offset[0] + 1, s_frame_sp_offset[0], s_tail_offset[0]);
            CHECK(_expect_text(&p, expected));
        }

        /* stack 0 与 dump 的最后一行（[SB+0]）同值 */
        {
            const char* value = NULL;
            size_t value_len = 0;

            CHECK(_expect_text(&p, "> "));
            CHECK(_expect_stack_slot(&p, 0, &value, &value_len));
            CHECK(value_len == last_value_len
                && memcmp(value, last_value, value_len) == 0);
        }
    }

    /* c：会话结束 */
    CHECK(_expect_text(&p, "> Continue running...\n"));
    CHECK(*p == '\0');
}

/* ===================================================================== */

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    woort_init(0, NULL);

    CHECK(woort_vfs_create(TEST_FILE, WOORT_TEST_SOURCE, sizeof(WOORT_TEST_SOURCE) - 1, true));

    woort_IRCompiler* irc = woort_IRCompiler_create();

    /* 数据常量先于闭包常量分配（CodeEnv 约定） */
    woort_IRConstantIndex c_a = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_b = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_f3 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_f2 = woort_IRCompiler_add_constant(irc);
    woort_IRConstantIndex c_main = woort_IRCompiler_add_constant(irc);

    woort_IRFunction* f3;
    woort_IRFunction* f2;
    woort_IRFunction* f_main;
    (void)woort_IRCompiler_add_function(irc, 0, 0, &f3);
    (void)woort_IRCompiler_add_function(irc, 0, 0, &f2);
    (void)woort_IRCompiler_add_function(irc, 0, 0, &f_main);
    {
        woort_IRFunction_set_name(f3, "f3");
        (void)woort_IRFunction_push_srcloc(f3, TEST_FILE_URI, LINE_F3, 0, LINE_F3, 200);
        woort_IRValue* v3 = woort_IRFunction_new_vreg(f3);
        (void)woort_IR_ADDI(f3, v3,
            woort_IRFunction_fetch_const(f3, c_a),
            woort_IRFunction_fetch_const(f3, c_b));
        (void)woort_IR_ret(f3, v3);
        woort_IRFunction_pop_srcloc(f3);

        woort_IRFunction_set_name(f2, "f2");
        (void)woort_IRFunction_push_srcloc(f2, TEST_FILE_URI, LINE_F2, 0, LINE_F2, 200);
        woort_IRValue* r2 = woort_IRFunction_new_vreg(f2);
        (void)woort_IR_CALLNWO(f2, c_f3, 0, r2);
        woort_IRValue* v2 = woort_IRFunction_new_vreg(f2);
        (void)woort_IR_ADDI(f2, v2, r2, woort_IRFunction_fetch_const(f2, c_a));
        (void)woort_IR_ret(f2, v2);
        woort_IRFunction_pop_srcloc(f2);

        woort_IRFunction_set_name(f_main, "main");
        (void)woort_IRFunction_push_srcloc(f_main, TEST_FILE_URI, LINE_MAIN, 0, LINE_MAIN, 200);
        woort_IRValue* r1 = woort_IRFunction_new_vreg(f_main);
        (void)woort_IR_CALLNWO(f_main, c_f2, 0, r1);
        woort_IRValue* v1 = woort_IRFunction_new_vreg(f_main);
        (void)woort_IR_ADDI(f_main, v1, r1, woort_IRFunction_fetch_const(f_main, c_a));
        (void)woort_IR_ret(f_main, v1);
        woort_IRFunction_pop_srcloc(f_main);
    }

    woort_CodeEnv* cenv;
    (void)woort_IRCompiler_finish(irc, &cenv);

    const woort_Bytecode* f3_addr;
    const woort_Bytecode* f2_addr;
    const woort_Bytecode* main_addr;
    (void)woort_CodeEnv_query_function(cenv, f3, &f3_addr);
    (void)woort_CodeEnv_query_function(cenv, f2, &f2_addr);
    (void)woort_CodeEnv_query_function(cenv, f_main, &main_addr);

    bool locked = woort_GC_sync_marking_lock();
    woort_CodeEnv_set_const_int(cenv, c_a, 30);
    woort_CodeEnv_set_const_int(cenv, c_b, 12);
    /* CALLNWO 读常量槽的 m_script_function（裸函数地址），须用 script_function 而非闭包 */
    woort_CodeEnv_set_const_script_function(cenv, c_f3, f3_addr);
    woort_CodeEnv_set_const_script_function(cenv, c_f2, f2_addr);
    woort_CodeEnv_set_const_script_closure(cenv, c_main, main_addr);
    if (locked) woort_GC_sync_marking_unlock();

    woort_WAIPO_Debugger* dbg = NULL;
    CHECK(woort_WAIPO_Debugger_attach(&_cmdline_cb, &dbg)
        == WOORT_DEBUGGER_ATTACH_RESULT_SUCCESS);

    woort_WAIPO_Debugger_BreakpointId id_f3 = 0;
    CHECK(woort_WAIPO_Debugger_set_source_breakpoint(dbg, TEST_FILE_URI, LINE_F3, &id_f3));

    {
        woort_VmCallStatus st;
        const woort_Int r = _run_main_once(cenv, c_main, &st);
        CHECK(st == WOORT_VM_CALL_STATUS_NORMAL);
        CHECK(r == (30 + 12) + 30 + 30); /* f3 → f2 → main */
    }

    CHECK(s_session_ok); /* 在 f3 入口停过一次并驱动了会话 */
    CHECK(s_session_behavior == WOORT_WAIPO_TRAP_CONTINUE); /* 脚本以 c 结束 */
    CHECK(dbg != NULL && dbg->m_current_frame_depth == 0); /* 最后一条成功的 frame */

    _check_session_output();

    /* 会话输出原样打印，便于直接运行时查看 REPL 的实际表现 */
    printf("---- session output ----\n%s"
           "---- session output end ----\n", s_output);

    /* ===== 清理 ===== */
    woort_CodeEnv_drop(cenv);
    woort_IRCompiler_close(irc);

    woort_shutdown(NULL, NULL);

    if (s_failures == 0)
    {
        printf("test_waipo_cmdline: ALL PASS\n");
        return 0;
    }
    printf("test_waipo_cmdline: %d FAILURES\n", s_failures);
    return 1;
}

#else
int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;
}
#endif
