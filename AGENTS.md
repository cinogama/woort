# AGENTS.md - WooRT Codebase Guide

## Project Overview

WooRT (Woolang Runtime) is the C11 runtime of the Woolang scripting language: a bytecode interpreter, a mark-sweep GC with the built-in `woort_mem` allocator, a low-level IR compiler, the typed SSA IR **IRv2** that lowers to it, a JIT (asmjit, x64 and arm64), binary serialization, VFS, dylib loading and the WAIPO debugger.

Public headers under `include/`; each opens `extern "C"` itself and must stay valid as C11 and as C++17.

| Header | Holds |
|---|---|
| `woort.h` | Runtime, VM and base types, plus only the runtime-side CodeEnv API: `woort_CodeEnv_drop` (with the `woort_codeenv_drop` macro) and binary save / restore |
| `woort_ir.h` | Low-level IR compiler and the compiler-side CodeEnv API: constant pool, static storage, source locations, traps, disassembly, extern constants and libraries, JIT, the deprecated `woort_CodeEnv_lock` / `woort_CodeEnv_unlock` |
| `woort_irv2.h` | IRv2, the typed SSA IR |

`woort_ir.h` includes `woort.h` and is not included by it, so code that uses IR or CodeEnv functions includes it explicitly. `woort_irv2.h` includes `woort_ir.h`.

```
include/    public headers
src/        implementation, woort_<module>.{c,h}, built into libwoort
3rd/asmjit  JIT backend, git submodule (WOORT_BUILD_WITH_ASMJIT, ON by default)
test/       one .c file = one executable = one ctest entry
doc/        architecture docs in Chinese; doc/README.md is the index and the code map
```

Module families in `src/`: `woort_vm*` interpreter; `woort_opcode*` bytecode definition, builder macros and dispatch tables; `woort_ir_*` low-level IR; `woort_irv2_*` typed SSA IR, lowering and optimization slots; `woort_jit_*` JIT (the `.cpp` files); `woort_gc*` GC object types; `woort_mem*` allocator and collector; `woort_codeenv*`; `woort_waipo_*` debugger; `woort_hashmap`, `woort_ordermap`, `woort_vector`, `woort_linklist` non-GC containers; `woort_builtin`, `woort_serialize`, `woort_vfs`, `woort_dylib` and utilities.

## Code Style (required)

These are house decisions that the maintainer enforces in review; several of them exist because a review rejected the alternative. Apply them to new code and to the lines you touch.

### Language and layout

- C11 for the library and the tests. The only C++ translation units are the asmjit JIT backends (`woort_jit_x64_impl.cpp`, `woort_jit_arm64_impl.cpp`, `woort_jit_asmjit.cpp`) and `woort_mem_thread_guard.cpp` (a C++ `thread_local` destructor). Do not introduce C++ elsewhere.
- 4-space indentation, no tabs, UTF-8 without BOM. The working tree is CRLF (`core.autocrlf=true`); a tool that writes a file with LF line endings must convert it back (`perl -pi -e 's/(?<!\r)\n/\r\n/' <file>`).
- Allman braces: `{` on its own line for functions and for every control-flow block; `else` on its own line. A single-statement body may omit braces.
- The star belongs to the type: `const char* option`, `void** out_value_addr`.
- `#` stays in column 0: `#include`, `#define` and `#ifdef` take no space after it; a directive nested in a conditional is indented after the `#` (`#   if`, `#   define`).
- No fixed column limit, but do not write very long lines. A long signature puts one parameter per line:

  ```c
  WOORT_NODISCARD woort_HashmapResult_t _woort_hashmap_get_or_emplace(
      woort_HashMap_t* map,
      const void* key,
      void** out_value_addr);
  ```

- Column-align sibling lines where the surrounding code does (struct members, enum rows with their trailing comments, designated initializers).
- Comments are `/* ... */`; `//` survives only in a few old places, do not add more. Most files open with a block comment naming the file (newer files add its role); sections are separated by `/* ========== Name ========== */`. Public header comments are English Doxygen (`/** @brief ... */`, `@param`, `@return`); `doc/` is Chinese; inside `src/` and `test/` both languages occur, so follow the file.
- `#pragma once` in every header, `static inline` for inline functions, `_Static_assert` for size and alignment checks.
- Include order: `"woort.h"`, blank line, project headers, blank line, system headers.
- Platform and compiler branches use the macros of `src/woort_platform.h` (`WOORT_PLATFORM_OS_WINDOWS`, `WOORT_PLATFORM_64`, `WOORT_COMPILER_MSVC`, `WOORT_COMPILER_GCC_COMPAT`), not raw `_WIN32` / `_MSC_VER` tests.

### Naming

| Thing | Pattern | Example |
|---|---|---|
| Public type: declared or defined in a public header | `woort_ModuleName` | `woort_VMRuntime`, `woort_CodeEnv`, `woort_Dylib` |
| Internal type shared by several source files: declared in a `src/` header | `woort_ModuleName_t` | `woort_HashMap_t`, `woort_MemGC_t`, `woort_AtomicInt32_t` |
| Internal type used by one source file only: declared in that `.c` / `.cpp` | `_woort_ModuleName_t` | `_woort_BinWriter_t`, `_woort_Token_t` |
| Public function | `woort_subject_verb` | `woort_VMRuntime_create`, `woort_CodeEnv_set_const_int` |
| Cross-file internal function | `_woort_subject_verb` | `_woort_vector_size`, `_woort_GC_mixed_write_barrier_value` |
| File-local (`static`) function | single `_` + lowercase snake | `_plan_window`, `_cli_parse_value` |
| Enum constant | `WOORT_...` spelled like its type | `WOORT_HASHMAP_RESULT_OK`, `WOORT_IRv2_TYPE_INT`, `WOORT_IRv2_OP_ADD` |
| Constant object | `WOORT_UPPER_SNAKE` | `WOORT_VERSION_STR`, `WOORT_VM_OFFSETOF_SP`, `WOORT_GCHANDLE_UNIT_PROXY` |
| Macro | `WOORT_UPPER_CASE`; the `_Upper` rule below does not apply to macros | `WOORT_NODISCARD`, `_EMIT_BEGIN` |
| Struct member | `m_name` | `m_size`, `m_bucket_count` |
| File-scope object, `static` | `s_name` | `s_settings`, `s_jit_context` |
| File-scope object, cross-file (`extern` in a header, defined in its source file) | `g_woort_name` | `g_woort_mem_gc`, `g_woort_gcunit_alloc_failed_log_mx` |
| Thread-local object, `static` | `t_name` | `t_codeenv_scope_depth`, `t_in_gc_external_marking_sync_guard` |
| Thread-local object, cross-file - A type is public when `include/*.h` declares or defines it (`woort_ModuleName`, no suffix). An internal type is split by how many source files use it: several files means `woort_ModuleName_t` and a declaration in the `src/` header they share; one file means `_woort_ModuleName_t`, declared in that source file, not in a header. A type that stops being shared moves into its one user (`_woort_StaticVarRecord_t` lives in `src/woort_ir_compiler.c`). The prefix is followed by PascalCase with no further underscore before the `_t` (`woort_OrderMapNode_t`, `woort_JITBackend_t`).. The prefix is followed by PascalCase with no further underscore (`_woort_OrderMapNode_t`, `woort_JITBackend_t`).
- `woort_api` is a conventional name, not a module type: it stays lower-case and is the one type outside these naming rules.
- A `const` object is a constant whatever its storage class: `static const`, `extern const` and the tables a translation unit keeps to itself are all `WOORT_UPPER_SNAKE`. A non-`const` object is a variable and takes `s_`, `g_woort_` or `t_` by the three rows above.
- No identifier the project defines may start with an underscore followed by an uppercase letter (reserved in C, C11 7.1.3). That is why a static function is `_lower_snake`. Compiler and system names (`_MSC_VER`, `_Interlocked*`, `_Static_assert`) are not ours.
- IRv2 prefixes are mixed case and it matters. Types, predicates, value kinds and terminators are `WOORT_IRv2_` (`WOORT_IRv2_TYPE_INT`, `WOORT_IRv2_VALUE_NO_RESULT`); op kinds, constant kinds and flag macros are `WOORT_IRV2_` (`WOORT_IRV2_OP_ADD`, `WOORT_IRV2_CONST_INT`). Check `src/woort_irv2_core.h` before typing one.
- Low-level IR emitters: instruction families in upper case (`woort_IR_ADDI`, `woort_IR_CALLNWO`), control flow in lower case (`woort_IR_jmp`, `woort_IR_jcc_*`).
- Every multi-word IRv2 API name is underscore-separated (`mk_vec`, `call_native`, `set_or_insert_map`).

### No defensive programming: the caller prepares

Do not check for a contract violation and then recover, fall back, or do the caller's work.

- A wrong parameter is caught by `assert`, never by an `if` that replaces it with a made-up result. Reserve `bool` and result enums for operations that can genuinely fail (allocation, lookup, parsing).
- The caller is responsible for all preparation (initialisation, locks, GC scope). A library function states its precondition and asserts it in Debug; it does not satisfy it silently. The `woort_CodeEnv_set_const_*` setters, for example, assert that the calling thread is in the GC scope instead of taking the lock themselves.
- Never weaken or remove an assert that exists to catch misuse; fix the caller instead.
- A local that exists only to be asserted is written like this, not as `if (!found) assert(false && "...")`:

  ```c
  const bool found = woort_CodeEnv_query_function(f->m_compiler->m_cenv, f->m_lir, &address);
  assert(found);
  (void)found;
  ```

- A call with a side effect stays on its own line, never inside `assert(...)`: `Release` and `RelWithDebInfo` define `NDEBUG`.
- Command-line input is never clamped. A `--woort-*` option takes the enum value itself (no CLI-index to enum table); a missing or invalid value, or an unknown option, prints one line to stderr through `_woort_log` and is treated as not written, so the setting keeps its default and startup continues. A recognized option always consumes the argument after it, even when that value is rejected.

### `/* OPTIONAL */` marks nullable pointers

- A pointer parameter, return value or member that may legitimately be NULL carries `/* OPTIONAL */` in front of its type. No mark means NULL is forbidden and asserted.

  ```c
  WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ char* woort_console_readline(void);

  WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_call(
      woort_IRv2Block* b,
      const woort_IRv2Function* callee,
      /* OPTIONAL: arg_count == 0 */ const woort_IRv2Value* const* args,
      uint32_t arg_count,
      /* OPTIONAL: the callee returns nothing */ woort_IRv2Value** out_result);
  ```

- Nullable only under a condition: write the condition, `/* OPTIONAL: <condition> */`. In a public header a long condition may live in the function's doc comment (as `woort_IRv2_call`'s does); everywhere else it is in the annotation itself, on its own line above the parameter or member when it does not fit. A NULL return that only means out-of-memory keeps the bare `/* OPTIONAL */`.
- Declaration and definition carry the same marks. Never mark a pointer that the function dereferences unconditionally.

### `WOORT_NODISCARD`

Every non-void function is marked `WOORT_NODISCARD` (defined at the top of `woort.h`): public declarations, cross-file internals and `static` helpers alike. It comes first, and a definition repeats only `WOORT_NODISCARD`:

```c
WOORT_NODISCARD WOORT_LIB_API bool woort_GC_sync_marking_lock(void);     /* header */
WOORT_NODISCARD size_t _woort_vector_size(const woort_Vector_t* vector);   /* internal */
```

A result that is deliberately dropped is written `(void)call;`.

One exemption: a function that is registered as a native (it returns `woort_api`, and the VM calls it from script code) carries no `WOORT_NODISCARD`. That covers the built-ins in `src/woort_builtin.c` and the natives a test registers. The ordinary C helpers in the same files keep it, and so do the functions that merely return a `woort_api` value, `woort_ret_*` included.

### Types

- Anything that holds an enum value is declared with the enum type: members, parameters and locals. Integer types are for bit masks and bitmaps, counts and wire-encoded bytes; a plain truth flag is `bool`.
- No sentinel value for "absent", never an out-of-range enum constant. Use a `bool` on the struct that owns the fact (`m_returns_value`) or a distinct constant of the enum whose kind really differs (`WOORT_IRv2_VALUE_NO_RESULT`).
- Every pointer parameter that the function does not write through is `const T*`, `static` helpers included. `void*` only for clearly read-only memory, never for `user_data`-style opaque pointers. Non-const by design: output designators (`out_*`, `dst`), pointers that are stored or owned, atomic and lock parameters. A `const` container also promises that its elements stay unchanged: a function that hands out an element as a mutable address (a `T*` return value or a `T** out_*`) takes a non-const container even when it writes nothing itself, while one that only copies an element out (`woort_GCPin_get`, `_woort_GCMap_get`) takes `const`. A callback follows its typedef: when a whole category is read-only, change the typedef; destructors stay non-const.

### Allocation failure

- Check every `malloc` / `calloc` / `realloc` result before use, free everything already allocated on that path (including arrays already stored in a caller-owned struct) and report the failure through the return value (NULL, `false` or an error enum). A check that exists only inside `assert` is not a check.
- Never report out-of-memory as a value the success path can also produce.
- The constructors the VM's build instructions use, `_woort_GCVec_new_sized_for_vm` and `_woort_GCMap_new_reserved_for_vm`, allocate the data area themselves (never through a `reserve` on the live object) and allocate nothing for size 0.

### Containers

- Never define a map or vector type of your own: use `woort_HashMap_t`, `woort_OrderMap_t` and `woort_Vector_t`. A fixed-size scratch array allocated once with `malloc` / `calloc` is fine.
- Read container sizes only through `_woort_vector_size()` and `_woort_hashmap_size()`; never touch `m_size` outside the container modules. Shrink with `_woort_vector_resize`, pop with the bool-returning `_woort_vector_pop_back`.

### Functions, structure, public API

- Fix the existing function instead of adding a sibling that generalises it: change it in place and update its callers, public functions included.
- Keep the diff small. No helper layers, named-constant macros or abstractions that the task did not ask for.
- Public declarations use `WOORT_LIB_API`, never `WOORT_API`. At the end of `woort.h`, `WOORT_API` is redefined into the export form that implementation sources use for their own definitions: `src/woort.c` spells it on its definitions, and elsewhere a definition carries no export macro at all once the header has declared the function.
- A new public IRv2 function also gets its `WOODYN_WRAP` line in `src/woort_woodyn.c`.

### Error reporting and logging

- A runtime error raised by the VM: `woort_panic(REASON, fmt, ...)` (a macro in `woort.h`).
- A diagnostic that must exist in Release goes through `_woort_log`. `WOORT_DEBUG(...)` compiles to nothing under `NDEBUG` and is only for debug traces.
- Boot failures follow `woort_init`: `WOORT_DEBUG` the reason, then `abort()`.

## Architecture Rules

- **Header ownership.** Never move a `woort_IR*`-typed declaration into `woort.h`. New compiler-side or instrumentation-side CodeEnv API goes into `woort_ir.h`; `woort.h` keeps what a host needs to run and load code. An API that only the tests use and that belongs to the IR side is moved there (renamed when the new home suggests a better name), not kept behind an alias.
- **An opcode comes with its IR API.** Adding a VM opcode is one change that covers `src/woort_opcode.h` (definition), `src/woort_opcode_builder.h` (builder macros), `src/woort_opcode_dispatcher.c` (dispatch tables), `src/woort_vm.c` (interpreter), `src/woort_disassembly.c`, both JIT backends, the `WOORT_IROP_KIND_*` constant in `src/woort_ir_op.h`, the emitter in `src/woort_ir_block.c`, the `_emit_op` case in `src/woort_ir_compiler.c`, the name in `src/woort_woodyn.c`, a test, and `doc/opcodes.md` with `doc/ir.md`.
- **IRv2 is strongly typed.** An interface takes exactly the types it means and has one meaning. `woort_IRv2_cond_br` takes a BOOL; an INT condition is `woort_IRv2_cast(b, x, WOORT_IRv2_TYPE_BOOL)`, written by the front-end. There is no HANDLE and no VOID type: a function that returns nothing has `return_type == NULL` and ends with `ret(b, NULL)`. NIL is a type of its own that converts to STRING and DYN only. Conversions are explicit casts. A value that nobody reads comes from `woort_IRv2_never_read_value`, never from `cast(nil, T)`. PVALUE cells and struct members carry no type by design, because the front-end does the complete type checking; do not add a type mechanism for them.
- **IRv2 owns constant filling.** Constants are declared with their value and filled inside `finish()`. Do not add a path that fills constant-pool slots after `finish()` through `woort_CodeEnv_set_const_*`.
- **IRv2 slots.** Every optional optimization is a built-in slot with one runtime switch, `--woort-optimize-<name> <0|1>` (a bit in `src/woort_irv2_pass.h`, the name table in `src/woort.c`). `--woort-optimize <0|1|2|3>` is the overall runtime level preset over the slots and the inline level (the mapping is in `src/woort_setting.c`; later switches override it). There is no per-function or per-compiler switch in the public C API and no plugin point. A slot that rewrites LIR instructions rather than IRv2 ops (the super-instruction merge, `src/woort_ir_super.c`) keeps its bit in the same mask and is called from a fixed place in LIR's `finish()`, not from the slot runner. `doc/irv2.md`「层级框架」describes the layers, the level presets and how to add a slot.
- **Runtime options follow their enum.** When an enum consumed by an option changes, change the accepted range, the help text of `woort_print_runtime_help()` and `doc/runtime.md` with it.
- **woort and Woolang are independent projects.** The Woolang compiler (`C:\Cinogama\woolang`, a sibling directory) shows how woort is used; it is never a design constraint. Its IRv2 integration targets an outdated interface; for how the front-end treats a language-level concern read its `origin/release` branch (read-only). Never modify woolang as part of a woort task: name the migration a change implies and carry on.

## Memory and GC

Read `doc/gc.md` before touching `src/woort_gc*` or `src/woort_mem*`.

- **Writing a GC reference always goes through a write barrier** (`doc/gc.md` names this file as the authority). They are `static inline` in `src/woort_gc.h`: `_woort_GC_mixed_write_barrier_*` overwrites an existing slot (old and new value stay alive), `_woort_GC_init_write_barrier_*` initializes a slot for the first time. The suffix names the slot type: `_value`, `_dynbox`, `_gcunit`, `_gcaddr`. The wrong category or suffix loses objects or mis-marks them.
- Two-phase allocation: `_woort_GCUnit_alloc_delay_init(sz)`, initialize the fields, then `_woort_GCUnit_init_delay_alloc(ATTRIB, ptr)`; the object becomes visible to the GC only at the second step. When something may fail in between, allocate with `_woort_mem_allocate_begin(sz)` directly. An object that needs several allocations (a container and its data area) keeps the instance unregistered until the rest is attached.
- **GC scope.** A thread is in scope while it runs a VM or holds `woort_GC_sync_marking_lock()`. Constant-pool and static-slot writes run write barriers on the caller's thread, so a host thread without a VM takes the scope itself:

  ```c
  bool locked = woort_GC_sync_marking_lock();   /* no-op while a VM runs here */
  /* ... woort_CodeEnv_set_const_* ... */
  if (locked)
      woort_GC_sync_marking_unlock();
  ```

  `woort_CodeEnv_lock` / `woort_CodeEnv_unlock` are deprecated and kept only as Woolang's bridge; new code and tests never call them. Internal CodeEnv locking is `_woort_CodeEnv_lock_state` / `_woort_CodeEnv_unlock_state`, mutex only.

## Build and Test

```bash
git submodule sync --recursive && git submodule update --init --recursive

# Windows (MSVC, from a VS developer prompt)
cmake -B build -G "Visual Studio 17 2022" -A x64 -DWOORT_BUILD_TEST_CASES=ON
cmake --build build --config Debug
ctest --test-dir build -C Debug --output-on-failure

# macOS / Linux
cmake -B build -DCMAKE_BUILD_TYPE=Debug -DWOORT_BUILD_TEST_CASES=ON
cmake --build build -j
ctest --test-dir build --output-on-failure

# one test; the name is the source file name without .c
ctest --test-dir build -C Debug -R test_c_api --output-on-failure
```

- Tests are off by default: pass `WOORT_BUILD_TEST_CASES=ON`. Other options: `WOORT_BUILD_WITH_ASMJIT` (ON), `WOORT_BUILD_FOR_ASAN_TEST`, `BUILD_SHARED_LIBS`, `WOORT_SPECIFY_PLATFORM_TYPE`.
- Sources are globbed without `CONFIGURE_DEPENDS`. After adding or removing a `.c` file, run the configure step again (plain `cmake <build-dir>`), or the file is silently not built.
- The library target is `woort`, output `libwoort` (`libwoort.dll` / `libwoort.so`; `_debug` postfix on 64-bit Debug, `32` / `32_debug` on 32-bit).
- MSVC: the `woort` target compiles with `/experimental:c11atomics` and `-DWOORT_IMPL` privately, and everything with `/utf-8`. Test translation units therefore use the fallback branch of `src/woort_atomic.h`, where `_woort_atomic_store_explicit(...)` is a `do {} while (0)` statement: call it as a plain statement, never as `(void)_woort_atomic_store_explicit(...)`.
- There is no lint, formatter or warning-level configuration in the repo (no `.clang-format`, no `.editorconfig`; woort's CMake sets no `/W` or `-Wall`). CI (`.gitlab-ci.yml`, GitLab) builds Debug and RelWithDebInfo on Windows Server 2022 x64, macOS arm64, Ubuntu 22.04 arm64 and Ubuntu 20.04 x86_64.
- A clean MSVC build is not enough. Clang rejects a callback whose signature no longer matches its typedef (`-Wincompatible-function-pointer-types`), and GCC rejects a `#pragma` inside an initializer list (diagnostic push / pop belongs at file scope around the declaration). Clang also rejects an attribute placed after a storage class: `static WOORT_NODISCARD T f(void)` compiles on MSVC and fails on macOS as `'nodiscard' attribute cannot be applied to types`, so `WOORT_NODISCARD` goes first.
- The JIT is on by default only where `NDEBUG` is defined (Release and RelWithDebInfo), so a Debug run never executes JIT code. Run RelWithDebInfo as well when touching opcodes, IRv2 lowering or the backends.

### Writing a test

- Each `test/*.c` is its own executable, linked against `woort` and `woort_options`, with `include/` and `src/` on the include path, so tests include internal headers (`woort_vm.h`, `woort_irv2_core.h`) directly. Keep scratch drivers out of `test/`.
- Skeleton:

  ```c
  #include "woort.h"
  #include "woort_ir.h"   /* only when the test uses the IR or the CodeEnv API */

  int main(int argc, char** argv)
  {
      woort_init(0, NULL);
      woort_VMRuntime* vm = NULL;
      woort_VMRuntime_create(&vm);
      /* ... */
      woort_VMRuntime_destroy(vm);
      woort_shutdown();
      return 0;
  }
  ```

- IRv2 tests share the helpers in `test/test_irv2_common.h` (`_run_program`, `_run_both` for interpreter and JIT, `_expect_panic`, `_check_int`). A test that only compiles and never runs code calls `woort_IRCompiler_create()` directly instead of creating a VM.
- Take the GC scope around constant writes as shown under Memory and GC; never `woort_CodeEnv_lock`.
- When a test guards one specific condition, check that it fails with that guard reverted, and say so in the commit message.

### Working on this Windows workstation

- `cl` and `ninja` are not on PATH in Git Bash. Put the build in a `.bat` that first calls `vcvars64.bat` (x64) or `vcvarsarm64.bat` (native arm64, the only build whose timings mean anything), point CMake at VS's bundled Ninja with `-DCMAKE_MAKE_PROGRAM=...`, and run the `.bat` as `cmd.exe //c "C:/path/to/x.bat"` (forward slashes). An existing build directory needs the vcvars of the architecture it was configured with.
- Compiler diagnostics are localized (GBK): read build logs with `iconv -c -f GBK -t UTF-8`, and search logs or process lists with `/usr/bin/grep -a`; the default `grep` is a ugrep wrapper that silently matches nothing in a non-UTF-8 file.
- A failed `assert` or `abort()` in a Debug executable pops a modal CRT dialog on the desktop and the process waits. Run test executables under `timeout` and pass `ctest --timeout`.
- Git Bash reports exit code 127 when a native process dies from a fast fail or a stack overflow; it does not mean "command not found".
- No native debugger and no POSIX environment are installed; a failure that CI sees only on Linux or macOS has to be reasoned from the code.

## Commits

- The message starts with `* ` and is written in Chinese with full-width punctuation. It is precise, not detailed: the diff already says what changed, so the message carries only what the diff cannot show.
- Its length follows the complexity of the change:
  - A simple change (a rename, a naming cleanup, doc or comment edits) is the subject line alone, naming the scope: `* 库内部类型按使用范围区分命名`. Doc and comment edits are never described; `修正 XXXX 的注释` or `文档同步` is enough.
  - A change with a mechanism to explain (a bug fix) adds a few indented `  - ` lines that explain it conceptually: what goes wrong, under which condition, by what means it is avoided.

    ```
    * 修复一个 GC 标记阶段可能导致对象漏标导致的崩溃
      - GC标记阶段，因为工作线程实现的 XXX 问题，在 YYY 的情况下，可能导致漏标
      - 通过 ZZZZ 手段避免出现此情况，并补充断言
    ```

- Never enumerate files, functions or fix steps, and never write a test or verification note: the remote CI runs the other platforms. Nothing beyond those lines, no trailers.
- A large change may be split into several commits while it is still being worked on, and a single one of them may be incomplete. Mark such a commit with `WIP: ` in front of its message (`WIP: * ...`); it says that the commit is still work in progress.
- Commit where the request says (the current `master`, or a new `fix/...` branch) and push only when the request says push. Run `git fetch origin` first.
- When asked to commit, do not build or run tests: review the diff for typos and obvious mistakes.
- A modified `WOORT_VERSION` in `include/woort.h` is the maintainer's own change and is never swept into another commit.

## Documentation to read first

| Area | Read |
|---|---|
| Index and code map | `doc/README.md` |
| Using the runtime, native functions, runtime options | `doc/runtime.md` |
| GC types, write barriers, collector | `doc/gc.md` |
| IRv2 lowering, slots, typing rules | `doc/irv2.md` (「层级框架」,「安全规则」) |
| New opcodes, low-level IR emitters | `doc/opcodes.md`, `doc/ir.md` |
| Value representation and boxing | `doc/values.md` |
| Serialization, VFS, dylib, WAIPO debugger, threads | `doc/subsystems.md` |

`doc/README.md` and `doc/gc.md` cite this file; keep it in step when a convention changes.
