# IRv2（带类型的 SSA 中间表示）

> **状态**：IRv2 已实现。接口声明在 [`include/woort_irv2.h`](../include/woort_irv2.h)，实现在 `src/woort_irv2*.c`：`woort_IRv2_finish()` 把每个函数变换到 LIR，再由 LIR 完成寄存器分配和字节码发射。行为由七组测试覆盖：`test/test_irv2.c`（调用、循环、块参数、变参、闭包、调试模式、回收、深层递归、出 SSA）、`test/test_irv2_values.c`（容器、展开、转换、静态存储槽、前端直接用到的接口、运行时错误）、`test/test_irv2_lower.c`（lowering 的产物：sp、指令数、内层构造直接写进实参槽、单用途结果的 MOV 并进生产者、窗口槽的布局、上限、融合、调试模式、出 SSA）、`test/test_irv2_random.c`（随机程序：同一棵语法树一边经 IRv2 编译后运行，一边用 C 求值，按变量、调试模式的变量、手工维护的块参数、库函数全部内联四种方式发射，每种再按默认设置与全部可选插槽关闭各编译一遍，结果必须一致）、`test/test_irv2_inline.c`（[调用内联](#调用内联)：挡位与标注、各种形状的被调方、多层与菱形调用、守卫、递归与互递归只展开一层、[化简](#化简)、成本模型、兼容性）、`test/test_irv2_tail.c`（[尾递归消除](#尾递归消除)：开关、回边形状与解释器/JIT 执行结果）、`test/test_irv2_pass.c`（[层级框架](#层级框架)的每个插槽：关掉之后多出来的指令，以及两种设置下相同的结果）。「性能」一节的指令数由 `test_irv2_lower.c` 逐条对照字节码核对。

## 概述

[`ir.md`](./ir.md) 介绍的 IR（下称 LIR）经过寄存器分配后与字节码基本对齐。它不建模操作数栈：每个实参靠一条带栈检查的 `PUSHCHK` 压栈，实参逆序、容器元素正序等约定由调用方维护，`argc`、`count` 与实际压入的数量是否一致也没有人检查。

IRv2 是 LIR 之上的一层更高层的 IR：

* **带类型。** 每个值在创建时声明它在 VM 栈槽中的表示类型。指令按操作数的类型选择字节码指令，并断言类型匹配；整数除法的检查、比较与分支的融合、装箱都由 IRv2 完成。
* **SSA 形式。** 一个值只定义一次。函数是基本块的列表，每个块以一条终结指令结束并且可以带参数，分支为它跳向的块传递实参。
* **符号引用。** 常量按值引用，函数和静态存储槽按句柄引用。常量池由编译器管理，在 `finish` 时填好。
* **调用与构造接收实参列表。** 实参放在 VM 栈的什么位置由 lowering 决定，调用方不再接触栈。

三个目标贯穿整个接口：

| 目标 | 含义 |
|------|------|
| 含义准确 | 每个接口只有一种含义，不依赖没有写出来的协议（压栈顺序、下标的种类、`argc` 与压栈数量一致等） |
| 安全 | 误用在 Debug 构建下由 `assert` 报告；生成的代码不会写到尚未预留的栈槽上 |
| 高性能 | 构建 IR 的开销与指令数成线性；生成的指令数以不多于 LIR 为目标，调用和构造不逐个压栈 |

IRv2 不替代 LIR。`woort_IRv2_finish()` 把每个函数变换到 LIR，再交给 `woort_IRCompiler_finish()` 完成寄存器分配和字节码发射。VM 和字节码不变；LIR 的公开接口只多了四个不弹栈的构造函数（见[与 LIR 的衔接](#与-lir-的衔接)）。`finish` 里的优化是可以逐项关闭的插槽，流程与代码的分层见[层级框架](#层级框架)。

## 概念

| 概念 | 句柄 | 说明 |
|------|------|------|
| 编译器 | `woort_IRv2Compiler` | 拥有用它构建的一切：函数、常量、静态存储槽 |
| 函数 | `woort_IRv2Function` | 基本块的列表；声明参数、捕获，以及返回类型（不返回值的函数没有） |
| 基本块 | `woort_IRv2Block` | 一段直线代码，以一条终结指令结束，可以带参数 |
| 值 | `woort_IRv2Value` | 一个 SSA 值：指令的结果、常量、函数参数、捕获值、块参数或不会被读到的值 |
| 变量 | `woort_IRv2Variable` | 可变的局部变量，`finish` 时提升为 SSA |
| 静态存储槽 | `woort_IRv2Global` | CodeEnv 静态存储区里的一个槽 |
| 原生函数 | `woort_IRv2Native` | `woort_IRv2_native()` 声明的 native 函数，`call_native` 的目标 |

```text
woort_IRv2_compiler()
        │
        │  woort_IRv2_const_int() 等          常量（按值去重）
        │  woort_IRv2_global()                静态存储槽
        ▼
woort_IRv2_function(c, ..., &entry)          每个函数
        │
        │  woort_IRv2_param() / capture()     函数入口可用的值
        │  woort_IRv2_variable()              可变局部变量
        │  woort_IRv2_block()                 基本块
        │  woort_IRv2_<指令>(b, ...)          往块里追加指令
        │  woort_IRv2_br() / cond_br() / ret()  结束一个块
        ▼
woort_IRv2_set_entry(c, f)                   入口函数
        ▼
woort_IRv2_finish(c, &cenv)                  产出常量池已填好的 CodeEnv
        ▼
woort_IRv2_close(c)                          释放编译器，CodeEnv 不受影响
```

### 调用约定

* 指令函数的第一个参数是它要追加到的块。没有「当前块」之类的隐式状态，所以也不会出现忘了一致地切换块的错误。
* 产生值的指令返回这个值，只有内存不足时才返回 `NULL`。不产生值的指令返回 `bool`。调用也返回 `bool`，结果经出参交出，因为被调方可能不返回值（见[调用与闭包](#调用与闭包)）。
* 标了 `OPTIONAL` 的指针参数可以为 `NULL`。只写 `OPTIONAL` 时任何时候都可以；只有特定情况下可以的写成 `/* OPTIONAL: 条件 */`，例如数组参数上的 `/* OPTIONAL: count == 0 */`。
* 误用是程序错误，Debug 构建下由 `assert` 报告，Release 构建不检查。
* 一个编译器只在一个线程里使用。
* `woort_IRv2_type_of()` 返回一个值的类型，供不跟踪类型的封装代码使用。

## 值与类型

### 类型

`woort_IRv2Type` 描述值在 VM 栈槽里的表示，这正是选择指令所需要的信息。

| 类型 | VM 栈槽表示 | 说明 |
|------|-------------|------|
| `INT` | 64 位有符号整数 | |
| `BOOL` | 整数槽里的 0 或 1 | |
| `NIL` | 零字 | |
| `REAL` | `double` | |
| `STRING` | UTF-8 字符串 | |
| `DYN` | `woort_DynBox` | |
| `VEC` | 向量 | 元素是 `DYN` |
| `MAP` | 映射 | 键和值都是 `DYN` |
| `STRUCT` | 结构体 | 字段原样存放；tuple 和 union 也是它 |
| `CLOSURE` | 闭包 | |
| `GCHANDLE` | GC 句柄 | 只由原生函数产生 |
| `PVALUE` | 指向一个堆单元的指针 | |

每个类型都是 VM 里实际有的类型，没有表示「没有值」的类型：函数和原生函数不返回值时就没有返回类型（见[创建函数](#创建函数)）；不会被读到的值也属于其中某个类型（`woort_IRv2_never_read_value`）。

类型服务于 IR 自身的基本检查，完整的类型检查是编译器前端的事。因此 `STRUCT` 的成员没有声明的类型，由前端在索引时指定；`PVALUE` 指向的单元同理（见[静态存储与内存](#静态存储与内存)）。

运行时没有「句柄」这种值：它只是对整数的一种解释。需要它的前端自己记住哪些 `INT` 是句柄，IRv2 不提供这个类型。

`INT` 和 `BOOL` 占用同一种 64 位整数槽，`BOOL` 在其中是 0 或 1：`BOOL` 转成 `INT` 不产生指令，`INT` 转成 `BOOL` 是一次「不等于 0」的比较。`NIL` 是独立的类型，与整数无关：它不是数，也不是真假，只是约定在栈值里存零字（装箱与否都是零），只能转成 `STRING` 和 `DYN`。

IRv2 是强类型的：每个操作都要求操作数恰好是规定的类型，值换一个类型只能显式经过 `cast`，类型之间不混淆、不混用。零字是表示上的事实，只在派发到无类型的 LIR 时利用，例如 `NIL` 转成 `DYN` 不产生指令。条件必须是 `BOOL`，别的类型不能直接当真假用。

装箱只是 `INT`、`BOOL` 和 `REAL` 的一种编码：`NIL` 值本身就是装箱后的 nil，GC 引用本身就是它自己的装箱。因此 `STRING`、`VEC`、`MAP`、`STRUCT`、`GCHANDLE`、`CLOSURE`、`NIL` 转成 `DYN` 都不产生指令。

装箱按值当前的类型进行。`cast(true, INT)` 得到的是类型为 `INT` 的值：再转成 `DYN`（`woort_IRv2_cast` 或放进向量）得到的是装箱的整数 1，不是装箱的 bool；`woort_IRv2_const_box` 只接收常量本身。

`NIL`、`STRING`、`STRUCT` 和闭包的常量本身就是装箱：`woort_IRv2_const_box` 得到的是同一个常量池槽的 `DYN` 视图，不新增常量。

涉及 `DYN` 的指令（`cast`、`unbox`、`check`、`assert_type`）把 IRv2 类型映射成装箱标签，两者同名。`PVALUE` 没有装箱标签，`DYN` 里也装不下它。

### 值的种类

| 值从哪里来 | 定义点 | 可以在哪里使用 |
|------------|--------|----------------|
| 指令的结果 | 该指令所在的位置 | 定义支配使用的地方 |
| 常量（`woort_IRv2_const_*`） | 无处不在 | 任何函数的任何块 |
| 函数参数（`woort_IRv2_param`）、捕获值（`woort_IRv2_capture`） | 函数入口 | 该函数的任何块 |
| 不会被读到的值（`woort_IRv2_never_read_value`） | 无处不在 | 该函数的任何块 |
| 块参数（`woort_IRv2_block_param`） | 该块的起点 | 该块支配的块 |

**定义点支配使用点**是 SSA 的核心规则：从入口块到使用点的每一条路径都经过定义点。分支为块传递的实参，必须在前驱块的末尾可用。

值定义之后不能再写。要把同一个变量先后存成不同的值，用 `woort_IRv2Variable`，或者用带参数的块手工表达。

`woort_IRv2_never_read_value(f, type)` 给出一个指定类型的值，留给语法上要有值、实际没人读的位置：`panic` 之后结束块的返回，或者不会执行到的分支里凑类型的实参。它是这个类型自己的一个值，不挂在 `NIL` 常量上，也不是常量：用到它的指令不会被折叠。派发到 LIR 时它是零字；读到它是误用，Debug 构建也不检查。这样的值不能靠 `cast` 得到：`NIL` 转不成 `INT`、`BOOL`。不可达的块被删掉之后，块里的变量读取，以及没人读而被去掉的块参数，也改成这种值：它们不再依赖定义点，也不冒充别的类型的常量。

### 常量

常量由编译器按值去重，在 `finish` 时写入常量池，可以在任何函数里使用。

| 函数 | 得到的常量 | 常量池的填写方式 |
|------|------------|------------------|
| `woort_IRv2_const_int`、`woort_IRv2_const_bool`、`woort_IRv2_const_nil` | `INT`、`BOOL`，以及存成零字的 `NIL` | `woort_CodeEnv_set_const_int` |
| `woort_IRv2_const_real` | `REAL` | `woort_CodeEnv_set_const_real` |
| `woort_IRv2_const_string` | `STRING` | `woort_CodeEnv_set_const_buffer` |
| `woort_IRv2_const_box` | 常量的 `DYN` 装箱：标量得到装箱的常量，`NIL`、`STRING`、`STRUCT` 和闭包常量就是原件 | `woort_CodeEnv_set_const_box_*`（只对标量） |
| `woort_IRv2_const_struct` | `STRUCT`，字段是表里的常量 | `woort_CodeEnv_set_const_struct` |
| `woort_IRv2_const_closure` | 不捕获的函数的 `CLOSURE` | `woort_CodeEnv_set_const_script_closure` |
| `woort_IRv2_const_extern_closure` | 原生函数的 `CLOSURE`，`call_value` 可调 | `woort_CodeEnv_set_const_extern_closure` |
| `woort_IRv2_const_closure_at` | 别的 CodeEnv 里函数的 `CLOSURE` | `woort_CodeEnv_set_const_script_closure` |
| `woort_IRv2_native` | 原生函数，`call_native` 的目标（不是值） | `woort_CodeEnv_set_const_extern_function` |

`woort_IRv2_const_struct()` 的字段可以是表里的任何常量（包括闭包）或嵌套的结构常量。

外部目标也是常量。`woort_IRv2_native()` 与 `woort_IRv2_const_extern_closure()` 带着函数指针、库名和符号名声明一个原生函数：同一个函数带着同样的名字只占一个常量池槽，库名与符号名随常量记录下来，保存成二进制的 CodeEnv 加载时按名字重新解析它。`woort_IRv2_const_closure_at()` 按字节码地址引用别的 CodeEnv 里的函数。它们都与其余常量一样在 `finish` 里由 IRv2 填好，调用方不需要在 `finish` 之后自己写常量池。

### 变量

`woort_IRv2_variable()` 声明一个可变局部变量，`woort_IRv2_store_var()` 写，`woort_IRv2_load_var()` 读。读到的是沿执行路径最近一次写入的值：同一块里更早的写入，否则是从前驱块流进来的值。写入必须支配读取：读一个在某条路径上尚未写入的变量是错误。

变量是给树遍历式前端准备的设施：循环体会修改哪些变量，要到发射完循环体才知道，而带参数的块要求在第一次跳向它之前就把参数定下来。`finish` 把变量提升为 SSA（见[变量与出 SSA](#变量与出-ssa)），只在值真正合流的地方生成块参数。不用变量、直接用块参数手工维护 SSA 也完全可以。

### 静态存储槽

`woort_IRv2_global()` 分配一个带类型的静态存储槽，初始为 nil，`woort_IRv2_load()` 读、`woort_IRv2_store()` 写（写入带写屏障）。槽按创建顺序编号，`woort_IRv2_global_index()` 给出下标，供 `woort_CodeEnv_set_static_value()` 一类接口使用，例如 REPL 把上一轮的静态变量带到下一轮。

`INT` 类型的槽还可以当原子变量用（`woort_IRv2_a_load`、`woort_IRv2_a_store`、`woort_IRv2_cas`）和一次性初始化标志（`woort_IRv2_once`）。

## 函数与基本块

### 创建函数

```c
const woort_IRv2Type return_type = WOORT_IRv2_TYPE_INT;
woort_IRv2Block* entry;
woort_IRv2Function* f = woort_IRv2_function(c, "fib",
    param_types, param_count,       /* 参数类型 */
    variadic,                       /* 是否接收多余的实参 */
    captured_types, captured_count, /* 捕获值的类型 */
    &return_type,                   /* 返回类型；NULL 表示不返回值 */
    &entry);
```

函数创建时只有一个空块 `entry`。`woort_IRv2_param()`、`woort_IRv2_capture()` 给出的值在整个函数里可用。

返回类型经指针给出，`NULL` 表示函数不返回值：IRv2 没有 `VOID` 类型。这样的函数用 `woort_IRv2_ret(b, NULL)` 结束块，调用它的地方不给出参。

入口块不能有参数，也不能成为跳转目标。

变参函数的计数槽由 IRv2 管理：调用方只管多传 `DYN` 类型的实参，被调方用 `woort_IRv2_pack_args()` 把多余的实参收成一个 `VEC`。

`woort_IRv2_function_export()` 把函数以给定的名字登记成 CodeEnv 的 extern 常量，`finish` 之后其它代码可以用 `woort_load_extern_const()` 按名字取到它的闭包。入口函数由 `woort_IRv2_set_entry()` 以 `WOORT_DEFAULT_ENTRY` 之名登记，不需要再导出。一个函数只导出一次，名字在编译器内唯一。导出函数和入口函数都不能有捕获；需要捕获值的函数只能通过 `mk_closure` 在调用方显式建闭包。

`finish` 成功之后、`close` 之前，`woort_IRv2_function_address()` 给出函数在 CodeEnv 里的字节码地址：别的编译器要调用这个函数时，把它交给 `woort_IRv2_const_closure_at()`，REPL 就是这样引用前一次求值的函数的。

### 块与终结指令

```c
woort_IRv2Block* join = woort_IRv2_block(f, param_types, param_count, insert_before);
```

块按创建顺序排布，`insert_before` 可以把新块插到某个已有块之前。参数列表在创建时就定下来：之后每条跳向它的分支都要为每个参数传一个实参，个数和类型都要相符。

每个块以恰好一条终结指令结束：

| 指令 | 含义 |
|------|------|
| `woort_IRv2_br(b, target, args, n)` | 跳到 `target` |
| `woort_IRv2_cond_br(b, cond, t, targs, tn, e, eargs, en)` | `cond` 是 `BOOL`：为真跳到 `t`，否则跳到 `e`；两个目标各带自己的实参 |
| `woort_IRv2_ret(b, value)` | 返回；不返回值的函数 `value` 为 `NULL` |

没有 fallthrough：块不以终结指令结束就没有后继。往已经终结的块里追加指令是错误。

`panic` 不是终结指令，它所在的块照样要以一条终结指令结束。有返回值的函数在 `panic` 之后没有值可返回，用 `woort_IRv2_ret(b, woort_IRv2_never_read_value(f, type))` 结束，见[值的种类](#值的种类)。

### 可达性

`finish` 只处理从入口块可达的块。前端经常先建好合流块再发现两个分支都返回了，这种不可达的块可以不写终结指令，也不会生成代码。反过来，一个可达的块必须以终结指令结束。

### 源码位置

`woort_IRv2_push_srcloc()` / `woort_IRv2_pop_srcloc()` 维护函数的源码位置栈，之后追加到该函数任意块的指令都关联栈顶的位置，与 LIR 的 [srcloc](./ir.md#源码位置srcloc) 相同。

## 指令

所有指令都追加到第一个参数指定的块。会陷入的指令在各自的表里注明。

### 静态存储与内存

| 指令 | 含义 |
|------|------|
| `woort_IRv2_load(b, g)` | 读静态存储槽，得到该槽类型的值 |
| `woort_IRv2_store(b, g, value)` | 写静态存储槽 |
| `woort_IRv2_mk_pvalue(b, value)` | 分配一个堆单元，内容为 `value`，得到 `PVALUE` |
| `woort_IRv2_load_pvalue(b, ptr, type)` | 读 `ptr` 指向的单元，`type` 说明其中值的类型 |
| `woort_IRv2_store_pvalue(b, ptr, value)` | 覆盖 `ptr` 指向的单元（带写屏障） |

堆单元没有声明的类型，这是有意的：与结构体的成员一样，IRv2 把完整的类型检查留给前端，由前端在每次访问时指明内容的类型。运行时不检查读出的值是不是 `woort_IRv2_load_pvalue()` 得到的 `type`。

### 运算

两个操作数的类型必须相同，结果的类型也是它。

| 指令 | `INT` | `REAL` | `STRING` | 字节码 |
|------|-------|-------|----------|--------|
| `woort_IRv2_add` | ✓ | ✓ | ✓（连接） | `ADDI` / `ADDR` / `ADDS` |
| `woort_IRv2_sub` | ✓ | ✓ | | `SUBI` / `SUBR` |
| `woort_IRv2_mul` | ✓ | ✓ | | `MULI` / `MULR` |
| `woort_IRv2_div` | ✓ | ✓ | | `CHKDIVILR` + `DIVI`，`DIVR` |
| `woort_IRv2_mod` | ✓ | ✓ | | `CHKDIVILR` + `MODI`，`MODR` |
| `woort_IRv2_neg` | ✓ | ✓ | | `NEGI` / `NEGR` |

整数的 `div`、`mod` 前面有一条检查，除数是 0 和 −1 以外的常量时省略。检查在除数为 0 以及 `INT64_MIN` 除以 −1 时 panic（整数除法失败）。`REAL` 的除法不检查。整数运算不做溢出检查。

### 比较与逻辑

| 指令 | 含义 |
|------|------|
| `woort_IRv2_cmp(b, pred, lhs, rhs)` | 比较，结果是 `BOOL` |
| `woort_IRv2_and`、`woort_IRv2_or`、`woort_IRv2_not` | 逻辑运算，操作数和结果都是 `BOOL` |

两边的类型必须相同，而且只能是 `INT`、`REAL`、`STRING` 或 `BOOL`。`INT` 按有符号 64 位整数比较，`REAL` 按 `double`，`STRING` 按内容，六个谓词都适用；`BOOL` 只判等（`EQ` 和 `NE`）。其余类型不提供比较：`NIL`、`DYN`、向量、map、结构体、闭包、`GCHANDLE`、`PVALUE` 都不能做 `cmp` 的操作数。

`woort_IRv2_and`、`woort_IRv2_or` 不短路：两个操作数都是已经算出来的值。需要短路时用 `woort_IRv2_cond_br`。

### 转换与动态类型

`woort_IRv2_cast(b, value, type)` 覆盖 VM 能做的全部转换，具体对应关系见头文件里的表。几个要点：

* 转成自己的类型不产生指令。
* `BOOL` 转成 `INT` 不产生指令；`INT` 转成 `BOOL` 是「不等于 0」。
* `NIL` 只能转成 `STRING` 和 `DYN`：nil 不是数，也不是真假。需要一个不会被读到的值时用 `woort_IRv2_never_read_value`，不要靠转换 `nil` 得到。
* 从 `DYN` 转到 `NIL`、`VEC`、`MAP`、`STRUCT`、`GCHANDLE`、`CLOSURE` 是拆箱，内容不是恰好那个类型时 panic（bad cast）。
* 装着 nil 的 `DYN` 转不成 `INT`、`BOOL`、`REAL`：bad cast。它唯一能转成的别的类型是 `STRING`（得到 `"nil"`）。

| 指令 | 含义 | 字节码 | 运行时错误 |
|------|------|--------|------------|
| `woort_IRv2_cast(b, value, type)` | 转换，允许强制 | 见头文件的表 | bad cast |
| `woort_IRv2_unbox(b, value, type)` | 取出 `DYN` 的内容，要求恰好是 `type`，不做任何转换 | `UNBOXDYN` | bad type |
| `woort_IRv2_check(b, value, type)` | `DYN` 的内容是否恰好是 `type`，结果是 `BOOL` | `CHECKDYN` | |
| `woort_IRv2_assert_type(b, value, type)` | 断言 `DYN` 的内容类型 | `ASSERTDYN` | bad type |

后三个接口的 `type` 是 `DYN` 里装得下的类型：不能是 `DYN`，也不能是没有装箱标签的 `PVALUE`。

### 索引

| 指令 | 容器 | 下标 | 结果 |
|------|------|------|------|
| `woort_IRv2_index_vec(b, vec, i, value_type)` | `VEC` | `INT` 值 | 类型为 `value_type` 的元素 |
| `woort_IRv2_index_map(b, map, key, value_type)` | `MAP` | `PVALUE` 以外任意类型的键 | 键对应的值，类型为 `value_type` |
| `woort_IRv2_index_string(b, string, i)` | `STRING` | `INT` 值 | 该位置的码点（`INT`） |
| `woort_IRv2_index_struct(b, s, field, type)` | `STRUCT` | `uint32_t` 立即数，`0..INT24_MAX` | 原样读取字段；`type` 由调用方指定 |

`value_type` 由前端保证，不是转换目标，不能是 `PVALUE`。`INT`、`REAL`、`BOOL` 自动拆箱；其他类型直接复制存储位。`NIL`、字符串和容器等 GC 引用的装箱前后表示相同，结果仍是指定类型。

**索引不会在运行时检查类型，也不会做类型转换。** 解码的指令（`LDIDVEC`、`LDIDDICT{I,R,B}`）只在前端确定元素类型是 `INT`、`REAL` 或 `BOOL` 时才选用；不能静态确定元素类型时 `value_type` 传 `DYN`，由带 `X` 的变体读出原始装箱值，需要验证其类型时再显式使用 `woort_IRv2_unbox` 等动态类型接口。保证不成立时不会报错：元素按自己的标签解码后被当成声明的类型使用，装着 nil 的元素读成 `INT` 得到 0，而 `cast` 把装着 nil 的 `DYN` 转成 `INT` 是 bad cast。

写入与读取对称，按容器分开：

| 指令 | 容器 | 下标 | 写入的值 |
|------|------|------|----------|
| `woort_IRv2_set_vec(b, vec, i, v)` | `VEC` | `INT` 值 | `INT`、`BOOL` 和 `REAL` 被装箱，其它类型按其装箱写入 |
| `woort_IRv2_set_map(b, map, key, v)` | `MAP` | 键 | 同上；**键必须已存在** |
| `woort_IRv2_set_or_insert_map(b, map, key, v)` | `MAP` | 键 | 同上；**键不存在则插入** |
| `woort_IRv2_set_struct(b, s, field, v)` | `STRUCT` | `uint32_t` 立即数，`0..INT24_MAX` | 原样写入 |

map 的两种写法是两个接口，值本身不区分：`set_map` 对应 `STIDDICT*`，`set_or_insert_map` 对应 `STIDMAP*`。`PVALUE` 不能放进向量或 map，也不能当作 map 的键。

下标越界、键不存在时 panic（index out of range）。结构体字段的下标不检查。

### 容器

| 指令 | 结果 |
|------|------|
| `woort_IRv2_mk_vec(b, elements, count)` | `VEC`，第 `i` 个元素是 `elements[i]` |
| `woort_IRv2_mk_map(b, items, count)` | `MAP`；`items` 依次是 k0、v0、k1、v1……，`count` 是 `items` 的项数；重复的键以后面的为准 |
| `woort_IRv2_mk_struct(b, fields, count)` | `STRUCT`，字段原样存放 |
| `woort_IRv2_mk_union(b, payload, tag)` | 两个字段的 `STRUCT`：字段 0 是 `tag`，字段 1 是 `payload` |

`mk_vec` 和 `mk_map` 的值按向量的规则装箱。元素列表里可以放展开值。

### 调用与闭包

| 指令 | 被调方 | 检查 |
|------|--------|------|
| `woort_IRv2_call(b, callee, args, n, out_result)` | 本编译器里的函数 | 实参的个数和类型 |
| `woort_IRv2_call_value(b, callee, result_type, args, n, out_result)` | 一个 `CLOSURE` 值 | 无（签名未知，返回类型由调用方声明） |
| `woort_IRv2_call_native(b, callee, args, n, out_result)` | `woort_IRv2_native()` 声明的原生函数 | 无 |
| `woort_IRv2_mk_closure(b, function, captures, n)` | — | 捕获的个数和类型 |
| `woort_IRv2_pack_args(b)` | — | 只能用在变参函数里 |

`call` 的 `args[i]` 是第 `i` 个参数的实参。被调方是变参函数时可以多传，多出的实参必须是 `DYN`。

三个调用都返回 `bool`，结果经出参交出：`out_result` 接收返回值，类型是被调方的返回类型。被调方不返回值时没有结果可交，`out_result` 传 `NULL`；给出与否必须与被调方一致。`call_value` 的签名未知，返回类型由调用方声明：`result_type` 指向这个类型，它与 `out_result` 要么同时给出，要么同时为 `NULL`。

调用方不接触操作数栈：压栈、取结果、恢复栈指针都在 lowering 里完成。

`mk_closure` 的 `captures[i]` 就是 `function` 里面 `capture(i)` 读到的值，按值复制进闭包。

`call` 的调用点可以被内联：`finish` 把被调方的函数体拼进调用方，见[调用内联](#调用内联)。`woort_IRv2_function_set_inline()` 标注一个函数要不要内联，运行时选项 `--woort-optimize-inline-call <0|1|2>` 决定默认策略。

### 展开

展开值代表若干个实参或元素，只能出现在 `call`、`call_value`、`call_native`、`mk_vec`、`mk_map`、`mk_struct`、`mk_closure` 的列表里。

| 指令 | 展开的值 |
|------|----------|
| `woort_IRv2_spread(b, vector, count, boxed)` | 向量的前 `count` 个元素；`boxed` 决定传内容还是传 `DYN` 装箱 |
| `woort_IRv2_spread_rest(b, vector, fixed_count, boxed)` | 向量的全部元素，个数到运行时才知道；`boxed` 为真时全部保留 `DYN` 装箱，为假时前 `fixed_count` 个拆箱、其余保留装箱 |
| `woort_IRv2_spread_struct(b, structure, field_modes, count)` | 结构体的前 `count` 个字段，按 `const woort_IRv2SpreadFieldMode*` 指定的方式逐个展开 |
| `woort_IRv2_spread_count(b, spread)` | `spread_rest` 的元素个数，`INT` |

结构体字段的模式为 `WOORT_IRv2_SPREAD_FIELD_COPY`（原样复制，包括已装箱的值和 GC 引用）、`WOORT_IRv2_SPREAD_FIELD_BOX_INT`（装箱 `INT`）、`WOORT_IRv2_SPREAD_FIELD_BOX_REAL`（装箱 `REAL`）或 `WOORT_IRv2_SPREAD_FIELD_BOX_BOOL`（装箱 `BOOL`）。向量与 map 需要装箱的元素；结构体展开不会因为目标是向量、map 或变参位置而自动装箱。

调用方负责让展开出的值的表示与使用位置匹配。向量拆箱按存储的标签进行，不会根据目标位置检查类型或转换。非展开的实参和捕获仍按展开后的位置检查类型（在有签名的地方），包括静态展开之后的普通值。

运行期展开（`spread_rest`）必须是参数列表的最后一项，并且列表里只能有一个运行期展开；它不能用在元素列表里，因为容器的元素个数必须是静态的。直接调用变参函数时，静态实参与 `fixed_count` 合计必须覆盖所有具名参数；如果由 `boxed = true` 的展开提供具名参数，这些参数必须接收 `DYN`。

向量长度不足 `spread` 的 `count` 或 `spread_rest` 的 `fixed_count` 时，展开会 panic（index out of range）；`spread_rest` 的最小长度要求与 `boxed` 无关。

### 原子操作与一次性初始化

| 指令 | 含义 |
|------|------|
| `woort_IRv2_a_load(b, g)` | acquire 读 |
| `woort_IRv2_a_store(b, g, value)` | release 写 |
| `woort_IRv2_cas(b, g, expected, desired)` | 槽的值等于 `expected` 时换成 `desired`；结果是操作之前槽里的值，所以成功时就是 `expected` |
| `woort_IRv2_once(b, flag, target)` | 一次性初始化，语义与 [`woort_IR_jifinited`](./ir.md#原子操作与一次性初始化) 相同 |

`once` 不是终结指令，但它会转移控制：`flag` 为 2 时跳到 `target`，只有抢到初始化的那个线程才会继续执行 `b` 里后面的指令。

### 陷阱

| 指令 | 含义 |
|------|------|
| `woort_IRv2_panic(b, message)` | 带着消息终止程序；块之后仍要有一条终结指令 |
| `woort_IRv2_debug_trap(b)` | 断点：有调试器时停在这里，没有时什么都不做 |
| `woort_IRv2_nop(b)` | 什么都不做 |

## 调用与容器的 lowering：操作数窗口

VM 的调用约定要求实参位于 `sp + 1` 起的位置，`MK*` 也从栈顶读元素。LIR 的做法是逐个 `PUSHCHK`；IRv2 把实参写进一块**在函数入口就预留好的区域**。

### 栈的布局

```text
高地址
  SB + 3 ...        参数
  SB + 2            返回地址 / 返回值
  SB + 1            调用方式与调用者的 SB 偏移
  SB + 0 ...        捕获值
  SB - k ...        函数帧：寄存器（LIR 分配）
  ...               操作数窗口，W 个槽（槽 0 最靠近 sp）
sp ──────────────   函数体内 sp 停在这里（压栈路径的序列里暂时更低）
低地址              被调函数的帧从这里往下生长
```

窗口的大小 W 是函数里所有调用和构造中**最大的静态操作数个数**（带运行期展开的不算，见后）。函数入口的 `PUSHRCHK` 把寄存器帧和窗口一并预留，所以窗口是入口检查覆盖的，函数体内不需要再检查。

捕获值、寄存器和窗口合计不超过逻辑槽 −125，并且参数少于 126 个时，窗口紧接在寄存器之下，入口预留就是「寄存器 + W」。否则（帧很深、捕获很多，或者参数很多）窗口从逻辑槽 −129 起布置：三个临时槽 −126/−127/−128 和发射层为越过边界的槽留出的 3 格填充都在窗口之上，入口预留因此多 3 格。两种情况下读序 0 的槽都紧挨着 `sp`。

### 值到窗口槽的对应

消费者从 `sp + 1` 起依次读各个值，也就是窗口槽 0、1、2……。VM 的读取顺序决定了每个值落在哪个槽：

| 消费者 | 值 | 窗口槽 |
|--------|----|--------|
| 调用 | 第 `i` 个实参 | `i` |
| `mk_vec`、`mk_struct`、`mk_closure` | 第 `i` 个元素 / 字段 / 捕获 | `count − 1 − i` |
| `mk_map` | 第 `i` 对的值 | `2i` |
| | 第 `i` 对的键 | `2i + 1` |

### 静态实参的写法

放得进窗口、也没有运行期展开的消费者按下表把每个值写进它的窗口槽，然后执行 `CALL*` 加 `RESULTNP`（结果有人用时），或者 `MK*NP`。两种消费指令都不弹栈，`sp` 不动。

| 值的来源 | 写入方式 |
|----------|----------|
| 常量 | `LOAD`（放不进 8 位偏移时用 `LOADEX`）；`mk_vec` / `mk_map` 的 `INT`、`BOOL` 和 `REAL` 常量先按值补一个装箱后的常量，再 `LOAD` 它 |
| 全局读，且只在这里使用 | `LOAD` |
| 纯粹、不会陷入的指令的结果，且只在这里使用 | 那条指令直接以窗口槽为目标，不再经过寄存器；要装箱的元素接着在原地 `BOXDYN` |
| 嵌套调用的结果，且只在这里使用 | 内层调用的 `RESULTNP` 直接以窗口槽为目标 |
| 寄存器里的 `INT`、`BOOL` 或 `REAL` 值，作为向量或 map 的元素 | `BOXDYN` 直接以窗口槽为目标 |
| 会陷入的指令的结果，或者不重新发射的内层调用的结果，且只在这里使用 | 指令留在原处，直接以窗口槽为目标（LIR 把只被一条 `MOV` 消费的结果并进生产者，见 [ir.md · `finish()` 内部处理流程](./ir.md#finish-内部处理流程)）；它和写槽的 `MOV` 之间隔着调用这类指令时仍走 `MOV` |
| 其它 | `MOV` |

「下沉」要满足的条件是：结果没有别的用途；定义与使用在同一个块里；定义之后到使用之间没有屏障（例如写内存、调用、可能陷入的指令或 acquire 读）。普通的静态存储槽读取 `load` 和嵌套的调用受最后一条约束，纯粹又不会陷入的指令（如加减乘和比较）不受。`a_load` 自身不下沉，也阻止它之前的读取或调用下沉越过它。会陷入的指令（除法、拆箱、越界检查的索引读取）不下沉，免得改变副作用的先后；它们的结果只被一次写进窗口槽时，LIR 让指令本身直接以那个槽为目标，位置和副作用的先后都不变。定义在别的块里的值、块参数、多次使用的值，都走 `MOV`。

槽是从读序靠后的往读序靠前的写的。内层调用会复用同一批窗口槽，所以外层的其它实参在内层调用返回之后才写；只有直接写进槽的内层结果例外。内层的构造同理：`MK*NP` 读完元素才写目的槽（见 [opcodes.md · 容器创建](./opcodes.md#9-容器创建)），目的槽可以是构造自己用过的元素槽。例如 `f([1, 2], [3, 4])`：`[3, 4]` 在读序 1，直接构造在这个槽上；`[1, 2]` 的读序是 0，轮到它时读序 1 已经写好，而它的元素要占读序 0 和 1，所以先构造进寄存器，再 `MOV` 到读序 0。结果另作他用的嵌套调用或构造先留在寄存器里，轮到外层时再 `MOV`。

### 带展开的消费者

静态展开（`spread`、`spread_struct`）的个数是已知的，展开出来的每个值各占一个窗口槽，直接读进槽里，之后与没有展开的消费者完全一样（放不进窗口的走压栈路径，见下一节）：

| 展开出来的值 | 读进窗口槽的指令 |
|--------------|------------------|
| `spread`，传内容 | `LDIDVEC` |
| `spread`，传装箱 | `LDIDVECX` |
| `spread_struct` 的字段 | `COPY` 用 `LDIDSTRUCT`；`BOX_INT`、`BOX_REAL`、`BOX_BOOL` 分别用 `LDIDSTBOXI`、`LDIDSTBOXR`、`LDIDSTBOXB` |

运行期展开（`spread_rest`）的个数到运行时才知道，只能走压栈路径（见[窗口的上限与压栈路径](#窗口的上限与压栈路径)），所以它只能出现在实参列表里：

1. `boxed` 为假时用 `UNPACKVECALL`，拆箱前 `fixed_count` 个元素；为真时用 `UNPACKVECXALL`，全部元素保留装箱。两条指令都检查最小长度和栈空间，压入向量的全部元素，并写出元素个数。
2. 展开值之前的静态实参逆序 `PUSHCHK`。
3. 计数槽：没有静态实参时就是解包指令写出的元素个数，否则是一条 `ADDI` 把静态个数加上去；然后 `PUSHCHK`。
4. 调用指令（`argc` 是静态个数加 1）。
5. `POPRS` 弹出展开的元素，`sp` 回到窗口底；静态压入的实参由调用指令自己弹掉。

`spread_count` 读到的就是第 1 步写出的元素个数。实参里没有运行期展开时，计数槽是 lowering 加上的一个常量实参，值是静态实参的总数。

### 窗口的上限与压栈路径

入口预留的窗口最多 32 个槽，避免一个很少执行的大调用让函数的每一帧都多占栈。放不进窗口的消费者——值超过 32 个，或者带运行期展开——改走**压栈路径**，也就是 LIR 自己的做法：

1. 值按读序从靠后的到靠前的压栈，每个值一条带栈检查的 `PUSHSCHK`（常量是 `PUSHCCHK`）；要装箱的元素先 `BOXDYN` 进一个临时寄存器。这条路径上的值不下沉。
2. 构造用会弹栈的 `MK*`（值超过 255 个时是带扩展字的 `MK*EXT`）；调用指令带着实参个数，由 `RESULT` 弹出实参，结果没人用时是一条 `POPR`。

消费指令自己把 `sp` 弹回窗口底，前后不需要预留和收回，之后的 `sp` 仍然停在入口预留之下。

## 指令选择

| IRv2 | 选择规则 |
|------|----------|
| `add`、`sub`、`mul`、`div`、`mod`、`neg`、`cmp` | 由操作数类型选 `INT`、`REAL` 或 `STRING` 的指令 |
| `div`、`mod`（`INT`） | 除数是 0 和 −1 以外的常量时不发 `CHKDIVILR` |
| `cond_br` 的条件是一个没有其它用途的 `cmp`，操作数是 `INT`，并且不是两个目标块的参数 | 融合成 `JFWDLT`、`JFWDEL` 一类的比较跳转（`JFDCMP` / `JBCKCMP` 指令组），不再生成布尔值 |
| `cond_br` 的条件是一个没有其它用途的 `cast`（`INT` 转 `BOOL`），操作数不是目标块的参数 | 融进条件跳转：跳转直接看操作数的寄存器，非零为真（`JFWDNZ`、`JFWDZ` 一类，`JFWDCND` / `JBCKCND` 指令组），不发 `NEI`；循环旋转也把这种 `cast` 当作可以重算的指令 |
| `index_vec` | 需要拆箱时用 `LDIDVEC`，否则用 `LDIDVECX` 原样读取 |
| `index_map` | 由键的表示选择 `LDIDDICT{I,R,B,X}`；不需要拆箱时再加结果后缀 `X` |
| `index_string`、`index_struct` | 分别用 `LDIDSTRING` 和 `LDIDSTRUCT`；结构体字段号超过 255 时用 `LDIDSTRUCTEXT` |
| `set_vec`、`set_map`、`set_or_insert_map`、`set_struct` | 由容器类型、下标类型和值类型选出 `STID*`；结构体字段号超过 1023 时用 `STIDSTRUCTEXT` |
| `cast` 到 `DYN`，来源是同一块里只在这里使用的结构体字段读取，字段号不超过 255，且中间没有屏障、结构体不直接取自调试变量的寄存器 | 融合成 `LDIDSTBOX{I,R,B}`：在 `cast` 的位置读取并装箱，不再下沉到后续消费者；宽字段单独读取和装箱 |
| `mk_vec`、`mk_map` 的 `INT`、`BOOL` 和 `REAL` 元素 | `BOXDYN` 直接以窗口槽为目标 |
| 布局 | `cond_br` 的某个目标正好是下一个块时那一边直接落下，只发一条条件跳转（是真边落下时条件取反）；`br` 到下一个块时不发指令 |

其余的编码选择（compound 形式、操作数宽度、跳转方向与溢出展开、常量加载的位置）仍由 LIR 完成。

表里的除法检查省略、比较（与 `INT` 转 `BOOL` 的 `cast`）融进条件跳转、字段读取装箱融合各是一个插槽（`div-check`、`branch-fusion`、`load-box-fusion`）。关掉时检查照发，比较单独算出布尔值再由条件跳转去看，字段读取与装箱是两条指令。

## 变量与出 SSA

### 提升

`finish` 对每个函数做一次：

1. 标记从入口可达的块，其余块丢弃。
2. 为每个块算出「各个变量在块入口的值」：块里第一次读之前有写，就用那个写；只有一个前驱，就取该变量在前驱块末尾的值；有多个前驱，就给这个块加一个参数，再从各个前驱求值。
3. 参数是按需生成的：只有变量在某个合流点之后被读到，才会在那里出现参数。循环回边带来的循环依赖，靠「先登记参数、再递归求前驱的值」解决。

读到一个在任何前驱里都没有写过的变量，是错误。

### 出 SSA

每个 SSA 值对应一个 LIR 的虚拟寄存器，之后交给 LIR 的线性扫描分配栈槽，不再活跃的值会共用槽位。

变量提升之后、发射之前，`finish` 对块参数依次做四件事（调试模式下都不做；第 1、3、4 件是插槽 `param-pruning`、`param-coalescing`、`direct-write`，第 2 件是它们与搬运的依据）：

1. **去掉平凡的块参数。** 一个提升出来的参数在各条入边上的实参（不算参数自己沿回边传给自己的那种）是同一个值时，读它的地方改读那个值，参数连同各条边上的搬运一起去掉。变量经过合流点时在哪条路上都没被改写，生成的就是这种参数。参数可能链在一起（外层循环头的参数以内层循环头的参数为实参），所以迭代到不再变化。没人读的参数也去掉。
2. **算块参数的活性。** 每个块记两份：块里直接读到的参数（指令、终结指令、各条出边上的实参），以及块末还活着的参数（后继块要读，或者后继块末还活着、并且进后继块的那条边不改写它）。进一个块的每条边都会改写这个块的全部参数，所以后者按 `live_out[b] = ⋃ ((uses[t] | live_out[t]) & ~own[t])` 迭代到不再变化，`own[t]` 是块 `t` 自己的参数。
3. **让同一个变量的块参数共用寄存器。** 两个块参数不在任何一个块里同时活着时共用一个寄存器：一个参数是另一个参数在入边上的实参（变量在这条路上没有被改写）时，这条边上的 `MOV` 就省掉了；循环体的参数与循环出口的参数带着同一个新值时，新值直接写进这个寄存器，两条边上都不用搬。同一个变量的两个版本是可以同时活着的——合流点之前读出来的值留到合流点之后再用——那时它们各要各的寄存器。共用按类合并，合并之前任何一对成员都不干扰；合并之后活性按寄存器重算。
4. **定下哪些定义直接写进目标参数的寄存器**（下表第二行）。

块参数在各条前驱边上取值：

| 边上的值 | 处理 |
|----------|------|
| 常量 | 在前驱块里直接加载到参数的寄存器 |
| 一串相接的块里一条指令的结果，结果的用途都在这串块和链尾的边上，并且参数的寄存器从那条指令之后到跳转都不再被读 | 那条指令直接以参数的寄存器为目标，不产生搬运 |
| 其它 | 一条 `MOV` |

第二行里「一串相接的块」（下称链）指以发跳转的块结尾的一串块：从它往前，每一块只有一个前驱，并且都排布在后面那块之前；中间的块只有一条出边，链首可以有多条出边。`for` 的循环体与 `i++` 的尾块是两块的链，`while` 的循环体自己就是链；`for (;;) { …; if (c) break; }` 的循环体带着条件、是多条出边的链首，它的回边隔着 continue 的合流块与尾块两个空块才发出，`++i`、`--j` 的新值照样直接写进循环体参数的寄存器。结果可以还有别的用途，只要都在这条链上和链尾的边上：那之后它的寄存器被进目标块的边改写。链首的其它出边上不能有写这个寄存器的搬运（它们可能被提前到分支之前）。

「参数的寄存器不再被读」说的是旧值：被参数所在块支配的块通过这个寄存器读它，所以定义之后不能再有人读旧值。算在内的有：定义所在块里定义之后的指令；定义之前、但可能下沉或融合到写点之后才发射的指令；块尾的终结指令与各条出边上的实参；以及定义所在块的块末还活着（链上后面的块要读，或者出了链还有人读）。共用寄存器的块参数算在一起。定义自己的读取不算（指令读完操作数才写结果槽），只有 `cas` 例外：它先写目的地（`expected` 的寄存器）再读 `desired`，`desired` 就在这个寄存器里时（`x = cas(g, e, x)`，结果是 `x` 沿回边的新值）不直接写，回边上搬一次；`old = cas(g, old, new)` 的 `expected` 在这个寄存器里，照旧直接写。一个寄存器在一条链上只直接写一次；多条出边的链首被它的每条出边各算一条链，所以一个块里也只直接写一次：`x0 = a % m; x2 = b % m; if (c) { x2 = x0 } else { … x2 = x2 % m … }` 里，`a % m` 沿着真边那条链成为合流点的 `x2`，`b % m` 沿着假边那条链成为循环体的 `x2`，两者都要直接写进 `x2` 的寄存器时只能留一个。

块内按依赖关系逆序估计每条指令最晚可能的发射位置。已经下沉到内层构造或调用的定义会跟着它继续下沉，不能只看第一跳消费者；死代码删除也可能让一个值变成单用途。只要旧值的读可能越过写点，就把搬运留在边上。

循环增量 `i = i + 1`、`x = -x` 之后接着用 `x` 做除法、尾块里的 `++i`，新值都直接写进循环头参数的寄存器，整个循环没有 `MOV`。`j = i + 1; s += i * 10 + j; i = j` 不行：`j` 定义之后旧值 `i` 还要读，`j` 先算进自己的寄存器，回边上再 `MOV`。

搬运放在哪里：

* `br`：搬运在前驱块末尾、跳转之前。目标正好是下一个块时不发跳转。
* `cond_br`：搬运留在分支之后各自的边上。插槽 `copy-hoisting` 把能提前的搬到分支之前，要同时满足两条：
  * **对另一条边安全。** 提前的搬运两条路都会执行。另一条边的目标若自己接管这个寄存器（有共用它的参数），它在这条边上的实参要么就是现在写进去的值，要么它的搬运到分支之后真的会发（实参不在寄存器里，也没有因前驱提前搬过而省掉）；那条边上别的搬运不能读这个寄存器里的另一个值；目标不接管时它的后面不能再读它。共用寄存器的块参数里可能有别的块（比如循环头）的参数，它的读者不被任何一个目标支配，所以这要看活性：`old = v; v = v + 1; if (d) goto J; s += old * 10` 里，`J` 的 `v` 与循环头的 `v` 共用寄存器，`J 的 v := v + 1` 就不能提前。
  * **另一条边不是回边。** 回边的目标支配本块时本块是循环尾：出循环那条边的搬运提前了就每轮迭代都执行一遍，而回边的那组反而应该提前——出循环那条路上与它相同的搬运就不用再发。

  * 两条边都能提前：搬完再发一条条件跳转。两组先后执行，后面一组里与前面一组写同一个寄存器、取同一个来源的不再发；后面一组的来源不能是前面一组的目的地，它写的寄存器若是前面那组的目标自己接管的、两个块期待的值还得一样，不满足时后面那组不提前。
  * 只有一条边能提前：另一条边的搬运放在分支之后，其中与提前的那组写同一个寄存器、取同一个来源的是多余的，不再发。
  * 都不能提前：这条边拆出一个只含搬运和跳转的块，条件跳转直接跳进它（插槽关着时每条带搬运的边都是这样）。
* 紧跟着的块只从这条分支进来、没有参数、出边也都在块末时，提前的搬运在它里面已经做过；本块有定义直接写进同一个参数寄存器时，那条提前的搬运就不再有效，其余的在出边上不再发同样的搬运。fannkuch 里 `if (flips > maxflips) maxflips = flips; break;` 的两个出口都去同一个合流点，`sum = sum + sign * flips` 带过去只搬一次。
* `once`：目标块的参数在跳向它的那条路上搬好。目标不支配本块、落下来的那条路也不读这些寄存器时，搬运放在 `JIFINITED` 之前；否则（目标支配本块，比如 once 在目标引领的循环里；或者本块里还要读这些寄存器）搬运放进单开的块，条件跳转直接跳进它。
* 被提前的搬运会改写比较的操作数时，比较不再融合，先算进寄存器；会改写条件的寄存器时，先把条件存进一个临时寄存器。
* 一条边上的多个搬运是并行语义：先打断环（需要时把一个值存进临时寄存器），再按依赖的顺序写。

剩下的代价：合流点上同一个变量的两个版本同时活着时各要各的寄存器，边上多一条 `MOV`（上面 `i = j` 的例子）；回边上两个变量互换时要把一个值存进临时寄存器。结果没有人读的指令整条去掉（插槽 `dead-code`），比如只写进变量、再没有别处读的 `x = a + b`：SSA 模式下写变量本来就不发代码，运算是这个插槽删的，关掉它时运算留着。

### 循环旋转

变量提升之前，`finish` 把条件在循环头的循环转成条件在循环尾。循环头 H 只含条件的计算（运算、比较、`INT` 转 `BOOL` 的 `cast` 这些可以重算的指令），并且这些指令的结果与 H 声明的参数只在 H 里用（后面的指令、条件、出边上的实参）时，每条以 `br` 回到 H 的回边 L → H（L 被 H 支配）改成 L 直接回到条件跳转的两边：

```
entry → H: c = f(…); cond_br(c, A, B)        entry → H: c = f(…); cond_br(c, A, B)
…                                             …
L: br H                                       L: c' = f'(…); cond_br(c', A, B)
```

H 里的指令在 L 末尾再算一遍，比较融进回边的跳转。每轮迭代少一条无条件的回边跳转：`for` / `while` 循环（条件在循环头）由此与手写 LIR 的循环（条件在底部）每轮指令数相同。在 H 里创建的变量读取，在 L 里换成读 L 末尾的变量；读自己声明的参数，换成回边上的实参——那正是下一轮进 H 时的值。H 用的变量读取若是在循环之前的块里创建的（比如循环前读出一次的 limit），照用那一次读取的结果：读取位置在循环之前，不是每轮重读。循环体只有一个块时回边接到它自己上；`continue` 那样的其它回边各自判断，不旋转的仍先经过 H 的检查。

回边不再经过 H，所以 H 的指令结果、H 声明的参数、在 H 里创建的变量读取不能在 H 之外用（H 的指令、条件、出边上的实参之外的地方），否则读到的是进循环那一轮的值；这样的回边不旋转。循环头里有读内存、调用这类不能重算的指令时也不旋转（fannkuch 的翻转循环头里有一段向量读取，就没有转）。

旋转是插槽 `loop-rotation`。关掉时回边仍然先跳回循环头，每轮迭代多一条无条件的跳转。

### 尾递归消除

`--woort-optimize-tail-recursion <0|1>` 控制这项优化（Debug 默认 `0`，Release 默认 `1`），与内联挡位和函数的内联标注独立。`finish` 在内联与化简之后、lowering 之前处理可达块：如果最后一条指令是直接调用本函数，终结指令原样返回该调用的结果（不返回值的函数则是 `ret(NULL)`），就把调用和返回换成一条回边。调用之后还有指令，或经另一个块转发结果而未被化简成上述形状时，不做转换。

原入口块变成循环头，函数参数变成循环头的块参数。新入口把 ABI 参数传入循环头；每条回边把已经算好的实参传给同一个循环头。出 SSA 负责并行搬运，因此 `return self(b, a)` 不会覆盖尚未读取的旧参数。原入口的计算和局部变量初始化随每轮迭代照常执行，普通返回和副作用也不变。

变参、捕获、展开实参、闭包调用以及仍指向其他函数的调用不转换。内联后若出现符合条件的直接自调用，仍可转换，但不会专门合并互递归函数，也不做通用尾调用优化。调试变量模式始终保留调用帧。解释器和 JIT 共用变换后的字节码：回跳仍有 GC/中断检查点，转换掉的调用不再增长调用栈，也不再出现在回溯中。需要保留这些帧时，把开关设为 `0`。

`test_irv2_tail.c` 交叉测试三档内联与尾递归开关，在解释器和 JIT 下核对结果，并在链接 JIT 前检查回跳、剩余调用的数量和目标。用例区分了内联新暴露的直接自调用、外层调用方留下的跨函数调用，以及经共享返回块转发而未被化简的调用。

### 调试模式

`woort_IRv2_set_debug_variables(c, true)` 之后，每个变量在整个生命周期里占用一个帧槽，读写直接访问该槽，不为变量生成块参数，效果与 LIR 的虚拟寄存器相同。代价是放弃对变量的上述优化，换来调试器可以按名字显示变量。写变量的语句直接算进变量的槽（`acc += i` 是一条 `CADDI [acc] += [i]`）：LIR 会把只被一条 `MOV` 消费的结果并进生产者，不再先算进临时槽再搬回去。

这种模式下不内联、不消除尾递归，调用栈与写出来的一样；削减块参数、共用寄存器、直接写入针对的是为变量生成的块参数，也都不运行。化简与循环旋转照常，它们不改变量独占的槽。

读取的值仍是读取点的值（`load_var` 的约定）。读取在使用它的指令里才访问槽，所以从读取点到某个用途之间槽会被改写时，`finish` 在读取点先把槽里的值读进一个临时寄存器，那个用途读这个寄存器。这样的用途有：本块里读取点之后的写之后的用途（含终结指令上的）；别的块里的用途，从本块末尾沿出边往前找，路上写过同一个变量、或者所进的块里用途之前写过。推迟到使用处才发射的指令（下沉的定义与内层调用、融进条件跳转的比较与 `INT` 转 `BOOL` 的 `cast`）不在此列，而是不许越过写：操作数直接读槽的读取，本块里读取点之后写过它的变量，这条指令就留在写之前发射。没有这种用途的读取照旧直接读槽，`acc += i` 这样的写法不受影响。副本是一条读变量槽的 `MOV`：登记过的变量寄存器不参与 LIR 把 `MOV` 并进生产者的合并，所以它前面那次写仍落在变量的槽里，调试器读到的始终是变量当前的值。

## 调用内联

`finish` 在变量提升之前把直接调用（`call`）换成被调方的函数体，省掉调用的栈帧、入口的栈检查与返回，并让调用方自己的优化看穿这次调用：实参是常量时被调方里的运算在编译期算出，条件分支按常量剪掉，剩下的直线代码与调用方融成一个块。`f(41)`（`f(x) = x + 1`）整个程序是一条 `RETVS`。

### 挡位与标注

运行时选项 `--woort-optimize-inline-call <0|1|2>` 选择默认策略（Debug 构建默认 `0`，Release 构建默认 `2`）：

| 挡位 | 内联哪些调用 |
|------|--------------|
| `0` | 只内联标注为强制内联的函数 |
| `1` | 再加上标注为要内联的函数 |
| `2` | 再加上 IRv2 按成本模型选出来的调用 |

`woort_IRv2_function_set_inline(f, mode)` 逐个函数标注：

| 标注 | 含义 |
|------|------|
| `WOORT_IRv2_INLINE_ALWAYS` | 强制内联：任何挡位下都内联 |
| `WOORT_IRV2_INLINE_MARKED` | 内联：挡位 `1`、`2` 下内联 |
| `WOORT_IRV2_INLINE_NEVER` | 强制不内联：任何挡位下都不内联 |
| `WOORT_IRv2_INLINE_DEFAULT` | 不标注（初始状态）：挡位 `0`、`1` 下不内联，挡位 `2` 下由成本模型决定 |

标注是意愿，不是保证。下列调用任何挡位、任何标注下都不内联：正在内联自身的调用（递归函数因此各展开一层，见[下文](#正在内联自身)）；变参被调方；带捕获的被调方；实参里带展开值的调用；编译器开了调试变量模式时的全部调用（那种模式下变量独占帧槽，内联会打乱它）。挡位 `2` 下含 `once` 或 `debug_trap` 的被调方也不内联。

### 不内联的调用

硬门禁对任何挡位、任何标注都成立：正在内联自身、变参被调方、带捕获的被调方、实参含展开值、调试变量模式，以及内联后调用方超过 4096 条指令或 512 个块的膨胀保护。挡位 `2` 另有策略门禁（含 `once` / `debug_trap` 的被调方）和成本模型：

* 极小叶子（没有子调用，不超过 6 条指令、2 个块）直接内联；
* 只有一个调用点的私有函数（未导出、不是入口、没有闭包常量、不是 `mk_closure` 的模板，不超过 48 条指令、8 个块）直接内联；
* 其余按基础上限（叶子 16 条 / 4 块，非叶子 8 条 / 2 块）；调用点在自然循环里放宽 8 条；实参带常量而被调方有条件分支或整数除法时放宽 8 条 / 2 块；
* 调用方的增长预算：内联后不超过 `max(原指令数 × 2, 256)` 条指令、128 个块；
* 栈槽预算：捕获值、调用方与被调方的峰值活跃值、常量、操作数窗口加起来不超过 110 个槽——超过逻辑槽 −125 之后寄存器要用 S8 偏移就得经临时槽中转，内联带来的收益会被吃掉。

### 克隆与拼接

被调方的函数参数换成调用点的实参，变量在调用方里克隆一份，变量读取的读取时刻照原样换算：前端常先把几个变量都读出来再交叉写回，读取时刻一变，后面的写就成了读到的新值。源码位置合并进调用方。

被调方函数体里带展开值的调用照常克隆，展开值在调用方里复制一份（硬门禁只看调用点自己的实参）。运行期展开（`spread_rest`）的元素个数由被调方经 `spread_count` 按需请求：请求过就随展开值一起克隆，定义点换成克隆出来的那条调用；没有请求过，克隆出来的展开值同样没有计数值，由 lowering 发射那条调用时创建，与不内联时相同。

被调方只有一个可达块时直接拼进调用块：调用点之后的指令往后挪，有返回值时在入口指令之后接一条内部复制指令（保留原调用结果，供随后的化简折叠），不新增块。多块时把调用块在调用点切开，后半段成为接续块，原来的调用结果直接成为接续块的块参数；被调方的每个 `ret` 改成跳到接续块，其余可达块按原相对顺序排在调用块与接续块之间。被调方的入口块拼进调用块。

按分量的逆拓扑序自底向上处理：先内联叶子函数，再内联调用它们的函数，多层内联与菱形调用（同一个叶子分别内联进几个调用方，再各自内联进它们的调用方）自然成立。

### 正在内联自身

内联器给每条由内联带进来的调用记一条内联链：这条调用是沿着哪些函数展开出来的。内联 `F` 时，从 `F` 克隆出来的每条调用都记下 `F`，并保留两条链：被替换调用点原有的链，以及克隆源调用点原来在 `F` 里的链。要内联的函数就是调用方自己，或者已经在当前调用点的链上，就是正在内联自身，这个调用到此为止。调用方自己写的调用不在任何链上，不受影响：两个独立调用点可以各自内联同一个被调方。

所以递归函数各展开一层：`down(n) = n == 0 ? 0 : down(n - 1)` 里 `down` 调自己的那一处不展开；`main` 调 `down(50)` 时展开一层，展开出来的 `down` 里的 `down(49)` 不再展开，`main` 里留着的就是那一次调用。

互递归的函数按上面的顺序逐个处理，内联读到的是被调方**当时**的函数体，所以展开的深度并不对称：`even` 先处理，`even → odd` 展开一层；`odd` 再处理时读到的是已经含了 `odd` 一层的 `even`，于是 `odd` 里是两层嵌套。每个函数都只留下有限次调用（互递归的每一对之间，后处理的那个会多套一层），运行结果与未内联时相同。要让它对称，需要在改写之前保留每个函数进入分量时的函数体，目前没有做。

### 化简

内联之后紧接着对同一个函数做，所以是对每个函数做的：没内联的函数照样化简。迭代到不再有变化：

1. 削减平凡的块参数：各条可达入边上传的是同一个值（且它在块入口有定义）时，从参数表与入边实参里去掉该参数并将所有用途改写为那个值；内联出来的接续块只有一个前驱时，它的返回值参数就是这样削掉的，接续块随之可以并进前驱。
2. 合并直线块：`a` 以无条件跳转结束、`b` 只有 `a` 这一个前驱且没有参数时，`b` 并入 `a`。
3. 常量折叠与复制传播：操作数都是常量的整数运算、实数运算、比较、布尔运算与转换在编译期算出，内部复制指令与同类型转换直接折为源值，指令删掉并改写所有用途。整数除法与取余只在除数非 0 且不是 `INT64_MIN / -1` 时折叠，其余保留运行时的检查；`REAL` 转 `INT` 只在不越界时折叠。转成 `DYN` 的转换按操作数自己的类型装箱，与不内联时的 `BOXDYN` 结果相同。不会被读到的值不当常量，用到它的指令照常保留。布尔运算的单侧恒等式（`true && x` 就是 `x`）也在这里。
4. 常量变量传播：读到的值一定是常量时（同块里读取之前写的常量；或者这个变量在整个函数里所有的写都是同一个常量），把这次读取的用途改写为那个常量。
5. 常量条件分支：`cond_br` 的条件是常量时换成那条一定走的 `br`，走不到的块删掉。

第 1、2 步让内联出来的接续块、被剪枝的分支留下的空块融进调用块，剪枝出的直线代码成为单个基本块，下沉与比较跳转融合才用得上。没内联的时候，与实参无关的常量表达式（被调方自己写的 `2 * 3`）也在这里折叠，依赖实参的那部分（`a + 6 + b`）留在被调方里运行时算。调试变量模式下照常化简，它不改变量独占的槽。`test_irv2_inline.c` 覆盖这些行为。

## 层级框架

`finish` 里只有必要处理是不可关闭的：CFG 与支配树、Debug 校验、变量提升（或者调试模式下的变量）、出 SSA 的基础（块参数登记寄存器与活性、操作数窗口）、按注记发射、常量池。其余的优化每一项是一个**插槽**，由运行时选项逐项开关（见 [runtime.md](./runtime.md#命令行选项)）：Release 构建默认全部打开，Debug 构建只关掉尾递归消除。

### 执行顺序

方括号里的是插槽。

```text
模块层（lowering 之前）
  调用图层：建调用图，按强连通分量的逆拓扑序逐个函数——[内联] → [化简]
  函数层：  逐个函数——[尾递归消除] → [循环旋转]
  收尾：    常量的使用次数按实际引用重算
下降层（逐个函数）
  CFG、逆后序、支配树、校验 → 变量提升 / 调试模式的变量 → 退掉写变量的使用
  → [削减平凡的块参数] → 块参数登记寄存器 → [共用寄存器] → [直接写入]
  → 操作数窗口
  → 逐块：[承接提前的搬运] → [删除没人用的结果] → [字段读取装箱融合] → [下沉] → [分支融合] → [除法检查省略]
  → 发射（发条件跳转之前：[搬运提前的规划]）→ LIR 的 finish → 填常量
```

化简紧跟在内联之后处理同一个函数，所以顺序仍是先被调方、后调用方。调试变量模式下不内联、不消除尾递归，三个针对块参数的插槽也没有对象（不为变量生成块参数），都不运行；其余插槽照常。

### 插槽

| 插槽 | 选项（取值都是 `<0\|1>`） | 运行在 | 文件 | 见 |
|------|---------------------------|--------|------|----|
| 内联 | `--woort-optimize-inline-call <0\|1\|2>` | 模块层·调用图层 | `woort_irv2_inline.c` | [调用内联](#调用内联) |
| 化简 | `--woort-optimize-simplify` | 模块层·调用图层 | `woort_irv2_simplify.c` | [化简](#化简) |
| 尾递归消除 | `--woort-optimize-tail-recursion` | 模块层·函数层 | `woort_irv2_tail.c` | [尾递归消除](#尾递归消除) |
| 循环旋转 | `--woort-optimize-loop-rotation` | 模块层·函数层 | `woort_irv2_loop_rotation.c` | [循环旋转](#循环旋转) |
| 削减平凡的块参数 | `--woort-optimize-param-pruning` | 下降层·登记寄存器之前 | `woort_irv2_param_pruning.c` | [出 SSA](#出-ssa) |
| 块参数共用寄存器 | `--woort-optimize-param-coalescing` | 下降层·出 SSA | `woort_irv2_param_coalescing.c` | [出 SSA](#出-ssa) |
| 直接写入 | `--woort-optimize-direct-write` | 下降层·出 SSA | `woort_irv2_direct_write.c` | [出 SSA](#出-ssa) |
| 删除没人用的结果 | `--woort-optimize-dead-code` | 下降层·逐块 | `woort_irv2_dead_code.c` | [出 SSA](#出-ssa) |
| 字段读取装箱融合 | `--woort-optimize-load-box-fusion` | 下降层·逐块 | `woort_irv2_load_box_fusion.c` | [指令选择](#指令选择) |
| 下沉 | `--woort-optimize-sinking` | 下降层·逐块 | `woort_irv2_sinking.c` | [生成的代码](#生成的代码) |
| 分支融合 | `--woort-optimize-branch-fusion` | 下降层·逐块 | `woort_irv2_branch_fusion.c` | [指令选择](#指令选择) |
| 搬运提前 | `--woort-optimize-copy-hoisting` | 下降层·逐块、发条件跳转之前 | `woort_irv2_copy_hoisting.c` | [出 SSA](#出-ssa) |
| 除法检查省略 | `--woort-optimize-div-check` | 下降层·逐块 | `woort_irv2_div_check.c` | [指令选择](#指令选择) |

关着的插槽什么都不做，代码走朴素路径：该搬的搬，该检查的检查，比较单独算出布尔值，回边先跳回循环头，调用留在原地。所以 IR 不该依赖某一项优化才正确——插槽全部关掉时程序算出的结果相同，只是指令多。

### 分层

| 层 | 文件 | 内容 |
|----|------|------|
| 构建 | `woort_irv2.c`、`woort_irv2_ops.c`、`woort_irv2_core.h` | 公共接口：建函数、块、指令、值 |
| IR 基础 | `woort_irv2_cfg.c/.h`、`woort_irv2_edit.c/.h`、`woort_irv2_verify.c` | 分析：可达块、逆后序、支配树、调用图；结构编辑：重算下标与使用次数、删块、删指令、合并块；Debug 校验 |
| 管线 | `woort_irv2_pass.h`、`woort_irv2_pipeline.c/.h` | 插槽的编号与开关位、插槽表、运行器、模块层的骨架 |
| 插槽 | 上表里的每个文件 | 一项优化一个文件 |
| 下降核心 | `woort_irv2_lower.c/.h`、`woort_irv2_emit.c` | 变量提升、调试模式的变量、出 SSA 的基础、操作数窗口、常量池；发射时只读插槽写下的注记 |
| LIR | `woort_IRCompiler_finish` | 不变 |

三条规则：

1. **核心不调用插槽。** 下降层的插槽只经运行器 `_woort_IRv2_run_slots(L, stage)` 调用；发射器只读插槽写下的注记：值上的 `DIRECT` / `SUNK` 标志，指令的 `DEAD` 状态与 `BOXED_GET` / `NO_DIV_CHECK` 标志，融进跳转的标记，已经提前的搬运，条件跳转各条边上的搬运规划。
2. **插槽之间互不引用。** 插槽只依赖 IR 基础层与下降上下文，几个插槽共用的东西下沉到基础层。
3. **分析按需计算，改动即失效。** 可达块、逆后序与支配树是每个函数一份的分析对象（`_woort_IRv2Cfg`），带 `ensure` / `invalidate`；下降上下文里另有块参数的活性。模块层的插槽改了 IR，运行器随后重编下标、重算分析；下降层的插槽改了块参数，运行器让活性作废。Debug 构建下运行器在插槽之后校验 IR。

### 加一个插槽

在 `woort_irv2_pass.h` 里登记编号（`src/woort.c` 的名字表与帮助文字随之各加一行），写一个只依赖 IR 基础层与下降上下文的 `.c` 文件，在 `woort_irv2_pipeline.h` 里声明入口，再在 `woort_irv2_pipeline.c` 的插槽表里给它选一个阶段。需要发射器配合时，把决定写成注记，由发射器读取；插槽关闭时注记为空，发射器走朴素路径。`test_irv2_pass.c` 给每个插槽一组用例（关掉之后多出来的指令、两种设置下相同的结果），`test_irv2_random.c` 默认多跑一组全部插槽关闭的随机程序。

## 安全规则

以下情况都是误用，Debug 构建下 `assert` 触发；Release 构建不检查，结果未定义。

**块与控制流**

* 往已经终结的块里追加指令，或者给一个块发第二条终结指令。
* 把入口块当作跳转目标。
* `br` / `cond_br` 的实参个数或类型与目标块的参数不符。
* `finish` 时有可达的块没有终结指令，或者没有设置入口函数。
* `once` 的目标块带有参数。

**值**

* 使用定义点不支配使用点的值，包括分支实参在前驱块末尾不可用。
* 读取没有支配性写入的变量。
* 调用的出参与被调方不符：有返回值的被调方没有给出参，或者不返回值的被调方给出了出参；`call_value` 的 `result_type` 与 `out_result` 没有同时给出，或者没有同时为 `NULL`。
* 在实参或元素列表之外使用展开值；参数列表里有不止一个运行期展开，或者它不是最后一项；在元素列表里使用运行期展开。
* 把一个编译器的值、函数、槽或块用在另一个编译器里。

**类型**

* 两个操作数类型不同的运算或比较；对 `INT` 或 `REAL` 以外的类型做算术（`STRING` 只能 `add`）；比较 `INT`、`REAL`、`STRING`、`BOOL` 以外的类型，或者对 `BOOL` 用 `EQ`、`NE` 以外的谓词。
* `cond_br` 的条件不是 `BOOL`：`INT` 要先 `cast` 成 `BOOL`。
* 运算、调用实参、`store`、`store_var`、`mk_closure` 的捕获与声明的类型不符（`INT` 与 `BOOL` 之间也要经过 `cast`）。
* 给出枚举范围之外的类型：函数的返回类型、参数、捕获，变量的类型，`cast` 的目标等。
* `cast` 到表中不允许的组合；`unbox`、`check`、`assert_type` 的操作数不是 `DYN`，或者 `type` 是 `DYN`、`PVALUE`。
* 索引与写入接口收到不匹配的容器或下标类型，或者结构体字段号不在允许范围内。
* 把 `PVALUE` 放进向量或 map，或者当作 map 的键。

**函数**

* `ret` 与函数的返回类型不符：不返回值的函数返回了一个值，有返回值的函数 `ret(NULL)`，或者返回值的类型不是函数的返回类型。
* `call` 的实参个数少于参数个数，或者非变参函数的实参个数多于参数个数；多出的实参不是 `DYN`。
* `mk_closure` 的捕获个数或类型与模板函数不符；`const_closure` 的函数有捕获。
* 导出函数或入口函数有捕获（`woort_IRv2_function_export` / `woort_IRv2_set_entry` 返回 `false`）。
* 在非变参函数里使用 `pack_args`。

## 性能

### 生成的代码

下表由 `test_irv2_lower.c` 的 `counts` 一组用例逐条对照字节码得出，以「除调用指令之外的指令数 / 其中带栈检查的条数」计：

| 代码 | LIR | IRv2 |
|------|-----|------|
| `f(x)`，结果丢弃 | `PUSHSCHK`、`POPR`：2 / 1 | `MOV`：1 / 0 |
| `f(a, b)`，结果存入变量 | `PUSHSCHK` ×2、`RESULT`：3 / 2 | `MOV` ×2、`RESULTNP`：3 / 0 |
| `f(a + b, c)`，结果存入变量 | `ADDI`、`PUSHSCHK` ×2、`RESULT`：4 / 2 | `MOV`、`ADDI` 直接写槽、`RESULTNP`：3 / 0 |
| `f(g(x), y)`，结果存入变量 | `PUSHSCHK` ×4、`RESULT` ×2：6 / 4 | `MOV` ×2、`RESULTNP` ×2：4 / 0 |
| 循环里每轮调用 `f(i)` | 每轮 `PUSHSCHK`、`POPR`：2 / 1 | 每轮 `MOV`：1 / 0 |
| `[a, b]`，`a`、`b` 是整数局部变量 | `BOXDYN` ×2、`PUSHSCHK` ×2、`MKVEC`：5 / 2 | `BOXDYN` ×2 直接写槽、`MKVECNP`：3 / 0 |
| leibniz 的循环体 `x = -x; pi += x / (2 * i - 1); i += 1`（REAL，`i += 1` 在 for 的尾块里），每轮 | `NEGR`、`MULR`、`CSUBR`、`DIVR`、`CADDR` ×2、`LTR`、`JBCKNZ`：8 / 0 | 同左：8 / 0（`ssa exit` 用例逐条对照） |
| fannkuch 的内层反转循环 `swap(q[i], q[j]); i = i + 1; j = j - 1; if (i >= j) break;`，每轮 | `LDIDVEC` ×2、`STIDVECI` ×2、`CADDI`、`CSUBI`、`JBCKLT`：7 / 0 | 同左：7 / 0（`ssa exit` 的 fk2，元素类型为 `INT`） |

要点：

* 放进窗口的调用和构造没有栈检查，检查只在入口的那条 `PUSHRCHK` 里；走压栈路径的消费者每个值带一次检查。
* `sp` 在函数体内不变（压栈路径的序列除外），循环里的调用每轮不需要重新预留。
* 只用一次的实参表达式直接算进槽位，省掉寄存器和搬运（插槽 `sinking`）。
* 会陷入的指令的结果直接写进实参槽：`bar3(v[1], v[2] / 3, pair2(w[2], w[1] % 5))` 里 `w[2]` 与 `w[1] % 5` 直接写进 `pair2` 的两个实参槽，`v[1]` 与 `v[2] / 3` 排在 `pair2` 的调用之前，结果仍经 `MOV` 进 `bar3` 的实参槽（`fold` 用例）。
* 作为实参的内层构造直接构造在它的实参槽上（`nested` 用例）：`f([1, 2], [3, 4])` 是 `LOAD` ×4、`MKVECNP` ×2、`MOV`，只有先构造进寄存器的那个向量多一条搬运；`f([9])` 是 `LOAD`、`MKVECNP`，没有搬运。
* 代价：每个函数帧多占 W 个槽（通常 1 到 4 个），GC 每轮多扫描这些槽；同一个变量的两个版本同时活着时，合流点多一条 `MOV`（见[出 SSA](#出-ssa)）。

### 构建 IR 的开销

* 指令追加到所属块的数组末尾，均摊常数时间；值从函数私有的池里分配。
* 使用次数在创建指令时累计，定义点是已知的；每个块发射之前的预处理（删除没人用的结果、标记下沉）是对块里指令的常数趟线性扫描。
* 出 SSA 对块参数做活性分析（位图，逆着逆后序迭代到不动点）与并查集的合并，开销与「块数 × 参数个数」成正比；没有块参数的函数（不用变量、或者变量都在单前驱的块里）这些都不做。
* 循环旋转在模块层做：对每条以 `br` 回到循环头的回边做一次常数时间的判断，旋转之后分析重算一次。
* `finish` 对每个函数做常数趟线性扫描，加上 LIR 原有的流程。

## 限制

| 项 | 上限 | 超出时 |
|----|------|--------|
| 函数的捕获个数 | 1023 | 不允许 |
| `spread`、`spread_rest` 的个数，`spread_struct` 的字段下标 | 255 | 不允许 |
| 结构体字段下标（`index_struct`、`set_struct`） | `INT24_MAX`（8,388,607） | 不允许 |
| 入口预留的窗口 | 32 个槽 | 放不进窗口的消费者走压栈路径 |

## 示例

以下示例省略了错误处理：返回的值为 `NULL`，或者指令返回的 `bool` 为 `false`，都表示内存不足。

### 调用

```c
woort_IRv2Compiler* c = woort_IRv2_compiler();
const woort_IRv2Type int_type = WOORT_IRv2_TYPE_INT;

/* func add(a: int, b: int) -> int { return a + b; } */
woort_IRv2Block* entry;
const woort_IRv2Type two_ints[2] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT };
woort_IRv2Function* add = woort_IRv2_function(c, "add", two_ints, 2, false,
    NULL, 0, &int_type, &entry);
woort_IRv2_ret(entry, woort_IRv2_add(entry, woort_IRv2_param(add, 0), woort_IRv2_param(add, 1)));

/* func main() -> int { return add(1 + 2, add(3, 4)); } */
woort_IRv2Function* main = woort_IRv2_function(c, "main", NULL, 0, false,
    NULL, 0, &int_type, &entry);
{
    const woort_IRv2Value* three = woort_IRv2_add(entry,
        woort_IRv2_const_int(c, 1), woort_IRv2_const_int(c, 2));

    /* 结果经出参交出 */
    const woort_IRv2Value* inner[2] = { woort_IRv2_const_int(c, 3), woort_IRv2_const_int(c, 4) };
    woort_IRv2Value* seven = NULL;
    woort_IRv2_call(entry, add, inner, 2, &seven);

    const woort_IRv2Value* outer[2] = { three, seven };
    woort_IRv2Value* sum = NULL;
    woort_IRv2_call(entry, add, outer, 2, &sum);
    woort_IRv2_ret(entry, sum);
}
woort_IRv2_set_entry(c, main);

woort_CodeEnv* cenv;
woort_IRv2_finish(c, &cenv);   /* 常量池已经填好，不需要再 set_const */
```

### 不返回值的函数

```c
/* func log(n: int) { counter += n; }   不返回值：不给返回类型，ret 不带值 */
const woort_IRv2Type one_int[1] = { WOORT_IRv2_TYPE_INT };
woort_IRv2Function* log = woort_IRv2_function(c, "log", one_int, 1, false,
    NULL, 0, NULL, &entry);
woort_IRv2_store(entry, counter, woort_IRv2_add(entry,
    woort_IRv2_load(entry, counter), woort_IRv2_param(log, 0)));
woort_IRv2_ret(entry, NULL);

/* 调用它：没有结果可交，不给出参 */
const woort_IRv2Value* args[1] = { n };
woort_IRv2_call(b, log, args, 1, NULL);
```

### 循环与变量

```c
/* func sum_to(n: int) -> int {
       var i = 0; var acc = 0;
       while (i < n) { acc = acc + i; i = i + 1; }
       return acc;
   } */
const woort_IRv2Type int_type = WOORT_IRv2_TYPE_INT;
const woort_IRv2Type one_int[1] = { WOORT_IRv2_TYPE_INT };
woort_IRv2Function* f = woort_IRv2_function(c, "sum_to", one_int, 1, false,
    NULL, 0, &int_type, &entry);
const woort_IRv2Value* n = woort_IRv2_param(f, 0);
const woort_IRv2Value* zero = woort_IRv2_const_int(c, 0);
const woort_IRv2Value* one  = woort_IRv2_const_int(c, 1);

woort_IRv2Variable* i   = woort_IRv2_variable(f, WOORT_IRv2_TYPE_INT, "i");
woort_IRv2Variable* acc = woort_IRv2_variable(f, WOORT_IRv2_TYPE_INT, "acc");

woort_IRv2Block* cond = woort_IRv2_block(f, NULL, 0, NULL);
woort_IRv2Block* body = woort_IRv2_block(f, NULL, 0, NULL);
woort_IRv2Block* exit = woort_IRv2_block(f, NULL, 0, NULL);

/* i = 0; acc = 0; */
woort_IRv2_store_var(entry, i, zero);
woort_IRv2_store_var(entry, acc, zero);
woort_IRv2_br(entry, cond, NULL, 0);

/* while (i < n) */
woort_IRv2_cond_br(cond,
    woort_IRv2_cmp(cond, WOORT_IRv2_PRED_LT, woort_IRv2_load_var(cond, i), n),
    body, NULL, 0, exit, NULL, 0);

/* acc = acc + i; i = i + 1; */
woort_IRv2_store_var(body, acc,
    woort_IRv2_add(body, woort_IRv2_load_var(body, acc), woort_IRv2_load_var(body, i)));
woort_IRv2_store_var(body, i,
    woort_IRv2_add(body, woort_IRv2_load_var(body, i), one));
woort_IRv2_br(body, cond, NULL, 0);

/* return acc; */
woort_IRv2_ret(exit, woort_IRv2_load_var(exit, acc));
```

`i` 和 `acc` 在循环里被修改，又在循环头被读取，`finish` 会给 `cond` 加上两个参数。比较与分支融合成一条比较跳转。

### 用块参数表达三元表达式

```c
/* r = cond ? a : b */
const woort_IRv2Type int_type = WOORT_IRv2_TYPE_INT;
woort_IRv2Block* join   = woort_IRv2_block(f, &int_type, 1, NULL);
woort_IRv2Block* then_b = woort_IRv2_block(f, NULL, 0, NULL);
woort_IRv2Block* else_b = woort_IRv2_block(f, NULL, 0, NULL);

woort_IRv2_cond_br(entry, cond, then_b, NULL, 0, else_b, NULL, 0);
{
    const woort_IRv2Value* args[1] = { a };
    woort_IRv2_br(then_b, join, args, 1);
}
{
    const woort_IRv2Value* args[1] = { b };
    woort_IRv2_br(else_b, join, args, 1);
}
const woort_IRv2Value* r = woort_IRv2_block_param(join, 0);
```

### 闭包

```c
/* func make_adder(k: int) -> function { return (x: int) => x + k; } */
const woort_IRv2Type int_type = WOORT_IRv2_TYPE_INT;
const woort_IRv2Type closure_type = WOORT_IRv2_TYPE_CLOSURE;
const woort_IRv2Type one_int[1] = { WOORT_IRv2_TYPE_INT };
woort_IRv2Block* lambda_entry;
woort_IRv2Function* lambda = woort_IRv2_function(c, "adder", one_int, 1, false,
    one_int /* 捕获的类型 */, 1, &int_type, &lambda_entry);
woort_IRv2_ret(lambda_entry, woort_IRv2_add(lambda_entry,
    woort_IRv2_param(lambda, 0), woort_IRv2_capture(lambda, 0)));

woort_IRv2Function* make_adder = woort_IRv2_function(c, "make_adder", one_int, 1, false,
    NULL, 0, &closure_type, &entry);
{
    const woort_IRv2Value* captures[1] = { woort_IRv2_param(make_adder, 0) };
    woort_IRv2_ret(entry, woort_IRv2_mk_closure(entry, lambda, captures, 1));
}
```

调用一个闭包值（返回类型由调用方声明）：

```c
const woort_IRv2Value* args[1] = { x };
const woort_IRv2Type result_type = WOORT_IRv2_TYPE_INT;
woort_IRv2Value* r = NULL;
woort_IRv2_call_value(b, closure, &result_type, args, 1, &r);
```

### 变参与展开

```c
/* func sum_all(...args) -> int：声明为变参，没有具名参数 */
const woort_IRv2Type int_type = WOORT_IRv2_TYPE_INT;
woort_IRv2Function* sum_all = woort_IRv2_function(c, "sum_all", NULL, 0, true,
    NULL, 0, &int_type, &entry);
/* 函数体内：多余的实参（都是 DYN）收成一个向量 */
woort_IRv2Value* extra = woort_IRv2_pack_args(entry);

/* 调用方：sum_all(1 as dynamic, 2 as dynamic, v...)，v 的三个元素以装箱形式传入 */
const woort_IRv2Value* args[3] = {
    woort_IRv2_const_box(c, woort_IRv2_const_int(c, 1)),
    woort_IRv2_const_box(c, woort_IRv2_const_int(c, 2)),
    woort_IRv2_spread(b, v, 3, true),
};
woort_IRv2Value* total = NULL;
woort_IRv2_call(b, sum_all, args, 3, &total);
```

## 与 LIR 的衔接

IRv2 通过 LIR 的公开接口发射绝大部分指令。为 lowering 新增或用到的 LIR 内部接口：

| 接口 | 用途 |
|------|------|
| `woort_IR_MKVECNP` / `MKMAPNP` / `MKSTRUCTNP` / `MKCLOSURENP`（`woort_ir.h`） | 不弹栈的构造。`CONSNP` 指令组此前没有 IR 接口，这四个是 LIR 公开接口里仅有的新增 |
| `_woort_IRFunction_new_slot(f, index)`（私有） | 操作数窗口的槽：一种新的值来源 `WOORT_IRVALUE_SOURCE_SLOT`，偏移在寄存器分配之后随帧大小确定。`index` 是窗口里的读序（0 最靠近 `sp`） |
| `woort_IRFunction` 的 `m_operand_window` 与帧大小的计算（私有） | 入口的 `PUSHRCHK` 把窗口一并预留，窗口落在临时槽 −126/−127/−128 之下（见[栈的布局](#栈的布局)） |
| `_woort_IR_LOADCONST`（私有） | 把常量直接加载到一个槽，不经过常量的寄存器：常量实参、装箱后的常量元素 |

调用不需要新接口：`CALLNWO` / `CALLNFP` / `CALL` 的 `argc` 传 0，LIR 就只发 `RESULTNP`（结果没人用时什么都不发），不弹实参。
