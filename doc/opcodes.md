# WooRT 指令集参考

本文档整理 WooRT 虚拟机的所有指令，按功能分组。权威定义见 [`src/woort_opcode.h`](../src/woort_opcode.h)（主指令枚举）与 [`src/woort_opcode_formal.h`](../src/woort_opcode_formal.h)（编码格式宏）。

## 栈模型

```
sp      |                        | < 下一个值压入位置
        |~~~~~~~~~~~~~~~~~~~~~~~|
...     |                        |
        |_______________________|
sb      |_______________________| < 闭包捕获解包位置（如果是闭包）
sb + 1  |__ CALLWAY & BPOFFSET __|
sb + 2  |____ RETURN ADDRESS ____| < * 返回值存储位置
sb + 3  |_____ ARGUMENT 0 ______| < 变长参数数量（如果是变长参数函数）
sb + 4  |_____ ARGUMENT 1 ______|
```

* 所有字节码中的栈偏移都是相对 `m_sb` 的有符号偏移。`sb+3+idx` 是第 idx 个参数。
* 闭包函数的捕获变量从 `sb-1` 开始向下排布：`sb-(1+idx)` 是第 idx 个 upvalue。

## 操作数符号

| 符号 | 含义 |
|------|------|
| `S8`/`S16`/`S32` | 有符号栈偏移（8/16/32 位） |
| `U8`/`U16` | 无符号偏移量（用于条件跳转距离） |
| `C16`/`C18`/`C24`/`C26`/`C32` | 常量区索引 |
| `N8`/`N10`/`N24`/`N32` | 计数/数量（无符号） |
| `T4`/`T8` | 类型标识（见下） |
| `BA26` | 绝对跳转地址（26 位） |
| `R_M_S8`/`R_M_S16` | 读操作数，对应容器会被修改 |

### 操作数属性

| 属性 | 说明 |
|------|------|
| `R_ONLY` | 只读操作数 |
| `W_ONLY` | 只写操作数 |
| `R_M` | 读操作数，对应的容器值将被修改 |
| `R_W` | 既读又写（复合赋值目标） |

**重要**：所有指令的读操作总是发生在写操作之前，目的操作数可以与源操作数重叠。

### 类型标识 T 的取值

`T8`/`T4` 用于动态类型相关的指令，取值与 `woort_BoxValueType` 一致：

| 值 | 含义 |
|----|------|
| `0` (`0b000`) | GCUNIT（GC 对象：string/vec/map/struct/closure/gchandle/扩展装箱） |
| `1` (`0b001`) | REAL（内联 Float63，或扩展装箱实数） |
| `2` (`0b010`) | INT（内联 Int62，或扩展装箱整数） |
| `4` (`0b100`) | BOOL（内联 Bool） |

> 装箱方案详见 [values.md](./values.md)。

---

## 字节码格式

每条字节码为 32 位，结构如下：

```
|__Main_Command(6bits)___|__Mode_(2bits)__|__A_(8bits)__ _|__B_(8bits)____|__C_(8bits)____|__EX_(32bits)__|
```

* `OP6`：主指令（6 位，最多 64 条主指令）。
* `M2`：模式选择（2 位，区分同一主指令下的 4 个变体）。
* `A8`/`B8`/`C8`：三个 8 位操作数字段。
* `EX`：可选的 32 位扩展操作数（紧跟主指令字之后的第二个 32 位字）。带 `EX` 的指令在 `opcode.h` 中以 `|_______X_______|` 标注。

下文的「格式」列给出该指令使用的字段组合（如 `MAB18_C8` 表示 mode+A+B 共 18 位作一个操作数，C 占 8 位）。

### 格式构造宏

使用 `_woort_OpCodeFormal_cons(FORMAL, ...)` 宏构造字节码（定义见 `woort_opcode_formal.h`）。`FORMAL` 取下列值之一：

| 格式名 | 字段布局 | 典型用途 |
|--------|----------|----------|
| `OP6` | OP6 | 无操作数（暂无指令使用） |
| `OP6_M2` | OP6 + M2 | 仅模式选择（RET mode=0） |
| `OP6_MABC26` | OP6 + M2+A8+B8+C8（26 位） | 常量索引/绝对跳转地址 |
| `OP6_MAB18_C8` | OP6 + (M2+A8+B8) + C8 | 18 位常量索引 + 8 位偏移 |
| `OP6_M2_ABC24` | OP6 + M2 + (A8+B8+C8) | 模式 + 24 位计数/偏移 |
| `OP6_M2_BC16` | OP6 + M2 + (B8+C8) | 模式 + 16 位偏移 |
| `OP6_M2_A8_BC16` | OP6 + M2 + A8 + (B8+C8) | 模式 + 8 位 + 16 位偏移 |
| `OP6_M2_A8_B8_C8` | OP6 + M2 + A8 + B8 + C8 | 三个独立 8 位偏移；SUPER 族 C8 为超指令编码 |
| `OP6_M2_AB16_C8` | OP6 + M2 + (A8+B8) + C8 | SUPER 的 LDEX 族：16 位目标栈槽 + C8 超指令编码 |
| `OP6_M2_B8_C8` | OP6 + M2 + B8 + C8 | 模式 + 两个 8 位偏移 |
| `OP6_MA10_BC16` | OP6 + (M2+A8=10 位) + (B8+C8) | 10 位计数 + 16 位偏移 |
| `OP6_MA10_B8_C8` | OP6 + (M2+A8=10 位) + B8 + C8 | 10 位计数 + 两个 8 位偏移；SUPER 的 LDIDSTEX 族：字段下标 N10 + 右操作数 S8 + 超指令编码 |

示例：

```c
_woort_OpCodeFormal_cons(OP6_M2, WOORT_OPCODE_RET, 0)              /* RET（无返回值） */
_woort_OpCodeFormal_cons(OP6_MABC26, WOORT_OPCODE_CALLNFP, 4)      /* 调用 G[4] */
_woort_OpCodeFormal_cons(OP6_MAB18_C8, WOORT_OPCODE_LOAD, 0, 0)    /* LOAD G[0] → [SB+0] */
_woort_OpCodeFormal_cons(OP6_M2_ABC24, WOORT_OPCODE_PUSHCHK, 0, 5) /* PUSHRCHK 5 */
_woort_OpCodeFormal_cons(OP6_M2_A8_B8_C8, WOORT_OPCODE_OPIASMD, 0, -4, -3, -4) /* ADDI */
```

> 便捷封装宏（`_woort_OpCode_LOAD`、`_woort_OpCode_PUSHRCHK` 等）定义在 `src/woort_opcode_builder.h` 中。

---

## 1. 空操作（已移除）

`WOORT_OPCODE_NOP` 已移除，该主指令族释放给后续指令；其余指令的枚举依次前移，释放出的最后一个编码（63）由 `WOORT_OPCODE_SUPER` 占用（见 §24）。低级 IR 的 `woort_IR_NOP` 与 IRv2 的 `woort_IRv2_nop` 接口保留（已弃用），但为空函数，不发射任何指令。

---

## 2. 数据加载/存储

### 2.1 常量区加载/存储（LOAD / STORE）

| 变体 | 格式 | 操作数 | 说明 |
|------|------|--------|------|
| `LOAD` | `OP6_MAB18_C8` | R_ONLY C18 → W_ONLY S8 | `G[c18] → [SB+s8]` |
| `STORE` | `OP6_MAB18_C8` | W_ONLY C18 ← R_ONLY S8 | `[SB+s8] → G[c18]` |

### 2.2 扩展加载/存储（LDSTEX，带 EX）

支持 32 位常量索引与 16 位栈偏移；mode 2/3 复用为 pvalue 指针的解引用加载/存储。

| 变体 | Mode | 字段 | 说明 |
|------|------|------|------|
| `LOADEX` | 0 | R_ONLY C32 (EX), W_ONLY S16 | `G[c32] → [SB+s16]` |
| `STOREEX` | 1 | R_ONLY C32 (EX), W_ONLY S16 | `[SB+s16] → G[c32]` |
| `LOADPVALUE` | 2 | W_ONLY S8, R_ONLY S16 | `[SB+s8] = *[SB+s16].m_pvalue`（解指针加载）|
| `STOREPVALUE` | 3 | R_ONLY S8, R_ONLY S16 | `*[SB+s16].m_pvalue = [SB+s8]`（解指针存储，**带写屏障**）|

> `LOADPVALUE`/`STOREPVALUE` 操作的是栈槽的 `m_pvalue` 字段（指向另一个 `woort_Value` 的 GC 指针，见 [values.md](./values.md)）。`STOREPVALUE` 走混合写屏障，因为目标单元会被原地修改。`MKPVALUE`（§15.4）用于创建这种 pvalue 盒子。

### 2.3 静态区加载/存储（LOAD/STORE，STATIC 段）

静态存储区（Static）与常量区共用 `G[idx]` 寻址空间，但由 `IR_LOAD`/`IR_STORE`（绑定 `woort_IRStaticIndex`）发射，运行时语义为读/写可变全局。

### 2.4 栈间移动（MOV）

在栈位置之间复制值。

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `MOVLD` | 0 | W_ONLY S8 ← R_ONLY S16 | 16 位偏移 → 8 位偏移 |
| `MOVST` | 1 | R_ONLY S8 → W_ONLY S16 | 8 位偏移 → 16 位偏移 |
| `MOVLDEXT` | 2 | W_ONLY S16 ← R_ONLY S32 (EX) | 32 位偏移 → 16 位偏移 |
| `MOVSTEXT` | 3 | R_ONLY S16 → W_ONLY S32 (EX) | 16 位偏移 → 32 位偏移 |

---

## 3. 栈操作

### 3.1 压栈并检查溢出（PUSHCHK）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `PUSHRCHK` | 0 | N24 | 预留 N 个栈槽（栈检查） |
| `PUSHSCHK` | 1 | R_ONLY S16 | 从栈偏移压入（栈检查） |
| `PUSHCCHK` | 2 | R_ONLY C24 | 从常量区压入（栈检查） |
| `PUSHCCHKEXT` | 3 | R_ONLY C32 (EX) | 从常量区压入（32 位索引，栈检查） |

### 3.2 弹栈（POP）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `POPR` | 0 | N24 | 弹出 N 个值，释放空间 |
| `POPS` | 1 | R_ONLY S16 | 弹出到栈偏移 |
| `POPC` | 2 | R_ONLY C24 | 弹出到常量区 |
| `POPCEXT` | 3 | R_ONLY C32 (EX) | 弹出到常量区（32 位索引） |

---

## 4. 整数除法安全检查（CHKDIVI）

> **新增指令组**。配合 `DIVI`/`MODI` 使用，在除法前检查会导致未定义行为的输入。

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `CHKDIVIL` | 0 | R_ONLY S16 | 检查被除数是否为 `INT64_MIN`（溢出） |
| `CHKDIVIR` | 1 | R_ONLY S16 | 检查除数是否为 `0` 或 `-1` |
| `CHKDIVIRZ` | 2 | R_ONLY S16 | 检查除数是否为 `0` |
| `CHKDIVILR` | 3 | R_ONLY S8, R_ONLY S16 | 同时检查除数 S8 与被除数 S16 |

检查失败时触发 panic（`ABORT`）。

---

## 5. 类型转换

### 5.1 整数转换（CASTI）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `ITORST` | 0 | R_ONLY S8 → W_ONLY S16 | 整数 → 实数 |
| `ITORLD` | 1 | R_ONLY S16 → W_ONLY S8 | 整数 → 实数 |
| `ITOSST` | 2 | R_ONLY S8 → W_ONLY S16 | 整数 → 字符串 |
| `ITOSLD` | 3 | R_ONLY S16 → W_ONLY S8 | 整数 → 字符串 |

### 5.2 实数转换（CASTR）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `RTOIST` | 0 | R_ONLY S8 → W_ONLY S16 | 实数 → 整数 |
| `RTOILD` | 1 | R_ONLY S16 → W_ONLY S8 | 实数 → 整数 |
| `RTOSST` | 2 | R_ONLY S8 → W_ONLY S16 | 实数 → 字符串 |
| `RTOSLD` | 3 | R_ONLY S16 → W_ONLY S8 | 实数 → 字符串 |

### 5.3 动态类型转换（CASTX）

> **新增指令组**。处理装箱值与标量/字符串之间的转换。

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `CASTSTO` | 0 | T8, R_ONLY S8 → W_ONLY S8 | 字符串 → 标量（类型 T） |
| `CASTSFROM` | 1 | T8, R_ONLY S8 → W_ONLY S8 | 标量（类型 T） → 字符串 |
| `CASTDYN` | 2 | T8, R_ONLY S8 → W_ONLY S8 | 动态类型间转换；内容是 nil 时转不成 INT / REAL / BOOL 等（bad cast），只能转成 STRING 或原样取出为 NIL |
| `ASSERTDYN` | 3 | T8, R_ONLY S16 | 断言动态类型为 T，否则 panic |

---

## 6. 函数调用

### 6.1 直接调用

| 指令 | 格式 | 操作数 | 说明 |
|------|------|--------|------|
| `CALLNWO` | `OP6_MABC26` | R_ONLY C26 | 调用脚本函数（NEAR，不发生 FAR_CALL） |
| `CALLNFP` | `OP6_MABC26` | R_ONLY C26 | 调用原生函数指针 |
| `CALLNJIT` | `OP6_MABC26` | JIT26 | 调用 JIT 编译函数（**操作数为 `CodeEnv::m_jit_functions` 下标**，不再是常量池 cidx）|

> **CALLNJIT 语义变更**：自 v1.0.6.x 起，`CALLNJIT` 的操作数不再编码常量池索引，而是 `CodeEnv::m_jit_functions` 数组的下标。这使 JIT 后端可以提前分配函数槽并嵌入稳定地址。`CALLNWO` 在 JIT 编译时被改写为 `CALLNJIT`，反汇编输出 `JIT[%u]` 而非 `G[%u]`。

### 6.2 间接调用与结果获取（CALL）

`CALLS`/`CALLC` 通过栈或常量区中持有的函数值（脚本/JIT/原生/闭包）调用。调用返回后返回值在栈顶（`sp[0]`），由同族的 `RESULT`/`RESULTNP` 取走。

| 变体 | Mode | 格式 | 操作数 | 说明 |
|------|------|------|--------|------|
| `CALLS` | 0 | `OP6_M2_BC16` | R_ONLY S16 | 从栈偏移调用 |
| `CALLC` | 1 | `OP6_M2_ABC24` | R_ONLY C24 | 从常量区调用 |
| `RESULT` | 2 | `OP6_M2_A8_BC16` | N8, W_ONLY S16 | 将栈顶值复制到 `[SB+s16]`，并弹出 N 个值（已消费的实参） |
| `RESULTNP` | 3 | `OP6_M2_BC16` | W_ONLY S16 | 将栈顶值复制到 `[SB+s16]`，不弹栈 |

> `RESULTNP` 即弹栈数为 0 的 `RESULT`，两者派发到同一个处理分支，反汇编统一输出 `RESULT`（`RESULTNP` 显示为 `POP 0`）。
>
> 编译器的发射规则：实参数为 1 到 255 时发 `RESULT`（计数只有 8 位）；没有实参时发 `RESULTNP`；更多时发 `RESULTNP` 加一条 `POPR`。

---

## 7. 返回指令（RET）

### 7.1 返回

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `RET` | 0 | — | 无返回值返回 |
| `RETVS` | 1 | R_ONLY S16 | 从栈偏移取返回值 |
| `RETVC` | 2 | R_ONLY C24 | 从常量区取返回值 |
| `POPRS` | 3 | R_ONLY S16 | **动态弹栈**（见 §7.2） |

### 7.2 动态弹栈（POPRS）

> 此变体借放在 RET 指令组中，但**不是**返回指令。它从栈偏移读取一个整数值作为数量 N，弹出 N 个值。用于变长参数处理等「弹栈数量运行时才确定」的场景。

### 7.3 结果获取

取调用结果的 `RESULT`/`RESULTNP` 属于 `CALL` 指令族，见 §6.2。

---

## 8. 跳转指令

### 8.1 无条件跳转

| 指令 | 格式 | 操作数 | 说明 |
|------|------|--------|------|
| `JFWD` | `OP6_MABC26` | BA26 | 向前无条件跳转 |
| `JBCK` | `OP6_MABC26` | BA26 | 向后跳转并触发检查点 |

> `JFWD`/`JBCK` 是 IR `jmp` 在发射阶段根据方向自动选择的结果。`JBCK`（回跳）同时充当 GC/中断检查点；向前跳转 `JFWD` 在需要时也会插入检查点。

### 8.2 条件跳转（JFWDCND / JBCKCND）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `JFWDNZ` / `JBCKNZ` | 0 | R_ONLY S8, U16 | 非零则跳转 |
| `JFWDZ` / `JBCKZ` | 1 | R_ONLY S8, U16 | 为零则跳转 |
| `JFWDEQ` / `JBCKEQ` | 2 | R_ONLY S8, R_ONLY S8, U8 | 相等则跳转 |
| `JFWDNEQ` / `JBCKNEQ` | 3 | R_ONLY S8, R_ONLY S8, U8 | 不等则跳转 |

`JFWD*` 向前跳转；`JBCK*` 向后跳转并带检查点。

### 8.3 整数比较跳转（JFDCMP / JBCKCMP）

比较后跳转，操作数顺序为 `a, b, distance`。

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `JFWDLT` / `JBCKLT` | 0 | R_ONLY S8, R_ONLY S8, U8 | 小于则跳转 |
| `JFWDGT` / `JBCKGT` | 1 | R_ONLY S8, R_ONLY S8, U8 | 大于则跳转 |
| `JFWDEL` / `JBCKEL` | 2 | R_ONLY S8, R_ONLY S8, U8 | 小于等于则跳转 |
| `JFWDEG` / `JBCKEG` | 3 | R_ONLY S8, R_ONLY S8, U8 | 大于等于则跳转 |

---

## 9. 容器创建

本节的构造指令都先把栈上的元素读完，最后才写目的槽，所以**目的槽可以与元素槽重叠**。例如 `MKVECNP 2` 读取 `sp+1`、`sp+2` 两格，把目的槽定在 `sp+2` 所在的格上，得到的是两个元素组成的向量，而不是一个含着自身的向量。构造过程中可能因内存不足让出虚拟机、触发一轮 GC，正在构造的容器此时不依赖目的槽保活（见 [gc.md · 两阶段分配模式](./gc.md#两阶段分配模式必需)），解释器与 JIT 的行为一致。

### 9.1 创建容器（CONS）

从栈顶弹出元素创建容器。元素按调用约定预先压栈。

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `MKVEC` | 0 | N8, W_ONLY S16 | 创建向量，弹出 N 个元素 |
| `MKMAP` | 1 | N8, W_ONLY S16 | 创建映射，弹出 N×2 个键值对 |
| `MKSTRUCT` | 2 | N8, W_ONLY S16 | 创建结构体，弹出 N 个字段 |
| `MKUNION` | 3 | N8, R_ONLY S8, W_ONLY S8 | 创建联合，N 为 id，S8 为负载 |

### 9.2 扩展创建容器（CONSEX）

支持更大数量（32 位计数）。

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `MKVECEXT` | 0 | W_ONLY S16, N32 | 创建向量（32 位计数） |
| `MKMAPEXT` | 1 | W_ONLY S16, N32 | 创建映射（32 位计数） |
| `MKSTRUCTEXT` | 2 | W_ONLY S16, N32 | 创建结构体（32 位计数） |
| `MKUNIONEXT` | 3 | R_ONLY S8, W_ONLY S16, N32 | 创建联合（32 位 id） |

### 9.3 创建闭包（MKCLOSURE）

| 指令 | 格式 | 操作数 | 说明 |
|------|------|--------|------|
| `MKCLOSURE` | `OP6_MA10_BC16` + EX | N10, W_ONLY S16, R_ONLY C32 | 创建闭包，捕获 N 个变量，函数索引 C32 |

### 9.4 不弹栈的构造（CONSNP）

与 `MKVEC`/`MKMAP`/`MKSTRUCT`/`MKCLOSURE` 读取相同的栈顶元素，区别仅在于**执行后不弹出它们**：`sp` 保持不变，元素留在栈上，何时弹出由后续指令决定。

数量上限为 255：`MKVECNP`/`MKMAPNP`/`MKSTRUCTNP` 是一字指令，操作数布局与对应的原指令相同；`MKCLOSURENP` 与 `MKCLOSURE` 一样带一个 EX 字放函数索引。元素更多的构造不采用预留栈槽的方式，仍使用 `MKVECEXT` 等原指令。

| 变体 | Mode | 格式 | 操作数 | 说明 |
|------|------|------|--------|------|
| `MKVECNP` | 0 | `OP6_M2_A8_BC16` | N8, W_ONLY S16 | 创建向量，读取 N 个元素，不弹出 |
| `MKMAPNP` | 1 | `OP6_M2_A8_BC16` | N8, W_ONLY S16 | 创建映射，读取 N×2 个键值对，不弹出 |
| `MKSTRUCTNP` | 2 | `OP6_M2_A8_BC16` | N8, W_ONLY S16 | 创建结构体，读取 N 个字段，不弹出 |
| `MKCLOSURENP` | 3 | `OP6_M2_A8_BC16` + EX | N8, W_ONLY S16, R_ONLY C32 | 创建闭包，捕获 N 个变量，函数索引 C32，不弹出 |

> `woort_IR_MKVECNP` 等接口发射这一族指令，IRv2 的 lowering 把它们用在操作数窗口里（见 [irv2.md · 调用与容器的 lowering](./irv2.md#调用与容器的-lowering操作数窗口)）：作为实参的内层构造直接以外层的实参槽为目的槽，这个槽可以是构造自己的元素槽。

---

## 10. 动态类型操作（DYN）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `BOXDYN` | 0 | T8, R_ONLY S8 → W_ONLY S8 | 将标量值装箱为类型 T 的 DynBox |
| `UNBOXDYN` | 1 | T8, R_ONLY S8 → W_ONLY S8 | 将 DynBox 拆箱（类型不匹配抛异常） |
| `CHECKDYN` | 2 | T8, R_ONLY S8 → W_ONLY S8 | 检查动态类型是否为 T（结果 1/0） |
| `PUSHBOXDYN` | 3 | T8, R_ONLY S16 | 装箱并压入栈顶 |

类型 T 取值见「操作数符号」表（0=GCUNIT，1=REAL，2=INT，4=BOOL）。

---

## 11. 整数算术运算

### 11.1 加减乘除（OPIASMD）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `ADDI` | 0 | R S8, R S8 → W S8 | 整数加法 |
| `SUBI` | 1 | R S8, R S8 → W S8 | 整数减法 |
| `MULI` | 2 | R S8, R S8 → W S8 | 整数乘法 |
| `DIVI` | 3 | R S8, R S8 → W S8 | 整数除法 |

### 11.2 取模与比较（OPIONLG）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `MODI` | 0 | R S8, R S8 → W S8 | 整数取模 |
| `NEGI` | 1 | R S8 → W S16 | 整数取负 |
| `LTI` | 2 | R S8, R S8 → W S8 | 小于比较（结果 1/0） |
| `GTI` | 3 | R S8, R S8 → W S8 | 大于比较（结果 1/0） |

### 11.3 比较运算（OPISREN）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `LEI` | 0 | R S8, R S8 → W S8 | 小于等于 |
| `GEI` | 1 | R S8, R S8 → W S8 | 大于等于 |
| `EQI` | 2 | R S8, R S8 → W S8 | 相等 |
| `NEI` | 3 | R S8, R S8 → W S8 | 不等 |

---

## 12. 实数算术运算

### 12.1 加减乘除（OPRASMD）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `ADDR` | 0 | R S8, R S8 → W S8 | 实数加法 |
| `SUBR` | 1 | R S8, R S8 → W S8 | 实数减法 |
| `MULR` | 2 | R S8, R S8 → W S8 | 实数乘法 |
| `DIVR` | 3 | R S8, R S8 → W S8 | 实数除法 |

### 12.2 取模与比较（OPRONLG）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `MODR` | 0 | R S8, R S8 → W S8 | 实数取模（`fmod`） |
| `NEGR` | 1 | R S8 → W S16 | 实数取负 |
| `LTR` | 2 | R S8, R S8 → W S8 | 小于比较 |
| `GTR` | 3 | R S8, R S8 → W S8 | 大于比较 |

### 12.3 比较运算（OPRSREN）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `LER` | 0 | R S8, R S8 → W S8 | 小于等于 |
| `GER` | 1 | R S8, R S8 → W S8 | 大于等于 |
| `EQR` | 2 | R S8, R S8 → W S8 | 相等 |
| `NER` | 3 | R S8, R S8 → W S8 | 不等 |

---

## 13. 字符串操作

### 13.1 连接与比较（OPSALGS）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `ADDS` | 0 | R S8, R S8 → W S8 | 字符串连接 |
| `LTS` | 1 | R S8, R S8 → W S8 | 小于比较 |
| `GTS` | 2 | R S8, R S8 → W S8 | 大于比较 |
| `LES` | 3 | R S8, R S8 → W S8 | 小于等于比较 |

### 13.2 比较运算（OPSREN）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `GES` | 0 | R S8, R S8 → W S8 | 大于等于比较 |
| `EQS` | 1 | R S8, R S8 → W S8 | 相等比较 |
| `NES` | 2 | R S8, R S8 → W S8 | 不等比较 |
| `<保留>` | 3 | — | — |

---

## 14. 逻辑运算（OPLAONI）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `LAND` | 0 | R S8, R S8 → W S8 | 逻辑与 |
| `LOR` | 1 | R S8, R S8 → W S8 | 逻辑或 |
| `LNOT` | 2 | R S8 → W S16 | 逻辑非 |
| `<保留>` | 3 | — | — |

整数的位运算不在这一族：它们在 [24. 超级指令](#24-超级指令super) 里（`BIT*`）。

---

## 15. 复合赋值运算

复合赋值指令的目标操作数为 `R_W`（既读又写）。

### 15.1 整数复合赋值（OPCIASMD）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `CADDI` | 0 | R S8, R_W S16 | `目标 += 操作数` |
| `CSUBI` | 1 | R S8, R_W S16 | `目标 -= 操作数` |
| `CMULI` | 2 | R S8, R_W S16 | `目标 *= 操作数` |
| `CDIVI` | 3 | R S8, R_W S16 | `目标 /= 操作数` |

### 15.2 实数复合赋值（OPCRASMD）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `CADDR` | 0 | R S8, R_W S16 | 复合加法 |
| `CSUBR` | 1 | R S8, R_W S16 | 复合减法 |
| `CMULR` | 2 | R S8, R_W S16 | 复合乘法 |
| `CDIVR` | 3 | R S8, R_W S16 | 复合除法 |

### 15.3 混合复合赋值（OPCSAIOO）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `CADDS` | 0 | R S8, R_W S16 | 字符串复合连接（`目标 += 操作数`） |
| `CVADDS` | 1 | R S8, R_W S16 | 字符串反向连接（`目标 = 操作数 + 目标`） |
| `CMODI` | 2 | R S8, R_W S16 | 整数复合取模 |
| `CMODR` | 3 | R S8, R_W S16 | 实数复合取模 |

### 15.4 逻辑复合赋值（OPCLAON）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `CLAND` | 0 | R S8, R_W S16 | 复合逻辑与 |
| `CLOR` | 1 | R S8, R_W S16 | 复合逻辑或 |
| `CLNOT` | 2 | R_W S16 | 复合逻辑非 |
| `MKPVALUE` | 3 | R S8, W S16 | **分配 GC 盒并取 pvalue 指针**：`[SB+s16].m_pvalue = new box; *box = [SB+s8]` |

> `MKPVALUE` 借放在 `OPCLAON` 的 mode 3 槽位，但**不是**复合逻辑运算。它分配一个新的 `woort_BoxedExValue_t` 盒（proxy 为 `WOORT_EX_BOX_PROXY`），把 `[SB+s8]` 的值写入盒中，并把盒子的地址作为 `m_pvalue` 写入 `[SB+s16]`。配合 `LOADPVALUE`/`STOREPVALUE`（§2.2）实现 pvalue 指针语义。

---

## 16. 索引加载

向量和映射的拆箱变体按存储的标签解码值，不校验预期类型，所以只在调用方确定元素类型时使用（IRv2 的 `value_type` 是 `INT` / `REAL` / `BOOL`）；类型不确定时用不拆箱的变体（`LDIDVECX`、末尾带结果 `X` 的 `LDIDDICT*`）直接复制存储位，读出原始装箱值。向量下标越界或映射键不存在时仍会报错。

### 16.1 从向量/结构体/字符串加载（LDID）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `LDIDVEC` | 0 | R S8(索引), R S8(向量) → W S8 | 从向量加载值 |
| `LDIDVECX` | 1 | R S8(索引), R S8(向量) → W S8 | 从向量加载到 DynBox |
| `LDIDSTRUCT` | 2 | N8(字段), R S8(结构体) → W S8 | 从结构体加载字段 |
| `LDIDSTRING` | 3 | R S8(字符索引), R S8(字符串) → W S8 | 从字符串加载字符 |

### 16.2 从映射加载（LDIDDICT）

按键类型分类。

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `LDIDDICTI` | 0 | R S8(整数键), R S8(映射) → W S8 | 整数键加载 |
| `LDIDDICTR` | 1 | R S8(实数键), R S8(映射) → W S8 | 实数键加载 |
| `LDIDDICTB` | 2 | R S8(布尔键), R S8(映射) → W S8 | 布尔键加载 |
| `LDIDDICTX` | 3 | R S8(动态键), R S8(映射) → W S8 | 动态类型键加载 |

### 16.3 从映射加载到动态类型（LDIDDICTX）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `LDIDDICTIX` | 0 | R S8, R S8 → W S8 | 整数键加载到 DynBox |
| `LDIDDICTRX` | 1 | R S8, R S8 → W S8 | 实数键加载到 DynBox |
| `LDIDDICTBX` | 2 | R S8, R S8 → W S8 | 布尔键加载到 DynBox |
| `LDIDDICTXX` | 3 | R S8, R S8 → W S8 | 动态键加载到 DynBox |

### 16.4 扩展索引加载（LDIDEX）

支持 16 位栈偏移。注意结构体字段为 N24。

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `LDIDVECEXT` | 0 | R S16(索引), R S16(向量) → W S16 | 从向量加载（扩展） |
| `LDIDVECXEXT` | 1 | R S16(索引), R S16(向量) → W S16 | 从向量加载到 DynBox（扩展） |
| `LDIDSTRUCTEXT` | 2 | N24(字段), R S16(结构体) → W S16 | 从结构体加载（扩展） |
| `LDIDSTRINGEXT` | 3 | R S16(字符索引), R S16(字符串) → W S16 | 从字符串加载（扩展） |

### 16.5 扩展映射加载（LDIDDICTEX / LDIDDICTEXX）

与 16.2/16.3 同构，操作数均为 `R S16(键), R S16(映射) → W S16`，区别仅在键类型（I/R/B/X）和是否装箱到 DynBox。共 8 个变体：

| 指令组 | 变体 |
|--------|------|
| `LDIDDICTEX` (mode 0–3) | `LDIDDICTIEXT`、`LDIDDICTREXT`、`LDIDDICTBEXT`、`LDIDDICTXEXT` |
| `LDIDDICTEXX` (mode 0–3) | `LDIDDICTIXEXT`、`LDIDDICTRXEXT`、`LDIDDICTBXEXT`、`LDIDDICTXXEXT` |

### 16.6 结构体索引装箱（LDIDSTBOX）

读取结构体的指定字段，按 int / real / bool 的 DynBox 格式装箱后**直接写入栈槽，不压栈**（`sp` 不变）。操作数布局与 `LDIDSTRUCT` 相同，装箱方式与 `PUSHIDSTBOXI/R/B`（§19）相同，相当于把 `LDIDSTRUCT` + `BOXDYN` 合成一条指令。

| 变体 | Mode | 格式 | 操作数 | 说明 |
|------|------|------|--------|------|
| `LDIDSTBOXI` | 0 | `OP6_M2_A8_B8_C8` | N8(字段), R S8(结构体) → W S8 | 装箱为整数：`[SB+c8] = box_int([SB+b8].n8)` |
| `LDIDSTBOXR` | 1 | `OP6_M2_A8_B8_C8` | N8(字段), R S8(结构体) → W S8 | 装箱为实数 |
| `LDIDSTBOXB` | 2 | `OP6_M2_A8_B8_C8` | N8(字段), R S8(结构体) → W S8 | 装箱为布尔 |
| `<保留>` | 3 | — | — | — |

> 两个栈偏移只有 8 位，超出时 IR 编译器自动经临时槽中转（`MOVLD` → `LDIDSTBOX*` → `MOVST`）。字段下标同样只有 8 位，更大的结构体仍用 `LDIDSTRUCT` + `BOXDYN`。mode 3 留空，按未知指令处理。

---

## 17. 索引存储

存储类指令的第一个容器操作数为 `R_M`（读且修改）。

### 17.1 存储到向量（STIDVEC）

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `STIDVECI` | 0 | R_M S8(向量), R S8(索引), R S8(整数值) | 存储整数 |
| `STIDVECR` | 1 | R_M S8(向量), R S8(索引), R S8(实数值) | 存储实数 |
| `STIDVECB` | 2 | R_M S8(向量), R S8(索引), R S8(布尔值) | 存储布尔 |
| `STIDVECX` | 3 | R_M S8(向量), R S8(索引), R S8(动态值) | 存储动态类型 |

### 17.2 存储到映射（STIDDICT*）

按「键类型 + 值类型」组合，共 4 组（键 I/R/B/X）× 4 组（值 I/R/B/X）= 16 个变体。命名规律 `STIDDICT<键><值>`，如 `STIDDICTIR` = 整数键、实数值。操作数均为 `R_M S8(映射), R S8(键), R S8(值)`。

> **存储 vs 设置**：`STIDDICT*` 要求键已存在（否则 panic）；`STIDMAP*`（§17.3）在键不存在时创建新条目。

| 指令组 | 变体 |
|--------|------|
| `STIDDICTI` (mode 0–3) | `II`、`IR`、`IB`、`IX` |
| `STIDDICTR` (mode 0–3) | `RI`、`RR`、`RB`、`RX` |
| `STIDDICTB` (mode 0–3) | `BI`、`BR`、`BB`、`BX` |
| `STIDDICTX` (mode 0–3) | `XI`、`XR`、`XB`、`XX` |

### 17.3 设置映射值（STIDMAP*）

语义同 17.2，但键不存在时创建新条目。同样 16 个变体：

| 指令组 | 变体 |
|--------|------|
| `STIDMAPI` (mode 0–3) | `II`、`IR`、`IB`、`IX` |
| `STIDMAPR` (mode 0–3) | `RI`、`RR`、`RB`、`RX` |
| `STIDMAPB` (mode 0–3) | `BI`、`BR`、`BB`、`BX` |
| `STIDMAPX` (mode 0–3) | `XI`、`XR`、`XB`、`XX` |

### 17.4 存储到结构体（STIDSTRUCT）

| 指令 | 格式 | 操作数 | 说明 |
|------|------|--------|------|
| `STIDSTRUCT` | `OP6_MA10_B8_C8` | N10(字段), R_M S8(结构体), R S8(值) | 存储到结构体字段 |

### 17.5 扩展索引存储（STIDEX）

支持 16 位栈偏移和类型编码。

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `STIDVECEXT` | 0 | T8(值类型), R_M S16(向量), R S16(索引), R S16(值) | 存储到向量（扩展） |
| `STIDDICTEXT` | 1 | T4(键)+T4(值), R_M S16(映射), R S16(键), R S16(值) | 存储到映射（扩展） |
| `STIDMAPEXT` | 2 | T4(键)+T4(值), R_M S16(映射), R S16(键), R S16(值) | 设置映射值（扩展） |
| `STIDSTRUCTEXT` | 3 | N24(字段), R_M S16(结构体), R S16(值) | 存储到结构体（扩展） |

类型 T 取值：0=整数，1=实数，2=布尔，3=动态类型（`STIDEX` 专用编码，与 §10 的 T 略有差异）。

---

## 18. 容器解包（UNPACK）

> **已扩展**。原 `UNPACKSTRUCT` 已移除；现在的语义是「按数量解包向量」。

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `UNPACKVEC` | 0 | N8(数量), R_ONLY S16(向量) | 解包向量前 N 个元素，按逆序压栈（作为 `woort_Value`） |
| `UNPACKVECX` | 1 | N8(数量), R_ONLY S16(向量) | 解包向量前 N 个元素到 DynBox，按逆序压栈 |
| `UNPACKVECALL` | 2 | N8, R_ONLY S8(向量) → W_ONLY S8(数量) | 全部解包，实际元素数写入目标 |
| `UNPACKVECXALL` | 3 | N8, R_ONLY S8(向量) → W_ONLY S8(数量) | 全部解包到 DynBox，实际元素数写入目标 |

---

## 19. 结构体索引装箱压栈（PUSHIDSTBOX）

从结构体读取指定字段，装箱为指定类型后压入栈顶。

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `PUSHIDSTRUCT` | 0 | N8(字段), R_ONLY S16(结构体) | 索引字段并原样压栈（`woort_Value`） |
| `PUSHIDSTBOXI` | 1 | N8(字段), R_ONLY S16(结构体) | 索引字段并装箱为整数压栈 |
| `PUSHIDSTBOXR` | 2 | N8(字段), R_ONLY S16(结构体) | 索引字段并装箱为实数压栈 |
| `PUSHIDSTBOXB` | 3 | N8(字段), R_ONLY S16(结构体) | 索引字段并装箱为布尔压栈 |

> 装箱结果写入栈槽而不压栈的版本是 `LDIDSTBOXI/R/B`（§16.6）。

---

## 20. 变长参数收集（PACKARG）

| 指令 | 格式 | 操作数 | 说明 |
|------|------|--------|------|
| `PACKARG` | `OP6_MA10_BC16` | N10(跳过计数), W_ONLY S16(目标) | 从 `SB+3+跳过计数` 处开始收集变长参数，打包成向量存储到目标 |

跳过计数表示需要跳过的固定参数数量。变长参数数量存储在 `SB+3` 处。

参数个数与各个参数都读完之后才写目标，目标槽可以落在被收集的参数之内。

---

## 21. 原子操作（ATOMIC）

> **新增指令组**。对静态存储区 `G[idx]`（32 位索引，位于 EX）执行原子操作。

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `ASTORE` | 0 | R_ONLY S16, W_ONLY C32 (EX) | 原子存储（release 语义）：`G[c32] = [SB+s16]` |
| `ALOAD` | 1 | W_ONLY S16, R_ONLY C32 (EX) | 原子加载（acquire 语义）：`[SB+s16] = G[c32]` |
| `CAS` | 2 | R_ONLY S8, R_W S16, R_W C32 (EX) | 比较并交换：若 `G[c32]==expected` 则写入 `desired` |
| `<保留>` | 3 | — | — |

---

## 22. 一次性初始化守卫（JIFINITED）

| 指令 | 格式 | 操作数 | 说明 |
|------|------|--------|------|
| `JIFINITED` | `OP6_MABC26` + EX | BA26, R_W C32 (EX) | 三态标志守卫（见下） |

把 `G[c32]` 当作三态标志：`0`=未初始化、`1`=初始化中（其他线程）、`2`=已完成。

* `flag == 2`：跳转到 BA26；
* `flag == 0`：CAS `0→1` 成功则顺序执行（调用方随后执行初始化代码，结束后应置 `2`）；
* `flag == 1` 或 CAS 失败：自旋（带 GC 检查点）直到 `flag == 2`，然后跳转。

---

## 23. 陷阱与 Panic（TRAP）

> **新增指令组**。

| 变体 | Mode | 操作数 | 说明 |
|------|------|--------|------|
| `DEBUGTRAP` | 0 | — | 调试陷阱/断点：有调试器时进入调试器；没有时，`set_trap` 留下的占位先换回原指令再执行它，IR 直接发射的 `DEBUGTRAP` 跳过 |
| `PANICS` | 1 | R_ONLY S16 | 带栈上的字符串消息 panic，触发 `ABORT` |
| `PANICC` | 2 | R_ONLY C24 | 带常量区字符串消息 panic，触发 `ABORT` |
| `<保留>` | 3 | — | — |

---

## 24. 超级指令（SUPER）

`WOORT_OPCODE_SUPER`（编码 63）是一条超级指令族：主指令字中 C8 存放超指令编码（`woort_Opcode_SuperCode_t`，定义见 `src/woort_opcode_super.h`），其余位为操作数，M2 默认为 0、需要时并入操作数。LDEX 族的 16 位目标栈槽占 A8+B8（AB16），其后的 EX 字为 32 位 `G[...]` 索引；LDIDSTEX 族的字段下标占 M2+A8（N10）。

| 超指令 | 编码 | 操作数 | 说明 |
|--------|------|--------|------|
| `VECLEN` | 0 | R_ONLY S8, W_ONLY S8 | `[SB+b] = len(vec at [SB+a])`（写入整数） |
| `MAPLEN` | 1 | R_ONLY S8, W_ONLY S8 | `[SB+b] = len(map at [SB+a])`（写入整数） |
| `STRLEN` | 2 | R_ONLY S8, W_ONLY S8 | `[SB+b] = len(string at [SB+a])`（UTF-8 字符数，同 `str_char_len`） |
| `LDEXVECLEN` | 3 | W_ONLY S16, R_ONLY C32 (EX) | `[SB+ab16] = len(vec at G[c32])`（两字指令） |
| `LDEXMAPLEN` | 4 | W_ONLY S16, R_ONLY C32 (EX) | `[SB+ab16] = len(map at G[c32])` |
| `LDEXSTRLEN` | 5 | W_ONLY S16, R_ONLY C32 (EX) | `[SB+ab16] = len(string at G[c32])`（UTF-8 字符数） |
| `VECEMPTY` | 6 | R_ONLY S8, W_ONLY S8 | `[SB+b] = (len(vec at [SB+a]) == 0)` |
| `MAPEMPTY` | 7 | R_ONLY S8, W_ONLY S8 | `[SB+b] = (len(map at [SB+a]) == 0)` |
| `LDEXVECEMPTY` | 8 | W_ONLY S16, R_ONLY C32 (EX) | `[SB+ab16] = (len(vec at G[c32]) == 0)` |
| `LDEXMAPEMPTY` | 9 | W_ONLY S16, R_ONLY C32 (EX) | `[SB+ab16] = (len(map at G[c32]) == 0)` |
| `LDIDSTEXADDI` | 10 | N10, R_ONLY S8, EX: R_ONLY S16, W_ONLY S16 | `[SB+dst] = [SB+st].n + [SB+rhs]`（整数，两字指令） |
| `LDIDSTEXSUBI` | 11 | N10, R_ONLY S8, EX: R_ONLY S16, W_ONLY S16 | `[SB+dst] = [SB+st].n - [SB+rhs]`（整数） |
| `LDIDSTEXMULI` | 12 | N10, R_ONLY S8, EX: R_ONLY S16, W_ONLY S16 | `[SB+dst] = [SB+st].n * [SB+rhs]`（整数） |
| `LDIDSTEXADDR` | 13 | N10, R_ONLY S8, EX: R_ONLY S16, W_ONLY S16 | `[SB+dst] = [SB+st].n + [SB+rhs]`（实数） |
| `LDIDSTEXSUBR` | 14 | N10, R_ONLY S8, EX: R_ONLY S16, W_ONLY S16 | `[SB+dst] = [SB+st].n - [SB+rhs]`（实数） |
| `LDIDSTEXMULR` | 15 | N10, R_ONLY S8, EX: R_ONLY S16, W_ONLY S16 | `[SB+dst] = [SB+st].n * [SB+rhs]`（实数） |
| `BITOR` | 16 | R_ONLY S16 (AB16), EX: R_ONLY S16, W_ONLY S16 | `[SB+dst] = [SB+a] \| [SB+b]`（整数，两字指令） |
| `BITAND` | 17 | R_ONLY S16 (AB16), EX: R_ONLY S16, W_ONLY S16 | `[SB+dst] = [SB+a] & [SB+b]`（整数，两字指令） |
| `BITXOR` | 18 | R_ONLY S16 (AB16), EX: R_ONLY S16, W_ONLY S16 | `[SB+dst] = [SB+a] ^ [SB+b]`（整数，两字指令） |
| `BITNOT` | 19 | R_ONLY S8, W_ONLY S8 | `[SB+b] = ~[SB+a]`（整数） |
| `BITSHL` | 20 | R_ONLY S16 (AB16), EX: R_ONLY S16, W_ONLY S16 | `[SB+dst] = [SB+a] << ([SB+b] & 63)`（整数，两字指令） |
| `BITSHR` | 21 | R_ONLY S16 (AB16), EX: R_ONLY S16, W_ONLY S16 | `[SB+dst] = (无符号的 [SB+a]) >> ([SB+b] & 63)`（逻辑右移，两字指令） |
| `BITASHR` | 22 | R_ONLY S16 (AB16), EX: R_ONLY S16, W_ONLY S16 | `[SB+dst] = [SB+a] >> ([SB+b] & 63)`（算术右移，两字指令） |

> `LDEX*` 的 `G[c32]` 与 `LOADEX` 一样可指向常量区或静态存储区。

> `LDIDSTEX*` 是结构体索引并计算，相当于把 `LDIDSTRUCTEXT` 与一条加减乘指令合成一条：主指令字为 `OP6_MA10_B8_C8`（M2+A8 是字段下标 N10，B8 是右操作数 `rhs`），EX 字与 `LDIDSTRUCTEXT` 相同（高 16 位结构体栈槽 `st`，低 16 位目的栈槽 `dst`）。结构体字段是左操作数。字段下标最多 1023、右操作数只有 8 位（与 `ADDI` 等相同），放不下时发射层经过临时槽再读。除法与取余没有对应的变体：被除数在结构体字段里，`CHKDIVI` 够不着。

> `BIT*` 是整数位运算，两字指令的布局与 `LDIDVECEXT` 相同：主指令字为 `OP6_M2_AB16_C8`（A+B 是左操作数 `a`），EX 字高 16 位为右操作数 `b`、低 16 位为目的栈槽 `dst`，三个操作数都是 S16；`BITNOT` 是一字指令（A8 读、B8 写，同 `VECLEN`）。移位量取低 6 位，与硬件移位指令一致；`BITSHR` 把左操作数当无符号数，`BITASHR` 是算术右移。七条都有 LIR 发射函数（`woort_IR_BIT*`，见 [ir.md](./ir.md#位运算)），IRv2 的[内置调用替换](./irv2.md#内置调用替换)（`--woort-optimize-builtin-call`）把对内置 `woostd_bit_*` 函数的调用改成它们。

> 长度与判空的五条有 LIR 发射函数（`woort_IR_VECLEN` 等，见 [ir.md](./ir.md#容器长度与判空)）；IRv2 的[内置调用替换](./irv2.md#内置调用替换)（`--woort-optimize-builtin-call`）把对内置长度函数的调用改成它们。`LDEX*` 与 `LDIDSTEX*` 没有发射函数，是 LIR 在 `finish()` 末尾的[超指令合并](./ir.md#finish-内部处理流程)（`--woort-optimize-super-instruction`）从 `LOAD` + 长度指令、`LDIDSTRUCT` + 算术合出来的。

---

## 指令统计

| 分类 | 主指令数 | 变体总数 |
|------|----------|----------|
| 超级指令（SUPER） | 1 | 23 |
| 数据加载/存储（LOAD/STORE/LDSTEX） | 3 | 6 |
| 栈间移动（MOV） | 1 | 4 |
| 栈操作（PUSHCHK/POP） | 2 | 8 |
| 整数除法检查（CHKDIVI） | 1 | 4 |
| 类型转换（CASTI/CASTR/CASTX） | 3 | 12 |
| 函数调用与结果获取（CALLN*/CALL） | 4 | 8 |
| 返回（RET） | 1 | 4 |
| 跳转指令（JFWD/JBCK/J*CND/J*CMP） | 6 | 20 |
| 容器创建（CONS/CONSEX/CONSNP/MKCLOSURE） | 4 | 13 |
| 动态类型（DYN） | 1 | 4 |
| 整数运算（OPIASMD/OPIONLG/OPISREN） | 3 | 12 |
| 实数运算（OPRASMD/OPRONLG/OPRSREN） | 3 | 12 |
| 字符串操作（OPSALGS/OPSREN） | 2 | 7 |
| 逻辑运算（OPLAONI） | 1 | 3 |
| 复合赋值（OPCIASMD/OPCRASMD/OPCSAIOO/OPCLAON） | 4 | 15 |
| 索引加载（LDID/LDIDSTBOX） | 7 | 27 |
| 索引存储（STID 系列） | 11 | 45 |
| 容器解包（UNPACK） | 1 | 4 |
| 结构体索引装箱（PUSHIDSTBOX） | 1 | 4 |
| 变长参数收集（PACKARG） | 1 | 1 |
| 原子操作（ATOMIC） | 1 | 3 |
| 一次性初始化（JIFINITED） | 1 | 1 |
| 陷阱与 Panic（TRAP） | 1 | 3 |
| **总计** | **65 个枚举值**（64 条主指令 + `count`） | — |

> 主指令受 6 位编码约束，上限 64 条（`_Static_assert(WOORT_OPCODE_COUNT <= 64, "")`，见 `src/woort_vm.c`）。64 个编码全部占用，最后一个（63）是 `WOORT_OPCODE_SUPER`，其超指令编码位于 C8（见 §24）；`LDIDSTBOX` 位于编码 16，其 mode 3 留空，按未知指令处理——解释器 panic「Bad command」，反汇编输出 `UNKNOWN_OPCODE(16)`，JIT 后端无处理器、不发射代码；`WOORT_OPCODE_COUNT` 是哨兵，不占编码。
