# WooRT 运行时使用指南

本文档介绍如何使用 WooRT 运行时：初始化、CodeEnv、VM 生命周期、调用约定以及原生（C）函数编写。权威 API 见 [`include/woort.h`](../include/woort.h)（运行时、VM 与 CodeEnv）与 [`include/woort_ir.h`](../include/woort_ir.h)（低层 IR 与编译器侧 CodeEnv 接口）。

> 阅读顺序建议：本文（运行时） → [values.md](./values.md)（值与装箱） → [ir.md](./ir.md)（IR 编译） → [opcodes.md](./opcodes.md)（指令集） → [gc.md](./gc.md)（GC） → [subsystems.md](./subsystems.md)（序列化/VFS/Dylib/调试器）。

## 概述

WooRT 运行时采用字节码解释执行模式，核心组件：

- **woort_CodeEnv**：代码环境，管理字节码、常量池、静态存储区与调试信息（PDB）。
- **woort_VMRuntime**：虚拟机运行时，管理执行栈与状态。每个线程同一时刻只有一个 VM 处于「当前 VM」状态。
- **woort_StackValue**：栈槽索引，所有公开 API 通过它读写值，而非直接操作裸指针。

## 栈槽模型（StackValue）

公开 API 不暴露 `woort_Value*`，而是通过 `woort_StackValue`（`int32_t`）间接寻址：

```c
typedef int32_t woort_StackValue;
#define WOORT_IGNORE       ((woort_StackValue)-2)  /* 丢弃返回值 */
#define WOORT_RETURN_SLOT  ((woort_StackValue)-1)  /* 当前函数的返回值槽 */
```

* `woort_StackValue` 的值 `n` 寻址栈槽 `SB+3+n`，一律相对于当前栈帧基址 `m_sb`。
* **非负值**：当前函数的参数。第 `i` 个参数位于 `SB+3+i`，索引就是 `i`，所以原生函数里 `woort_int(0)` 读的是第 0 个参数（见下）。
* **负值**：当前栈帧内的槽。`WOORT_RETURN_SLOT (-1)` 即 `SB+2`，是约定写返回值的位置；`WOORT_IGNORE (-2)` 对应 `SB+1`，只作「丢弃该参数」的占位，不会被读写。临时槽经 `woort_push_reserve` 预留，得到的也是负值索引。

## 初始化与关闭

```c
#include "woort.h"

int main(int argc, char** argv) {
    woort_init(argc, argv);        /* 必须最先调用；会同时 setlocale */
    /* ... 使用运行时 ... */
    woort_shutdown();              /* 必须最后调用 */
    return 0;
}
```

> **签名变更**：`woort_init` 现在接收 `(int argc, char** argv)`（通常直接传 `main` 的参数）。

`woort_init` 会：

1. 初始化 woort_mem（GC 堆）；
2. 注册内置伪库 `"woolang"`（含 `print`、`panic` 等）；
3. 设置平台 locale（UTF-8）。

### 命令行选项

传给 `woort_init` 的参数里，以 `--woort-` 开头的由运行时解释（`argv[0]` 不算在内），其余的留给程序自己。`woort_print_runtime_help()` 打印下表。

| 选项 | 取值 | 默认 | 含义 |
|------|------|------|------|
| `--woort-enable-ctrlc-debug <0\|1>` | | `1` | 挂上 Ctrl+C，按下时进入交互式调试器 |
| `--woort-enable-jit <0\|1>` | | Release 构建为 `1`，Debug 构建为 `0` | 启用 JIT 编译器 |
| `--woort-optimize <0\|1\|2\|3>` | `0`、`1`、`2` 或 `3`，否则报错并忽略该项 | Release 构建为 `3`，Debug 构建为 `0` | IRv2 优化总挡位，见 [irv2.md · 总挡位](./irv2.md#总挡位)：`0` 全部关闭；`1` 开启除尾递归消除、循环旋转之外的全部插槽；`2` 开启全部插槽并只内联标注为要内联的函数（内联挡位 `1`）；`3` 开启全部插槽并用成本模型选择内联（内联挡位 `2`）。同一命令行中写在其后的逐项开关覆盖对应设置 |
| `--woort-optimize-inline-call <0\|1\|2>` | `0`、`1` 或 `2`，否则报错并忽略该项 | Release 构建为 `2`，Debug 构建为 `0` | IRv2 直接调用的内联挡位，见 [irv2.md · 调用内联](./irv2.md#调用内联)：`0` 不内联（强制内联的函数除外），`1` 再加上标注为要内联的函数，`2` 再加上 IRv2 按成本模型选出来的调用 |
| `--woort-debug-level <0\|1\|2\|3\|4>` | `0`～`4`（`0` 即 `DEFAULT`），否则报错并忽略该项 | Release 构建为 `3`，Debug 构建为 `4` | IRv2 的[调试等级](./irv2.md#调试等级)，取值就是 `woort_IRv2DebugLevel` 的枚举值，以 `WOORT_IRv2_DEBUG_DEFAULT` 建立的编译器（`woort_IRv2_compiler`）用它：`0` 用构建的默认等级，`1` 不带调试信息，`2` 只带函数名，`3` 带函数名与源码位置，`4` 带源码位置、函数名、变量与静态变量的名字 |
| `--woort-optimize-simplify <0\|1>` | `0` 关闭，`1` 开启 | Release 构建为 `1`，Debug 构建为 `0` | IRv2 [化简](./irv2.md#化简)：常量折叠、常量分支剪枝、削减平凡的块参数、合并直线块，对每个函数做（插槽见 [irv2.md · 层级框架](./irv2.md#层级框架)） |
| `--woort-optimize-tail-recursion <0\|1>` | `0` 关闭，`1` 开启 | Release 构建为 `1`，Debug 构建为 `0` | IRv2 [直接自尾递归消除](./irv2.md#尾递归消除)，与内联挡位独立 |
| `--woort-optimize-loop-rotation <0\|1>` | `0` 关闭，`1` 开启 | Release 构建为 `1`，Debug 构建为 `0` | IRv2 [循环旋转](./irv2.md#循环旋转)：回边直接回到循环头条件的两边，条件在循环尾重算 |
| `--woort-optimize-param-pruning <0\|1>` | `0` 关闭，`1` 开启 | Release 构建为 `1`，Debug 构建为 `0` | IRv2 [出 SSA](./irv2.md#出-ssa)：去掉平凡的块参数 |
| `--woort-optimize-param-coalescing <0\|1>` | `0` 关闭，`1` 开启 | Release 构建为 `1`，Debug 构建为 `0` | IRv2 出 SSA：让同一个变量的块参数共用寄存器 |
| `--woort-optimize-direct-write <0\|1>` | `0` 关闭，`1` 开启 | Release 构建为 `1`，Debug 构建为 `0` | IRv2 出 SSA：定义直接写进目标块参数的寄存器 |
| `--woort-optimize-dead-code <0\|1>` | `0` 关闭，`1` 开启 | Release 构建为 `1`，Debug 构建为 `0` | IRv2：删除没有人读的结果 |
| `--woort-optimize-load-box-fusion <0\|1>` | `0` 关闭，`1` 开启 | Release 构建为 `1`，Debug 构建为 `0` | IRv2 [指令选择](./irv2.md#指令选择)：结构体字段的读取与装箱融成一条指令 |
| `--woort-optimize-sinking <0\|1>` | `0` 关闭，`1` 开启 | Release 构建为 `1`，Debug 构建为 `0` | IRv2：只用一次的定义下沉到消费它的调用或构造里，直接算进实参槽 |
| `--woort-optimize-branch-fusion <0\|1>` | `0` 关闭，`1` 开启 | Release 构建为 `1`，Debug 构建为 `0` | IRv2 指令选择：比较融进条件跳转 |
| `--woort-optimize-copy-hoisting <0\|1>` | `0` 关闭，`1` 开启 | Release 构建为 `1`，Debug 构建为 `0` | IRv2 出 SSA：条件跳转边上的搬运提前到分支之前 |
| `--woort-optimize-div-check <0\|1>` | `0` 关闭，`1` 开启 | Release 构建为 `1`，Debug 构建为 `0` | IRv2 指令选择：除数是 0 和 -1 以外的常量时省掉除法检查 |
| `--woort-optimize-identity-call <0\|1>` | `0` 关闭，`1` 开启 | Release 构建为 `1`，Debug 构建为 `0` | IRv2 [身份调用消除](./irv2.md#身份调用消除)：内置 `woostd_return_it_self` 的单实参原生调用直接留下实参 |
| `--woort-optimize-builtin-length <0\|1>` | `0` 关闭，`1` 开启 | Release 构建为 `1`，Debug 构建为 `0` | IRv2 [长度调用替换](./irv2.md#长度调用替换)：内置的 `woostd_array_len`、`woostd_map_len`、`woostd_str_char_len`、`woostd_array_empty`、`woostd_map_empty` 的单实参原生调用换成容器的长度、判空指令 |
| `--woort-optimize-super-instruction <0\|1>` | `0` 关闭，`1` 开启 | Release 构建为 `1`，Debug 构建为 `0` | LIR [超指令合并](./irv2.md#超指令合并)：结构体字段的读取并进读它的算术（`LDIDSTEX*`），常量或静态槽的加载并进读它的长度指令（`LDEX*`） |
| `--woort-gc-max-reserved-memory <MB>` | 十进制整数（MB） | `1024` | GC 最多预留的内存 |
| `--woort-halt-panic-vm <0\|1\|2\|3>` | `0`、`1`、`2` 或 `3`，否则报错并忽略该项 | `0` | VM panic 时的行为：`0` 交互式提示，`1` 只中止出错的 VM，`2` `abort()` 整个进程，`3` `raise(SIGABRT)` |

取值都必须是十进制无符号整数：缺值、不是十进制整数、超出范围，以及不认识的 `--woort-` 选项，都会向 stderr 报一条错误，然后把这一项按没有写处理——相关设置保持默认值，启动照常继续，不钳制也不中断。不以 `--woort-` 开头的参数原样留给宿主程序。

## 完整使用流程

下面展示从 IR 编译到执行的完整流程（IR 部分详见 [ir.md](./ir.md)）：

```c
#include "woort.h"
#include "woort_ir.h"
#include <stdio.h>

woort_api my_print(void) {
    /* 读取第 0 个参数（整数）：参数的栈槽索引就是它的序号 */
    woort_Int x = woort_int(0);
    printf("%lld\n", (long long)x);
    return woort_ret_void();       /* 写返回槽并返回 NORMAL */
}

int main(int argc, char** argv) {
    woort_init(argc, argv);

    /* 1. 用 IR 编译器构造 CodeEnv */
    woort_IRCompiler irc;
    _woort_IRCompiler_init(&irc);
    /* ... woort_IRCompiler_add_function / woort_IR_* 发射指令 ... */
    woort_IRConstantIndex c_print = woort_IRCompiler_add_constant(&irc);
    woort_IRConstantIndex c_val   = woort_IRCompiler_add_constant(&irc);
    /* ... */
    woort_CodeEnv* cenv;
    woort_IRCompiler_finish(&irc, &cenv);

    /* 2. 填充常量池（每个槽写一次；写屏障要求调用方处在 GC 作用域里） */
    bool locked = woort_GC_sync_marking_lock();   /* 当前线程有 VM 在运行时返回 false */
    /* libname/funcname 供二进制序列化按名重解析，可传 NULL 省略 */
    woort_CodeEnv_set_const_extern_function(cenv, c_print, my_print, NULL, NULL);
    woort_CodeEnv_set_const_int(cenv, c_val, 100);
    if (locked) woort_GC_sync_marking_unlock();

    /* 3. 创建 VM 并切换为当前线程的 active VM */
    woort_VMRuntime* vm;
    woort_VMRuntime_create(&vm);
    woort_VMRuntime_swap(vm);

    /* 4. 调用入口函数 */
    woort_VmCallStatus st = woort_bootup(WOORT_IGNORE, cenv, false);

    /* 5. 释放 CodeEnv（GC 会回收其字节码/常量内存） */
    woort_CodeEnv_drop(cenv);

    /* 6. 清理 */
    woort_VMRuntime_swap(NULL);
    woort_VMRuntime_destroy(vm);
    woort_shutdown();
    return 0;
}
```

---

## woort_CodeEnv

### 结构

`woort_CodeEnv` 是 GC 对象（以 `woort_GCUnit_t` 为首成员），定义见 `src/woort_codeenv.h`。公开 API 中它是**不透明句柄**，关键字段：

| 字段（内部） | 说明 |
|--------------|------|
| `m_code_begin` / `m_code_end` | 字节码区间 |
| `m_data_begin[]` | 常量池 + 静态存储区（柔性数组，`woort_Value`） |
| `m_const_records.m_size` / `m_data_count` | 常量数 / 总数据槽数（常量区为 `m_data_begin` 前 `m_const_records.m_size` 个槽，其余为静态存储区） |
| `m_pdb` | 程序调试数据库（源码映射、函数边界、局部变量的位置区间） |
| `m_trap_records` | 断点（trap）记录表 |
| `m_extern_constants` | 外部常量名 → 索引 注册表 |
| `m_extern_libs` | 关联的外部库句柄列表 |
| `m_const_records` | 常量池元数据（用于二进制序列化） |
| `m_mutex` | CodeEnv 自身状态的互斥锁（JIT、断点、二进制保存 / 加载在内部使用；常量池的写入不再靠它） |

### 主要函数

接口分属两个头文件：`woort.h` 提供生命周期与二进制接口（`woort_CodeEnv_drop`、二进制保存/加载），`woort_ir.h` 提供编译器侧接口（常量池填充、静态存储、`woort_CodeEnv_query_function`、源码位置查询、断点陷阱、反汇编、外部常量注册、外部库关联、JIT 与已废弃的 `woort_CodeEnv_lock/unlock`）。下表不区分头文件。

| 函数 | 说明 |
|------|------|
| `_woort_CodeEnv_create(bytecodes, count, const_count, static_count, &out)` | 从裸字节数组创建（低层 API） |
| `woort_CodeEnv_drop(env)` | 释放 CodeEnv 及其全部资源 |
| `woort_CodeEnv_lock(env)` / `unlock(env)` | **已废弃**：不再是互斥锁，转发到 `woort_GC_sync_marking_lock()` / `unlock()`（见下） |
| `woort_CodeEnv_query_function(env, f, &out_addr)` | 查询某 IR 函数的字节码入口地址 |
| `_woort_CodeEnv_find(env_addr, &out)` | 按字节码地址反查所属 CodeEnv |
| `woort_CodeEnv_set_const_*(env, cidx, val)` | 写常量池（int/real/string/extern_function/...） |
| `woort_CodeEnv_find_srcloc_by_offset(...)` | 字节码偏移 → 源码位置 |
| `woort_CodeEnv_find_function_name_by_offset(...)` | 字节码偏移 → 函数名 |
| `woort_CodeEnv_register_extern_constant(env, name, &cidx)` | 注册具名外部常量 |
| `woort_CodeEnv_save_binary / restore_binary` | 二进制序列化（见 [subsystems.md](./subsystems.md)） |

### 全局表与回收

`_woort_CodeEnv_create` 把 CodeEnv 按代码起始地址登记进全局表；`_woort_CodeEnv_find` 取起始地址不超过给定地址、并且范围包含它的那个条目。未 `drop` 的 CodeEnv 每轮回收都作为根被标记；`drop` 之后如果没有手动标记（`woort_GC_mark_droped_env_manually`），它和它的代码缓冲区都会被回收。

代码缓冲区和 CodeEnv 是两个 GC 单元，清扫释放它们的时刻不同，而释放的内存立刻可以分配给别的 CodeEnv。所以表项随代码缓冲区走：代码缓冲区被清扫时就从全局表移除这个 CodeEnv（`_codeenv_gc_destroy_code`），不等 CodeEnv 自己的析构。否则在两者之间，死 CodeEnv 的条目可能落在新 CodeEnv 的代码范围里，按地址查找会查到它。

### 常量池填充约定

常量池索引（`woort_IRConstantIndex`）必须在 `woort_IRCompiler_finish()` **之前**通过 `woort_IRCompiler_add_constant()` 预留；**之后**用 `woort_CodeEnv_set_const_*` 写入实际值，每个槽只写一次。

写入经过 GC 写屏障，而写屏障必须运行在 GC 的作用域里，这由调用方保证：当前线程有 VM 在运行，或者持有标记同步锁 `woort_GC_sync_marking_lock()`。没有作用域时，屏障可能在 GC 关掉标记之后才把值标灰，这条灰单元要到下一轮才会被弹出，收集器把它当作错误拦下（Debug 构建断言；setter 自己也在入口处断言调用方处在作用域里）。已废弃的 `woort_CodeEnv_lock()` / `unlock()` 转发到标记同步锁，旧的调用方因此仍然满足要求；新代码直接持锁：

```c
bool locked = woort_GC_sync_marking_lock();   /* 当前线程有 VM 在运行时返回 false */
woort_CodeEnv_set_const_int(cenv, cidx_int, 42);
woort_CodeEnv_set_const_real(cenv, cidx_real, 3.14);
woort_CodeEnv_set_const_buffer(cenv, cidx_str, "hello", 5);   /* 字符串经 buffer 写入 */
woort_CodeEnv_set_const_extern_function(cenv, cidx_fn, my_native_fn, NULL, NULL);
if (locked) woort_GC_sync_marking_unlock();
```

`woort_CodeEnv_set_static_value()` 的写屏障有同样的要求。JIT（`woort_CodeEnv_jit`）、断点（`woort_CodeEnv_set_trap` / `clear_trap`）和二进制的保存 / 加载由运行时在内部持 CodeEnv 自己的互斥锁，调用方不需要再持任何锁。

extern 函数/闭包的 `lib_name`/`func_name` 参数与 `_woort_CodeEnv_set_const_record()` 对应：两者都提供时，`save_binary` 直接按登记名序列化（restore 时按名从库重解析：库先在存档的外部库表里找，表里没有的按库名取），不再反查 dylib 运行时表。不需要序列化信息时传 `NULL`。

### 执行入口约定

默认入口是常量池中名为 `WOORT_DEFAULT_ENTRY`（`"@entry"`）的具名外部常量。`woort_bootup` 会加载该常量并调用（`jit` 参数为 `true` 时先做 JIT 编译）。也可以用 `woort_CodeEnv_load_const` / `woort_load_extern_const` 自行加载任意函数值后用 `woort_invoke` 调用。

---

## woort_VMRuntime

`woort_VMRuntime` 是不透明句柄（内部结构见 `src/woort_vm.h`）。

### 生命周期

| 函数 | 说明 |
|------|------|
| `woort_VMRuntime_create(&out)` | 创建 VM 实例 |
| `woort_VMRuntime_destroy(vm)` | 销毁 VM 实例 |
| `woort_VMRuntime_swap(vm)` | 把当前线程的 active VM 切换为 `vm`，返回前一个 |
| `woort_VMRuntime_current()` | 获取当前线程的 active VM |
| `woort_VMRuntime_weaken(vm)` | 把 VM 标记为弱引用（GC 不再自动当作 root） |

**多线程模型**：每个线程同一时刻只有一个 VM 处于「当前 VM」。所有依赖栈的 API（`woort_set_*`、`woort_int`、`woort_invoke` 等）都作用于 `woort_VMRuntime_current()`。切换 VM 用 `woort_VMRuntime_swap`，传 `NULL` 则脱离当前线程的 VM 作用域。

### 调用入口

```c
/* 加载默认入口 @entry 并调用（jit=false 不做 JIT 编译） */
woort_VmCallStatus woort_bootup(woort_StackValue dst, woort_CodeEnv* cenv, bool jit);

/* 调用栈上已就位的函数值 */
woort_VmCallStatus woort_invoke(woort_StackValue dst, woort_StackValue f);

/* 启动协程 / 恢复协程 */
woort_VmCallStatus woort_spawn(woort_StackValue dst, woort_StackValue f);
woort_VmCallStatus woort_resume(woort_StackValue dst);
```

* `dst`：返回值写入的栈槽，传 `WOORT_IGNORE` 丢弃。
* `f`：持有可调用值（脚本函数/JIT/原生/闭包）的栈槽。

### 调用状态（woort_VmCallStatus）

```c
typedef enum woort_VmCallStatus {
    WOORT_VM_CALL_STATUS_NORMAL,   /* 正常返回 */
    WOORT_VM_CALL_STATUS_YIELD,    /* 协程主动让出（仅 spawn/resume 可返回）*/
    WOORT_VM_CALL_STATUS_ABORTED,  /* 程序终止（panic/abort），VM 不可继续 */
    WOORT_VM_CALL_STATUS_RESYNC,   /* JIT/解释执行切换需要重新同步 */
} woort_VmCallStatus;
```

| 状态 | 说明 |
|------|------|
| `NORMAL` | 函数正常返回 |
| `YIELD` | 协程请求暂停，可稍后 `woort_resume` 继续。`invoke` 若返回 `YIELD` 会 panic |
| `ABORTED` | 程序被终止，VM 被标记为 aborted，拒绝继续执行 |
| `RESYNC` | JIT 与解释执行切换时的内部状态，外部 dispatch 需再次调度 |

---

## 栈布局

VM 栈用于存储局部变量、临时值、函数参数与调用帧信息。

```
sp      |                        | < 下一个值压入位置
        |~~~~~~~~~~~~~~~~~~~~~~~|
...     |   局部变量 / 临时值     |
        |_______________________|
sb      |_______________________| < 闭包捕获解包位置（如果是闭包）
sb + 1  |__ CALLWAY & BPOFFSET __| < 调用方式 + 调用者帧偏移
sb + 2  |____ RETURN ADDRESS ____| < * 返回值存储位置（WOORT_RETURN_SLOT）
sb + 3  |_____ ARGUMENT 0 ______| < 变长参数数量（如果是变长参数函数）
sb + 4  |_____ ARGUMENT 1 ______|
```

### 关键指针（内部，定义于 src/woort_vm.h）

| 指针 | 说明 |
|------|------|
| `m_stack` | 栈空间起始地址 |
| `m_stack_end` | 栈空间尾后位置（不可访问） |
| `m_sb` | 当前栈帧基址（Stack Base） |
| `m_sp` | 栈顶（下一个压入位置） |
| `m_ip` | 指令指针。native 函数运行期间（含经 C API 调起的 native 闭包）为该函数的地址，供调用栈追踪 |
| `m_env` | 最近一次同步的 CodeEnv（调试器等应通过调用栈查询而非依赖此字段） |

### 栈预留/释放（公开 API）

```c
bool woort_push_reserve(size_t count, woort_StackValue* out_stack);  /* 预留 count 个槽，返回基址索引 */
void woort_pop(size_t count);                                         /* 弹出并丢弃 count 个值 */
woort_Value* woort_internal_value(woort_StackValue src);             /* 直接读栈槽指针（内部 API）*/
```

---

## 原生（C）函数编写

### 函数签名

原生函数是一个**不接收 C 参数**、返回 `woort_VmCallStatus`（`woort_api`）的函数：

```c
typedef woort_api(*woort_NativeFunction)(void);
```

参数通过 VM 栈传递，用栈读取函数访问。函数指针通过 `woort_CodeEnv_set_const_extern_function` 写入常量池，或包装为闭包用 `woort_CodeEnv_set_const_extern_closure`。

### 读取参数

第 `i` 个参数位于 `SB+3+i`，它的 `woort_StackValue` 就是 `i`。原生函数内，第 0 个参数用索引 `0` 读，第 1 个用 `1`，依此类推：

```c
woort_api add(void) {
    woort_Int a = woort_int(0);       /* 第 0 个参数 */
    woort_Int b = woort_int(1);       /* 第 1 个参数 */
    return woort_ret_int(a + b);      /* 写返回槽并返回 NORMAL */
}
```

读取族函数（`woort_<type>`）：

| 函数 | 说明 |
|------|------|
| `woort_int(src)` | 读整数 |
| `woort_real(src)` / `woort_float(src)` | 读实数/单精度 |
| `woort_bool(src)` | 读布尔 |
| `woort_string(src)` | 读 UTF-8 C 字符串指针 |
| `woort_buffer(src, &len)` | 读缓冲区指针与长度 |
| `woort_pointer(src)` | 读指针（整数强转） |
| `woort_gcpointer(src)` | 读裸 GC 指针 |
| `woort_unbox_int/real/bool(src)` | 从 DynBox 拆箱读标量 |
| `woort_unbox(dst, src)` | 拆箱并返回类型标签 |
| `woort_unbox_type(src)` | 查询 DynBox 类型标签 |

### 写返回值

返回值通过写 `WOORT_RETURN_SLOT` 槽实现。便捷宏 `woort_ret_*` 会写槽并求值为 `WOORT_VM_CALL_STATUS_NORMAL`，须以 `return` 把它作为函数的返回值：

```c
return woort_ret_void();            /* 返回 void */
return woort_ret_int(42);
return woort_ret_real(3.14);
return woort_ret_bool(true);
return woort_ret_string("hello");
return woort_ret_value(some_slot);  /* 返回栈上某槽的值 */
return woort_ret_nil();
return woort_ret_box_int(42);       /* 返回装箱整数 */
```

### 非正常返回

```c
woort_api woort_ret_panic(const char* fmt, ...);   /* 触发 panic，返回 ABORTED */
woort_api woort_ret_yield(void);                    /* 协程让出（仅协程函数可用）*/
```

### 写栈槽（woort_set_*）

`woort_set_*` 族用于向任意栈槽写值（参数传递、构建容器等）：

```c
woort_set_int(dst, 42);
woort_set_real(dst, 3.14);
woort_set_string(dst, "hello");
woort_set_string_fmt(dst, "x=%d", x);
woort_set_buffer(dst, buf, len);
woort_set_value(dst, src);            /* 槽间复制 */
woort_set_dup_boxed(dst, src);        /* 深拷贝 vec/map/struct */
woort_set_nil(dst);

/* 创建容器 */
woort_set_vec(dst);                   /* 空向量 */
woort_set_map(dst);                   /* 空映射 */
woort_set_struct(dst, cap);           /* 空结构体（指定容量）*/

/* 装箱值 */
woort_set_box_int(dst, 42);
woort_set_box_real(dst, 3.14);
woort_set_box_bool(dst, true);
```

### GC 安全：GCPin

原生函数中若需要在调用其他会触发 GC 的 API 时保住某些值，使用 `woort_GCPin`：

```c
woort_GCPin* pin = woort_GCPin_create(2);
woort_GCPin_set(pin, 0, some_slot);
/* ... 执行可能触发 GC 的操作 ... */
woort_GCPin_get(dst, pin, 0);
woort_GCPin_destroy(pin);
```

详见 [gc.md](./gc.md)。

### 示例：原生打印字符串

```c
woort_api print_string(void) {
    woort_U8CString s = woort_string(0);   /* 第 0 个参数 */
    fputs(s, stdout);
    fputc('\n', stdout);
    return woort_ret_void();
}
```

### 示例：访问与修改容器

```c
woort_api vec_sum(void) {
    woort_StackValue vec = 0;              /* 第 0 个参数是向量 */
    size_t n = woort_vec_len(vec);
    woort_Int sum = 0;
    woort_StackValue tmp;
    if (!woort_push_reserve(1, &tmp))      /* 在栈顶预留 1 个临时槽 */
        return woort_ret_panic("Stack overflow.");
    for (size_t i = 0; i < n; ++i) {
        if (!woort_vec_get(tmp, vec, i))   /* 取出第 i 个（装箱值）到 tmp */
            return woort_ret_panic("index out of range");
        sum += woort_unbox_int(tmp);       /* 拆箱为整数累加 */
    }
    woort_pop(1);
    return woort_ret_int(sum);
}
```

> 容器读写、union/option/result 构造等 API 的完整列表见 [values.md](./values.md)。

---

## 异步请求机制（CheckRequest）

VM 支持异步请求处理，通过 `m_check_request_mask`（原子）协调 GC、调试器、终止等事件。请求在**检查点**（`JBCK` 回跳、native-call 返回等）被处理。主要请求位：

| 请求位 | 说明 |
|--------|------|
| `ABORT` | 程序终止（panic 后设置） |
| `STACK_OCCUPYING` | 栈正被重分配或外部读取，VM 挂起 |
| `GC_CHECK` | GC 工作线程请求 VM 自标记 |
| `GC_PROCESSING` | VM 正被代理标记 |
| `GC_LEAVE` | VM 暂时脱离 GC 作用域 |
| `DEBUG_CALLBACK` | 请求 VM 执行调试回调 |
| `YIELD` | 请求以 YIELD 结束执行 |
| `TERMINATE` | 外部请求立即终止 |
| `SHRINK_STACK` | 请求收缩栈 |
| `GC_MARK_FINISHED` | 标记阶段完成 |

相关内部函数：`_woort_VMRuntime_request_set/check/accept`、`_woort_VMRuntime_hangup/wakeup`、`_woort_VMRuntime_gc_checkpoint`。

---

## 调用栈追踪

调用栈 trace 用于查看某个 VM 当前的调用链，panic 输出、调试器 `bt`、脚本内建 `debug_trace_callstack` 都基于它（实现见 `src/woort_vm.c`）。

```c
woort_VMRuntime_TraceCallstack_Iter iter;
woort_VMRuntime_trace_begin(vm, &iter);              /* 从 vm 当前栈帧开始 */

woort_VMRuntime_TraceCallstack frame;
while (woort_VMRuntime_trace_next(&iter, &frame)) {   /* 返回 false 表示已无更外层帧 */
    /* frame 包含该层的函数名、文件、源码位置等 */
}
```

便捷函数：

```c
void woort_VMRuntime_log_trace(woort_VMRuntime_TraceCallstack* trace);        /* 只输出一帧的信息 */
void woort_VMRuntime_print_backtrace(woort_VMRuntime* vm, size_t max_depth);  /* 输出整条调用栈 */
```

* `trace_next` 每调用一次前进一层：第 0 层是 VM 当前所在帧，其后依次向外。第二个参数可传 NULL（只计数，不解析符号）。迭代器以相对 `m_stack_end` 的偏移记录位置，每前进一层都先通过 `STACK_OCCUPYING` 请求与 VM 握手（见 `src/woort_vm.h`）再读栈。
* 帧的代码地址（`m_code_addr`）：第 0 层取 `m_ip`；其余各层取调用者的恢复地址（被调帧中保存的返回地址）。解析源码位置时回退一条指令，使其落在发起调用的指令上。
* 符号解析：地址属于某个 CodeEnv 时，函数名与源码位置各查各的：查到源码映射就给出文件和起止行列（`m_has_location = true`）；没有源码位置时只报函数边界表里的函数名（例如 IRv2 的调试等级为 `FUNCTIONS`，见 [irv2.md · 调试等级](./irv2.md#调试等级)）；函数名也没有时（调试等级为 `NONE`）报 `<unknown>`。地址不属于任何 CodeEnv 时按已注册的动态库反查函数名与库名；都查不到则输出 `<unknown>`。
* `m_location_begin` / `m_location_end` 是 0 起始的 `[行, 列]`，`woort_VMRuntime_log_trace` 输出时加 1。
* `m_callstack_offset_of_base` 是该帧基址到 `m_stack_end` 的距离，`vm->m_stack_end - m_callstack_offset_of_base` 即该帧的 `sb`（调试器据此读取指定帧的局部变量）。
* `m_call_way` 是该帧的进入方式（`woort_CallWay`，定义于 `woort.h`）：`WOORT_CALL_WAY_NEAR` / `WOORT_CALL_WAY_FAR` 表示由脚本调用（同 / 不同代码环境），`WOORT_CALL_WAY_FROM_NATIVE` 表示由 native 函数或宿主进入。离栈顶不足 3 个槽的位置放不下完整的帧（VM 空闲时、宿主调起的顶层帧之外），那里的帧一律报 `WOORT_CALL_WAY_FROM_NATIVE`。
* `log_trace` 只输出一帧的信息——`函数名 (文件:行:列)`、native 帧的 `函数名 (库名)`、只有函数名时的 `函数名`，查不到的为 `<unknown>`——不带缩进、`at` 与换行，版式由调用方拼接，例如 `_woort_log("    at "); woort_VMRuntime_log_trace(&trace); _woort_log("\n");`。
* `print_backtrace` 先输出 `Backtrace:`，再逐帧输出 `    at ` 加该帧的信息；`max_depth` 是最多输出的帧数，0 表示不限，被截断时输出 `...`。

**从 native 进入的帧**：宿主经 `woort_invoke` / `woort_spawn` 调起脚本，或 native 函数回调脚本时，建立的帧调用方式为 `WOORT_CALL_WAY_FROM_NATIVE`（见[栈布局](#栈布局)），trace 会照常穿过：

* native 函数运行期间 `vm->m_ip` 是它的函数地址——无论由脚本经 `CALLNFP` / `CALL` 调用、由 JIT 调用，还是作为闭包经 C API 调起，三者一致。它再回调脚本时，新帧保存的返回地址就是这个地址，因此调用栈里会多出一帧代表该 native 函数：它注册在某个动态库（含伪库）时显示为 `函数名 (库名)`，否则为 `<unknown>`；再往外才是脚本调用者。
* 宿主直接调起的顶层帧没有更外层的帧，其返回地址为 NULL，trace 到此为止。

### 自动输出调用栈的场合

| 场合 | 输出 |
|------|------|
| panic（默认处理器，`_woort_raise_panic_v`） | panic 消息与 C 侧位置（`Location:`，即 `woort_panic` 的调用点），随后是 `Trace:`；连续相同的帧折叠为 `... (repeated N times)` |
| `_woort_GC_shutdown` 时仍有 VM 未退出 | 每秒至多一次、且仅在存活 VM 数量变化时警告，输出至多 3 个 VM 各 4 帧，其余的帧与 VM 只给数量。每个 VM 以缩进 4 格的 `VM <地址> trace:` 起头，它的帧行缩进 8 格；`... (N more frames not shown)` 与帧行对齐，`... N more VM(s) not shown` 与 VM 标题对齐 |
| GC 单元分配失败（`_woort_GCUnit_alloc_failed`） | `GC Allocate failed` 与至多 8 帧 |
| 调试器 | `bt [depth]`（默认 32 帧）、`vm` / `list vm`（每个 VM 3 帧）：每帧输出 `#层号  函数 (文件:行:列)`，层号自栈顶 0 起算，即 `frame` 命令的 frameid；`bt` 另在层号前以 `>` 标出 `frame` 命令当前选中的帧。见 [subsystems.md](./subsystems.md) |
| 脚本内建 `debug_trace_callstack(layer_count)` | 不打印；把各帧转成向量返回，每个元素为「函数名、文件名、位置」三项，位置是 `option<((起始行, 起始列), (结束行, 结束列))>`。`layer_count > 0` 时只取前 `layer_count` 层 |

---

## 注意事项

1. **初始化顺序**：先 `woort_init(argc, argv)`，最后 `woort_shutdown()`。
2. **当前 VM**：所有栈操作 API 作用于 `woort_VMRuntime_current()`。线程内切换用 `woort_VMRuntime_swap`。
3. **常量池写入**：调用方要处在 GC 作用域里（有 VM 在运行，或持有 `woort_GC_sync_marking_lock()`），且索引需在 `finish()` 前预留；每个槽只写一次。
4. **GC 对象**：字符串、向量、映射、结构体、闭包由 GC 管理，无需手动释放。
5. **原生函数返回值**：必须用 `woort_ret_*` 宏写返回槽并返回 `WOORT_VM_CALL_STATUS_NORMAL`（或 `ret_yield`/`ret_panic`）。
6. **线程安全**：每个线程同时只能有一个 VM 处于运行状态。跨线程访问 GC 对象需用 `woort_GC_sync_marking_lock`（见 [gc.md](./gc.md)）。
7. **CodeEnv 释放**：`woort_CodeEnv_drop` 释放全部资源；执行完成后即可调用（字节码在执行期间已被 VM 引用）。
