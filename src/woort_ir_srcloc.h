#pragma once

/*
 * woort_ir_srcloc.h
 *
 * IR 源码位置信息支持。
 *
 * 包含：
 *   - woort_SourceLocation: 源码位置（文件路径 + 起止行列号）
 *   - woort_StringPool: 字符串池（intern 语义，去重，统一管理生命周期）
 *   - woort_SourceLocationStack: 源码位置栈（编译期 push/pop 控制当前 IR 的源码信息）
 *   - woort_SourceMap: 字节码偏移 <-> 源码位置 映射表（边界记录 + 二分查找）
 */

#include "woort.h"
#include "woort_ir.h"

#include "woort_diagnosis.h"
#include "woort_vector.h"
#include "woort_hashmap.h"

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* 无源码位置的哨兵值 */
#define WOORT_SRCLOC_INVALID_INDEX UINT32_MAX

/* 比较两个 SourceLocation 是否相同（m_filepath 使用指针比较） */
WOORT_NODISCARD bool _woort_SourceLocation_equal(
    const woort_SourceLocation* a,
    const woort_SourceLocation* b);

/* ========== 字符串池 ========== */

/*
 * 字符串池（intern 语义）：
 * 相同内容的字符串只存储一份，intern 返回相同的指针。
 * 所有字符串由池管理生命周期，在 deinit 时统一释放。
 */
typedef struct woort_StringPool
{
    woort_HashMap /* const char* -> const char* */ m_map;
    woort_Vector /* char* */ m_strings;

} woort_StringPool;

void _woort_StringPool_init(woort_StringPool* pool);
void _woort_StringPool_deinit(woort_StringPool* pool);

/*
 * intern 一个字符串到池中。
 * 如果池中已有相同内容的字符串，返回已有的指针。
 * 否则复制并存储，返回新指针。
 * 返回 NULL 表示 OOM，或者参数为 NULL。
 */
WOORT_NODISCARD /* OPTIONAL */ const char* _woort_StringPool_intern(
    woort_StringPool* pool, /* OPTIONAL */ const char* str);

/* ========== 源码位置栈 ========== */

/*
 * 编译期源码位置栈。
 * 调用者通过 push/pop 控制当前 IR 指令关联的源码位置。
 * 栈为空时表示无源码信息。
 */
typedef struct woort_SourceLocationStack
{
    woort_Vector /* woort_SourceLocation */ m_stack;

} woort_SourceLocationStack;

void _woort_SourceLocationStack_init(woort_SourceLocationStack* stack);
void _woort_SourceLocationStack_deinit(woort_SourceLocationStack* stack);

/* 推入一个源码位置 */
WOORT_NODISCARD bool _woort_SourceLocationStack_push(
    woort_SourceLocationStack* stack,
    const woort_SourceLocation* loc);

/* 弹出栈顶的源码位置 */
void _woort_SourceLocationStack_pop(woort_SourceLocationStack* stack);

/* 获取栈顶的源码位置。栈为空时返回 NULL。 */
WOORT_NODISCARD /* OPTIONAL */ const woort_SourceLocation*
    _woort_SourceLocationStack_top(const woort_SourceLocationStack* stack);

/* 栈是否为空 */
WOORT_NODISCARD bool _woort_SourceLocationStack_empty(
    const woort_SourceLocationStack* stack);

/* ========== 局部变量记录（编译期） ========== */

/*
 * 局部变量名 -> IRValue 的编译期记录。
 * finish 阶段解析为栈偏移，转移到 CodeEnv 的 m_pdb.m_local_var_debug_info。
 */
typedef struct woort_LocalVarRecord
{
    /* OPTIONAL */ const char* m_name;
    /* OPTIONAL */ woort_IRValue* m_ir_value;

} woort_LocalVarRecord;

/*
 * 静态变量名 -> IRStaticIndex 的编译期记录。
 * finish 阶段转移到 CodeEnv 的 m_pdb.m_static_var_debug_info。
 */
typedef struct woort_StaticVarRecord
{
    /* OPTIONAL */ const char* m_name;
    woort_IRStaticIndex m_static_idx;

} woort_StaticVarRecord;

/* ========== 源码映射表 ========== */

/*
 * 映射表条目：字节码偏移 -> 源码位置。
 * 按 m_bytecode_offset 升序排列。
 */
typedef struct woort_SourceMap_Entry
{
    uint32_t m_bytecode_offset;     /* 相对于 CodeEnv.m_code_begin 的偏移 */
    woort_SourceLocation m_location;

} woort_SourceMap_Entry;

typedef struct woort_Function_SourceMap
{
    woort_IRFunction* m_ir_function;
    woort_Vector /* woort_SourceMap_Entry */ m_entries;

} woort_Function_SourceMap;

/*
 * 源码映射表。
 * 包含一组按字节码偏移升序排列的条目。
 * 查询时使用二分查找。
 *
 * 映射表拥有自身的 m_entries 数组的所有权。
 * 映射表中的 m_filepath 指针指向 CodeEnv 持有的字符串副本。
 */
typedef struct woort_SourceMap
{
    /* OPTIONAL */ woort_SourceMap_Entry* m_entries;
    uint32_t m_entry_count;

} woort_SourceMap;

/*
 * 根据字节码偏移查找最匹配的源码位置。
 * 在映射表中二分查找 <= bytecode_offset 的最大条目。
 * 返回 true 表示找到了匹配的源码位置。
 */
WOORT_NODISCARD bool _woort_SourceMap_find_by_offset(
    const woort_SourceMap* map,
    uint32_t bytecode_offset,
    woort_SourceLocation* out_location);

/*
 * 根据源码位置（文件路径 + 行号）查找最匹配的字节码偏移。
 * 在映射表中线性扫描，找到文件路径匹配且行号 >= line 的最小条目。
 * filepath 必须是 intern 过的指针（使用指针比较）。
 * 返回 true 表示找到了匹配条目。
 */
WOORT_NODISCARD bool _woort_SourceMap_find_by_line(
    const woort_SourceMap* map,
    const char* filepath,
    uint32_t line,
    uint32_t* out_bytecode_offset);

/*
 * 枚举回调：每个匹配条目的字节码偏移。
 * 返回 false 终止迭代。
 */
typedef bool (*woort_SourceMap_OffsetCallback)(
    uint32_t bytecode_offset,
    void* user_data);

/*
 * 根据源码位置（文件路径 + 行号）枚举所有关联的字节码偏移。
 * 一行源码可能对应多条指令（如 for 头部会分别生成初始化、条件、增量代码），
 * 每个源码位置覆盖该行的条目都会按字节码偏移升序回调。
 * 若没有条目覆盖该行，回退到最近的有条目的行（优先取 >= line 的最小行，
 * 否则取 < line 的最大行，与 find_by_line 一致），回调覆盖回退行的全部条目。
 * filepath 必须是 intern 过的指针（使用指针比较）。
 * 回调返回 false 时提前终止迭代。
 * 返回 true 表示至少回调了一个条目。
 */
WOORT_NODISCARD bool _woort_SourceMap_foreach_by_line(
    const woort_SourceMap* map,
    const char* filepath,
    uint32_t line,
    woort_SourceMap_OffsetCallback callback,
    void* user_data);
