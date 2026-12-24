# 垃圾回收（GC）

本文档介绍 WooRT 的 GC 架构：内存分配层（`woort_mem`，源自独立的 woomem 项目，现已内置到 `src/`）、`woort_GCUnit_t` 对象模型、两阶段分配模式、写屏障，以及 root set 与标记同步。权威定义见 [`src/woort_mem.h`](../src/woort_mem.h)、[`src/woort_gc.h`](../src/woort_gc.h)、[`src/woort_gc_units.h`](../src/woort_gc_units.h)、[`src/woort_gc.c`](../src/woort_gc.c)。

> **历史**：woomem 原本是独立的 git 子模块（`3rd/woomem/`）。自 v1.0.6.x 起，woomem 已整体内置到仓库 `src/woort_mem*.{h,c}` 中，所有公开符号由 `woomem_*` 改名为 `woort_mem_*`，旧路径不再存在。

## 分层架构

```
┌─────────────────────────────────────────────┐
│  应用 / Woolang 前端                          │
├─────────────────────────────────────────────┤
│  WooRT 运行时（VM、容器、IR）                  │
│  ├─ woort_GCUnit_t / woort_GCUnitProxy_t（类型表）│
│  ├─ 写屏障（src/woort_gc.h，static inline）   │
│  └─ GC 生命周期（bootup/shutdown/root VM）    │
├─────────────────────────────────────────────┤
│  woort_mem（内存分配层，内置在 src/）          │
│  ├─ 堆分配 / mark-sweep                       │
│  ├─ marking 状态标志 + mark API               │
│  └─ 回调 WooRT 的 marker/destructor trampoline │
└─────────────────────────────────────────────┘
```

* **woort_mem** 拥有堆、执行 mark/sweep、维护全局 marking 状态，并通过回调通知 WooRT。
* **WooRT** 在分配层之上加了「类型表」（`woort_GCUnitProxy_t`）和「写屏障」，使具体对象类型（string/vec/map/...）可被正确标记与析构。

## 全局状态（woort_mem）

```c
extern uint8_t  g_woort_mem_gc_marking_round_counter;                 /* mark 轮次计数 */
extern bool     g_woort_mem_gc_marking_state_flag;                    /* true = 当前处于 mark 阶段 */
extern size_t   g_woort_mem_gc_memory_size_after_last_round_sweep;
```

`g_woort_mem_gc_marking_state_flag` 是**所有写屏障的门控**——mark 阶段之外，写屏障退化为普通赋值，零开销。

### 分配属性（woort_mem_Attrib）

```c
WOORT_MEM_ATTRIB_NEED_SWEEP      /* 需要在 sweep 阶段回收 */
WOORT_MEM_ATTRIB_AUTO_MARK       /* 分配层自动扫描对象内部的内嵌指针 */
WOORT_MEM_ATTRIB_MARK_CALLBACK   /* 调用注册的 mark 回调 */
WOORT_MEM_ATTRIB_FREE_CALLBACK   /* sweep 时调用析构回调 */
```

WooRT 的封装宏（`src/woort_gc_units.h`）：

| 宏 | 含义 |
|----|------|
| `WOORT_GCUNIT_ALLOC_ATTRIB_O` | 普通对象（仅 `NEED_SWEEP`） |
| `_A` | `AUTO_MARK` |
| `_M` | `MARK_CALLBACK` |
| `_F` | `FREE_CALLBACK` |
| `_AM`/`_AF`/`_MF`/`_AMF` | 组合 |

---

## woort_GCUnit_t：对象模型

所有 GC 对象都以 `woort_GCUnit_t` 为**首成员**：

```c
typedef struct woort_GCUnitProxy_t {
    /* OPTIONAL */ woort_GCUnitProxy_MarkCallback   m_marker;     /* mark 回调 */
    /* OPTIONAL */ woort_GCUnitProxy_DestructCallback m_destructor; /* 析构回调 */
} woort_GCUnitProxy_t;

struct woort_GCUnit_t {
    const woort_GCUnitProxy_t* m_proxy;   /* 指向静态类型表 */
};
```

`m_proxy` 是该类型的「虚表」：一个指向静态分配的 `woort_GCUnitProxy_t` 常量的指针，携带该类型的 mark + 析构回调。因为 `woort_GCUnit_t` 总是首成员，任何 `woort_GCUnit_t*` 都能向上转型为具体类型。

woort_mem 通过两个 trampoline 回调到 WooRT，再由 proxy 分派（`src/woort_gc.c`）：

```c
static void _gc_marker_callback(void* unit) {
    woort_GCUnit_t* gcunit = unit;
    gcunit->m_proxy->m_marker(gcunit);
}
static void _woort_GC_destroier_callback(void* unit) {
    woort_GCUnit_t* gcunit = unit;
    gcunit->m_proxy->m_destructor(gcunit);
}
```

每个具体类型导出一个单例 proxy，例如：

| 类型 | Proxy 常量 | 定义 |
|------|-----------|------|
| `woort_GCString_t` | `WOORT_GCSTRING_UNIT_PROXY` | `src/woort_gc_string.h` |
| `woort_GCVec_t` | `WOORT_GCVEC_UNIT_PROXY` | `src/woort_gc_vec.h` |
| `woort_GCMap_t` | `WOORT_GCMAP_UNIT_PROXY` | `src/woort_gc_map.h` |
| `woort_GCStruct_t` | `WOORT_GCSTRUCT_UNIT_PROXY` | `src/woort_gc_struct.h` |
| `woort_GCClosure_t` | `WOORT_GCCLOSURE_UNIT_PROXY` | `src/woort_gc_closure.h` |
| `woort_GCHandle_t` | `WOORT_GCHANDLE_UNIT_PROXY` | `src/woort_gc_gchandle.h` |
| `woort_BoxedExValue_t` | `WOORT_EX_BOX_PROXY`（mark=NULL，析构=NULL） | `src/woort_value.h` |

---

## 两阶段分配模式（必需）

woort_mem 的并发 mark/sweep 要求分配与「向 GC 注册」分离，否则 GC 的 marker 回调可能命中一个半构造（`m_proxy` 还是 NULL）的对象。因此 WooRT 强制使用**两阶段分配**：

```c
/* 阶段 1：分配未初始化、未跟踪的内存（不暴露给 GC）*/
MyType* obj = _woort_GCUnit_alloc_delay_init(sizeof(MyType));

/* 阶段 1.5：写入 m_proxy 及 mark 回调会读取的所有字段 */
obj->m_gc_unit.m_proxy = &MY_TYPE_UNIT_PROXY;
obj->m_field = ...;

/* 阶段 2：向 woort_mem 注册，此刻起对象对 GC 可见 */
_woort_GCUnit_init_delay_alloc(ATTRIB, obj);
```

* `_woort_GCUnit_alloc_delay_init(sz)`：循环调用 `_woort_mem_allocate_begin`，OOM 时触发一次 GC 后重试。返回的内存**尚未注册**。
* `_woort_GCUnit_init_delay_alloc(ATTRIB, PTR)` 宏：展开为 `_woort_mem_allocate_end(PTR, WOORT_MEM_ATTRIB_NEED_SWEEP | ATTRIB)`。这是对象对 GC 可见的时刻。

> **可能失败的分配**：若需要在分配后、注册前执行可能失败的操作，改用 `_woort_mem_allocate_begin(sz)` 直接分配，失败可中途放弃；成功初始化字段后再 `_woort_GCUnit_init_delay_alloc`。

还有 `_woort_GCUnit_realloc(ptr, sz)` 用于原地扩容（调用 `_woort_mem_reallocate`）。

**需要多次分配的对象**（容器的实例与它的数据区）：让实例保持未注册，先把数据区分配好挂到实例上，最后才注册实例。数据区的分配失败、让出 GC 作用域时，未注册的单元不参与回收，实例既不会被清扫，也不需要先写进虚拟机栈里保活。VM 构造指令（`MKVEC*` / `MKMAP*` / `PACKARG`，解释器与 JIT）使用的 `_woort_GCVec_new_sized_for_vm` 与 `_woort_GCMap_new_reserved_for_vm` 就是这样实现的，所以这些指令可以读完栈上的元素再写目的槽；装箱值的副本（`woort_set_dup_boxed`、`woort_GCPin_set_dup_boxed`）同理，用 `*_new_with_copy_for_vm` 连数据区一起建好再填内容。这类构造函数返回之后、实例被写到可被扫描到的地方之前，调用方不得再触发分配。实例已经可以放进栈上或别的能被扫到的地方时（`woort_set_union_vec` / `woort_set_union_map`），就先放好再扩容：扩容里的分配让出 GC 作用域时它已经能被扫到。

---

## 写屏障（Write Barriers）

写屏障保证在 mark 阶段「被覆盖的旧值」与「写入的新值」都不会被错误回收。所有写屏障都在 `src/woort_gc.h` 中以 `static inline` 定义，**由 `g_woort_mem_gc_marking_state_flag` 门控**——非 mark 阶段时退化为普通赋值。

> AGENTS.md 规定：**写入 GC 引用时必须使用写屏障**。这是硬性要求。

### 三类写屏障

| 类别 | 用途 | 函数（按槽位类型） |
|------|------|-------------------|
| **mixed** | 覆盖一个**已存在**的槽（旧值和新值都要保活） | `_gcaddr` / `_gcunit` / `_value` / `_dynbox` |
| **init** | **首次**初始化一个槽（只需保活新值） | `_gcaddr` / `_gcunit` / `_value` / `_dynbox` |
| **delete** | 销毁/移除一个**未被写屏障覆盖**的引用 | `_gcaddr` / `_gcunit` / `_value` / `_dynbox` |

后缀含义：

| 后缀 | 槽位类型 | 标记方式 |
|------|----------|----------|
| `_gcaddr` | 裸 `void*`，可能指向对象内部（内部指针） | `_woort_mem_mark_fuzzy_unit`（src 与 old 都用 fuzzy） |
| `_gcunit` | 裸 `void*`，指向对象**头部**（`woort_GCUnit_t`） | src 用 `mark_unit_head`（精确），old 用 `mark_fuzzy_unit_head` |
| `_value` | `woort_Value` 联合体 | 经 `m_gcinstance` 字段 fuzzy 标记 |
| `_dynbox` | `woort_DynBox_t`（装箱值） | 仅当 `boxed != 0 && (boxed & 0b111) == 0`（即 GCUNIT 标签）时标记 |

### 使用场景

```c
/* 写一个 GC 对象指针到容器内部的槽（覆盖旧值）*/
_woort_GC_mixed_write_barrier_gcunit(&container->m_slot, new_obj);

/* 首次写入一个 woort_Value 槽 */
_woort_GC_init_write_barrier_value(&slot, val);

/* 从容器移除一个元素前，对被移除值发 delete barrier */
_woort_GC_delete_barrier_dynbox(removed_box);
```

公开 API 层的封装：

| 公开函数 | 内部调用 |
|----------|----------|
| `woort_GC_set_internal_value_with_mixed_write_barrier(dst, val)` | `mixed_write_barrier_value` |
| `woort_GC_internal_value_delete_barrier(dst)` | `delete_barrier_value` |
| `woort_GC_set_addr_with_mixed_write_barrier(dst, p)` | `mixed_write_barrier_gcaddr` |
| `woort_GC_addr_delete_barrier(p)` | `delete_barrier_gcaddr` |

`woort_DynBox_box_*_with_barrier`（见 [values.md](./values.md)）内部使用 `init_write_barrier_dynbox`，用于向容器写入装箱值。

> **fuzzy vs head**：fuzzy 标记（`_woort_mem_mark_fuzzy_unit[_head]`）允许传入内部指针或已被 sweep 的地址；head 标记（`_woort_mem_mark_unit_head`）要求传入有效的对象头部指针。具体见 `src/woort_mem.h`。

---

## GC 生命周期

```c
bool _woort_GC_bootup(size_t reserving_memory_size);   /* woort_init 内部调用 */
void _woort_GC_shutdown(void);                          /* woort_shutdown 内部调用 */
```

`_woort_GC_bootup` 调用 `_woort_mem_init`，注册四个回调：

| 回调 | 作用 |
|------|------|
| `_gc_start_callback` | mark 阶段开始：遍历所有 root VM，请求 GC 检查点 |
| `_gc_stop_mark_callback` | mark 阶段结束 |
| `_gc_marker_callback` | 分派到对象的 `m_proxy->m_marker` |
| `_woort_GC_destroier_callback` | 分派到对象的 `m_proxy->m_destructor` |

### 回收触发

**没有** `woort_GC_collect`。回收由 woort_mem 的 `_woort_mem_trigger_gc(bool async)` 触发，WooRT 在两处调用：

1. **分配失败**：`_woort_GCUnit_alloc_failed`（`src/woort_gc_units.c`）临时脱离当前 VM（保存/恢复 `m_sp`），同步触发 GC 后重试分配。
2. **关闭**：`_woort_GC_shutdown` 执行最后一次 mark → finalize → sweep。

除上述强制路径外，GC 主线程（`src/woort_mem_gc.c`）按以下策略自动触发并发回收，每 100ms 轮询一次：

1. **比例门限（按存活内存分层）**：自上轮 GC 以来的新分配量达到门限即触发。

   ```
   门限 = max(最小存活门限, 上轮 sweep 后存活内存) / 比例
   ```

   比例随存活内存增大逐级降低——小堆回收更懒惰（存活集很小但分配频繁的程序不会打转 GC），大堆回收更积极（限制堆峰值超出存活集太多）：

   | 存活内存（取 max 之后） | 触发比例 |
   |------------------------|---------|
   | ≤ 16MB | 1/1 |
   | ≤ 64MB | 1/2 |
   | ≤ 256MB | 1/4 |
   | > 256MB | 1/8 |

2. **最小存活门限**：把参与上式计算的存活内存垫高，默认 **4MB**（对齐 Go 的 `minHeapSize` 思路），为 `src/woort_mem_gc.c` 内部常量 `WOORT_MEM_GC_TRIGGER_MIN_EDGE_DEFAULT`。

3. **周期触发**：距上轮 10 秒必跑一轮（即使几乎没有新分配）。

---

## Root Set

GC 的根集合包括：

### 1. 注册的 VM（自动 root）

```c
bool _woort_GC_register_root_vm(vm);
void _woort_GC_unregister_root_vm(vm);
void _woort_GC_foreach_root_vm(callback, user_data);
```

每个运行中的 VM 都是 root。mark 开始时，`_gc_start_callback` 遍历所有 root VM，请求 GC 检查点，等待 VM 自标记其栈/env（`_woort_VMRuntime_mark_vm_after_sync`），或由 GC 线程代理标记。

### 2. 弱 VM（手动标记）

```c
void woort_VMRuntime_weaken(vm);                 /* 让 GC 不再自动当作 root */
void woort_GC_mark_weak_vm_manually(vm);         /* 在 mark 回调中手动标记 */
```

`weaken` 后，用户必须从 GCHandle 的 mark 回调中调用 `mark_weak_vm_manually` 来保活该 VM 的对象。

### 3. 显式 root

```c
void* woort_GC_allocate_as_root(sz, attribute);  /* 分配并注册为 root */
void  woort_GC_unregister_root(p);               /* 从 root 集移除 */
void  woort_GC_mark_addr_manually(p);            /* 手动标记一个指针 */
void  woort_GC_mark_droped_env_manually(env);    /* 手动标记 dropped CodeEnv */
void  woort_GC_mark_internal_value_manually(val);/* 手动标记一个 woort_Value */
```

`woort_GC_mark_droped_env_manually` 标记的是 CodeEnv 单元，它的自动扫描会把代码缓冲区一并标上。未 `drop` 的 CodeEnv 不需要手动标记：每轮开始时 `_woort_CodeEnv_GC_mark_all_envs()` 把它们都当作根。代码缓冲区和 CodeEnv 是两个 GC 单元，全局表里的表项随代码缓冲区被清扫而移除（见 [runtime.md](./runtime.md)）。

### 4. GC Pin

`woort_GCPin` 是固定大小的值槽数组，本身作为 root：

```c
woort_GCPin* woort_GCPin_create(count);
void  woort_GCPin_destroy(pin);
void  woort_GCPin_set(pin, idx, stack_val);
void  woort_GCPin_get(dst, pin, idx);
void  woort_GCPin_set_dup_boxed(pin, idx, val);     /* 深拷贝 vec/map/struct */
void  woort_GCPin_set_internal(pin, idx, val_ptr);  /* 直接从 woort_Value 写（无需 active VM）*/
void  woort_GCPin_get_internal(dst, pin, idx);
```

`_internal` 变体不要求 active VM，但仍要求 GC 作用域（见下）。

---

## GC 作用域与标记同步锁

每个线程要么有一个 active VM（VM 运行提供 GC 检查点保证），要么需要显式获取 GC 作用域：

```c
bool woort_GC_sync_marking_lock(void);     /* 返回 true = 调用方必须配对 unlock */
void woort_GC_sync_marking_unlock(void);
```

* **用途**：当一个线程**没有运行中的 VM**，但又必须安全地操作 `woort_Value`（如拷贝值到 GCPin）时使用。
* **机制**：获取 GC 阶段切换锁的读锁，阻塞 GC 在 mark/sweep 阶段间切换。
* **返回值语义**：返回 `true` 表示调用方获得了锁（**必须**调用 `unlock`）；返回 `false` 表示当前线程已有 active VM，或者已经持有这把锁（自带检查点 / 已在作用域里，**不要**调用 `unlock`）。
* **限制**：持锁期间禁止 `woort_VMRuntime_swap`（会死锁）。
* **写屏障也要在作用域里**：写屏障先读「标记中」标志、再把值标灰入队，GC 在一轮回收开始之前、关掉标记之后都会等持锁的线程，所以在作用域里标灰一定赶得上 final mark 的排空；不在作用域里的写屏障（没有 VM 的线程上未经同步的调用）可能迟到，留到下一轮才被 worker 弹出，收集器把它当作错误拦下。常量池与静态存储区的写入口（`woort_CodeEnv_set_const_*`、`woort_CodeEnv_set_static_value`）因此要求调用方处在作用域里，这是调用方的责任；Debug 构建在入口处断言。已废弃的 `woort_CodeEnv_lock()` / `unlock()` 转发到这把锁，老的调用方不用改。
* **持锁时分配失败**：分配失败会同步触发一轮回收（`_woort_GCUnit_alloc_failed`），而那一轮的开始与结束都要等这把锁；它发现当前线程持锁时会先放锁、回收之后再取回来。

典型用法：

```c
bool locked = woort_GC_sync_marking_lock();
/* ... 安全地操作 woort_Value / GCPin ... */
if (locked) woort_GC_sync_marking_unlock();
```

---

## 内部容器（非 GC）

`src/` 中还有两个**非 GC** 的容器原语，用于 GC 上下文、CodeEnv 等内部数据结构，**不**通过 `woort.h` 公开：

* **`woort_HashMap_t`**（`src/woort_hashmap.h`）：桶数组哈希表，键/值为任意定长 blob（由 `hash_fn`/`equal_fn` 配置）。
* **`woort_OrderMap_t`**（`src/woort_ordermap.h`）：有序红黑树，支持范围查询（`lower_bound`/`upper_bound`/`find_le`）。

> 这些**不是** Woolang 层的 map。Woolang 的 map 是 GC 对象 `woort_GCMap_t`（键/值为 `woort_DynBox_t`），见 [values.md](./values.md)。

---

## 内部实现要点（开发者）

* 写入 GC 引用必须配写屏障——这是 AGENTS.md 的硬性要求。选错屏障类别（mixed/init/delete）或槽位后缀（gcaddr/gcunit/value/dynbox）会导致 GC 丢失对象或误标。
* 新增 GC 类型时：(1) 定义以 `woort_GCUnit_t m_gc_unit` 为首成员的结构；(2) 实现 mark/destructor；(3) 导出单例 `woort_GCUnitProxy_t`；(4) 用两阶段分配构造。
* mark 回调中若需要访问其他 VM（如弱 VM），使用 `woort_GC_mark_weak_vm_manually` 等手动标记 API。
* `woort_DynBox_t` 的 GCUNIT 判定：`boxed != 0 && (boxed & 0b111) == 0`（低 3 位全 0）。这是 `_dynbox` 系写屏障判断是否需要标记的依据。
* 标记带轮次戳，sweep 不回写存活单元：单元头的状态字里，单元的生命周期与最近一次标记它的 mark 轮次合为一个原子量，清扫只把「本轮标记过」当作存活的依据，上一轮留下的标记视同未标记；下一轮的标记方遇到带旧轮次戳的已标记单元，会重新把它置灰。生命周期与轮次经同一次比较交换一起改变：读到旧轮次标记的标记方，不会在该单元被本轮扫描完之后再次把它置灰，一个单元一轮只置灰一次、mark 回调只执行一次。自分配以来是否被清扫过，由分配时记下的回收周期号（`m_alloc_cycle`）判断，清扫因此不必再递减年龄。
