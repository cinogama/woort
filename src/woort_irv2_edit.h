#pragma once

/*
 * woort_irv2_edit.h
 *
 * IRv2 的 IR 基础层：编辑。改动了函数的结构（块、指令、操作数）之后要恢复的不变量——
 * 块的下标、每条指令之前最近的调用与内存写的位置、值的使用次数——以及几种常用的结构改动。
 * 只做机械的搬动与记账，不做任何判断：判断留给插槽。
 */

#include "woort_hashmap.h"
#include "woort_irv2_core.h"

#include "woort_vector.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 把各块在块列表里的下标重新写一遍（新插入的块下标还是 0） */
void _woort_IRv2_reindex_blocks(
    const woort_IRv2Function* f);

/* 放掉一个数组（它的元素带 const）；可以为 NULL */
void _woort_IRv2_free_array(
    /* OPTIONAL */ const void* array);

/*
 * 把函数里「定义在 from 块、下标不小于 first」的值的定义点改到 to 块、下标加上 delta
 * （delta 可以为负）。指令的结果、运行期展开的定义点、变量读取的读取时刻都这样挪。
 */
void _woort_IRv2_shift_definitions(
    const woort_IRv2Function* f,
    const woort_IRv2Block* from,
    uint32_t first,
    woort_IRv2Block* to,
    int32_t delta);

/*
 * 放掉一个块的内容：释放它持有的指令实参数组与向量。块本身的存储随函数的块池释放。
 * keep_args 为真时实参数组不释放（所有权已经转给别的块）。
 */
void _woort_IRv2_dispose_block_contents(
    woort_IRv2Block* b,
    bool keep_args);

/*
 * 一个操作数对常量的使用次数加一（count 为真）或减一。常量在函数之间共用，它的次数跟着指令走：
 * 指令被克隆、被删除、实参被移走时在这里加减。本函数的值由 _woort_IRv2_recompute 按可达块重算，这里不管。
 *
 * 减到 0 就不再减，这个保护是必要的：化简把一个值改成指向常量的别名时不记账（被替换掉的值
 * 不是常量，没有来源可退），之后读它的指令再被删除，就会在这里退一次从未记过的使用，账面偏低。
 * _woort_IRv2_recount_constants 最后按实际引用重算，偏低由此修正；若没有这里的保护，账面会下溢。
 */
void _woort_IRv2_touch_operand(
    const woort_IRv2Value* value,
    bool count);

/*
 * 一条指令（或终结指令）对它的操作数里常量的使用次数加一（count 为真）或减一。
 * 常量在函数之间共用，它的次数跟着指令走：指令被克隆、被删除时在这里加减。
 * 本函数的值在 _woort_IRv2_recompute 里按可达块重算，这里不管。返回 false 表示 OOM。
 */
WOORT_NODISCARD bool _woort_IRv2_touch_operands(
    const woort_IRv2Op* op,
    woort_IRv2Terminator terminator,
    bool count,
    woort_Vector* operands);

/*
 * 改动之后统一重算：
 *   - 各块在块列表里的下标；
 *   - 每条指令之前最近的调用 / 内存写（m_prev_consumer、m_prev_effect）与块的 m_last_*；
 *   - 本函数的值的使用次数：清零后按可达块里的指令重新累计。
 * 常量在函数之间共用，它的次数不走这里：指令的克隆与删除在 _woort_IRv2_touch_operands 里加减，
 * 操作数改成指向常量（折叠、传播、削减参数、调用的结果）时由改指向的地方把使用次数转过去。
 * 不可达块不在这里删，但它们的使用不计。reach 按块的下标。返回 false 表示 OOM。
 */
WOORT_NODISCARD bool _woort_IRv2_recompute(
    const woort_IRv2Function* f,
    const bool* reach);

/*
 * 常量的使用次数统一重算。常量在函数之间共用一份计数，克隆与删除指令时在 _woort_IRv2_touch_operands 里加减，
 * 但化简把操作数改成指向常量（折叠、传播、削减参数）时，那些使用没有来源可加——被替换掉的值不是常量。
 * 所以模块层的插槽跑完之后按实际引用重算一遍：先把块列表里（含不可达块）的指令记在常量身上的使用退掉
 * ——每条还在的指令克隆或构建时都记过一次——再按可达块里的指令加回来。不可达块里的使用由此去掉，
 * 它们不会再被发射。本函数的值不在其列：每个函数的 _woort_IRv2_recompute 只管自己的。
 *
 * 这里能修正的只有偏低的账面：中途少记的使用让计数低于块列表里的实际引用数，退到 0 就停
 * （_woort_IRv2_touch_operand 的保护），再加回实际引用数。账面若偏高，退完还剩多出来的那部分，这里修正不了。
 * 返回 false 表示 OOM。
 */
WOORT_NODISCARD bool _woort_IRv2_recount_constants(
    const woort_IRv2Compiler* c);

/*
 * 块里定义的值（指令的结果、变量读取、运行期展开）作废：它们所在的块要从块列表里拿掉了，
 * 定义点不能再指向它。变量读取改成不会被读到的值——lowering 按变量读取的定义点找所在的块，
 * 不再有人读这些值，换成不依赖定义点的种类只是让它有个合法的样子。
 */
void _woort_IRv2_detach_values(
    woort_IRv2Function* f,
    const woort_IRv2Block* block);

/*
 * 从块列表里拿掉不可达的块。调用方先把 reach 算好（按块的下标）。块里的指令对常量的使用随之退掉；
 * 指令引用的本函数的值留在值池里，没有人再读它们。
 * 先按指针收集要删的块再删：删掉一个块，后面的块下标就变了，reach 不能再按下标用。返回 false 表示 OOM。
 */
WOORT_NODISCARD bool _woort_IRv2_remove_unreachable(
    woort_IRv2Function* f,
    const bool* reach,
    woort_Vector* operands);

/*
 * 压缩块里要删掉的指令（delete_flags 按指令下标）。留下的指令挪到前面，
 * 本块里的定义点与读取时刻按前面的删除数往前挪，被删指令对操作数的使用退掉。返回 false 表示 OOM。
 */
WOORT_NODISCARD bool _woort_IRv2_erase_ops(
    const woort_IRv2Function* f,
    woort_IRv2Block* b,
    const uint8_t* delete_flags,
    woort_Vector* operands);

/*
 * 块 b 并入块 a：a 以无条件跳转到 b 结尾，b 只有 a 这一个前驱、没有参数。
 * b 的指令接在 a 的后面，a 的终结指令换成 b 的。b 从块列表里拿掉。返回 false 表示 OOM。
 */
WOORT_NODISCARD bool _woort_IRv2_merge_block(
    woort_IRv2Function* f,
    uint32_t a_index,
    uint32_t b_index,
    woort_Vector* operands);

/*
 * 值替换映射（from -> to）及操作数重写：
 * 收集一批被消除/解析的旧值到替代值的映射后，统一改写函数内所有指令、终结指令与展开值的操作数指针。
 */
void _woort_IRv2_replace_init(
    woort_HashMap* map);

WOORT_NODISCARD bool _woort_IRv2_replace_put(
    woort_HashMap* map,
    const woort_IRv2Value* from,
    const woort_IRv2Value* to);

WOORT_NODISCARD /* OPTIONAL */ const woort_IRv2Value* _woort_IRv2_replace_resolve(
    const woort_HashMap* map,
    /* OPTIONAL */ const woort_IRv2Value* v);

void _woort_IRv2_rewrite_uses(
    woort_IRv2Function* f,
    const woort_HashMap* map);
