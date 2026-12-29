# IR（中间表示）

WooRT 的字节码受操作数范围、跳转范围等一系列制约因素约束。为此我们提供一个类似 AsmJit 风格的 IR 接口——无限可变虚拟寄存器 + Label 显式跳转，开发者通过调用这些 IR API，生成最终的 WooRT 字节码。

IR 接口的声明集中在 [`include/woort_ir.h`](../include/woort_ir.h) 的 `IR Compiler` / `IR Instruction Emission` 两节，内部实现位于 `src/woort_ir_*.c`。CodeEnv 的**编译器侧**接口（常量池、静态存储、按 IR 函数句柄查询地址、源码位置查询、断点陷阱、反汇编、外部常量注册表、外部库关联、JIT 编译与已废弃的 lock/unlock）也声明在这个头文件里；生命周期与二进制序列化等运行时接口在 `woort.h`。

## 概念

* **IRCompiler (`woort_IRCompiler`)**：顶层编译器，管理一系列函数、常量池（constant pool）、静态存储区（static storage），编排 `finish` 流程。
* **IRFunction (`woort_IRFunction`)**：一个待编译的函数，持有虚拟寄存器、Label、线性指令列表以及源码位置栈。
* **CodeEnv (`woort_CodeEnv`)**：概念上类似 Module，由 `woort_IRCompiler_finish()` 产出，包含一系列函数的字节码和它们所需的常量/静态存储区域。详见 [runtime.md](./runtime.md)。
* **ByteCode**：字节码，由 VM 直接执行的指令码，每条 32 位，部分指令带额外 32 位拓展操作数。详见 [opcodes.md](./opcodes.md)。
* **IR**：结构上类似字节码，但是编写时不考虑操作数的寻址/跳转范围，由 `finish` 流程负责整理、优化并生成最终字节码。
* **虚拟寄存器 (`woort_IRValue*`)**：可变的无限虚拟寄存器，可被多次读写。在 `finish()` 阶段通过活跃性分析分配栈槽。
* **Label (`woort_IRLabel*`)**：跳转目标标记。用户通过 `woort_IR_bind` 绑定 Label 到指令流中的某个位置，然后用 `woort_IR_jmp` / `woort_IR_jcc_*` 跳转。

## 设计理念

* **无 SSA/PHI**：虚拟寄存器是可变的，同一个寄存器可以在不同位置被赋不同值。循环变量的合流通过显式 `woort_IR_MOV` 实现。
* **Label + Block 混合模型**：用户接口是线性指令流 + Label + 显式跳转；框架在 `finish()` 时根据 Label 和跳转指令自动切分基本块，用于内部分析。
* **无类型信息**：WooRT 是 Woolang 的运行时，Woolang 的编译器前端负责执行类型检查，保证类型正确。因此 IR 操作不带类型标注，整数/实数/字符串/动态类型有各自独立的指令族。
* **自动指令选择**：compound 指令（如 `CADDI`）、操作数编码宽度（8/16/24/32 位）、跳转方向（`JFWD`/`JBCK`）与编码均由发射层自动处理。
* **超指令合并**：`finish()` 的最后一步把两条指令合成一条超级指令（compound 形式再往上一级）：结构体字段的读取并进读它的算术（`LDIDSTEX*`），常量或静态槽的加载并进读它的长度指令（`LDEX*`）。只删指令、换指令，不改栈槽分配；运行时选项 `--woort-optimize-super-instruction <0|1>` 关闭时是原来的两条指令。
* **常量加载放置**：框架在 `finish()` 阶段通过 dominator 分析将常量加载提升到合适位置，避免重复加载。

## 编译流程总览

```text
_woort_IRCompiler_init(&irc)
        │
        │  （可选）woort_IRCompiler_intern_string()  预注册源码路径
        │  （可选）woort_IRCompiler_add_static()      预留静态存储槽
        ▼
woort_IRCompiler_add_function(irc, param_count, captured_count, &f)
        │
        │  woort_IRFunction_new_vreg / get_argument / get_captured
        │  woort_IRFunction_fetch_const(f, cidx)        常量值引用
        │  woort_IRFunction_new_label / push_srcloc / record_local_var
        │  woort_IR_*(f, ...)                           发射指令
        ▼
woort_IRCompiler_add_constant(&irc)                      预留常量槽（每个常量）
        ▼
woort_IRCompiler_finish(&irc, &cenv)                     生成 CodeEnv
        │
        ▼
woort_GC_sync_marking_lock() → woort_CodeEnv_set_const_*(...) → woort_GC_sync_marking_unlock()
        填充常量池的实际值（调用方要处在 GC 作用域里，见 runtime.md）
```

## 核心 API

### 编译器与函数

```c
woort_IRCompiler irc;
_woort_IRCompiler_init(&irc);

/* 在 add_function 之前先预留常量/静态槽（按需，顺序无关） */
woort_IRConstantIndex ci = woort_IRCompiler_add_constant(&irc);
woort_IRStaticIndex   si = woort_IRCompiler_add_static(&irc);

/* 新增函数：param_count = 参数个数，captured_count = 闭包捕获个数 */
woort_IRFunction* f;
woort_IRCompiler_add_function(&irc, param_count, captured_count, &f);

/* 源码路径字符串需先 intern，再用于 push_srcloc */
const char* path = woort_IRCompiler_intern_string(&irc, "foo.wo");
```

> **签名变更**：`woort_IRCompiler_add_function` 现在需要 **三个** 参数 `(c, param_count, captured_count, &out_f)`。闭包函数需要通过 `captured_count` 声明捕获数量，随后用 `woort_IRFunction_get_captured(f, idx)` 获取每个 upvalue 对应的虚拟寄存器。

### 虚拟寄存器与常量

```c
woort_IRValue* v   = woort_IRFunction_new_vreg(f);          /* 可变虚拟寄存器 */
woort_IRValue* arg = woort_IRFunction_get_argument(f, 0);    /* 参数，预分配到 SB+3+idx */
woort_IRValue* upv = woort_IRFunction_get_captured(f, 0);    /* 闭包捕获，预分配到 SB-(1+idx) */

/* 常量值：返回绑定到 G[idx] 的 const IRValue*，同一 idx 返回同一指针（天然去重）。
 * 它代表不可变常量，不应作为指令的 dst。 */
const woort_IRValue* c = woort_IRFunction_fetch_const(f, ci);
```

虚拟寄存器有三种来源（`woort_IRValueSource_t`）：

| 来源 | 创建方式 | 栈位置 | 可变性 |
|------|----------|--------|--------|
| `VREG` | `new_vreg` | `finish()` 阶段分配 | 可变 |
| `ARGUMENT` | `get_argument` | `SB+3+idx`（固定） | 只读 |
| `CONST` | `fetch_const` | 绑定 `G[idx]` | 不可变 |

另有第四种来源 `SLOT`（`_woort_IRFunction_new_slot`，私有头文件里），只给 [IRv2](./irv2.md) 的 lowering 使用：它是**操作数窗口**里的一个槽，下标是窗口里的读序（0 最靠近 `sp`），偏移到栈槽分配时随帧大小一起确定。函数的 `m_operand_window`（私有）大于 0 时，入口的 `PUSHRCHK` 把窗口和寄存器一并预留，放得进的调用与构造把实参直接写进这些槽，不需要逐个压栈。

### 指令发射

所有 `woort_IR_*` 发射函数将一条 `woort_IROp_t` 追加到函数的线性指令列表，返回 `bool`，`false` 表示 OOM。命名约定：**指令族用大写**（`woort_IR_ADDI`、`woort_IR_CALLNWO`），**控制流用小写**（`woort_IR_jmp`、`woort_IR_jcc_*`、`woort_IR_bind`）。

```c
/* 数据移动 */
woort_IR_MOV(f, dst, src);            /* dst = src              */
woort_IR_LOAD(f, dst, si);            /* dst = Static[si]       */
woort_IR_STORE(f, si, src);           /* Static[si] = src       */

/* pvalue 指针（见 opcodes.md §2.2 / §15.4）*/
woort_IR_LOADPVALUE(f, dst, ptr);     /* dst = *ptr.m_pvalue    */
woort_IR_STOREPVALUE(f, ptr, src);    /* *ptr.m_pvalue = src（带写屏障）*/
woort_IR_MKPVALUE(f, dst, src);       /* 分配 GC 盒：dst.m_pvalue -> new box; *box = src */

/* 栈操作 */
woort_IR_PUSHCHK(f, src);             /* 压栈（带溢出检查）       */
woort_IR_PUSHSTATICCHK(f, si);        /* 压入静态值（带检查）     */
woort_IR_POP(f, dst);                 /* dst = pop              */
woort_IR_POPR(f, count);              /* 弹出并丢弃 count 个     */
woort_IR_POPRS(f, count_src);         /* 弹出数量由寄存器决定     */

/* 算术（整数族 / 实数族 / 字符串族） */
woort_IR_ADDI(f, dst, a, b);          /* dst = a + b            */
woort_IR_SUBI / MULI / DIVI / MODI / NEGI(f, ...)
woort_IR_ADDR / SUBR / MULR / DIVR / MODR / NEGR(f, ...)
woort_IR_ADDS(f, dst, a, b);          /* 字符串连接              */

/* 比较（结果为 0/1 整数） */
woort_IR_LTI / GTI / LEI / GEI / EQI / NEI(f, dst, a, b)
woort_IR_LTR / GTR / LER / GER / EQR / NER(f, dst, a, b)
woort_IR_LTS / GTS / LES / GES / EQS / NES(f, dst, a, b)

/* 逻辑 */
woort_IR_LAND / LOR(f, dst, a, b)
woort_IR_LNOT(f, dst, src);

/* 类型转换 */
woort_IR_ITOR / ITOS(f, dst, src);    /* int → real / string   */
woort_IR_RTOI / RTOS(f, dst, src);    /* real → int / string   */

/* 除法安全检查（与 DIVI/MODI 配合使用） */
woort_IR_CHKDIVIL(f, src);            /* 检查左操作数为 INT64_MIN */
woort_IR_CHKDIVIR(f, src);            /* 检查右操作数为 0 或 -1  */
woort_IR_CHKDIVIRZ(f, src);           /* 检查右操作数为 0        */
woort_IR_CHKDIVILR(f, l, r);          /* 同时检查左右           */

/* 函数调用 */
woort_IR_PUSHCHK(f, arg0);
woort_IR_PUSHCHK(f, arg1);
woort_IR_CALLNWO(f, cidx_target, argc, dst);  /* 调用脚本函数 */
woort_IR_CALLNFP(f, cidx_target, argc, dst);  /* 调用原生函数 */
woort_IR_CALLNJIT(f, cidx_target, argc, dst); /* 调用 JIT 函数 */
woort_IR_CALL(f, callee_vreg, argc, dst);     /* 间接调用（vreg 持有函数值） */

/* 控制流 */
woort_IR_bind(f, L);                  /* 绑定 Label             */
woort_IR_jmp(f, L);                   /* 无条件跳转             */
woort_IR_jcc(f, cond, L);             /* if (cond != 0) goto L */
woort_IR_jccz(f, cond, L);            /* if (cond == 0) goto L */
woort_IR_jcc_lt(f, a, b, L);          /* if (a <  b) goto L    */
woort_IR_jcc_le(f, a, b, L);          /* if (a <= b) goto L    */
woort_IR_jcc_eq(f, a, b, L);          /* if (a == b) goto L    */
woort_IR_jcc_gt(f, a, b, L);          /* if (a >  b) goto L    （a/b 交换的 lt）*/
woort_IR_jcc_ge(f, a, b, L);          /* if (a >= b) goto L    （a/b 交换的 le）*/
woort_IR_jcc_ne(f, a, b, L);          /* if (a != b) goto L    （参数交换 + 取反）*/
woort_IR_ret(f, val);                 /* return val            */
woort_IR_ret_void(f);                 /* return void           */
```

> **关于 `jcc_gt/ge/ne`**：它们是语法糖。`finish` 阶段会把 `gt(a,b)` 改写为 `lt(b,a)`、`ge(a,b)` 改写为 `le(b,a)`、`ne(a,b)` 改写为参数交换并取反的形式，最终复用硬件友好的 `JFWD*`/`JBCK*` 比较跳转指令。

### 动态类型 / 装箱

```c
/* 装箱：把标量值装箱为 woort_DynBox（T = INT/REAL/BOOL/GCUNIT） */
woort_IR_BOXDYN(f, dst, type, src);
woort_IR_PUSHBOXDYN(f, type, src);         /* 装箱并压栈 */

/* 拆箱：类型不匹配时抛异常 */
woort_IR_UNBOXDYN(f, dst, type, src);

/* 检查：结果为 0/1 整数 */
woort_IR_CHECKDYN(f, dst, type, src);

/* 装箱类型的转换（CASTX 指令族，详见 opcodes.md §10） */
woort_IR_CASTSTO(f, dst, type, src);       /* 字符串 → 标量 */
woort_IR_CASTSFROM(f, dst, type, src);     /* 标量 → 字符串 */
woort_IR_CASTDYN(f, dst, type, src);       /* 动态类型间转换 */
woort_IR_ASSERTDYN(f, type, src);          /* 断言动态类型，否则 panic */
```

### 容器与闭包

```c
/* 创建向量/映射/结构体/联合：
 * 先用 PUSHCHK 依次压入元素，再调用对应的 MK* 指令。
 * - MKVEC:   count 个元素
 * - MKMAP:   count*2 个值（键值交替）
 * - MKSTRUCT: count 个字段
 * - MKUNION: id(整数) + 1 个负载值 */
woort_IR_MKVEC(f, dst, count);
woort_IR_MKMAP(f, dst, count);
woort_IR_MKSTRUCT(f, dst, count);
woort_IR_MKUNION(f, dst, id, src);

/* 创建闭包：先压入捕获值，再调用。
 * cidx_target 指向常量池中的脚本函数字节码入口。*/
woort_IR_MKCLOSURE(f, dst, cidx_target, capture_count);

/* 不弹栈的版本（CONSNP 指令组）：值同样从栈顶读，但执行后 sp 不变。
 * 调用方要自己保证这些槽已经预留好——IRv2 的 lowering 把它们写进入口预留的操作数窗口。 */
woort_IR_MKVECNP(f, dst, count);
woort_IR_MKMAPNP(f, dst, count);
woort_IR_MKSTRUCTNP(f, dst, count);
woort_IR_MKCLOSURENP(f, dst, count, cidx_target);
```

### 索引读写

WooRT 为不同的「容器 × 键类型 × 值是否装箱」组合提供独立的 IR 指令，命名规律为：

* `LDID<容器>` —— 加载（读）：`LDIDVEC`、`LDIDVECX`（读到 DynBox）、`LDIDSTRUCT`、`LDIDSTRING`、`LDIDDICT{I,R,B,X}`、`LDIDDICT{I,R,B,X}X`。
* `LDIDSTBOX{I,R,B}` —— 读取结构体字段并装箱到寄存器（不压栈）：等价于 `LDIDSTRUCT` + `BOXDYN`，但只有一条指令。
* `STID<容器><键类型><值类型>` —— 存储（写）：`STIDVEC{I,R,B,X}`、`STIDDICT<键><值>`、`STIDMAP<键><值>`（不存在则插入）、`SDIDSTRUCT`。

其中 `I/R/B/X` 分别表示整数/实数/布尔/动态（DynBox）键或值。完整列表见 [opcodes.md §16–§17](./opcodes.md)。

```c
woort_IR_LDIDVEC(f, dst, idx, vec);
woort_IR_STIDVECI(f, vec, idx, val);   /* 写整数到向量 */
woort_IR_STIDMAPII(f, map, ikey, ival); /* 写整数到映射（键为整数，不存在则插入） */

/* 读取结构体字段并装箱写入 dst，不压栈 */
woort_IR_LDIDSTBOXI(f, dst, st, idx);  /* dst = box_int(st.idx)   */
woort_IR_LDIDSTBOXR(f, dst, st, idx);  /* dst = box_real(st.idx)  */
woort_IR_LDIDSTBOXB(f, dst, st, idx);  /* dst = box_bool(st.idx)  */
```

### 容器长度与判空

容器的长度字段由 `SUPER` 指令组的指令直接读，不用调用内置函数：

```c
woort_IR_VECLEN(f, dst, vec);    /* dst = vec 的元素个数   */
woort_IR_MAPLEN(f, dst, map);    /* dst = map 的条目个数   */
woort_IR_STRLEN(f, dst, str);    /* dst = str 的字符个数   */
woort_IR_VECEMPTY(f, dst, vec);  /* dst = vec 是否为空     */
woort_IR_MAPEMPTY(f, dst, map);  /* dst = map 是否为空     */
```

`dst` 是整数寄存器，判空的结果是布尔。从 `G` 直接取容器的 `LDEX*` 与字段读取并进算术的 `LDIDSTEX*` 没有发射函数：它们是 [`finish()` 的超指令合并](#finish-内部处理流程)从 `LOAD` + 长度指令、`LDIDSTRUCT` + 算术合出来的。IRv2 的[内置调用替换](./irv2.md#内置调用替换)把对内置 `woostd_array_len` 等函数的调用换成这五条指令。

### 位运算

整数的位运算由 `SUPER` 指令组的指令直接算，不用调用内置函数：

```c
woort_IR_BITOR(f, dst, a, b);    /* dst = a | b                   */
woort_IR_BITAND(f, dst, a, b);   /* dst = a & b                   */
woort_IR_BITXOR(f, dst, a, b);   /* dst = a ^ b                   */
woort_IR_BITNOT(f, dst, a);      /* dst = ~a                      */
woort_IR_BITSHL(f, dst, a, b);   /* dst = a << (b mod 64)         */
woort_IR_BITSHR(f, dst, a, b);   /* dst = (无符号的 a) >> (b mod 64) */
woort_IR_BITASHR(f, dst, a, b);  /* dst = a >> (b mod 64)，算术右移 */
```

移位量取低 6 位，与硬件移位指令一致。IRv2 的[内置调用替换](./irv2.md#内置调用替换)把对内置 `woostd_bit_*` 函数的调用换成这七条指令。

### 解包与字段压栈

```c
/* 解包向量：把前 count 个元素按逆序压栈 */
woort_IR_UNPACKVEC(f, count, vec);
woort_IR_UNPACKVECX(f, count, vec);       /* 解包为 DynBox */
woort_IR_UNPACKVECALL(f, dst_count, vec); /* 全部解包，元素数写入 dst_count */
woort_IR_UNPACKVECXALL(f, dst_count, vec);

/* 读取结构体字段并装箱/压栈 */
woort_IR_PUSHIDSTRUCT(f, field_idx, st);      /* 原样压栈（woort_Value） */
woort_IR_PUSHIDSTBOXI(f, field_idx, st);      /* 装箱为整数 */
woort_IR_PUSHIDSTBOXR(f, field_idx, st);      /* 装箱为实数 */
woort_IR_PUSHIDSTBOXB(f, field_idx, st);      /* 装箱为布尔 */
```

`PUSHIDSTBOX*` 把结果压栈，供随后从栈顶取值的指令（`MKVEC`、调用等）使用；要把装箱结果直接写进某个寄存器、不压栈，用 `woort_IR_LDIDSTBOXI/R/B`（见「索引读写」）。

### 变长参数收集

变长参数函数把多余的实参打包成向量：

```c
/* 从 SB+3+skip 开始收集剩余参数，打包为向量写入 dst。
 * skip = 固定参数个数；实际变长参数数存在 SB+3 处。*/
woort_IR_PACKARG(f, dst, skip);
```

### 原子操作与一次性初始化

静态存储区（`Static[idx]`）可用作原子变量，支持 release-store / acquire-load / CAS：

```c
woort_IR_ASTORE(f, si, src);    /* atomic store（release） */
woort_IR_ALOAD(f, dst, si);     /* atomic load（acquire）  */
woort_IR_CAS(f, si, expected, desired);  /* CAS：si==expected 则写 desired */
```

线程安全的「一次性初始化」可用 `woort_IR_jifinited`。它把 `Static[cond_idx]` 当作三态标志（0=未初始化、1=初始化中、2=已完成）：

* `flag == 2`：跳转到 `target`；
* `flag == 0`：CAS 0→1 成功则顺序执行（调用方随后发射初始化代码）；
* `flag == 1` 或 CAS 失败：自旋（带 GC 检查点）直到 `flag == 2`，然后跳转。

```c
woort_IR_jifinited(f, cond_idx, target);
```

### 陷阱与 Panic

```c
woort_IR_debugtrap(f);          /* 发射 DEBUGTRAP：有调试器时停在这里，没有时什么都不做 */
woort_IR_panic(f, msg);         /* 带字符串消息 panic，触发 ABORT */
```

## 源码位置（srcloc）

IR 支持把源码位置关联到每条指令，用于调试与错误定位。编译期维护一个**源码位置栈**：

```c
const char* path = woort_IRCompiler_intern_string(&irc, "fib.wo");

woort_IRFunction_push_srcloc(f, path,
    /*begin_line=*/10, /*begin_column=*/5,
    /*end_line=*/10,   /*end_column=*/20);
    woort_IR_ADDI(f, sum, r1, r2);   /* 关联到上面的 srcloc */
woort_IRFunction_pop_srcloc(f);
```

* 栈为空时发射的指令无源码信息（`m_srcloc_index = WOORT_SRCLOC_INVALID_INDEX`）。
* `finish()` 阶段会把每个函数的源码映射合并到 `CodeEnv` 的 PDB 中，可通过 `woort_CodeEnv_find_srcloc_by_offset()` 查询。

局部变量名可通过 `woort_IRFunction_record_local_var(f, name, ir_value)` 记录，`finish` 后转移到 PDB 供调试器显示。记录过的寄存器始终留着变量的当前值：读它的 `MOV` 不会被并进写它的指令。登记的也可以是参数或捕获值的槽（IRv2 的 `woort_IRv2_set_debug_name()` 这样做）：函数里没有指令写这种槽，不涉及 `MOV` 的合并。

这样登记的变量在调试信息里是一条覆盖整个函数的位置区间（`woort_VarLocation_t`，`src/woort_ir_srcloc.h`）：停在本函数的任何指令上，值都在那个寄存器的栈槽里。栈槽随用随弃的代码（IRv2 的 SSA 模式，见 [irv2.md](./irv2.md#调试信息里的变量位置)）没有这样一个槽，由上层算出每个停点上值在哪：`woort_IRFunction::m_debug_track` 是留给上层的钩子，栈槽分配与 `MOV` 合并之后调用，往 `woort_IRFunction::m_var_locations` 里追加区间，两端是 LIR 指令下标；发射之后 LIR 把两端换成字节码偏移（算上跳转展开），把栈槽偏移换成运行期的实际偏移（`_woort_IR_fact_offset`：深槽让开临时槽 `-126`/`-127`/`-128` 之后的落位），与 `record_local_var` 的记录一起转移进 PDB。调试器只认区间包含停点的条目；两头都是 0 的条目只有名字（这个变量在整个函数里都没有位置）。

每个函数都进 CodeEnv 的函数边界表（JIT 按它枚举函数）；源码映射只收函数通过源码位置栈关联的位置，没有压过源码位置的函数没有源码映射条目，边界照旧在。

## 示例代码：递归 Fibonacci

```c
woort_IRCompiler irc;
_woort_IRCompiler_init(&irc);

woort_IRConstantIndex c2   = woort_IRCompiler_add_constant(&irc);
woort_IRConstantIndex c1   = woort_IRCompiler_add_constant(&irc);
woort_IRConstantIndex cfib = woort_IRCompiler_add_constant(&irc);
woort_IRConstantIndex cn   = woort_IRCompiler_add_constant(&irc);

/* ====== func fib(n: int) => int ====== */
woort_IRFunction* f_fib;
woort_IRCompiler_add_function(&irc, /*param_count=*/1, /*captured_count=*/0, &f_fib);
{
    woort_IRValue* n_arg = woort_IRFunction_get_argument(f_fib, 0);
    const woort_IRValue* v2 = woort_IRFunction_fetch_const(f_fib, c2);
    const woort_IRValue* v1 = woort_IRFunction_fetch_const(f_fib, c1);
    woort_IRValue* tmp1 = woort_IRFunction_new_vreg(f_fib);
    woort_IRValue* tmp2 = woort_IRFunction_new_vreg(f_fib);
    woort_IRValue* r1   = woort_IRFunction_new_vreg(f_fib);
    woort_IRValue* r2   = woort_IRFunction_new_vreg(f_fib);
    woort_IRValue* sum  = woort_IRFunction_new_vreg(f_fib);

    woort_IRLabel* L_base = woort_IRFunction_new_label(f_fib);

    woort_IR_jcc_lt(f_fib, n_arg, v2, L_base);  /* if (n < 2) goto base */

    /* 递归分支 */
    woort_IR_SUBI(f_fib, tmp1, n_arg, v1);       /* tmp1 = n - 1 */
    woort_IR_SUBI(f_fib, tmp2, n_arg, v2);       /* tmp2 = n - 2 */

    woort_IR_PUSHCHK(f_fib, tmp1);
    woort_IR_CALLNWO(f_fib, cfib, 1, r1);        /* r1 = fib(n-1) */

    woort_IR_PUSHCHK(f_fib, tmp2);
    woort_IR_CALLNWO(f_fib, cfib, 1, r2);        /* r2 = fib(n-2) */

    woort_IR_ADDI(f_fib, sum, r1, r2);           /* sum = r1 + r2 */
    woort_IR_ret(f_fib, sum);

    /* 基本情况：return n */
    woort_IR_bind(f_fib, L_base);
    woort_IR_ret(f_fib, n_arg);
}

/* ====== func main() => void ====== */
woort_IRFunction* f_main;
woort_IRCompiler_add_function(&irc, /*param_count=*/0, /*captured_count=*/0, &f_main);
{
    const woort_IRValue* vn = woort_IRFunction_fetch_const(f_main, cn);
    woort_IRValue* result = woort_IRFunction_new_vreg(f_main);

    woort_IR_PUSHCHK(f_main, vn);
    woort_IR_CALLNWO(f_main, cfib, 1, result);
    woort_IR_ret(f_main, result);
}

woort_CodeEnv* cenv;
woort_IRCompiler_finish(&irc, &cenv);

/* 填充常量池（写屏障要求调用方处在 GC 作用域里：有 VM 在运行，或持标记同步锁） */
bool locked = woort_GC_sync_marking_lock();   /* 当前线程有 VM 在运行时返回 false */
woort_CodeEnv_set_const_int(cenv, c2, 2);
woort_CodeEnv_set_const_int(cenv, c1, 1);
woort_CodeEnv_set_const_script_function(cenv, cfib, cenv->m_code_begin + f_fib->m_code_offset);
woort_CodeEnv_set_const_int(cenv, cn, 10);
if (locked) woort_GC_sync_marking_unlock();

/* 执行（详见 runtime.md） */
woort_VMRuntime* vm;
woort_VMRuntime_create(&vm);
woort_VMRuntime_swap(vm);
/* ... 通过 woort_bootup / woort_invoke 调用 main ... */
woort_VMRuntime_swap(NULL);
woort_VMRuntime_destroy(vm);
```

## 示例代码：循环求和（MOV 替代 PHI）

```c
/*
 * func sum_1_to_n(n: int) => int {
 *     i = 1; acc = 0;
 *     while (i <= n) { acc += i; i += 1; }
 *     return acc;
 * }
 */
woort_IRFunction* f;
woort_IRCompiler_add_function(&irc, /*param_count=*/1, /*captured_count=*/0, &f);
{
    woort_IRValue* n_arg = woort_IRFunction_get_argument(f, 0);
    const woort_IRValue* v0 = woort_IRFunction_fetch_const(f, c0);  /* 常量 0 */
    const woort_IRValue* v1 = woort_IRFunction_fetch_const(f, c1);  /* 常量 1 */
    woort_IRValue* i   = woort_IRFunction_new_vreg(f);   /* 可变：循环计数器 */
    woort_IRValue* acc = woort_IRFunction_new_vreg(f);   /* 可变：累加器 */

    woort_IRLabel* L_header = woort_IRFunction_new_label(f);
    woort_IRLabel* L_exit   = woort_IRFunction_new_label(f);

    /* 初始化循环变量 */
    woort_IR_MOV(f, i, v1);          /* i = 1   */
    woort_IR_MOV(f, acc, v0);        /* acc = 0 */

    /* 循环头 */
    woort_IR_bind(f, L_header);
    woort_IR_jcc_gt(f, i, n_arg, L_exit);  /* if (i > n) goto exit */

    /* 循环体 */
    woort_IR_ADDI(f, acc, acc, i);        /* acc += i */
    woort_IR_ADDI(f, i, i, v1);           /* i += 1   */
    woort_IR_jmp(f, L_header);

    /* 退出 */
    woort_IR_bind(f, L_exit);
    woort_IR_ret(f, acc);
}
```

## `finish()` 内部处理流程

`woort_IRCompiler_finish()` 对每个函数执行以下分析与代码生成：

1. **源码位置去重**：把编译期 `push_srcloc` 产生的 `woort_SourceLocation` 去重合并到 `m_source_locations`。
2. **Label → Block 切分**：根据 Label 绑定点和跳转指令自动切分基本块，构建 CFG。
3. **活跃性分析**：标准的迭代数据流分析（USE/DEF → LIVE_IN/LIVE_OUT）。`CONST` 源的 vreg 不参与 bitset 活跃性。
4. **常量直连标记**：检查 `CONST` vreg 是否仅被一条支持直连的指令（`PUSHCHK`/`RET`/`CALL`）使用，标记为 `m_is_const_direct`（发射 `PUSHCCHK`/`RETVC`/`CALLC`）。
5. **栈槽分配**：线性扫描算法，活跃区间不重叠的普通 vreg 共享栈槽。`CONST` vreg 跳过。函数带有操作数窗口时（IRv2），帧的大小把窗口计算在内，窗口的槽紧挨着入口 `PUSHRCHK` 之后的 `sp`。
6. **Dominator 分析 + 循环检测**：Cooper-Harvey-Kennedy 算法构建支配树，检测自然循环。
7. **常量加载放置**：为非 const_direct 的 `CONST` vreg 分配独立栈槽，将 `LOAD` 放置到使用点的公共支配者处；循环内的常量加载提升到循环外。
8. **单用途结果的 MOV 并进生产者**：当一条 `MOV`（`MOV c = t`）读取的虚拟寄存器 `t` 的所有到达定义都只被这条 `MOV` 消费时，让这些生产者直接写 `c`，那条 `MOV` 去掉（支持跨基本块、多分支合流的多生产者以及迭代折叠 MOV 链）。指令的位置不变，所以会陷入的指令（除法、下标读取）和调用之后取的结果（`RESULTNP`）也可以这样改写；IRv2 的下沉是把指令挪到使用处，两者互补。要满足的条件：
    * 沿 CFG 从 `MOV` 反向搜索 `t` 的所有到达定义，每条从函数入口到该 `MOV` 的路径都必须先经过一个合法生产者，且中途不能绕回该 `MOV` 本身；
    * 生产者到 `MOV` 之间的任意路径上（含跨入块头部发射的常量加载）没有调用、容器构造、压栈/弹栈、解包、`CAS`、`PACKARG`、`DEBUGTRAP`、`PANIC` 等屏障指令，也没有任何指令读写 `c` 所在的栈槽——按栈槽而不是按虚拟寄存器判断，活跃区间不重叠的 vreg 共用栈槽；
    * 生产者不能是上述带目的地的屏障指令（`CAS` 的目的地同时是它的输入），调用除外；
    * 从每个生产者之后沿 CFG 正向检查：`t` 在被重定义之前不会到达该 `MOV` 之外的任何读取（允许同一可变 vreg 在不重叠区段复用），且离开生产者的**所有**路径（含不经过该 `MOV` 的分叉路径与循环回边）在到达该 `MOV`、被完全覆写或函数返回之前都不读 `c` 所在的栈槽、也不经过屏障指令。

   生产者先读完源再写目的地，所以 `c` 所在的栈格恰好也是生产者的源没有关系（发射层会选复合形式，`a /= b`；若有循环回边让生产者再次执行并读该槽，正向检查会拦住）。`c` 超出生产者的编码范围时，发射层照常经过临时槽再搬回去。这一步在栈槽分配之后做，只改写入目标，不改栈槽分配。各种边界情形见 `test/test_ir_mov_fold.c`。
9. **超指令合并**（运行时选项 `--woort-optimize-super-instruction <0|1>`，默认只在 Release 构建打开）：在同一个块里找两种形状，把两条指令换成一条超级指令（`SUPER` 指令组，见 [opcodes.md](./opcodes.md)）。
    * `LDIDSTRUCT a = st.n` 之后的 `ADDI`、`SUBI`、`MULI`、`ADDR`、`SUBR`、`MULR` 以 `a` 为一个操作数，`a` 在整个函数里只被这条算术读，字段号不超过 1023：换成 `LDIDSTEX*`，读取挪到算术的位置。加与乘允许字段在任意一边，减只有「字段 − 右操作数」。`st` 改在算术处才读，所以从读取到算术之间不能有指令写 `st` 所在的栈槽（按栈槽判断，不按虚拟寄存器：`st` 若到读取就不再有人读，它的槽可能已经分给别的寄存器）。字段也改到那时才读，所以中间也不能有调用，不能有写这个字段的 `SDIDSTRUCT`（结构体经别的寄存器别名时认不出来，同一个下标的都算）。
    * `VECLEN`、`MAPLEN`、`STRLEN`、`VECEMPTY`、`MAPEMPTY` 读的寄存器只被它读，来自常量，或者来自一条 `LOAD` / `LOADCONST`：换成 `LDEX*`，直接读 `G`，加载去掉（常量在块头的加载记录一并删除）。`LOAD` 读的是静态槽时，中间不能有调用，也不能有写这个槽的指令。

   调试变量的寄存器与操作数窗口的槽不参与：前者的值要留给调试器读，后者会被消费指令隐式地读。这一步同样在栈槽分配之后做，只删指令、把一条指令换成另一条，不改任何寄存器的栈槽。
10. **字节码发射**：逐指令翻译 IR → 字节码，自动选择 compound 指令和最优编码宽度。`CONST` vreg 自动产生 `PUSHCCHK`/`RETVC`/`LOAD`。
11. **跳转修补**：解析 Label 地址，选择 `JFWD`/`JBCK` 编码，处理 offset overflow 扩展。

## 注意事项

* `fetch_const` 返回的 const IRValue* 代表不可变常量，**不应**作为指令的 `dst`。可变变量用 `new_vreg` 创建，通过 `woort_IR_MOV` 从常量初始化。
* 同一 `const_index` 多次调用 `fetch_const` 返回相同指针（天然去重）。
* 常量值的加载时机由框架自动决定：单次用于 `PUSHCHK`/`RET`/`CALL` 时直接特化指令；多次使用时在最优位置放置 `LOAD`。
* `CALLNWO/CALLNFP/CALLNJIT/CALL` 的 `argc` 表示调用前已压入栈的实参数量：`argc` 为 1 到 255 时生成 `RESULT`（取返回值并弹出实参），为 0 时生成 `RESULTNP`（只取返回值），超过 255 时生成 `RESULTNP` 加一条 `POPR`。
* 如果调用的 `dst` 为 `NULL`，则不生成 `RESULT`，直接 `POPR`；`argc` 也是 0 时什么都不发。
* 所有指令发射函数返回 `bool`，`false` 表示 OOM。
* `finish()` 后，每个函数的 `m_code_offset` / `m_code_length` 可用，用于定位它在 `CodeEnv->m_code_begin` 中的位置。
* 常量池的实际值要在 `finish()` 之后通过 `woort_CodeEnv_set_const_*` 填充，每个槽写一次；写屏障要求调用方处在 GC 作用域里（有 VM 在运行，或持有 `woort_GC_sync_marking_lock()`；已废弃的 `woort_CodeEnv_lock()` 转发到它）。
