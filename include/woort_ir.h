#pragma once

/*
 * Low-level IR and the compiler-side CodeEnv API.
 *
 * The IR compiler (woort_IRCompiler) builds a function instruction by
 * instruction over unlimited, mutable virtual registers; jumps are
 * expressed with explicit labels. woort_IRCompiler_finish() assigns
 * registers and stack slots, splits the instruction lists into basic
 * blocks and produces a CodeEnv.
 *
 * This header also declares the CodeEnv API that belongs to the compiler
 * and instrumentation side: constant pool and static storage access,
 * function lookup by IR handle, source locations, breakpoint traps,
 * disassembly, the extern constant registry, extern library association,
 * JIT compilation and the deprecated lock/unlock GC-scope pair. Lifecycle
 * and binary serialization are declared in woort.h.
 *
 * It includes woort.h and is not included by it: code that only runs a
 * VM does not need this header. The typed SSA IR in woort_irv2.h is
 * built on top of this layer.
 */

#include "woort.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========== IR Types ========== */

/** @brief Opaque handle to an IR compiler used to build CodeEnv objects. */
typedef struct woort_IRCompiler woort_IRCompiler;

/** @brief Opaque handle to an IR function being compiled. */
typedef struct woort_IRFunction woort_IRFunction;

/** @brief Opaque handle to an IR virtual register (value operand). */
typedef struct woort_IRValue woort_IRValue;

/** @brief Opaque handle to an IR label (branch target). */
typedef struct woort_IRLabel woort_IRLabel;

/** @brief Index into the constant pool of a CodeEnv. */
typedef uint32_t woort_IRConstantIndex;

/** @brief Index into the static data area of a CodeEnv. */
typedef uint32_t woort_IRStaticIndex;

/* ========== CodeEnv IR API ========== */

/**
 * @brief Query the compiled bytecode address of a function within a CodeEnv.
 * @param code_env     The code environment to query. Must not be NULL.
 * @param f            The IR function handle to look up.
 * @param[out] out_f_addr  Pointer to receive the bytecode address. Must not be NULL.
 * @return true if the function was found, false otherwise.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_CodeEnv_query_function(
    const woort_CodeEnv* code_env,
    const woort_IRFunction* f,
    const woort_Bytecode** out_f_addr);

/**
 * @brief Deprecated. Enters the GC scope of the calling thread.
 *
 * No longer a mutex for the CodeEnv. It forwards to
 * woort_GC_sync_marking_lock(): on a thread without a running VM it takes
 * the marking sync lock, so that the write barriers of the constant pool
 * setters may run; on a thread with a running VM it does nothing (the VM
 * provides the scope). Calls may be nested.
 *
 * New code takes the GC scope itself instead:
 *
 * @code
 *   bool locked = woort_GC_sync_marking_lock();
 *   woort_CodeEnv_set_const_int(cenv, cidx, 42);
 *   if (locked) woort_GC_sync_marking_unlock();
 * @endcode
 *
 * @param code_env  Ignored.
 */
WOORT_DEPRECATED WOORT_LIB_API void woort_CodeEnv_lock(
    const woort_CodeEnv* code_env);

/**
 * @brief Deprecated. Leaves the GC scope entered by woort_CodeEnv_lock().
 * @param code_env  Ignored.
 */
WOORT_DEPRECATED WOORT_LIB_API void woort_CodeEnv_unlock(
    const woort_CodeEnv* code_env);

/**
 * @brief Look up the source location by given bytecode offset.
 *
 * bytecode_offset is relative to m_code_begin.
 *
 * @param env             The code environment. Must not be NULL.
 * @param bytecode_offset The bytecode offset to look up.
 * @param[out] out_location  Pointer to receive the source location. Must not be NULL.
 * @return true if a matching source location was found.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_CodeEnv_find_srcloc_by_offset(
    const woort_CodeEnv* env,
    uint32_t bytecode_offset,
    woort_SourceLocation* out_location);

/**
 * @brief Look up the bytecode offset closest to a given source location.
 *
 * filepath can be any string pointer (internally compared using strcmp).
 *
 * @param env       The code environment. Must not be NULL.
 * @param filepath  The source file path to look up.
 * @param line      The source line number.
 * @param[out] out_bytecode_offset  Pointer to receive the bytecode offset. Must not be NULL.
 * @return true if a matching entry was found.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_CodeEnv_find_offset_by_srcloc(
    const woort_CodeEnv* env,
    const char* filepath,
    uint32_t line,
    uint32_t* out_bytecode_offset);

/**
 * @brief Callback invoked for each bytecode offset matching a source line.
 *
 * @param bytecode_offset Bytecode offset relative to m_code_begin.
 * @param user_data       Opaque data passed to the foreach function.
 * @return false to stop the iteration early, true to continue.
 */
typedef bool (*woort_CodeEnv_OffsetCallback)(
    uint32_t bytecode_offset,
    void* user_data);

/**
 * @brief Enumerate every bytecode offset associated with a source line.
 *
 * A single source line can compile to multiple instructions (e.g. a 'for'
 * header emits separate code for the initializer, the condition and the
 * increment). Every entry whose source location matchs the given line is
 * visited in ascending bytecode offset order. If no entry matchs the line,
 * the function falls back to the nearest line that has entries (preferring
 * lines at or after the requested one), mirroring
 * woort_CodeEnv_find_offset_by_srcloc.
 *
 * filepath can be any string pointer (internally compared using strcmp).
 *
 * @param env       The code environment. Must not be NULL.
 * @param filepath  The source file path to look up.
 * @param line      The source line number.
 * @param callback  Invoked for each matching bytecode offset. Must not be NULL.
 * @param user_data Opaque data passed to the callback. May be NULL.
 * @return true if at least one matching entry was visited.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_CodeEnv_foreach_offset_by_srcloc(
    const woort_CodeEnv* env,
    const char* filepath,
    uint32_t line,
    woort_CodeEnv_OffsetCallback callback,
    /* OPTIONAL */ void* user_data);

/**
 * @brief Look up the function name for a given bytecode offset.
 *
 * Searches the function boundary table to find the function that contains
 * the given bytecode offset.
 *
 * @param env             The code environment. Must not be NULL.
 * @param bytecode_offset The bytecode offset to look up.
 * @return The function name, or NULL if no function boundary contains the offset
 *         or the function is anonymous.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const char* woort_CodeEnv_find_function_name_by_offset(
    const woort_CodeEnv* env,
    uint32_t bytecode_offset);

/**
 * @brief Set a breakpoint (trap) at the given bytecode address.
 *
 * Replaces the bytecode instruction at @p code with the DEBUGTRAP opcode,
 * saving the original instruction in an internal lookup table so it can be
 * restored later by woort_CodeEnv_clear_trap().  Thread-safe: acquires the
 * CodeEnv mutex internally.
 *
 * @param env   The code environment. Must not be NULL.
 * @param code  Pointer to the bytecode instruction to trap.  Must point into
 *              the range [env->m_code_begin, env->m_code_end).
 * @return true  if the trap was set successfully (the address was not already
 *               trapped).
 * @return false if the address was already trapped or the internal hashmap
 *               ran out of memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_CodeEnv_set_trap(
    woort_CodeEnv* env,
    woort_Bytecode* code);

/**
 * @brief Clear a breakpoint (trap) at the given bytecode address.
 *
 * Restores the original bytecode instruction that was overwritten by
 * woort_CodeEnv_set_trap() and removes the trap record.  Thread-safe:
 * acquires the CodeEnv mutex internally.
 *
 * @param env   The code environment. Must not be NULL.
 * @param code  Pointer to the bytecode instruction whose trap should be
 *              cleared.  Must point into the range
 *              [env->m_code_begin, env->m_code_end).
 * @return true  if the trap was found and cleared successfully.
 * @return false if no trap was set at the given address.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_CodeEnv_clear_trap(
    woort_CodeEnv* env,
    woort_Bytecode* code);

/**
 * @brief Retrieve the original (pre-trap) bytecode instruction at the given
 *        address.
 *
 * If the instruction at @p code has been replaced by a DEBUGTRAP opcode
 * (i.e. a breakpoint is active), this function looks up and returns the
 * original instruction from the internal trap record.  If no trap is set,
 * the bytecode is returned as-is.  Thread-safe: a trap lookup takes the
 * environment's own mutex for its breakpoint records, so this may be
 * called while the JIT compiles (which holds the environment's state
 * mutex).
 *
 * This is primarily useful for disassembly or inspection of bytecode that
 * may have active breakpoint traps.
 *
 * @param env   The code environment. Must not be NULL.
 * @param code  Pointer to the bytecode instruction to read.  Must point into
 *              the range [env->m_code_begin, env->m_code_end).
 * @return The original bytecode instruction at the given address.
 */
WOORT_NODISCARD WOORT_LIB_API woort_Bytecode woort_CodeEnv_raw_trap(
    woort_CodeEnv* env,
    const woort_Bytecode* code);

/**
 * @brief Disassemble and print codes to stdout.
 * @param env  The code environment to dump. Must not be NULL.
 */
WOORT_LIB_API void woort_CodeEnv_dumps(
    const woort_CodeEnv* env);

/**
 * @brief Register an extern constant with the given name and IR constant index.
 * @param env   The code environment. Must not be NULL.
 * @param name  The name of the extern constant. Must not be NULL.
 * @param cidx  The IR constant index to associate with the name.
 * @return true on success, false if the name already exists or out of memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_CodeEnv_register_extern_constant(
    woort_CodeEnv* env,
    const char* name,
    woort_IRConstantIndex cidx);

/**
 * @brief Find the IR constant index of an extern constant by name.
 * @param env       The code environment. Must not be NULL.
 * @param name      The name of the extern constant to look up. Must not be NULL.
 * @param[out] out_cidx  Pointer to receive the IR constant index. Must not be NULL.
 * @return true if the extern constant was found, false otherwise.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_CodeEnv_find_extern_constant(
    const woort_CodeEnv* env,
    const char* name,
    woort_IRConstantIndex* out_cidx);

/**
 * @brief Associate a dynamic library handle with a CodeEnv.
 *
 * The library's reference count is incremented.  When the CodeEnv is
 * garbage-collected, woort_dylib_unload(WOORT_DYLIB_UNREF) is called on
 * every associated library, ensuring the library outlives the CodeEnv
 * but is released when the CodeEnv is no longer needed.
 *
 * @param env  The code environment. Must not be NULL.
 * @param lib  The library handle to associate. Must not be NULL.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_CodeEnv_add_extern_lib(
    woort_CodeEnv* env,
    woort_Dylib* lib);

/**
 * @brief JIT-compile every function in a code environment.
 *
 * Compiles all functions in @p cenv to native code through
 * _woort_JIT_compile_env() and rewrites the script call opcodes in place so
 * the VM executes the compiled bodies on subsequent invocations. The CodeEnv
 * write lock is held for the whole compilation, serializing it against a
 * concurrent dejit.
 *
 * @param cenv  The code environment to compile. Must not be NULL.
 *
 * @note Do not call this on a code environment that is booted through
 *       woort_bootup(). woort_bootup() JIT-compiles the code environment
 *       itself when its @p jit argument is true, so a separate call is at
 *       best redundant and, when the VM is already executing @p cenv's
 *       bytecode, corrupts execution by rewriting the opcodes underneath
 *       the running interpreter. To run a booted code environment under
 *       JIT, pass @c jit = true to woort_bootup() instead.
 */
WOORT_LIB_API void woort_CodeEnv_jit(woort_CodeEnv* cenv);

/* ========== IR Compiler ========== */

/**
 * @brief Create a new IR compiler instance.
 * @return The new compiler handle, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRCompiler* woort_IRCompiler_create(void);

/**
 * @brief Close and destroy an IR compiler instance.
 * @param c  The compiler to close. Must not be NULL.
 */
WOORT_LIB_API void woort_IRCompiler_close(
    woort_IRCompiler* c);

/**
 * @brief Intern a string in the compiler's string pool.
 *
 * Returns a stable pointer for the given string.  Identical content
 * returns the same pointer, enabling pointer-equality comparisons in
 * source-location lookups.  Required by woort_IRFunction_push_srcloc().
 *
 * @param c    The compiler. Must not be NULL.
 * @param str  The string to intern. May be NULL.
 * @return A stable pointer to the interned string, or NULL on OOM
 *         or if str is NULL.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const char* woort_IRCompiler_intern_string(
    woort_IRCompiler* c,
    /* OPTIONAL */ const char* str);

/**
 * @brief Add a new function definition to the compiler.
 * @param c              The compiler. Must not be NULL.
 * @param param_count    The number of parameters the function accepts.
 * @param captured_count The number of captured upvalues the function closes over.
 * @param[out] out_f     Pointer to receive the IR function handle. Must not be NULL.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRCompiler_add_function(
    woort_IRCompiler* c,
    uint32_t param_count,
    uint32_t captured_count,
    woort_IRFunction** out_f);

/**
 * @brief Allocate a new constant pool slot and return its index.
 * @param c  The compiler. Must not be NULL.
 * @return The index of the newly allocated constant slot.
 */
WOORT_NODISCARD WOORT_LIB_API woort_IRConstantIndex woort_IRCompiler_add_constant(
    woort_IRCompiler* c);

/**
 * @brief Allocate a new static data slot and return its index.
 * @param c  The compiler. Must not be NULL.
 * @return The index of the newly allocated static slot.
 */
WOORT_NODISCARD WOORT_LIB_API woort_IRStaticIndex woort_IRCompiler_add_static(
    woort_IRCompiler* c);

/**
 * @brief Finalize compilation and produce a CodeEnv.
 *
 * Once this function is called, the woort_IRCompiler will become a read-only object, 
 * and no new functions, instructions, constants, or static variables can be added to 
 * it.
 *
 * @param c              The compiler. Must not be NULL.
 * @param[out] out_cenv  Pointer to receive the compiled CodeEnv. Must not be NULL.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRCompiler_finish(
    woort_IRCompiler* c,
    woort_CodeEnv** out_cenv);

/**
 * @brief Create a new virtual register in the function.
 * @param f  The IR function. Must not be NULL.
 * @return The new IR value handle, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRValue* woort_IRFunction_new_vreg(
    woort_IRFunction* f);

/**
 * @brief Get the virtual register for a function parameter (pre-allocated at SB+3+idx).
 * @param f         The IR function. Must not be NULL.
 * @param param_idx Zero-based parameter index.
 * @return The IR value handle for the parameter, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRValue* woort_IRFunction_get_argument(
    woort_IRFunction* f,
    uint32_t param_idx);

/**
 * @brief Get the virtual register for a captured variable (closure upvalue).
 * @param f            The IR function. Must not be NULL.
 * @param captured_idx Zero-based captured variable index.
 * @return The IR value handle for the captured variable, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRValue* woort_IRFunction_get_captured(
    woort_IRFunction* f,
    uint32_t captured_idx);

/**
 * @brief Create a new label (branch target) in the function.
 * @param f  The IR function. Must not be NULL.
 * @return The new label handle, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRLabel* woort_IRFunction_new_label(
    woort_IRFunction* f);

/**
 * @brief Get an IR value representing constant pool entry G[idx].
 *
 * Multiple calls with the same const_index return the same IRValue* (naturally deduplicated).
 * The returned IRValue* has m_source set to WOORT_IRVALUE_SOURCE_CONST.
 *
 * @param f    The IR function. Must not be NULL.
 * @param idx  The constant pool index.
 * @return The IR value for the constant, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRValue* woort_IRFunction_fetch_const(
    woort_IRFunction* f,
    woort_IRConstantIndex idx);

/**
 * @brief Push a source location onto the function's source location stack.
 *
 * Subsequently emitted IR instructions will be associated with the top-of-stack
 * source location.
 *
 * @param f             The IR function. Must not be NULL.
 * @param filepath      Interned source file path string (may be NULL).
 * @param begin_line    Start line number.
 * @param begin_column  Start column number.
 * @param end_line      End line number.
 * @param end_column    End column number.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRFunction_push_srcloc(
    woort_IRFunction* f,
    /* OPTIONAL */ const char* filepath,
    uint32_t begin_line,
    uint32_t begin_column,
    uint32_t end_line,
    uint32_t end_column);

/**
 * @brief Pop the top-of-stack source location.
 *
 * The stack must not be empty, otherwise an assert is triggered.
 *
 * @param f  The IR function. Must not be NULL.
 */
WOORT_LIB_API void woort_IRFunction_pop_srcloc(woort_IRFunction* f);

/**
 * @brief Set the name of an IR function.
 *
 * The name string need not be interned; it will be copied into the
 * CodeEnv's string pool during woort_IRCompiler_finish().
 * The pointer must remain valid until after finish() completes.
 *
 * @param f     The IR function. Must not be NULL.
 * @param name  The function name. Must not be NULL.
 */
WOORT_LIB_API void woort_IRFunction_set_name(
    woort_IRFunction* f,
    const char* name);

/**
 * @brief Record a local variable name -> IRValue mapping for debug info.
 *
 * During woort_IRCompiler_finish(), each recorded mapping is resolved to
 * a stack offset and transferred into the CodeEnv's m_pdb.m_local_var_debug_info.
 *
 * finish() keeps every write to @p v where it is: a MOV that reads @p v is
 * not folded into the instruction that produced its value, so the slot holds
 * the variable's current value.
 *
 * @param f     The IR function. Must not be NULL.
 * @param name  The variable name. Must not be NULL.
 * @param v     The IR value representing the variable. Must not be NULL.
 */
WOORT_LIB_API void woort_IRFunction_record_local_var(
    woort_IRFunction* f,
    const char* name,
    woort_IRValue* v);

/**
 * @brief Record a static variable name -> IRStaticIndex mapping for debug info.
 *
 * During woort_IRCompiler_finish(), each recorded mapping is transferred
 * into the CodeEnv's m_pdb.m_static_var_debug_info.
 *
 * @param c     The IR compiler. Must not be NULL.
 * @param name  The variable name. Must not be NULL.
 * @param idx   The static data index to associate with the variable.
 */
WOORT_LIB_API void woort_IRCompiler_record_static_var(
    woort_IRCompiler* c,
    const char* name,
    woort_IRStaticIndex idx);

/**
 * @name IR Instruction Emission
 * @brief woort_IR_* functions will append an IROp to the linear instruction list of @p f.
 * @return true on success, false on out-of-memory or invalid arguments.
 * @{
 */

 /** @name Data Movement */
 /**@{*/

/**
 * @brief Deprecated. No-operation: retained for compatibility, emits no instruction.
 *
 * The bytecode NOP opcode has been removed. This function does nothing and
 * always returns true.
 *
 * @param f  The function. Must not be NULL.
 * @return Always true.
 */
WOORT_NODISCARD WOORT_DEPRECATED WOORT_LIB_API bool woort_IR_NOP(
    woort_IRFunction* f);

/**
 * @brief Move: dst = src.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param src  Source value.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MOV(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* src);

/**
 * @brief Load static: dst = Static[idx].
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param idx  Static storage index to load from.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LOAD(
    woort_IRFunction* f,
    woort_IRValue* dst,
    woort_IRStaticIndex idx);

/**
 * @brief Store static: Static[idx] = src.
 *
 * @param f    The function receiving the instruction.
 * @param idx  Static storage index to store into.
 * @param src  Value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STORE(
    woort_IRFunction* f,
    woort_IRStaticIndex idx,
    const woort_IRValue* src);

/**
 * @brief Load through pvalue pointer: dst = *ptr.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param ptr  Register holding the pvalue pointer to read.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LOADPVALUE(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* ptr);

/**
 * @brief Store through pvalue pointer (with write barrier): *ptr = src.
 *
 * @param f    The function receiving the instruction.
 * @param ptr  Register holding the pvalue pointer to write through.
 * @param src  Value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STOREPVALUE(
    woort_IRFunction* f,
    const woort_IRValue* ptr,
    const woort_IRValue* src);

/**
 * @brief Box src into a new pvalue pointer: dst = new box(src).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param src  Value to box.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MKPVALUE(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* src);

/**@}*/

/** @name Stack Operations */
/**@{*/

/**
 * @brief Push value onto stack with overflow check.
 *
 * @param f    The function receiving the instruction.
 * @param src  Value to push.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_PUSHCHK(
    woort_IRFunction* f,
    const woort_IRValue* src);

/**
 * @brief Push static storage value onto stack with overflow check.
 *
 * Equivalent to LOAD + PUSHCHK but without intermediate vreg.
 *
 * @param f    The function receiving the instruction.
 * @param src  Static storage index of the value to push.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_PUSHSTATICCHK(
    woort_IRFunction* f,
    woort_IRStaticIndex src);

/**
 * @brief Pop top of stack into dst.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_POP(
    woort_IRFunction* f,
    woort_IRValue* dst);

/**
 * @brief Pop count items from stack (discard).
 *
 * @param f      The function receiving the instruction.
 * @param count  Number of items to pop. Nothing is emitted when it is zero.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_POPR(
    woort_IRFunction* f,
    uint32_t count);

/**
 * @brief Pop count_src items from stack (discard, count from register).
 *
 * @param f          The function receiving the instruction.
 * @param count_src  Register holding the number of items to pop.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_POPRS(
    woort_IRFunction* f,
    const woort_IRValue* count_src);

/**@}*/

/** @name Type Conversions */
/**@{*/

/**
 * @brief Convert integer to real: dst = (woort_Real)src.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param src  Value to convert.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_ITOR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* src);

/**
 * @brief Convert integer to string: dst = tostring(src).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param src  Value to convert.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_ITOS(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* src);

/**
 * @brief Convert real to integer: dst = (woort_Int)src.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param src  Value to convert.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_RTOI(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* src);

/**
 * @brief Convert real to string: dst = tostring(src).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param src  Value to convert.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_RTOS(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* src);

/** @}*/

/** @name Function Calls */
/**@{*/

/**
 * @brief Call a woolang function (NEAR).
 * @param f       The IR function being compiled.
 * @param target  Constant pool index of the callee.
 * @param argc    Number of arguments already pushed onto the stack.
 * @param dst     Destination register for the return value (may be NULL for void calls).
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_CALLNWO(
    woort_IRFunction* f,
    woort_IRConstantIndex target,
    uint32_t argc,
    /* OPTIONAL */ woort_IRValue* dst);

/**
 * @brief Call a native function.
 * @param f       The IR function being compiled.
 * @param target  Constant pool index of the callee.
 * @param argc    Number of arguments already pushed onto the stack.
 * @param dst     Destination register for the return value (may be NULL for void calls).
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_CALLNFP(
    woort_IRFunction* f,
    woort_IRConstantIndex target,
    uint32_t argc,
    /* OPTIONAL */ woort_IRValue* dst);

/**
 * @brief Call a JIT-compiled function.
 * @param f       The IR function being compiled.
 * @param target  Constant pool index of the callee.
 * @param argc    Number of arguments already pushed onto the stack.
 * @param dst     Destination register for the return value (may be NULL for void calls).
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_CALLNJIT(
    woort_IRFunction* f,
    woort_IRConstantIndex target,
    uint32_t argc,
    /* OPTIONAL */ woort_IRValue* dst);

/**
 * @brief Indirect call through a function value (closure / first-class function).
 * @param f        The IR function being compiled.
 * @param func_val Register holding the callable value.
 * @param argc     Number of arguments already pushed onto the stack.
 * @param dst      Destination register for the return value (may be NULL for void calls).
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_CALL(
    woort_IRFunction* f,
    const woort_IRValue* func_val,
    uint32_t argc,
    /* OPTIONAL */ woort_IRValue* dst);

/**@}*/

/** @name Closures / Containers */
/**@{*/

/**
 * @brief Create a closure: dst = new Closure(func_idx, captures...).
 * @param f          The IR function being compiled.
 * @param dst        Destination register for the new closure.
 * @param elem_count Number of captured upvalues on the stack.
 * @param func_idx   Constant pool index of the enclosed function.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MKCLOSURE(
    woort_IRFunction* f,
    woort_IRValue* dst,
    uint32_t elem_count,
    woort_IRConstantIndex func_idx);

/**
 * @brief Create a vector: dst = new Vec, and emplace elements.
 * @param f          The IR function being compiled.
 * @param dst        Destination register for the new vector.
 * @param elem_count Number of elements already pushed onto the stack.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MKVEC(
    woort_IRFunction* f,
    woort_IRValue* dst,
    uint32_t elem_count);

/**
 * @brief Create a map: dst = new Map, and emplace key-value pairs.
 * @param f            The IR function being compiled.
 * @param dst          Destination register for the new map.
 * @param kvpair_count Number of key-value pairs already pushed onto the stack.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MKMAP(
    woort_IRFunction* f,
    woort_IRValue* dst,
    uint32_t kvpair_count);

/**
 * @brief Create a struct: dst = new Struct(fields...).
 * @param f          The IR function being compiled.
 * @param dst        Destination register for the new struct.
 * @param elem_count Number of field values already pushed onto the stack.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MKSTRUCT(
    woort_IRFunction* f,
    woort_IRValue* dst,
    uint32_t elem_count);

/**
 * @brief Create a vector from the elements at the top of the stack, without popping them.
 *
 * The elements stay on the stack and sp is unchanged, unlike woort_IR_MKVEC().
 * @param f          The IR function being compiled.
 * @param dst        Destination register for the new vector.
 * @param elem_count Number of elements at the top of the stack. At most 255.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MKVECNP(
    woort_IRFunction* f,
    woort_IRValue* dst,
    uint32_t elem_count);

/**
 * @brief Create a map from the key-value pairs at the top of the stack, without popping them.
 *
 * The values stay on the stack and sp is unchanged, unlike woort_IR_MKMAP().
 * @param f            The IR function being compiled.
 * @param dst          Destination register for the new map.
 * @param kvpair_count Number of key-value pairs at the top of the stack. At most 255.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MKMAPNP(
    woort_IRFunction* f,
    woort_IRValue* dst,
    uint32_t kvpair_count);

/**
 * @brief Create a struct from the fields at the top of the stack, without popping them.
 *
 * The fields stay on the stack and sp is unchanged, unlike woort_IR_MKSTRUCT().
 * @param f          The IR function being compiled.
 * @param dst        Destination register for the new struct.
 * @param elem_count Number of field values at the top of the stack. At most 255.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MKSTRUCTNP(
    woort_IRFunction* f,
    woort_IRValue* dst,
    uint32_t elem_count);

/**
 * @brief Create a closure from the captures at the top of the stack, without popping them.
 *
 * The captured values stay on the stack and sp is unchanged, unlike woort_IR_MKCLOSURE().
 * @param f          The IR function being compiled.
 * @param dst        Destination register for the new closure.
 * @param elem_count Number of captured upvalues on the stack. At most 255.
 * @param func_idx   Constant pool index of the enclosed function.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MKCLOSURENP(
    woort_IRFunction* f,
    woort_IRValue* dst,
    uint32_t elem_count,
    woort_IRConstantIndex func_idx);

/**
 * @brief Create a tagged union: dst = new Union(union_id, src).
 * @param f         The IR function being compiled.
 * @param dst       Destination register for the new union value.
 * @param src       Source register holding the union payload value.
 * @param union_id  Variant tag identifying which union case this is.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MKUNION(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* src,
    uint32_t union_id);

/**@}*/

/** @name Dynamic Typing (Boxing / Unboxing) */
/**@{*/

/**
 * @brief Box a value into a dynamic container: dst = Box(typ, src).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param typ  Type tag stored in the box.
 * @param src  Value to box.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_BOXDYN(
    woort_IRFunction* f,
    woort_IRValue* dst,
    uint8_t typ,
    const woort_IRValue* src);

/**
 * @brief Unbox a dynamic value: dst = unbox(src, typ). Panics if type mismatches.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param typ  Type tag expected inside the box.
 * @param src  Register holding the dynamic value to unbox.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_UNBOXDYN(
    woort_IRFunction* f,
    woort_IRValue* dst,
    uint8_t typ,
    const woort_IRValue* src);

/**
 * @brief Check dynamic type: dst = (unbox_type(src) == typ).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param typ  Type tag to compare against.
 * @param src  Register holding the dynamic value to check.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_CHECKDYN(
    woort_IRFunction* f,
    woort_IRValue* dst,
    uint8_t typ,
    const woort_IRValue* src);

/**
 * @brief Box and push a dynamic value onto the stack.
 *
 * @param f    The function receiving the instruction.
 * @param typ  Type tag stored in the box.
 * @param src  Value to box and push.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_PUSHBOXDYN(
    woort_IRFunction* f,
    uint8_t typ,
    const woort_IRValue* src);

/**@}*/

/** @name String / Boxed Conversions */
/**@{*/

/**
 * @brief Convert string value to T8-specified type: dst = cast_to<T>(src).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param typ  Target T8 type to cast to.
 * @param src  Source string value.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_CASTSTO(
    woort_IRFunction* f,
    woort_IRValue* dst,
    uint8_t typ,
    const woort_IRValue* src);

/**
 * @brief Convert T8-typed value to string: dst = tostring(src).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param typ  T8 type of the source value.
 * @param src  Source value.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_CASTSFROM(
    woort_IRFunction* f,
    woort_IRValue* dst,
    uint8_t typ,
    const woort_IRValue* src);

/**
 * @brief Unbox a BOXED value to T8-specified type: dst = unbox_to<T>(src).
 *
 * A boxed nil converts to STRING only (or unboxes as NIL); any other type panics
 * (bad cast).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param typ  Target T8 type to unbox to.
 * @param src  Source boxed value.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_CASTDYN(
    woort_IRFunction* f,
    woort_IRValue* dst,
    uint8_t typ,
    const woort_IRValue* src);

/**
 * @brief Assert BOXED value is of T8-specified type; panic if not.
 *
 * @param f    The function receiving the instruction.
 * @param typ  T8 type the value must have.
 * @param src  Source boxed value.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_ASSERTDYN(
    woort_IRFunction* f,
    uint8_t typ,
    const woort_IRValue* src);

/**@}*/

/** @name Integer Arithmetic (dst = a OP b) */
/**@{*/

/**
 * @brief Integer addition: dst = a + b.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_ADDI(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Integer subtraction: dst = a - b.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_SUBI(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Integer multiplication: dst = a * b.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MULI(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Integer division overflow check: panics if a == INT64_MIN.
 *
 * @param f  The function receiving the instruction.
 * @param a  Dividend to check.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_CHKDIVIL(
    woort_IRFunction* f,
    const woort_IRValue* a);
/**
 * @brief Integer division guard: panics if a == 0 or a == -1.
 *
 * @param f  The function receiving the instruction.
 * @param a  Divisor to check.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_CHKDIVIR(
    woort_IRFunction* f,
    const woort_IRValue* a);
/**
 * @brief Integer division zero guard: panics if a == 0.
 *
 * @param f  The function receiving the instruction.
 * @param a  Divisor to check.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_CHKDIVIRZ(
    woort_IRFunction* f,
    const woort_IRValue* a);
/**
 * @brief Integer division full check: panics if b == 0 or (b == -1 and a == INT64_MIN).
 *
 * @param f  The function receiving the instruction.
 * @param a  Dividend.
 * @param b  Divisor.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_CHKDIVILR(
    woort_IRFunction* f,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Integer division: dst = a / b.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_DIVI(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Integer modulo: dst = a % b.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MODI(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Integer negation: dst = -src.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param src  Value to negate.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_NEGI(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* src);

/**@}*/

/** @name Integer Comparison (dst = (a OP b) ? 1 : 0) */
/**@{*/

/**
 * @brief Integer less-than: dst = (a < b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LTI(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Integer greater-than: dst = (a > b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_GTI(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Integer less-or-equal: dst = (a <= b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LEI(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Integer greater-or-equal: dst = (a >= b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_GEI(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Integer equal: dst = (a == b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_EQI(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Integer not-equal: dst = (a != b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_NEI(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**@}*/

/** @name Real Arithmetic (dst = a OP b) */
/**@{*/

/**
 * @brief Real addition: dst = a + b.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_ADDR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Real subtraction: dst = a - b.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_SUBR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Real multiplication: dst = a * b.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MULR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Real division: dst = a / b.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_DIVR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Real modulo: dst = fmod(a, b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MODR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Real negation: dst = -src.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param src  Value to negate.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_NEGR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* src);

/**@}*/

/** @name Real Comparison (dst = (a OP b) ? 1 : 0) */
/**@{*/

/**
 * @brief Real less-than: dst = (a < b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LTR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Real greater-than: dst = (a > b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_GTR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Real less-or-equal: dst = (a <= b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LER(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Real greater-or-equal: dst = (a >= b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_GER(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Real equal: dst = (a == b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_EQR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Real not-equal: dst = (a != b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_NER(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**@}*/

/** @name String Operations */
/**@{*/

/**
 * @brief String concatenation: dst = a .. b.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_ADDS(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief String less-than (lexicographic): dst = (a < b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LTS(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief String greater-than (lexicographic): dst = (a > b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_GTS(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief String less-or-equal (lexicographic): dst = (a <= b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LES(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief String greater-or-equal (lexicographic): dst = (a >= b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_GES(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief String equal: dst = (a == b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_EQS(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief String not-equal: dst = (a != b).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_NES(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**@}*/

/** @name Logical Operations */
/**@{*/

/**
 * @brief Logical AND: dst = a && b.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LAND(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Logical OR: dst = a || b.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param a    Left operand.
 * @param b    Right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LOR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Logical NOT: dst = !src.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register.
 * @param src  Value to negate.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LNOT(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* src);

/**@}*/

/** @name Index Load (Read element from container) */
/**@{*/

/**
 * @brief Load vector element by integer index (bounds-checked): dst = container[idx].
 *
 * @param f          The function receiving the instruction.
 * @param dst        Destination virtual register.
 * @param container  Register holding the vector value.
 * @param idx        Register holding the element index.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LDIDVEC(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* container,
    const woort_IRValue* idx);

/**
 * @brief Load vector element by integer index (bounds-checked): dst = container[idx].
 *
 * @param f          The function receiving the instruction.
 * @param dst        Destination virtual register (receives a DynBox).
 * @param container  Register holding the vector value.
 * @param idx        Register holding the element index.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LDIDVECX(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* container,
    const woort_IRValue* idx);

/**
 * @brief Load struct field by constant index: dst = container[idx].
 *
 * @param f          The function receiving the instruction.
 * @param dst        Destination virtual register.
 * @param container  Register holding the struct value.
 * @param idx        Constant field index.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LDIDSTRUCT(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* container,
    uint32_t idx);

/**
 * @brief Load struct field by constant index, boxed as int (DynBox result): dst = box_int(container[idx]).
 *
 * @param f          The function receiving the instruction.
 * @param dst        Destination virtual register.
 * @param container  Register holding the struct value.
 * @param idx        Constant field index.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LDIDSTBOXI(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* container,
    uint32_t idx);

/**
 * @brief Load struct field by constant index, boxed as real (DynBox result): dst = box_real(container[idx]).
 *
 * @param f          The function receiving the instruction.
 * @param dst        Destination virtual register.
 * @param container  Register holding the struct value.
 * @param idx        Constant field index.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LDIDSTBOXR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* container,
    uint32_t idx);

/**
 * @brief Load struct field by constant index, boxed as bool (DynBox result): dst = box_bool(container[idx]).
 *
 * @param f          The function receiving the instruction.
 * @param dst        Destination virtual register.
 * @param container  Register holding the struct value.
 * @param idx        Constant field index.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LDIDSTBOXB(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* container,
    uint32_t idx);

/**
 * @brief Load string character by integer index: dst = container[idx].
 *
 * @param f          The function receiving the instruction.
 * @param dst        Destination virtual register.
 * @param container  Register holding the string value.
 * @param idx        Register holding the character index.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LDIDSTRING(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* container,
    const woort_IRValue* idx);

/**
 * @brief Load map element by integer key: dst = container[key].
 *
 * @param f          The function receiving the instruction.
 * @param dst        Destination virtual register.
 * @param container  Register holding the map value.
 * @param idx        Register holding the integer key.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LDIDDICTI(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* container,
    const woort_IRValue* idx);

/**
 * @brief Load map element by real key: dst = container[key].
 *
 * @param f          The function receiving the instruction.
 * @param dst        Destination virtual register.
 * @param container  Register holding the map value.
 * @param idx        Register holding the real key.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LDIDDICTR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* container,
    const woort_IRValue* idx);

/**
 * @brief Load map element by bool key: dst = container[key].
 *
 * @param f          The function receiving the instruction.
 * @param dst        Destination virtual register.
 * @param container  Register holding the map value.
 * @param idx        Register holding the bool key.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LDIDDICTB(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* container,
    const woort_IRValue* idx);

/**
 * @brief Load map element by boxed (dynamic) key: dst = container[key].
 *
 * @param f          The function receiving the instruction.
 * @param dst        Destination virtual register.
 * @param container  Register holding the map value.
 * @param idx        Register holding the boxed (dynamic) key.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LDIDDICTX(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* container,
    const woort_IRValue* idx);

/**
 * @brief Load map element by integer key (boxed result): dst = box(container[key]).
 *
 * @param f          The function receiving the instruction.
 * @param dst        Destination virtual register (receives a DynBox).
 * @param container  Register holding the map value.
 * @param idx        Register holding the integer key.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LDIDDICTIX(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* container,
    const woort_IRValue* idx);

/**
 * @brief Load map element by real key (boxed result): dst = box(container[key]).
 *
 * @param f          The function receiving the instruction.
 * @param dst        Destination virtual register (receives a DynBox).
 * @param container  Register holding the map value.
 * @param idx        Register holding the real key.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LDIDDICTRX(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* container,
    const woort_IRValue* idx);

/**
 * @brief Load map element by bool key (boxed result): dst = box(container[key]).
 *
 * @param f          The function receiving the instruction.
 * @param dst        Destination virtual register (receives a DynBox).
 * @param container  Register holding the map value.
 * @param idx        Register holding the bool key.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LDIDDICTBX(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* container,
    const woort_IRValue* idx);

/**
 * @brief Load map element by dynamic key (boxed result): dst = box(container[key]).
 *
 * @param f          The function receiving the instruction.
 * @param dst        Destination virtual register (receives a DynBox).
 * @param container  Register holding the map value.
 * @param idx        Register holding the boxed (dynamic) key.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_LDIDDICTXX(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* container,
    const woort_IRValue* idx);

/**@}*/

/** @name Container Length / Emptiness */
/**@{*/

/**
 * @brief Vector length: dst = len(vec).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register (receives an integer).
 * @param vec  Register holding the vector value.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_VECLEN(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* vec);

/**
 * @brief Map length: dst = len(map).
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register (receives an integer).
 * @param map  Register holding the map value.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MAPLEN(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* map);

/**
 * @brief String length in UTF-8 characters: dst = len(str), the same count as str_char_len.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register (receives an integer).
 * @param str  Register holding the string value.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STRLEN(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* str);

/**
 * @brief Vector emptiness: dst = (len(vec) == 0), written as an integer 0 or 1.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register (receives a bool).
 * @param vec  Register holding the vector value.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_VECEMPTY(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* vec);

/**
 * @brief Map emptiness: dst = (len(map) == 0), written as an integer 0 or 1.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register (receives a bool).
 * @param map  Register holding the map value.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_MAPEMPTY(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* map);

/**@}*/

/** @name Bitwise Operations (SUPER family) */
/**@{*/

/**
 * @brief Bitwise OR: dst = a | b.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register (receives an integer).
 * @param a    Register holding the left operand.
 * @param b    Register holding the right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_BITOR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Bitwise AND: dst = a & b.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register (receives an integer).
 * @param a    Register holding the left operand.
 * @param b    Register holding the right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_BITAND(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Bitwise XOR: dst = a ^ b.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register (receives an integer).
 * @param a    Register holding the left operand.
 * @param b    Register holding the right operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_BITXOR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Bitwise NOT: dst = ~a.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register (receives an integer).
 * @param a    Register holding the operand.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_BITNOT(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a);

/**
 * @brief Shift left: dst = a << (b mod 64).
 *
 * The count is taken modulo 64, like the hardware shift instructions.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register (receives an integer).
 * @param a    Register holding the value to shift.
 * @param b    Register holding the shift count.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_BITSHL(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Logical shift right: dst = (a as unsigned 64-bit) >> (b mod 64).
 *
 * The count is taken modulo 64, like the hardware shift instructions.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register (receives an integer).
 * @param a    Register holding the value to shift.
 * @param b    Register holding the shift count.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_BITSHR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**
 * @brief Arithmetic shift right: dst = a >> (b mod 64), the sign bit is kept.
 *
 * The count is taken modulo 64, like the hardware shift instructions.
 *
 * @param f    The function receiving the instruction.
 * @param dst  Destination virtual register (receives an integer).
 * @param a    Register holding the value to shift.
 * @param b    Register holding the shift count.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_BITASHR(
    woort_IRFunction* f,
    woort_IRValue* dst,
    const woort_IRValue* a,
    const woort_IRValue* b);

/**@}*/

/** @name Index Store — Vector (container[idx] = val) */
/**@{*/

/**
 * @brief Store integer value into vector at index.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the vector value.
 * @param idx  Register holding the element index.
 * @param val  Integer value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDVECI(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Store real value into vector at index.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the vector value.
 * @param idx  Register holding the element index.
 * @param val  Real value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDVECR(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Store bool value into vector at index.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the vector value.
 * @param idx  Register holding the element index.
 * @param val  Bool value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDVECB(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Store boxed (dynamic) value into vector at index.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the vector value.
 * @param idx  Register holding the element index.
 * @param val  Boxed (dynamic) value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDVECX(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**@}*/

/** @name Index Store — Dict (container[key] = val)
 *
 * Naming convention: STIDDICT{KeyType}{ValueType} where
 * I=int, R=real, B=bool, X=boxed(dynamic).
 * @{*/

/**
 * @brief Dict[int] = int.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the integer key.
 * @param val  Integer value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDDICTII(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Dict[int] = real.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the integer key.
 * @param val  Real value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDDICTIR(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Dict[int] = bool.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the integer key.
 * @param val  Bool value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDDICTIB(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Dict[int] = boxed.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the integer key.
 * @param val  Boxed (dynamic) value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDDICTIX(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Dict[real] = int.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the real key.
 * @param val  Integer value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDDICTRI(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Dict[real] = real.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the real key.
 * @param val  Real value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDDICTRR(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Dict[real] = bool.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the real key.
 * @param val  Bool value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDDICTRB(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Dict[real] = boxed.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the real key.
 * @param val  Boxed (dynamic) value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDDICTRX(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Dict[bool] = int.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the bool key.
 * @param val  Integer value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDDICTBI(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Dict[bool] = real.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the bool key.
 * @param val  Real value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDDICTBR(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Dict[bool] = bool.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the bool key.
 * @param val  Bool value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDDICTBB(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Dict[bool] = boxed.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the bool key.
 * @param val  Boxed (dynamic) value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDDICTBX(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Dict[boxed] = int.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the boxed (dynamic) key.
 * @param val  Integer value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDDICTXI(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Dict[boxed] = real.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the boxed (dynamic) key.
 * @param val  Real value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDDICTXR(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Dict[boxed] = bool.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the boxed (dynamic) key.
 * @param val  Bool value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDDICTXB(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Dict[boxed] = boxed.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the boxed (dynamic) key.
 * @param val  Boxed (dynamic) value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDDICTXX(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**@}*/

/** @name Index Store — Map (container[key] = val)
 *
 * Same key/value type convention as Dict: I=int, R=real, B=bool, X=boxed(dynamic).
 * @{*/

/**
 * @brief Map[int] = int.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the integer key.
 * @param val  Integer value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDMAPII(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Map[int] = real.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the integer key.
 * @param val  Real value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDMAPIR(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Map[int] = bool.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the integer key.
 * @param val  Bool value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDMAPIB(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Map[int] = boxed.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the integer key.
 * @param val  Boxed (dynamic) value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDMAPIX(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Map[real] = int.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the real key.
 * @param val  Integer value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDMAPRI(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Map[real] = real.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the real key.
 * @param val  Real value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDMAPRR(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Map[real] = bool.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the real key.
 * @param val  Bool value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDMAPRB(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Map[real] = boxed.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the real key.
 * @param val  Boxed (dynamic) value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDMAPRX(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Map[bool] = int.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the bool key.
 * @param val  Integer value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDMAPBI(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Map[bool] = real.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the bool key.
 * @param val  Real value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDMAPBR(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Map[bool] = bool.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the bool key.
 * @param val  Bool value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDMAPBB(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Map[bool] = boxed.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the bool key.
 * @param val  Boxed (dynamic) value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDMAPBX(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Map[boxed] = int.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the boxed (dynamic) key.
 * @param val  Integer value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDMAPXI(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Map[boxed] = real.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the boxed (dynamic) key.
 * @param val  Real value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDMAPXR(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Map[boxed] = bool.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the boxed (dynamic) key.
 * @param val  Bool value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDMAPXB(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**
 * @brief Map[boxed] = boxed.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the container value.
 * @param idx  Register holding the boxed (dynamic) key.
 * @param val  Boxed (dynamic) value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDMAPXX(
    woort_IRFunction* f,
    const woort_IRValue* c,
    const woort_IRValue* idx,
    const woort_IRValue* val);

/**@}*/

/** @name Index Store — Struct (container[idx] = val, idx is a constant) */
/**@{*/

/**
 * @brief Store value into struct field at constant index.
 *
 * @param f    The function receiving the instruction.
 * @param c    Register holding the struct value.
 * @param idx  Constant field index.
 * @param val  Value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_STIDSTRUCT(
    woort_IRFunction* f,
    const woort_IRValue* c,
    uint32_t idx,
    const woort_IRValue* val);

/**@}*/

/** @name Unpacking */
/**@{*/

/**
 * @brief Unpack vector and unbox elements onto stack.
 * @param f IR function
 * @param count Number of elements to unpack
 * @param val Vector value to unpack
 * @return true on success, false on OOM
 * @note Emits UNPACKVEC bytecode (mode=0)
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_UNPACKVEC(
    woort_IRFunction* f,
    uint8_t count,
    const woort_IRValue* val);

/**
 * @brief Unpack vector without unboxing onto stack.
 * @param f IR function
 * @param count Number of elements to unpack
 * @param val Vector value to unpack
 * @return true on success, false on OOM
 * @note Emits UNPACKVECX bytecode (mode=1)
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_UNPACKVECX(
    woort_IRFunction* f,
    uint8_t count,
    const woort_IRValue* val);

/**
 * @brief Unpack all vector elements, unboxing at least count elements.
 * @param f IR function
 * @param dst Output slot to store actual unpacked count
 * @param count Minimum number of elements to unpack and unbox
 * @param val Vector value to unpack
 * @return true on success, false on OOM
 * @note Emits UNPACKVECALL bytecode (mode=2)
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_UNPACKVECALL(
    woort_IRFunction* f,
    woort_IRValue* dst,
    uint8_t count,
    const woort_IRValue* val);

/**
 * @brief Unpack all vector elements without unboxing, writing count to dst.
 * @param f IR function
 * @param dst Output slot to store actual unpacked count
 * @param count Minimum number of elements to unpack
 * @param val Vector value to unpack
 * @return true on success, false on OOM
 * @note Emits UNPACKVECXALL bytecode (mode=3)
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_UNPACKVECXALL(
    woort_IRFunction* f,
    woort_IRValue* dst,
    uint8_t count,
    const woort_IRValue* val);

/**@}*/

/** @name Struct Field Push to Stack */
/**@{*/

/**
 * @brief Push struct field at constant index onto the stack.
 *
 * @param f    The function receiving the instruction.
 * @param src  Register holding the struct value.
 * @param idx  Constant field index.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_PUSHIDSTRUCT(
    woort_IRFunction* f,
    const woort_IRValue* src,
    uint32_t idx);

/**
 * @brief Push boxed int struct field at index onto stack.
 *
 * @param f    The function receiving the instruction.
 * @param src  Register holding the struct value.
 * @param idx  Constant field index.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_PUSHIDSTBOXI(
    woort_IRFunction* f,
    const woort_IRValue* src,
    uint32_t idx);

/**
 * @brief Push boxed real struct field at index onto stack.
 *
 * @param f    The function receiving the instruction.
 * @param src  Register holding the struct value.
 * @param idx  Constant field index.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_PUSHIDSTBOXR(
    woort_IRFunction* f,
    const woort_IRValue* src,
    uint32_t idx);

/**
 * @brief Push boxed bool struct field at index onto stack.
 *
 * @param f    The function receiving the instruction.
 * @param src  Register holding the struct value.
 * @param idx  Constant field index.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_PUSHIDSTBOXB(
    woort_IRFunction* f,
    const woort_IRValue* src,
    uint32_t idx);

/**
 * @brief Atomic store operation (release semantics).
 * @param f    The IR function. Must not be NULL.
 * @param idx  Static index of the atomic variable.
 * @param src  The value to store.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_ASTORE(
    woort_IRFunction* f,
    woort_IRStaticIndex idx,
    const woort_IRValue* src);

/**
 * @brief Atomic load operation (acquire semantics).
 * @param f    The IR function. Must not be NULL.
 * @param dst  The destination virtual register to store the loaded value.
 * @param idx  Static index of the atomic variable.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_ALOAD(
    woort_IRFunction* f,
    woort_IRValue* dst,
    woort_IRStaticIndex idx);

/**
 * @brief Compare-and-swap operation.
 * @param f        The IR function. Must not be NULL.
 * @param idx      Static index of the atomic variable.
 * @param expected The expected current value (compare and load).
 * @param desired  The desired new value to swap in if comparison succeeds.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_CAS(
    woort_IRFunction* f,
    woort_IRStaticIndex idx,
    woort_IRValue* expected,
    const woort_IRValue* desired);

/**
 * @brief Pack remaining arguments into an array for variadic function calls.
 * @param f                The IR function. Must not be NULL.
 * @param named_param_count Number of named parameters to skip (arguments already bound).
 * @param dst              The destination to store the packed argument array.
 * @return true on success, false if named_param_count exceeds 1023 or on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_PACKARG(
    woort_IRFunction* f,
    uint16_t named_param_count,
    woort_IRValue* dst);

/**@}*/

/** @} */ /* end IR Instruction Emission group */

/* ============ Control Flow ============ */

/**
 * @brief Bind a label to the current emission position.
 * @param f      The IR function. Must not be NULL.
 * @param label  The label to bind. Must not be NULL.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_bind(woort_IRFunction* f, woort_IRLabel* label);

/**
 * @brief Unconditional jump to target label.
 * @param f       The IR function. Must not be NULL.
 * @param target  The label to jump to. Must not be NULL.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_jmp(woort_IRFunction* f, woort_IRLabel* target);

/**
 * @brief Thread-safe once-only initialization guard.
 *
 * Emits a JIFINITED instruction that performs an atomic check on the static
 * data value. The 64-bit integer at that slot acts as a tri-state
 * flag: 0 = uninitialized, 1 = initializing (another thread), 2 = initialized.
 *
 * - If flag == 2: jump to @p target (initialization already complete).
 * - If flag == 0: atomically CAS flag 0 -> 1; on success, fall through to
 *   the next instruction so the caller can emit initialization code.
 * - If flag == 1 or CAS failed: spin (with GC checkpoints) until flag
 *   becomes 2, then jump to @p target.
 *
 * @param f          The IR function. Must not be NULL.
 * @param cond_idx   Static index of the atomic flag slot.
 * @param target     The label to jump to when initialized. Must not be NULL.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_jifinited(
    woort_IRFunction* f,
    woort_IRStaticIndex cond_idx,
    woort_IRLabel* target);

/**
 * @brief Conditional jump: if (cond != 0) goto target.
 * @param f       The IR function. Must not be NULL.
 * @param cond    The condition register.
 * @param target  The label to jump to. Must not be NULL.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_jcc(
    woort_IRFunction* f,
    const woort_IRValue* cond,
    woort_IRLabel* target);

/**
 * @brief Conditional jump: if (cond == 0) goto target.
 * @param f       The IR function. Must not be NULL.
 * @param cond    The condition register.
 * @param target  The label to jump to. Must not be NULL.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_jccz(
    woort_IRFunction* f,
    const woort_IRValue* cond,
    woort_IRLabel* target);

/** @name Compare-and-Jump
 * @brief Combined comparison and conditional branch: if (a OP b) goto target.
 * @return true on success, false on OOM.
 * @{ */

/**
 * @brief Jump if a < b.
 *
 * @param f       The IR function. Must not be NULL.
 * @param a       Left operand.
 * @param b       Right operand.
 * @param target  The label to jump to when the comparison holds. Must not be NULL.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_jcc_lt(
    woort_IRFunction* f,
    const woort_IRValue* a,
    const woort_IRValue* b,
    woort_IRLabel* target);

/**
 * @brief Jump if a <= b.
 *
 * @param f       The IR function. Must not be NULL.
 * @param a       Left operand.
 * @param b       Right operand.
 * @param target  The label to jump to when the comparison holds. Must not be NULL.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_jcc_le(
    woort_IRFunction* f,
    const woort_IRValue* a,
    const woort_IRValue* b,
    woort_IRLabel* target);

/**
 * @brief Jump if a == b.
 *
 * @param f       The IR function. Must not be NULL.
 * @param a       Left operand.
 * @param b       Right operand.
 * @param target  The label to jump to when the comparison holds. Must not be NULL.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_jcc_eq(
    woort_IRFunction* f,
    const woort_IRValue* a,
    const woort_IRValue* b,
    woort_IRLabel* target);

/**
 * @brief Jump if a > b.
 *
 * @param f       The IR function. Must not be NULL.
 * @param a       Left operand.
 * @param b       Right operand.
 * @param target  The label to jump to when the comparison holds. Must not be NULL.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_jcc_gt(
    woort_IRFunction* f,
    const woort_IRValue* a,
    const woort_IRValue* b,
    woort_IRLabel* target);

/**
 * @brief Jump if a >= b.
 *
 * @param f       The IR function. Must not be NULL.
 * @param a       Left operand.
 * @param b       Right operand.
 * @param target  The label to jump to when the comparison holds. Must not be NULL.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_jcc_ge(
    woort_IRFunction* f,
    const woort_IRValue* a,
    const woort_IRValue* b,
    woort_IRLabel* target);

/**
 * @brief Jump if a != b.
 *
 * @param f       The IR function. Must not be NULL.
 * @param a       Left operand.
 * @param b       Right operand.
 * @param target  The label to jump to when the comparison holds. Must not be NULL.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_jcc_ne(
    woort_IRFunction* f,
    const woort_IRValue* a,
    const woort_IRValue* b,
    woort_IRLabel* target);

/** @} */

/* ============ Trap / Panic ============ */

/**
 * @brief Emit a debug trap (breakpoint).
 * @param f  The IR function. Must not be NULL.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_debugtrap(woort_IRFunction* f);

/**
 * @brief Emit a panic with a string message.
 * @param f    The IR function. Must not be NULL.
 * @param msg  The string value to use as the panic message.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_panic(
    woort_IRFunction* f, const woort_IRValue* msg);

/* ============ Return ============ */

/**
 * @brief Return a value from the current function.
 * @param f    The IR function. Must not be NULL.
 * @param val  The return value register.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_ret(woort_IRFunction* f, const woort_IRValue* val);

/**
 * @brief Return void from the current function.
 * @param f  The IR function. Must not be NULL.
 * @return true on success, false on OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IR_ret_void(woort_IRFunction* f);

/* ========== CodeEnv Constant Pool Access ========== */

/**
 * @brief Load a constant from a CodeEnv into a stack slot.
 * @param dst       Destination stack slot.
 * @param code_env  The code environment holding the constant pool.
 * @param cidx      The constant pool index to load.
 */
WOORT_LIB_API void woort_CodeEnv_load_const(
    woort_StackValue dst, const woort_CodeEnv* code_env, woort_IRConstantIndex cidx);

/**
 * @name CodeEnv Constant Pool Setters
 * @brief Set the value of a constant pool entry of a new CodeEnv.
 *
 * @note These functions are for the one-time initialization of a CodeEnv
 *       right after it was created: each slot is written once. The values
 *       go through GC write barriers, so the calling thread must be inside
 *       the GC scope, which the caller is responsible for: either a VM is
 *       running on it, or it holds the marking sync lock
 *       (@code bool locked = woort_GC_sync_marking_lock(); @endcode and
 *       the matching woort_GC_sync_marking_unlock() afterwards). Without
 *       it a barrier may gray a unit after the current round's final mark,
 *       which the collector rejects (debug builds assert inside
 *       woort_mem_gc.c; these functions assert on the scope directly).
 *       The deprecated woort_CodeEnv_lock() / woort_CodeEnv_unlock() pair
 *       still provides the scope for existing callers.
 *
 * @note The constant pool index @p cidx must have been allocated via
 *       woort_IRCompiler_add_constant() BEFORE calling woort_IRCompiler_finish().
 *       After finish(), the constant pool layout is fixed and no new constants
 *       can be added.
 *
 * Usage pattern:
 * @code
 *   woort_IRCompiler_add_constant(irc);  // allocate before finish
 *   woort_IRCompiler_finish(irc, &cenv);
 *   bool locked = woort_GC_sync_marking_lock();  // no-op while a VM runs here
 *   woort_CodeEnv_set_const_int(cenv, cidx, 42);  // set value
 *   if (locked) woort_GC_sync_marking_unlock();
 * @endcode
 * @{
 */

 /**
  * @brief Set a constant pool entry to an integer value.
  * @param code_env  The locked code environment.
  * @param cidx      The constant pool index (must be allocated before finish).
  * @param val       The integer value to store.
  */
WOORT_LIB_API void woort_CodeEnv_set_const_int(
    woort_CodeEnv* code_env,
    woort_IRConstantIndex cidx,
    woort_Int val);

/**
 * @brief Set a constant pool entry to a real (floating-point) value.
 * @param code_env  The locked code environment.
 * @param cidx      The constant pool index (must be allocated before finish).
 * @param val       The real value to store.
 */
WOORT_LIB_API void woort_CodeEnv_set_const_real(
    woort_CodeEnv* code_env,
    woort_IRConstantIndex cidx,
    woort_Real val);

/**
 * @brief Set a constant pool entry to a buffer value.
 * @param code_env  The locked code environment.
 * @param cidx      The constant pool index (must be allocated before finish).
 * @param buf       The buffer data to store (a GCString is created).
 * @param buflen    The length of the buffer in bytes.
 */
WOORT_LIB_API void woort_CodeEnv_set_const_buffer(
    woort_CodeEnv* code_env,
    woort_IRConstantIndex cidx,
    const void* buf,
    size_t buflen);

/**
 * @brief Set a constant pool entry to a script function entry point.
 * @param code_env  The locked code environment.
 * @param cidx      The constant pool index (must be allocated before finish).
 * @param val       Pointer to the bytecode of the script function entry point.
 *
 * @note This creates a reference to a script function. For closures that
 *       capture the environment, use woort_CodeEnv_set_const_script_closure().
 */
WOORT_LIB_API void woort_CodeEnv_set_const_script_function(
    woort_CodeEnv* code_env,
    woort_IRConstantIndex cidx,
    const woort_Bytecode* val);

/**
 * @brief Set a constant pool entry to an extern (native) function.
 * @param code_env  The locked code environment.
 * @param cidx      The constant pool index (must be allocated before finish).
 * @param val       Pointer to the native function entry point.
 * @param lib_name  Library name recorded for serialization.
 * @param func_name Function name recorded for serialization.
 *
 * @note The native function must follow the woort_api calling convention
 *       and return woort_VmCallStatus.
 *
 * @note lib_name/func_name correspond to _woort_CodeEnv_set_const_record().
 *       When both are given, woort_CodeEnv_save_binary() uses them to
 *       re-resolve the function on restore instead of reverse-looking up
 *       the dylib runtime table. Pass NULL to omit either.
 * @return true on success, false on OOM while copying the names.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_CodeEnv_set_const_extern_function(
    woort_CodeEnv* code_env,
    woort_IRConstantIndex cidx,
    woort_NativeFunction val,
    /* OPTIONAL */ const char* lib_name,
    /* OPTIONAL */ const char* func_name);

/**
 * @brief Set a constant pool entry to a script closure (function + env).
 * @param code_env  The locked code environment.
 * @param cidx      The constant pool index (must be allocated before finish).
 * @param val       Pointer to the bytecode entry point of the script function.
 *
 * @note This creates a GCClosure wrapping the script function. The closure
 *       inherits the CodeEnv from the bytecode address.
 */
WOORT_LIB_API void woort_CodeEnv_set_const_script_closure(
    woort_CodeEnv* code_env,
    woort_IRConstantIndex cidx,
    const woort_Bytecode* val);

/**
 * @brief Set a constant pool entry to an extern (native) closure.
 * @param code_env  The locked code environment.
 * @param cidx      The constant pool index (must be allocated before finish).
 * @param val       Pointer to the native function entry point.
 * @param lib_name  Library name recorded for serialization.
 * @param func_name Function name recorded for serialization.
 *
 * @note This creates a GCClosure wrapping the native function. The closure
 *       can be called from script code via CALL.
 *
 * @note lib_name/func_name correspond to _woort_CodeEnv_set_const_record().
 *       When both are given, woort_CodeEnv_save_binary() uses them to
 *       re-resolve the function on restore instead of reverse-looking up
 *       the dylib runtime table. Pass NULL to omit either.
 * @return true on success, false on OOM while copying the names.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_CodeEnv_set_const_extern_closure(
    woort_CodeEnv* code_env,
    woort_IRConstantIndex cidx,
    woort_NativeFunction val,
    /* OPTIONAL */ const char* lib_name,
    /* OPTIONAL */ const char* func_name);

/**
 * @brief Set a constant pool entry to a boxed integer value.
 * @param code_env  The locked code environment.
 * @param cidx      The constant pool index (must be allocated before finish).
 * @param val       The integer value to box.
 *
 * @note Use woort_unbox_int() to retrieve the value.
 */
WOORT_LIB_API void woort_CodeEnv_set_const_box_int(
    woort_CodeEnv* code_env,
    woort_IRConstantIndex cidx,
    woort_Int val);

/**
 * @brief Set a constant pool entry to a boxed real value.
 * @param code_env  The locked code environment.
 * @param cidx      The constant pool index (must be allocated before finish).
 * @param val       The real value to box.
 *
 * @note Use woort_unbox_real() to retrieve the value.
 */
WOORT_LIB_API void woort_CodeEnv_set_const_box_real(
    woort_CodeEnv* code_env,
    woort_IRConstantIndex cidx,
    woort_Real val);

/**
 * @brief Set a constant pool entry to a boxed boolean value.
 * @param code_env  The locked code environment.
 * @param cidx      The constant pool index (must be allocated before finish).
 * @param val       The boolean value to box.
 *
 * @note Use woort_unbox_bool() to retrieve the value.
 */
WOORT_LIB_API void woort_CodeEnv_set_const_box_bool(
    woort_CodeEnv* code_env,
    woort_IRConstantIndex cidx,
    bool val);

/**
 * @brief Set a constant pool entry to a struct composed of member constants.
* @param code_env     The locked code environment.
* @param cidx         The constant pool index for the struct (must be allocated before finish).
* @param members      Array of constant indices for each struct field.
* @param member_count Number of fields in the struct.
*
* @note Each member must already have its value set via one of the other
*       set_const functions before calling this function.
*/
WOORT_LIB_API void woort_CodeEnv_set_const_struct(
    woort_CodeEnv* code_env,
    woort_IRConstantIndex cidx,
    /* OPTIONAL if member_count == 0 */ const woort_IRConstantIndex* members,
    size_t member_count);

/** @} */ /* end CodeEnv Constant Pool Setters */

/* ========== CodeEnv Static Storage Access ========== */

/**
 * @brief Write a typed value into a static storage slot.
 *
 * Static slots are the per-CodeEnv storage for global/static variables,
 * located after the constant pool in @ref woort_CodeEnv::m_data_begin.
 * They are zero-initialized at CodeEnv creation and normally written by
 * bytecode STORE instructions during execution. This function allows the
 * host to inject values before booting the CodeEnv (e.g., for REPL session
 * state restoration).
 *
 * @param code_env  The locked code environment.
 * @param sidx      The static storage index (allocated via
 *                  woort_IRCompiler_add_static() before finish()).
 * @param val       The value to store.
 *
 * @note The value goes through a GC write barrier, so the calling thread must
 *       be inside the GC scope: a VM is running on it, or it holds the
 *       marking sync lock (see woort_GC_sync_marking_lock()). The caller is
 *       responsible for that; debug builds assert on it.
 */
WOORT_LIB_API void woort_CodeEnv_set_static_value(
    woort_CodeEnv* code_env,
    woort_IRStaticIndex sidx,
    const woort_Value* val);

/**
 * @brief Read a typed value from a static storage slot.
 *
 * @param code_env  The code environment. Must not be NULL.
 * @param sidx      The static storage index.
 * @param[out] out_val  Receives the value stored in the slot. Must not be NULL.
 *
 * @note A plain read of the slot: woort takes no lock here, the caller
 *       synchronizes with whatever may be writing the slot at the same time.
 */
WOORT_LIB_API void woort_CodeEnv_get_static_value(
    const woort_CodeEnv* code_env,
    woort_IRStaticIndex sidx,
    woort_Value* out_val);

/**
 * @brief Get the number of static storage slots in a CodeEnv.
 *
 * Static slots are located after the constant pool in
 * @ref woort_CodeEnv::m_data_begin. This returns the count of those
 * slots (i.e., total data slots minus constant pool slots).
 *
 * @param code_env  The code environment. Must not be NULL.
 * @return The number of static storage slots.
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_CodeEnv_get_static_storage_count(
    const woort_CodeEnv* code_env);

/* ========== Convenience Aliases ========== */

/** @brief Alias for woort_IRConstantIndex. */
typedef woort_IRConstantIndex woort_constidx;

#ifdef __cplusplus
}
#endif
