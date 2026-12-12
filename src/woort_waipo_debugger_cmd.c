#include "woort_waipo_debugger.h"
#include "woort_gc.h"
#include "woort_codeenv.h"
#include "woort_disassembly.h"
#include "woort_gc_struct.h"
#include "woort_gc_gchandle.h"
#include "woort_vector.h"
#include "woort_value.h"
#include "woort_serialize.h"
#include "woort_util.h"
#include "woort_platform.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <inttypes.h>
#include <assert.h>

typedef enum woort_WAIPO_CommandResult
{
    WOORT_WAIPO_CMD_REINPUT,
    WOORT_WAIPO_CMD_CONTINUE,
    WOORT_WAIPO_CMD_STEPIR,
    WOORT_WAIPO_CMD_STEPIN,
    WOORT_WAIPO_CMD_STEPOVER,
    WOORT_WAIPO_CMD_STEPOUT,

} woort_WAIPO_CommandResult;

typedef woort_WAIPO_CommandResult(*woort_WAIPO_CommandHandler)(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count);

typedef struct woort_WAIPO_CommandEntry
{
    const char* m_name;
    const char* m_alias;
    woort_WAIPO_CommandHandler m_handler;
} woort_WAIPO_CommandEntry;

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_help(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    (void)dbg;
    (void)vm;
    (void)args;
    (void)arg_count;

    (void)printf(
        "WAIPO Debugger command list:\n"
        "\n"
        "COMMAND     ALIAS   ARGUMENT        DESCRIBE\n"
        "----------------------------------------------------------------------\n"
        "continue    c                       Continue to run.\n"
        "exit                                Invoke _Exit(0) to shutdown.\n"
        "help        ?                       Get help informations.\n"
        "list        l       codeenv         List all CodeEnv(s).\n"
        "                    vm              List all VM(s).\n"
        "quit                                Stop all vm to exit.\n"
        "clear       cls                     Clean the screen.\n"
        "backtrace   bt      [depth]         Print callstack backtrace (default 32).\n"
        "                                    Frames are numbered from 0 (innermost),\n"
        "                                    '>' marks the frame selected by 'frame'.\n"
        "break       b       [line]          Set or list breakpoints.\n"
        "                    [func]          Break at function entry.\n"
        "                    [file:line]     Break at specific file:line.\n"
        "delete      d       <num>           Delete breakpoint by number.\n"
        "frame       f       [frameid]       Select a call frame by its number in 'bt'\n"
        "                                    and show its source. Without argument, show\n"
        "                                    the currently selected frame.\n"
        "source      src     [file|range]    Display source code.\n"
        "dis                 [funcname]      Dump current VM's running bytecodes.\n"
        "                    --all           Or dump all bytecodes in current CodeEnv.\n"
        "                    [offset length] Or dump bytecodes in specified range.\n"
        "where       w       <offset>        Locate the function and source of a bytecode offset.\n"
        "stepir      si                      Step one bytecode instruction.\n"
        "step        s                       Step one source line.\n"
        "next        n                       Step over to next source line, not entering callees.\n"
        "return      r                       Return to caller frame.\n"
        "print       p       <varname>       Print variable value by name.\n"
        "global      g       <index>         Print const/static slot value by global index.\n"
        "stack       st      [offset]        Dump the selected frame's stack slots from\n"
        "                                    its own SP to SB (SP included, stack grows\n"
        "                                    downwards). With offset, print [SB+offset];\n"
        "                                    the accessible range is the frame's own SP\n"
        "                                    to the stack tail, both SB-relative.\n"
        "vm                  [id]            List all VM(s), or switch to VM by id.\n"
        "\n");

    return WOORT_WAIPO_CMD_REINPUT;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_continue(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    (void)args;
    (void)arg_count;

    (void)printf("Continue running...\n");
    return WOORT_WAIPO_CMD_CONTINUE;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_quit(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    (void)dbg;
    (void)vm;
    (void)args;
    (void)arg_count;

    woort_VMRuntime_Debugger_terminate_all_vm();
    return WOORT_WAIPO_CMD_CONTINUE;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_exit(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    (void)dbg;
    (void)vm;
    (void)args;
    (void)arg_count;

    _Exit(0);

    return WOORT_WAIPO_CMD_CONTINUE;
}

/*
 * 输出调用栈的一帧：'#' 后是层号，自栈顶 0 起向外递增，与 frame 命令的 frameid
 * 是同一套编号；is_selected 的帧（frame 命令当前选中的那帧）在层号前以 '>' 标记
 * （不放在行首，免得与 REPL 提示符 '> ' 混淆），其余帧同位置留空，各帧对齐。
 */
static void _waipo_print_frame(
    size_t frame_id,
    const woort_VMRuntime_TraceCallstack* trace,
    bool is_selected)
{
    (void)printf("%s#%-2zu ", is_selected ? "  > " : "    ", frame_id);

    if (trace->m_function_name != NULL)
        (void)printf("%s", trace->m_function_name);
    else
        (void)printf("<unknown>");

    if (trace->m_file_or_lib_name != NULL)
    {
        if (trace->m_has_location)
            (void)printf(" (%s:%zu:%zu)",
                trace->m_file_or_lib_name,
                trace->m_location_begin[0] + 1,
                trace->m_location_begin[1] + 1);
        else
            (void)printf(" (%s)", trace->m_file_or_lib_name);
    }

    (void)printf("\n");
}

/*
 * 逐帧输出 vm 的调用栈，返回调用栈的总层数（含因 max_depth 而未输出的帧）。
 * max_depth 是最多输出的帧数，0 表示不限；未输出的帧只计数，不解析符号。
 * selected_frame（可为 NULL）是 frame 命令当前选中的层号。
 */
WOORT_NODISCARD static size_t _waipo_print_callstack(
    woort_VMRuntime* vm,
    size_t max_depth,
    /* OPTIONAL */ const woort_WAIPO_Debugger_FrameId* selected_frame)
{
    woort_VMRuntime_TraceCallstack_Iter trace_iter;
    woort_VMRuntime_trace_begin(vm, &trace_iter);

    woort_VMRuntime_TraceCallstack trace;
    size_t depth = 0;
    while (woort_VMRuntime_trace_next(
        &trace_iter, (max_depth == 0 || depth < max_depth) ? &trace : NULL))
    {
        if (max_depth == 0 || depth < max_depth)
        {
            _waipo_print_frame(
                depth, &trace, selected_frame != NULL && *selected_frame == depth);
        }
        ++depth;
    }

    return depth;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_backtrace(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    size_t max_depth = 32;
    if (arg_count >= 2)
    {
        const long val = strtol(args[1], NULL, 10);
        if (val > 0)
            max_depth = (size_t)val;
    }

    (void)printf("Backtrace:\n");

    const size_t depth =
        _waipo_print_callstack(vm, max_depth, &dbg->m_current_frame_depth);

    if (max_depth != 0 && depth > max_depth)
    {
        (void)printf("    ... (%zu more frame%s, 'bt %zu' shows all",
            depth - max_depth, (depth - max_depth) == 1 ? "" : "s", depth);

        /* 选中的帧被截掉时看不到 '>' 标记，另行说明 */
        if (dbg->m_current_frame_depth >= max_depth)
            (void)printf("; current frame #%" PRIu64 " is not shown",
                dbg->m_current_frame_depth);

        (void)printf(")\n");
    }

    return WOORT_WAIPO_CMD_REINPUT;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_clear(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    (void)dbg;
    (void)vm;
    (void)args;
    (void)arg_count;

#if defined(WOORT_PLATFORM_OS_WINDOWS)
    { int _woort_sys_ret = system("cls"); (void)_woort_sys_ret; }
#else
    { int _woort_sys_ret = system("clear"); (void)_woort_sys_ret; }
#endif

    return WOORT_WAIPO_CMD_REINPUT;
}

typedef struct _woort_WAIPO_ListCodeEnvContext
{
    size_t m_index;
} _woort_WAIPO_ListCodeEnvContext;

WOORT_NODISCARD static bool _waipo_list_codeenv_callback(
    woort_CodeEnv* cenv, void* user_data)
{
    _woort_WAIPO_ListCodeEnvContext* ctx =
        (_woort_WAIPO_ListCodeEnvContext*)user_data;

    (void)printf(
        "[%zu] %p  hold=%d  codes=[%p-%p]  data=%zu  const=%zu  funcs=%zu\n",
        ctx->m_index,
        (void*)cenv,
        cenv->m_hold ? 1 : 0,
        (const void*)cenv->m_code_begin,
        (const void*)cenv->m_code_end,
        cenv->m_data_count,
        _woort_vector_size(&cenv->m_const_records),
        _woort_vector_size(&cenv->m_function_boundaries));

    ++ctx->m_index;
    return true;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_list_codeenv(
    const woort_WAIPO_Debugger* dbg,
    const woort_VMRuntime* vm)
{
    (void)dbg;
    (void)vm;

    _woort_WAIPO_ListCodeEnvContext ctx;
    ctx.m_index = 0;

    _woort_CodeEnv_foreach(&_waipo_list_codeenv_callback, &ctx);

    if (ctx.m_index == 0)
        (void)printf("No CodeEnv.\n");

    return WOORT_WAIPO_CMD_REINPUT;
}

typedef struct _woort_WAIPO_ListVMContext
{
    size_t m_index;
    /* OPTIONAL */ const woort_VMRuntime* m_current;
} _woort_WAIPO_ListVMContext;

WOORT_NODISCARD static bool _waipo_list_vm_callback(
    woort_VMRuntime* vm, void* user_data)
{
    _woort_WAIPO_ListVMContext* ctx =
        (_woort_WAIPO_ListVMContext*)user_data;

    const size_t stack_total = (size_t)(vm->m_stack_end - vm->m_stack);
    const size_t stack_used = (size_t)(vm->m_stack_end - vm->m_sp);

    const double usage = stack_total > 0
        ? (double)stack_used / (double)stack_total * 100.0
        : 0.0;

    (void)printf(
        "%c[%zu] VMRuntime(%p)  ip=%p  sp=%p  stack=[%p-%p]  usage=%.1f%%\n",
        vm == ctx->m_current ? '*' : ' ',
        ctx->m_index,
        (void*)vm,
        (const void*)vm->m_ip,
        (void*)vm->m_sp,
        (void*)vm->m_stack,
        (void*)vm->m_stack_end,
        usage);

    (void)printf("Backtrace:\n");
    if (_waipo_print_callstack(vm, 3, NULL) > 3)
        (void)printf("    ...\n");

    ++ctx->m_index;
    return true;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_list_vm(
    const woort_WAIPO_Debugger* dbg,
    const woort_VMRuntime* vm)
{
    (void)dbg;

    _woort_WAIPO_ListVMContext ctx;
    ctx.m_index = 0;
    ctx.m_current = vm;

    _woort_GC_foreach_root_vm(&_waipo_list_vm_callback, &ctx);

    if (ctx.m_index == 0)
        (void)printf("No VM.\n");

    return WOORT_WAIPO_CMD_REINPUT;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_list(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    if (arg_count < 2)
    {
        (void)printf("Usage: list <codeenv|vm>\n");
        return WOORT_WAIPO_CMD_REINPUT;
    }

    if (strcmp(args[1], "codeenv") == 0)
        return _waipo_list_codeenv(dbg, vm);

    if (strcmp(args[1], "vm") == 0)
        return _waipo_list_vm(dbg, vm);

    (void)printf("Unknown list target: '%s'. Available: codeenv, vm\n", args[1]);

    return WOORT_WAIPO_CMD_REINPUT;
}

WOORT_NODISCARD static bool _waipo_is_numeric(const char* s)
{
    assert(s != NULL);

    if (*s == '\0')
        return false;

    for (const char* p = s; *p != '\0'; ++p)
    {
        if (*p < '0' || *p > '9')
            return false;
    }
    return true;
}

#define WOORT_WAIPO_DOT "@"

static void _waipo_emit_source_line(
    const char* line_buf,
    size_t current_line,
    bool has_highlight,
    size_t highlight_begin_line,
    size_t highlight_end_line,
    size_t highlight_begin_col,
    size_t highlight_end_col,
    bool has_bp)
{
    const bool is_highlight = has_highlight
        && current_line >= highlight_begin_line
        && current_line <= highlight_end_line;

    if (is_highlight)
    {
        const size_t line_len = strlen(line_buf);
        size_t col_start = 0;
        size_t col_end = line_len;
        if (current_line == highlight_begin_line && highlight_begin_col < line_len)
            col_start = highlight_begin_col;
        if (current_line == highlight_end_line && highlight_end_col < line_len)
            col_end = highlight_end_col;

        if (has_bp)
            (void)printf(WOORT_ANSI_HIR WOORT_WAIPO_DOT WOORT_ANSI_RST " %5zu | %.*s" WOORT_ANSI_INV "%.*s" WOORT_ANSI_RST "%.*s \n",
                current_line + 1,
                (int)col_start, line_buf,
                (int)(col_end - col_start), line_buf + col_start,
                (int)(line_len - col_end), line_buf + col_end);
        else
            (void)printf("> %5zu | %.*s" WOORT_ANSI_INV "%.*s" WOORT_ANSI_RST "%.*s \n",
                current_line + 1,
                (int)col_start, line_buf,
                (int)(col_end - col_start), line_buf + col_start,
                (int)(line_len - col_end), line_buf + col_end);
    }
    else if (has_bp)
        (void)printf(WOORT_ANSI_HIR WOORT_WAIPO_DOT WOORT_ANSI_RST " %5zu | %s\n",
            current_line + 1,
            line_buf);
    else
        (void)printf("  %5zu | %s\n",
            current_line + 1,
            line_buf);
}

/*
 * 查询行号是否落在断点行集合中（元素为 srcloc 起始行，0 起始）。
 */
WOORT_NODISCARD static bool _waipo_bp_lines_contains(
    const woort_Vector* bp_lines, size_t line)
{
    for (size_t i = 0; i < _woort_vector_size(bp_lines); ++i)
    {
        if (*(const size_t*)_woort_vector_at(bp_lines, i) == line)
            return true;
    }
    return false;
}

static void _waipo_print_source_file(
    woort_WAIPO_Debugger* dbg,
    const char* filepath,
    bool has_highlight,
    size_t highlight_begin_line,
    size_t highlight_end_line,
    size_t highlight_begin_col,
    size_t highlight_end_col,
    size_t from_line,
    size_t to_line)
{
    woort_VFile* f = NULL;
    if (!woort_vfile_open(filepath, &f))
    {
        (void)printf("Cannot open source: '%s'.\n", filepath);
        return;
    }

    woort_Vector /* size_t */ bp_lines;
    _woort_vector_init(&bp_lines, sizeof(size_t));

    woort_Vector /* const woort_Bytecode* */ bp_ips;
    _woort_vector_init(&bp_ips, sizeof(const woort_Bytecode*));
    /* Collecet breakpoints in this file. */
    _woort_WAIPO_BreakpointCollection_collect_debug_breakpoints(
        &dbg->m_breakpoint_collection, &bp_ips);

    /*
     * 将每个断点地址反查回源码位置，文件与当前展示文件一致时
     * 记录其起始行（srcloc 行号，0 起始），供逐行输出时标记断点。
     */
    for (size_t i = 0; i < _woort_vector_size(&bp_ips); ++i)
    {
        const woort_Bytecode* const ip =
            *(const woort_Bytecode* const*)_woort_vector_at(&bp_ips, i);

        woort_CodeEnv* bp_cenv = NULL;
        if (!_woort_CodeEnv_find(ip, &bp_cenv))
            continue;

        woort_SourceLocation bp_loc;
        if (!woort_CodeEnv_find_srcloc_by_offset(
                bp_cenv, (uint32_t)(ip - bp_cenv->m_code_begin), &bp_loc))
            continue;

        if (bp_loc.m_filepath == NULL
            || strcmp(bp_loc.m_filepath, filepath) != 0)
            continue;

        const size_t begin_line = (size_t)bp_loc.m_begin_line;
        if (!_waipo_bp_lines_contains(&bp_lines, begin_line))
            (void)_woort_vector_push_back(&bp_lines, 1, &begin_line);
    }

    _woort_vector_deinit(&bp_ips);

    (void)printf("%s from line %zu to ", filepath, from_line + 1);
    if (to_line == SIZE_MAX)
        (void)printf("<end>:\n");
    else
        (void)printf("line %zu:\n", to_line + 1);

    char line_buf[4096];
    size_t current_line = 0;
    size_t line_idx = 0;
    char ch;
    bool prev_was_cr = false;

    for (;;)
    {
        if (woort_vfile_read(f, &ch, 1) == 0)
            break;

        if (ch == '\r')
        {
            prev_was_cr = true;
            line_buf[line_idx] = '\0';

            if (current_line >= from_line
                && (to_line == SIZE_MAX || current_line <= to_line))
            {
                const bool has_bp = _waipo_bp_lines_contains(
                    &bp_lines, current_line);

                _waipo_emit_source_line(
                    line_buf, current_line,
                    has_highlight,
                    highlight_begin_line,
                    highlight_end_line,
                    highlight_begin_col, 
                    highlight_end_col,
                    has_bp);
            }

            ++current_line;
            line_idx = 0;
        }
        else if (ch == '\n')
        {
            if (prev_was_cr)
            {
                prev_was_cr = false;
                continue;
            }

            line_buf[line_idx] = '\0';

            if (current_line >= from_line
                && (to_line == SIZE_MAX || current_line <= to_line))
            {
                const bool has_bp = _waipo_bp_lines_contains(
                    &bp_lines, current_line);

                _waipo_emit_source_line(
                    line_buf, current_line,
                    has_highlight,
                    highlight_begin_line, 
                    highlight_end_line,
                    highlight_begin_col, 
                    highlight_end_col,
                    has_bp);
            }

            ++current_line;
            line_idx = 0;
        }
        else
        {
            prev_was_cr = false;
            if (line_idx < sizeof(line_buf) - 1)
                line_buf[line_idx++] = ch;
        }
    }

    /* Handle last line if file does not end with a newline */
    if (line_idx > 0)
    {
        line_buf[line_idx] = '\0';

        if (current_line >= from_line
            && (to_line == SIZE_MAX || current_line <= to_line))
        {
            const bool has_bp = _waipo_bp_lines_contains(
                &bp_lines, current_line);

            _waipo_emit_source_line(
                line_buf, current_line,
                has_highlight,
                highlight_begin_line,
                highlight_end_line,
                highlight_begin_col,
                highlight_end_col,
                has_bp);
        }
    }

    _woort_vector_deinit(&bp_lines);
    woort_vfile_close(f);
    (void)printf("\n");
}

#undef WOORT_WAIPO_DOT

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_source(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    woort_VMRuntime_TraceCallstack trace;
    if (!_woort_WAIPO_trace_to_depth(vm, dbg->m_current_frame_depth, &trace))
    {
        (void)printf("No callstack.\n");
        return WOORT_WAIPO_CMD_REINPUT;
    }

    if (!trace.m_has_location || trace.m_file_or_lib_name == NULL)
    {
        (void)printf("No source location available for current frame.\n");
        return WOORT_WAIPO_CMD_REINPUT;
    }

    size_t display_range = 5;
    const char* target_file = trace.m_file_or_lib_name;
    const size_t highlight_begin = trace.m_location_begin[0];
    const size_t highlight_end = trace.m_location_end[0];
    const size_t highlight_begin_col = trace.m_location_begin[1];
    const size_t highlight_end_col = trace.m_location_end[1];
    bool has_highlight = true;
    bool show_full = false;

    if (arg_count >= 2)
    {
        if (_waipo_is_numeric(args[1]))
        {
            display_range = (size_t)strtoul(args[1], NULL, 10);
        }
        else
        {
            target_file = args[1];
            if (strcmp(args[1], trace.m_file_or_lib_name) == 0)
                has_highlight = true;
            else
            {
                has_highlight = false;
                show_full = true;
            }
        }
    }

    if (show_full)
    {
        _waipo_print_source_file(
            dbg,
            target_file,
            false,
            0,
            0,
            0,
            0,
            0,
            SIZE_MAX);
    }
    else
    {
        const size_t from_line = highlight_begin >= display_range / 2
            ? highlight_begin - display_range / 2
            : 0;
        const size_t to_line = highlight_end + display_range / 2;

        _waipo_print_source_file(
            dbg,
            target_file,
            has_highlight,
            highlight_begin,
            highlight_end,
            highlight_begin_col,
            highlight_end_col,
            from_line,
            to_line);
    }

    return WOORT_WAIPO_CMD_REINPUT;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_frame(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    if (arg_count >= 2 && !_waipo_is_numeric(args[1]))
    {
        (void)printf("Invalid frame id: %s\n", args[1]);
        return WOORT_WAIPO_CMD_REINPUT;
    }

    /* 不带层号时沿用当前选中的帧：只重新显示，不切换 */
    const woort_WAIPO_Debugger_FrameId frame_id = arg_count < 2
        ? dbg->m_current_frame_depth
        : (woort_WAIPO_Debugger_FrameId)strtoull(args[1], NULL, 10);

    woort_VMRuntime_TraceCallstack trace;
    if (!woort_WAIPO_Debugger_do_switch_trace_frame(dbg, frame_id, &trace))
    {
        (void)printf("No such frame: %" PRIu64 " (valid frame ids: 0-%zu)\n",
            frame_id, _woort_WAIPO_get_current_callstack_depth(vm) - 1);
        return WOORT_WAIPO_CMD_REINPUT;
    }

    _waipo_print_frame((size_t)frame_id, &trace, true);

    /* 选中一帧多半是要看它停在哪儿，直接展示其源码 */
    return _waipo_cmd_source(dbg, vm, NULL, 0);
}

static void _waipo_dump_disassembly_range(
    const woort_CodeEnv* cenv,
    size_t begin_offset,
    size_t end_offset,
    const woort_Bytecode* current_ip,
    const char* sign)
{
    const size_t code_count = (size_t)(cenv->m_code_end - cenv->m_code_begin);
    if (begin_offset > code_count)
        begin_offset = code_count;
    if (end_offset > code_count)
        end_offset = code_count;
    if (begin_offset >= end_offset)
        return;

    const woort_Bytecode* pc = cenv->m_code_begin + begin_offset;
    const woort_Bytecode* end = cenv->m_code_begin + end_offset;
    const woort_Bytecode* next_bc = pc;

    while (pc < end)
    {
        const size_t offset = (size_t)(pc - cenv->m_code_begin);
        const bool is_current = (pc == current_ip);

        if (is_current)
            (void)printf(WOORT_ANSI_HIG "%s\t%04zu:\t" WOORT_ANSI_RST, sign, offset);
        else
            (void)printf("\t%04zu:\t", offset);

        if (pc == next_bc)
            next_bc = _woort_disassembly(pc, (woort_Disassembly_DumpCallback)printf);
        else
            (void)printf("\n");

        ++pc;
    }

    (void)printf("\n");
}

typedef struct _woort_WAIPO_DisSearchFuncContext
{
    const char* m_funcname;
    size_t m_funcname_len;
    bool m_fullmatch;
    size_t m_match_count;
    const woort_CodeEnv* m_last_cenv;
    uint32_t m_last_offset_begin;
    uint32_t m_last_code_length;
} _woort_WAIPO_DisSearchFuncContext;

WOORT_NODISCARD static bool _waipo_dis_search_func_callback(
    woort_CodeEnv* cenv, void* user_data)
{
    _woort_WAIPO_DisSearchFuncContext* ctx =
        (_woort_WAIPO_DisSearchFuncContext*)user_data;

    const size_t boundary_count = _woort_vector_size(&cenv->m_function_boundaries);
    for (size_t i = 0; i < boundary_count; ++i)
    {
        const woort_FunctionBoundary* boundary =
            (const woort_FunctionBoundary*)_woort_vector_at(
                (woort_Vector*)&cenv->m_function_boundaries, i);

        if (boundary->m_name == NULL)
            continue;

        const bool match = ctx->m_fullmatch
            ? (strcmp(boundary->m_name, ctx->m_funcname) == 0)
            : (strstr(boundary->m_name, ctx->m_funcname) != NULL);

        if (match)
        {
            ++ctx->m_match_count;
            ctx->m_last_cenv = cenv;
            ctx->m_last_offset_begin = boundary->m_offset_begin;
            ctx->m_last_code_length = boundary->m_code_length;

            (void)printf("In function: " WOORT_ANSI_HIG "%s" WOORT_ANSI_RST "\n",
                boundary->m_name);

            _waipo_dump_disassembly_range(
                cenv,
                boundary->m_offset_begin,
                boundary->m_offset_begin + boundary->m_code_length,
                NULL,
                NULL);
        }
    }

    return true;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_dis(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    woort_VMRuntime_TraceCallstack trace;
    if (!_woort_WAIPO_trace_to_depth(vm, dbg->m_current_frame_depth, &trace))
    {
        (void)printf(WOORT_ANSI_HIR "No callstack.\n" WOORT_ANSI_RST);
        return WOORT_WAIPO_CMD_REINPUT;
    }

    const char* const sign = dbg->m_current_frame_depth == 0 ? "=>" : "\\>";

    const woort_Bytecode* frame_ip = trace.m_code_addr;
    if (frame_ip == NULL)
        frame_ip = vm->m_ip;

    woort_CodeEnv* cenv;
    if (!_woort_CodeEnv_find(frame_ip, &cenv))
    {
        (void)printf(WOORT_ANSI_HIR "Cannot locate CodeEnv for current IP.\n" WOORT_ANSI_RST);
        return WOORT_WAIPO_CMD_REINPUT;
    }

    const size_t current_ip_offset = (size_t)(frame_ip - cenv->m_code_begin);

    if (arg_count < 2)
    {
        const char* func_name =
            woort_CodeEnv_find_function_name_by_offset(cenv, (uint32_t)current_ip_offset);

        if (func_name != NULL)
        {
            const size_t boundary_count = _woort_vector_size(&cenv->m_function_boundaries);
            for (size_t i = 0; i < boundary_count; ++i)
            {
                const woort_FunctionBoundary* boundary =
                    (const woort_FunctionBoundary*)_woort_vector_at(
                        (woort_Vector*)&cenv->m_function_boundaries, i);

                if (boundary->m_name != NULL
                    && strcmp(boundary->m_name, func_name) == 0)
                {
                    (void)printf("In function: " WOORT_ANSI_HIG "%s" WOORT_ANSI_RST "\n",
                        func_name);

                    _waipo_dump_disassembly_range(
                        cenv,
                        boundary->m_offset_begin,
                        boundary->m_offset_begin + boundary->m_code_length,
                        frame_ip,
                        sign);

                    return WOORT_WAIPO_CMD_REINPUT;
                }
            }
        }

        (void)printf("Unable to locate function, display following 100 words.\n");
        _waipo_dump_disassembly_range(
            cenv,
            current_ip_offset,
            current_ip_offset + 100,
            frame_ip,
            sign);

        return WOORT_WAIPO_CMD_REINPUT;
    }

    const char* first_arg = args[1];

    if (_waipo_is_numeric(first_arg))
    {
        const size_t begin_offset = (size_t)strtoul(first_arg, NULL, 10);

        if (arg_count >= 3)
        {
            const size_t length = (size_t)strtoul(args[2], NULL, 10);
            (void)printf("Display +%04zu to +%04zu.\n",
                begin_offset, begin_offset + length);

            _waipo_dump_disassembly_range(
                cenv, begin_offset,
                begin_offset + length,
                frame_ip,
                sign);
        }
        else
        {
            (void)printf(WOORT_ANSI_HIR "Missing length, command failed.\n" WOORT_ANSI_RST);
        }

        return WOORT_WAIPO_CMD_REINPUT;
    }

    if (strcmp(first_arg, "--all") == 0)
    {
        _waipo_dump_disassembly_range(cenv, 0, SIZE_MAX, frame_ip, sign);
        return WOORT_WAIPO_CMD_REINPUT;
    }

    _woort_WAIPO_DisSearchFuncContext ctx;
    ctx.m_funcname = first_arg;
    ctx.m_funcname_len = strlen(first_arg);
    ctx.m_fullmatch = false;
    ctx.m_match_count = 0;
    ctx.m_last_cenv = NULL;
    ctx.m_last_offset_begin = 0;
    ctx.m_last_code_length = 0;

    _woort_CodeEnv_foreach(&_waipo_dis_search_func_callback, &ctx);

    (void)printf("Find %zu symbol(s).\n", ctx.m_match_count);

    return WOORT_WAIPO_CMD_REINPUT;
}

/* ====================================================================
 * where / w command
 * ==================================================================== */

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_where(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    if (arg_count < 2 || !_waipo_is_numeric(args[1]))
    {
        (void)printf("Usage: where <offset>\n");
        return WOORT_WAIPO_CMD_REINPUT;
    }

    /*
     * 以当前选中调用栈帧所属的 CodeEnv 为反查上下文，
     * 与 dis 命令的帧解析保持一致。
     */
    woort_VMRuntime_TraceCallstack trace;
    if (!_woort_WAIPO_trace_to_depth(vm, dbg->m_current_frame_depth, &trace))
    {
        (void)printf(WOORT_ANSI_HIR "No callstack.\n" WOORT_ANSI_RST);
        return WOORT_WAIPO_CMD_REINPUT;
    }

    const woort_Bytecode* frame_ip = trace.m_code_addr;
    if (frame_ip == NULL)
        frame_ip = vm->m_ip;

    woort_CodeEnv* cenv;
    if (!_woort_CodeEnv_find(frame_ip, &cenv))
    {
        (void)printf(WOORT_ANSI_HIR
            "Cannot locate CodeEnv for current frame.\n" WOORT_ANSI_RST);
        return WOORT_WAIPO_CMD_REINPUT;
    }

    const size_t code_count =
        (size_t)(cenv->m_code_end - cenv->m_code_begin);

    const size_t offset = (size_t)strtoul(args[1], NULL, 10);
    if (offset >= code_count)
    {
        (void)printf("Offset %zu out of range [0, %zu).\n",
            offset, code_count);
        return WOORT_WAIPO_CMD_REINPUT;
    }

    (void)printf("Offset +%04zu in CodeEnv(%p):\n", offset, (void*)cenv);

    /* 函数归属：由函数边界表反查。 */
    const woort_FunctionBoundary* const boundary =
        _woort_CodeEnv_find_function_boundary_by_offset(
            cenv, (uint32_t)offset);

    if (boundary == NULL)
        (void)printf("    Function: <not covered by any function>\n");
    else if (boundary->m_name != NULL)
        (void)printf("    Function: " WOORT_ANSI_HIG "%s" WOORT_ANSI_RST
            "  [+%04u, +%04u)\n",
            boundary->m_name,
            boundary->m_offset_begin,
            boundary->m_offset_begin + boundary->m_code_length);
    else
        (void)printf("    Function: <anonymous>  [+%04u, +%04u)\n",
            boundary->m_offset_begin,
            boundary->m_offset_begin + boundary->m_code_length);

    /*
     * 源码位置：映射表二分查找 <= offset 的最近条目，
     * 一行源码产生的多条指令共享同一条目。
     */
    woort_SourceLocation loc;
    if (woort_CodeEnv_find_srcloc_by_offset(cenv, (uint32_t)offset, &loc)
        && loc.m_filepath != NULL)
    {
        if (loc.m_begin_line == loc.m_end_line
            && loc.m_begin_column == loc.m_end_column)
        {
            (void)printf("    Source:   %s:%u:%u\n",
                loc.m_filepath,
                loc.m_begin_line + 1,
                loc.m_begin_column + 1);
        }
        else
        {
            (void)printf("    Source:   %s:%u:%u - %u:%u\n",
                loc.m_filepath,
                loc.m_begin_line + 1,
                loc.m_begin_column + 1,
                loc.m_end_line + 1,
                loc.m_end_column + 1);
        }
    }
    else
    {
        (void)printf("    Source:   <no source location>\n");
    }

    /* 附带打印该偏移处的指令本身。 */
    (void)printf("    Code:     ");
    (void)_woort_disassembly(cenv->m_code_begin + offset,
        (woort_Disassembly_DumpCallback)printf);

    return WOORT_WAIPO_CMD_REINPUT;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_stepir(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    (void)printf("Stepping to next instruction...\n");
    return WOORT_WAIPO_CMD_STEPIR;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_step(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    (void)printf("Stepping to next source line...\n");
    return WOORT_WAIPO_CMD_STEPIN;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_next(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    (void)printf("Stepping over to next source line...\n");
    return WOORT_WAIPO_CMD_STEPOVER;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_return(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    (void)printf("Returning to caller...\n");
    return WOORT_WAIPO_CMD_STEPOUT;
}

/* ====================================================================
 * print / p command
 * ==================================================================== */

void _woort_WAIPO_print_value(woort_DynBox boxed, bool is_fuzzy)
{
    woort_Vector buf;
    _woort_vector_init(&buf, sizeof(char));

    woort_HashMap visited_set;
    _woort_hashmap_init(
        &visited_set,
        sizeof(const woort_GCUnit*),
        0,
        _woort_util_ptr_hash,
        _woort_util_ptr_equal);

    if (_woort_serialize_dynbox_to_buf_for_debug(
        boxed, &buf, &visited_set, 0, is_fuzzy))
    {
        (void)printf("%.*s", (int)_woort_vector_size(&buf), (const char*)buf.m_data);
    }

    _woort_vector_deinit(&buf);
    _woort_hashmap_deinit(&visited_set);
}

typedef struct _woort_WAIPO_PrintVarContext
{
    size_t m_found_count;

    /* 当前 CodeEnv 的常量个数：数据区下标小于它的条目是值在常量池里的局部变量 */
    size_t m_const_count;

} _woort_WAIPO_PrintVarContext;

WOORT_NODISCARD static bool _waipo_print_var_callback(
    const woort_WAIPO_Debugger_VariableInfo* info,
    void* userdata)
{
    _woort_WAIPO_PrintVarContext* const ctx = userdata;

    /* 值在常量池里的局部变量：数据区下标小于常量个数（静态变量的下标不小于它） */
    const bool in_pool =
        !info->m_is_local && info->m_location.m_static_constant_index < ctx->m_const_count;

    if (info->m_is_local)
    {
        (void)printf(
            "[local]  %s@[SB%+d] = ",
            info->m_name,
            info->m_location.m_stack_frame_bp_offset);
    }
    else if (in_pool)
    {
        (void)printf(
            "[const]  %s = ",
            info->m_name);
    }
    else
    {
        (void)printf(
            "[static] %s@G[%u] = ",
            info->m_name,
            info->m_location.m_static_constant_index);
    }

    _woort_WAIPO_print_value(info->m_value->m_dynamic, true);

    printf("\n");

    ++ctx->m_found_count;
    return true;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_print(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    (void)vm;

    if (arg_count < 2)
    {
        (void)printf("Usage: print <varname>\n");
        return WOORT_WAIPO_CMD_REINPUT;
    }

    const char* const var_name = args[1];

    /*
     * 按名检索当前帧在这个停点上读得到的局部变量，以及当前 CodeEnv 的静态变量。
     */
    _woort_WAIPO_PrintVarContext ctx;
    ctx.m_found_count = 0;
    ctx.m_const_count = _woort_WAIPO_Debugger_current_const_count(dbg);

    (void)woort_WAIPO_Debugger_do_get_variable_by_name(
        dbg, var_name, &_waipo_print_var_callback, &ctx);

    if (ctx.m_found_count == 0)
    {
        /*
         * 函数里有这个名字，只是这个停点上它的值不在任何位置上：
         * 还没有赋值（或者初值是折叠进去的），或者已经被优化掉了。
         */
        if (_woort_WAIPO_Debugger_has_local_name(dbg, var_name))
            (void)printf("'%s' has no stored value at this point (not assigned yet, or optimized out).\n", var_name);
        else
            (void)printf("No variable named '%s' in current frame.\n", var_name);
    }

    return WOORT_WAIPO_CMD_REINPUT;
}

/* ====================================================================
 * global / g command
 * ==================================================================== */

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_global(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    if (arg_count < 2 || !_waipo_is_numeric(args[1]))
    {
        (void)printf("Usage: global <index>\n");
        return WOORT_WAIPO_CMD_REINPUT;
    }

    const long index = strtol(args[1], NULL, 10);
    if (index < 0)
    {
        (void)printf("Invalid index: %s\n", args[1]);
        return WOORT_WAIPO_CMD_REINPUT;
    }

    /*
     * 定位当前选中的调用栈帧。
     */
    woort_VMRuntime_TraceCallstack trace;
    if (!_woort_WAIPO_trace_to_depth(vm, dbg->m_current_frame_depth, &trace))
    {
        (void)printf("No callstack at current frame.\n");
        return WOORT_WAIPO_CMD_REINPUT;
    }

    if (trace.m_code_addr == NULL)
    {
        (void)printf("No code address for current frame.\n");
        return WOORT_WAIPO_CMD_REINPUT;
    }

    woort_CodeEnv* cenv = NULL;
    if (!_woort_CodeEnv_find(trace.m_code_addr, &cenv))
    {
        (void)printf("Cannot locate CodeEnv for current frame.\n");
        return WOORT_WAIPO_CMD_REINPUT;
    }

    const size_t global_index = (size_t)index;
    if (global_index >= cenv->m_data_count)
    {
        (void)printf("Index %zu out of range [0, %zu).\n",
            global_index, cenv->m_data_count);
        return WOORT_WAIPO_CMD_REINPUT;
    }

    /*
     * m_data_begin 前 m_const_records.m_size 个槽位为常量区，其余为静态区。
     */
    const size_t const_count = _woort_vector_size(&cenv->m_const_records);

    if (global_index < const_count)
    {
        const woort_ConstRecord* record =
            (const woort_ConstRecord*)_woort_vector_at(
                (woort_Vector*)&cenv->m_const_records, global_index);

        if (record->m_func_name != NULL)
            (void)printf("[const]  %s@G[%zu] = ",
                record->m_func_name, global_index);
        else
            (void)printf("[const]  G[%zu] = ", global_index);
    }
    else
    {
        /* Resolve the static variable name from debug info when available. */
        const size_t static_idx = global_index - const_count;
        const char* var_name = NULL;

        for (size_t i = 0;
            i < _woort_vector_size(&cenv->m_pdb.m_static_var_debug_info); ++i)
        {
            const woort_StaticVarDebugInfo* info =
                (const woort_StaticVarDebugInfo*)_woort_vector_at(
                    (woort_Vector*)&cenv->m_pdb.m_static_var_debug_info, i);

            if ((size_t)info->m_static_idx == static_idx)
            {
                var_name = info->m_name;
                break;
            }
        }

        if (var_name != NULL)
            (void)printf("[static] %s@G[%zu] = ",
                var_name, global_index);
        else
            (void)printf("[static] G[%zu] = ", global_index);
    }

    _woort_WAIPO_print_value(cenv->m_data_begin[global_index].m_dynamic, true);
    printf("\n");

    return WOORT_WAIPO_CMD_REINPUT;
}

/* ====================================================================
 * stack / st command
 * ==================================================================== */

/*
 * 解析带符号的十进制偏移：可带前导 '+' 或 '-'，其余必须是数字。
 * 超出范围的值由 strtoll 饱和，后面的区间检查照样能判出越界。
 */
WOORT_NODISCARD static bool _waipo_parse_signed_offset(
    const char* s, int64_t* out_offset)
{
    assert(s != NULL);

    const char* p = s;
    if (*p == '+' || *p == '-')
        ++p;

    if (*p == '\0')
        return false;

    for (; *p != '\0'; ++p)
    {
        if (*p < '0' || *p > '9')
            return false;
    }

    *out_offset = (int64_t)strtoll(s, NULL, 10);
    return true;
}

/*
 * 选中帧自己的 SP。栈顶帧就是 VM 当前的 SP；外层帧停在它发起调用的那一刻，
 * 它的 SP 槽正是被调帧 SB 上方第二格（SB+2，调用时返回信息占掉 SP 槽与其下
 * 一格，被调帧的 SB 再往下两格），逐层回推即可。不能用 vm->m_sp：那是栈顶帧
 * 的 SP，按它取范围会把内层各帧的槽都算进选中帧。
 */
WOORT_NODISCARD static const woort_Value* _waipo_frame_sp(
    const woort_VMRuntime* vm,
    woort_WAIPO_Debugger_FrameId frame_id)
{
    const woort_Value* sb = vm->m_sb;
    const woort_Value* sp = vm->m_sp;

    for (woort_WAIPO_Debugger_FrameId depth = 0; depth < frame_id; ++depth)
    {
        sp = sb + 2;
        sb += 2 + sb[1].m_ret_bp.m_bp_offset;
    }

    return sp;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_stack(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    woort_VMRuntime_TraceCallstack trace;
    if (!_woort_WAIPO_trace_to_depth(vm, dbg->m_current_frame_depth, &trace))
    {
        (void)printf("No callstack.\n");
        return WOORT_WAIPO_CMD_REINPUT;
    }

    const woort_Value* const sb =
        vm->m_stack_end - trace.m_callstack_offset_of_base;

    /*
     * 栈自高地址向低地址生长：SP 是选中帧自己的帧底（最低的可用槽），栈尾是
     * m_stack_end - 1（最高地址）。这两处之间的槽都可以按 SB 相对偏移访问。
     */
    const int64_t sp_offset =
        (int64_t)(_waipo_frame_sp(vm, dbg->m_current_frame_depth) - sb);
    const int64_t tail_offset = (int64_t)((vm->m_stack_end - 1) - sb);

    if (arg_count >= 2)
    {
        int64_t offset;
        if (!_waipo_parse_signed_offset(args[1], &offset))
        {
            (void)printf("Invalid offset: %s\n", args[1]);
            return WOORT_WAIPO_CMD_REINPUT;
        }

        if (offset < sp_offset || offset > tail_offset)
        {
            (void)printf(
                "Offset %+" PRId64 " out of range [%+" PRId64 ", %+" PRId64 "]"
                " (SB-relative, selected frame's SP to stack tail).\n",
                offset, sp_offset, tail_offset);
            return WOORT_WAIPO_CMD_REINPUT;
        }

        (void)printf("[SB%+" PRId64 "] = ", offset);
        _woort_WAIPO_print_value(sb[offset].m_dynamic, true);
        (void)printf("\n");

        return WOORT_WAIPO_CMD_REINPUT;
    }

    /*
     * 选中帧的全部槽：自该帧自己的 SP 起到该帧的 SB，含 SP。SP 槽本身是下一个
     * 待用槽（外层帧的 SP 槽里是被调帧的返回地址），内容不是本帧的数据，这里
     * 照样输出。
     */
    const int64_t begin_offset = sp_offset > 0 ? 0 : sp_offset;

    (void)printf("Frame #%zu (%s): [SB%+" PRId64 "]..[SB+0]\n",
        trace.m_callstack_depth,
        trace.m_function_name != NULL ? trace.m_function_name : "<unknown>",
        begin_offset);

    for (int64_t offset = begin_offset; offset <= 0; ++offset)
    {
        (void)printf("[SB%+" PRId64 "] = ", offset);
        _woort_WAIPO_print_value(sb[offset].m_dynamic, true);
        (void)printf("\n");
    }

    return WOORT_WAIPO_CMD_REINPUT;
}

/* ====================================================================
 * break / b command
 * ==================================================================== */

/*
 * 落一个源码行断点并打印结果，break 的三种源码行形式
 * （行号 / 文件:行号 / 文件 行号）共用此收尾。
 */
WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_break_at_source(
    woort_WAIPO_Debugger* dbg,
    const char* file,
    uint32_t line)
{
    if (line == 0)
        line = 1;

    /* 命令行号 1 起始，接口行号 0 起始 */
    woort_WAIPO_Debugger_BreakpointId bp_id = 0;
    if (!woort_WAIPO_Debugger_set_source_breakpoint(dbg, file, line - 1, &bp_id))
    {
        (void)printf("No code at %s:%u\n", file, line);
        return WOORT_WAIPO_CMD_REINPUT;
    }

    (void)printf("Breakpoint %" PRIu64 " at %s:%u\n", bp_id, file, line);
    return WOORT_WAIPO_CMD_REINPUT;
}

typedef struct _woort_WAIPO_ListBreakpointContext
{
    size_t m_count;

} _woort_WAIPO_ListBreakpointContext;

WOORT_NODISCARD static bool _waipo_list_breakpoint_callback(
    const woort_WAIPO_Debugger_BreakpointInfo* info,
    void* userdata)
{
    _woort_WAIPO_ListBreakpointContext* const ctx = userdata;

    /* 表头随首条输出打印，空表由命令体提示 */
    if (ctx->m_count == 0)
        (void)printf("Id   Desc\n");

    if (info->m_name[0] == 0)
        (void)printf("%-4" PRIu64 " <unknown>\n", info->m_id);
    else if (info->m_line != WOORT_WAIPO_DEBUGGER_BREAKPOINT_NO_LINE)
        (void)printf("%-4" PRIu64 " %s:%zu\n",
            info->m_id, info->m_name, info->m_line + 1);
    else
        (void)printf("%-4" PRIu64 " %s\n", info->m_id, info->m_name);

    ++ctx->m_count;
    return true;
}

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_break(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    if (arg_count < 2)
    {
        /*
         * 枚举当前全部用户断点。
         */
        _woort_WAIPO_ListBreakpointContext ctx;
        ctx.m_count = 0;

        (void)woort_WAIPO_Debugger_query_breakpoints(
            dbg, &_waipo_list_breakpoint_callback, &ctx);

        if (ctx.m_count == 0)
            (void)printf("No breakpoints.\n");

        return WOORT_WAIPO_CMD_REINPUT;
    }

    const char* arg = args[1];

    if (_waipo_is_numeric(arg))
    {
        const uint32_t line = (uint32_t)strtoul(arg, NULL, 10);
        if (line == 0)
        {
            (void)printf("Invalid line number: %s\n", arg);
            return WOORT_WAIPO_CMD_REINPUT;
        }

        woort_VMRuntime_TraceCallstack trace;
        if (!_woort_WAIPO_trace_to_depth(vm, dbg->m_current_frame_depth, &trace))
        {
            (void)printf("No callstack. Use 'break <file>:<line>' to specify file.\n");
            return WOORT_WAIPO_CMD_REINPUT;
        }

        if (trace.m_code_addr == NULL || trace.m_file_or_lib_name == NULL)
        {
            (void)printf("Current frame has no source location.\n");
            return WOORT_WAIPO_CMD_REINPUT;
        }

        return _waipo_break_at_source(dbg, trace.m_file_or_lib_name, line);
    }

    /* 'break <file>:<line>' 形式 */
    const char* colon = strchr(arg, ':');
    if (colon != NULL && _waipo_is_numeric(colon + 1))
    {
        const size_t file_len = (size_t)(colon - arg);
        char filepath[512];
        const size_t copy_len = file_len < sizeof(filepath) - 1
            ? file_len : sizeof(filepath) - 1;
        (void)memcpy(filepath, arg, copy_len);
        filepath[copy_len] = '\0';

        return _waipo_break_at_source(
            dbg, filepath, (uint32_t)strtoul(colon + 1, NULL, 10));
    }

    /* Check for 'break <file> <line>' two-arg format */
    if (arg_count >= 3 && _waipo_is_numeric(args[2]))
    {
        return _waipo_break_at_source(
            dbg, arg, (uint32_t)strtoul(args[2], NULL, 10));
    }

    /* Treat as function name */
    {
        woort_WAIPO_Debugger_BreakpointId bp_id = 0;
        if (!woort_WAIPO_Debugger_set_function_breakpoint(dbg, arg, &bp_id))
        {
            (void)printf("Function '%s' not found.\n", arg);
            return WOORT_WAIPO_CMD_REINPUT;
        }

        (void)printf("Breakpoint %" PRIu64 " at %s\n", bp_id, arg);
        return WOORT_WAIPO_CMD_REINPUT;
    }
}

/* ====================================================================
 * delete / d command
 * ==================================================================== */

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_delete(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    (void)vm;

    if (arg_count < 2)
    {
        (void)printf("Usage: delete <breakpoint_num>\n");
        return WOORT_WAIPO_CMD_REINPUT;
    }

    const long num = strtol(args[1], NULL, 10);
    if (num <= 0)
    {
        (void)printf("Invalid breakpoint number: %s\n", args[1]);
        return WOORT_WAIPO_CMD_REINPUT;
    }

    const woort_WAIPO_Debugger_BreakpointId target_id =
        (woort_WAIPO_Debugger_BreakpointId)num;

    if (!woort_WAIPO_Debugger_delete_breakpoint(dbg, target_id))
    {
        (void)printf("No breakpoint number %" PRIu64 ".\n", target_id);
        return WOORT_WAIPO_CMD_REINPUT;
    }

    (void)printf("Breakpoint %" PRIu64 " deleted.\n", target_id);

    return WOORT_WAIPO_CMD_REINPUT;
}

typedef struct _woort_WAIPO_SwitchVMContext
{
    long m_id;
    /* OPTIONAL */ woort_VMRuntime* m_target;

} _woort_WAIPO_SwitchVMContext;

WOORT_NODISCARD static bool _waipo_count_vm_to_break(
    woort_VMRuntime* vm, void* user_data)
{
    _woort_WAIPO_SwitchVMContext* const ctx =
        (_woort_WAIPO_SwitchVMContext*)user_data;

    if (ctx->m_id < 0)
        return false;

    if (ctx->m_id-- == 0)
    {
        ctx->m_target = vm;

        /* Let the target vm breakdown at its next request checkpoint. */
        (void)_woort_VMRuntime_request_set(
            vm, WOORT_VMRUNTIME_CHECK_REQUEST_DEBUG_BREAK);

        return false;
    }
    return true;
}

/* ====================================================================
 * vm command
 * ==================================================================== */

WOORT_NODISCARD static woort_WAIPO_CommandResult _waipo_cmd_vm(
    woort_WAIPO_Debugger* dbg,
    woort_VMRuntime* vm,
    char** args,
    size_t arg_count)
{
    /* 'vm' with no argument lists all VMs (ids come from this listing). */
    if (arg_count < 2)
        return _waipo_list_vm(dbg, vm);

    if (!_waipo_is_numeric(args[1]))
    {
        (void)printf("Invalid VM id: %s\n", args[1]);
        return WOORT_WAIPO_CMD_REINPUT;
    }

    const long id = strtol(args[1], NULL, 10);

    _woort_WAIPO_SwitchVMContext ctx = {
        .m_id = id,
        .m_target = NULL,
    };

    _woort_GC_foreach_root_vm(&_waipo_count_vm_to_break, &ctx);

    if (ctx.m_target == NULL)
    {
        (void)printf("No such VM: %ld\n", id);
        return WOORT_WAIPO_CMD_REINPUT;
    }

    if (ctx.m_target == vm)
    {
        (void)printf("Already debugging VM %ld.\n", id);
        return WOORT_WAIPO_CMD_REINPUT;
    }

    (void)printf("Switching to VM %ld...\n", id);

    /*
     * Release the current VM and let it resume; the target VM holds a
     * pending DEBUG_BREAK request and traps into the debugger on its own.
     */
    return WOORT_WAIPO_CMD_CONTINUE;
}

static const woort_WAIPO_CommandEntry _woort_WAIPO_command_table[] = {
    { "help",      "?",    &_waipo_cmd_help },
    { "continue",  "c",    &_waipo_cmd_continue },
    { "quit",      NULL,   &_waipo_cmd_quit },
    { "exit",      NULL,   &_waipo_cmd_exit },
    { "clear",     "cls",  &_waipo_cmd_clear },
    { "backtrace", "bt",   &_waipo_cmd_backtrace },
    { "frame",     "f",    &_waipo_cmd_frame },
    { "source",    "src",  &_waipo_cmd_source },
    { "list",      "l",    &_waipo_cmd_list },
    { "dis",       NULL,   &_waipo_cmd_dis },
    { "where",     "w",    &_waipo_cmd_where },
    { "stepir",    "si",   &_waipo_cmd_stepir },
    { "step",      "s",    &_waipo_cmd_step },
    { "next",      "n",    &_waipo_cmd_next },
    { "return",    "r",    &_waipo_cmd_return },
    { "print",     "p",    &_waipo_cmd_print },
    { "global",    "g",    &_waipo_cmd_global },
    { "stack",     "st",   &_waipo_cmd_stack },
    { "break",     "b",    &_waipo_cmd_break },
    { "delete",    "d",    &_waipo_cmd_delete },
    { "vm",        NULL,   &_waipo_cmd_vm },
};

static const size_t _woort_WAIPO_command_table_size =
sizeof(_woort_WAIPO_command_table) / sizeof(_woort_WAIPO_command_table[0]);

WOORT_NODISCARD static /* OPTIONAL */ woort_WAIPO_CommandHandler _waipo_find_command(
    const char* name)
{
    for (size_t i = 0; i < _woort_WAIPO_command_table_size; ++i)
    {
        if (strcmp(name, _woort_WAIPO_command_table[i].m_name) == 0)
            return _woort_WAIPO_command_table[i].m_handler;

        if (_woort_WAIPO_command_table[i].m_alias != NULL
            && strcmp(name, _woort_WAIPO_command_table[i].m_alias) == 0)
            return _woort_WAIPO_command_table[i].m_handler;
    }
    return NULL;
}

WOORT_NODISCARD static size_t _waipo_split_line(
    char* line, char** tokens, size_t max_tokens)
{
    size_t count = 0;
    char* p = line;

    while (*p != '\0' && count < max_tokens)
    {
        while (*p != '\0' && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'))
            ++p;

        if (*p == '\0')
            break;

        tokens[count++] = p;

        while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r')
            ++p;

        if (*p != '\0')
            *p++ = '\0';
    }

    return count;
}

WOORT_NODISCARD woort_WAIPO_TrapEndBehavior _woort_WAIPO_Debugger_process_cmdline(
    woort_WAIPO_Debugger* debugger_instance, woort_VMRuntime* vm)
{
    {
        woort_VMRuntime_TraceCallstack_Iter trace_iter;
        woort_VMRuntime_TraceCallstack trace;

        woort_VMRuntime_trace_begin(vm, &trace_iter);
        if (woort_VMRuntime_trace_next(&trace_iter, &trace))
        {
            /* Reset frame depth. */
            debugger_instance->m_current_frame_depth = 0;

            (void)printf("Breakdown VM(%p) at:\n", (void*)vm);

            if (trace.m_function_name != NULL && trace.m_file_or_lib_name != NULL)
            {
                if (trace.m_has_location)
                    (void)printf("    %s (%s:%zu:%zu)",
                        trace.m_function_name,
                        trace.m_file_or_lib_name,
                        trace.m_location_begin[0] + 1,
                        trace.m_location_begin[1] + 1);
                else
                    (void)printf("    %s (%s)",
                        trace.m_function_name,
                        trace.m_file_or_lib_name);
            }
            else if (trace.m_function_name != NULL)
            {
                (void)printf("    %s",
                    trace.m_function_name);
            }
            else
            {
                (void)printf("    <unknown>");
            }

            woort_CodeEnv* cenv;
            if (_woort_CodeEnv_find(vm->m_ip, &cenv))
            {
                const uint32_t code_offset =
                    (uint32_t)(vm->m_ip - cenv->m_code_begin);
                (void)printf("\nBytecode offset = %04u", code_offset);
            }

            (void)printf("\n");

            (void)_waipo_cmd_source(debugger_instance, vm, NULL, 0);
        }
    }

    if (debugger_instance->m_first_breakdown)
    {
        debugger_instance->m_first_breakdown = false;
        (void)printf("Note: You can input '?' for more informations.\n");
    }

    /* Keep m_last_command across breakdowns: an empty input line repeats
     * the last command even after step/next re-entered the debugger. */
    debugger_instance->m_current_frame_depth = 0;

    for (;;)
    {
        (void)printf("> ");
        (void)fflush(stdout);

        char line_buf[4096];
        if (fgets(line_buf, sizeof(line_buf), stdin) == NULL)
        {
            /* Failed to input. treat as continue. */
            return WOORT_WAIPO_TRAP_CONTINUE;
        }

        char* tokens[128];
        size_t token_count = _waipo_split_line(
            line_buf, tokens, 128);

        if (token_count == 0)
        {
            if (debugger_instance->m_last_command[0] == '\0')
                continue;

            (void)strncpy(line_buf, debugger_instance->m_last_command,
                sizeof(line_buf) - 1);
            line_buf[sizeof(line_buf) - 1] = '\0';

            token_count = _waipo_split_line(
                line_buf, tokens, 128);

            if (token_count == 0)
                continue;
        }

        /* Remember the whole command line, not just the command name. */
        size_t last_pos = 0;
        for (size_t i = 0; i < token_count; ++i)
        {
            if (i > 0
                && last_pos + 1 < sizeof(debugger_instance->m_last_command))
            {
                debugger_instance->m_last_command[last_pos++] = ' ';
            }

            for (const char* q = tokens[i]; *q != '\0'; ++q)
            {
                if (last_pos + 1 >= sizeof(debugger_instance->m_last_command))
                    break;
                debugger_instance->m_last_command[last_pos++] = *q;
            }
        }
        debugger_instance->m_last_command[last_pos] = '\0';

        woort_WAIPO_CommandHandler handler =
            _waipo_find_command(tokens[0]);

        if (handler == NULL)
        {
            (void)printf(
                "Unknown debug command, please input 'help' for more informations.\n");
            continue;
        }

        woort_WAIPO_CommandResult result =
            handler(debugger_instance, vm, tokens, token_count);

        switch (result)
        {
        case WOORT_WAIPO_CMD_REINPUT:
            continue;
        case WOORT_WAIPO_CMD_CONTINUE:
            return WOORT_WAIPO_TRAP_CONTINUE;
        case WOORT_WAIPO_CMD_STEPIR:
            return WOORT_WAIPO_TRAP_STEPIR;
        case WOORT_WAIPO_CMD_STEPIN:
            return WOORT_WAIPO_TRAP_STEPIN;
        case WOORT_WAIPO_CMD_STEPOVER:
            return WOORT_WAIPO_TRAP_STEPOVER;
        case WOORT_WAIPO_CMD_STEPOUT:
            return WOORT_WAIPO_TRAP_STEPOUT;
        }

        /* Never been here. */
        abort();
    }

    /* Never been here. */
    abort();
}
