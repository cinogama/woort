#pragma once

/*
 * IRv2: the typed, SSA-form IR above the low-level IR of woort_ir.h.
 *
 * The low-level IR (woort_IR_*) is register-allocated and close to the final
 * bytecode. It has no notion of the operand stack: every call argument is
 * pushed by its own checked instruction, and the pushing conventions (reverse
 * order for arguments, forward order for container elements) are the caller's
 * job. IRv2 sits on top of it:
 *
 *  - Values are typed and assigned exactly once (SSA). Instruction selection
 *    (ADDI / ADDR / ADDS, LDIDVEC / LDIDVECX, STIDDICTII ..., CHKDIVI,
 *    compare-and-branch fusion) follows from the operand types.
 *  - A function is a list of basic blocks. Every block ends with exactly one
 *    terminator and may take parameters; a branch carries the arguments of the
 *    block it jumps to. There is no fallthrough and no mutable register.
 *  - Mutable locals are woort_IRv2Variable cells. finish() promotes them to
 *    SSA, creating block parameters only where a value is actually merged.
 *  - Constants, functions and static storage are referenced by value or by
 *    handle. The compiler owns the pools and fills them in.
 *  - Calls and constructors take argument lists. Where the arguments are
 *    placed on the VM stack is decided by the lowering, not by the caller.
 *
 * woort_IRv2_finish() verifies the IR, lowers every function onto the
 * low-level IR, runs the low-level finish() and returns a CodeEnv whose
 * constant pool is complete.
 *
 * Conventions:
 *  - An instruction is appended to the block passed as its first argument.
 *  - An instruction that produces a value returns it; the result is NULL only
 *    on out-of-memory. An instruction without a result returns bool. A call
 *    returns bool and hands its result over through an out-parameter, because
 *    its callee may return nothing (see Calls and Closures).
 *  - A parameter marked OPTIONAL may be NULL. A bare OPTIONAL means it may
 *    always be NULL; "OPTIONAL: condition" states when, for example
 *    "OPTIONAL: count == 0" on an array parameter.
 *  - Misuse is a programming error and is reported by assert() in debug
 *    builds. Release builds do not check.
 *  - A compiler is used from one thread.
 */

#include "woort_ir.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========== IRv2 Types ========== */

/**
 * @brief Representation of a value in a VM stack slot.
 *
 * IRv2 types describe how a value is stored, which is what instruction
 * selection needs. IRv2 is strongly typed: an operation requires the exact
 * operand types, and a value takes another type only through an explicit
 * conversion. INT and BOOL share the 64-bit integer slot, with BOOL stored as
 * 0 or 1: BOOL converts to INT without code; INT converts to BOOL by comparing
 * with zero. NIL is a type of its own, related to no other: it is neither a
 * number nor a truth value, by convention it stores the zero word whether or
 * not it is boxed, and it converts to STRING and DYN only.
 *
 * Every type is one the VM has; there is no type for "no value". A function
 * or a native function that returns nothing has no return type, and a value
 * that nobody reads still has one of these types (woort_IRv2_never_read_value()).
 *
 * The types serve the basic checks of the IR itself. The complete type
 * checking is the front-end's job: the members of a struct and the value kept
 * in a heap cell (PVALUE) therefore have no declared type here, and the
 * front-end states the type where it reads or writes one.
 */
typedef enum woort_IRv2Type
{
    WOORT_IRv2_TYPE_INT,      /**< @brief 64-bit signed integer. */
    WOORT_IRv2_TYPE_BOOL,     /**< @brief Boolean stored as 0 or 1 in an integer slot. */
    WOORT_IRv2_TYPE_NIL,      /**< @brief Nil: the zero word. */
    WOORT_IRv2_TYPE_REAL,     /**< @brief Double-precision floating point. */
    WOORT_IRv2_TYPE_STRING,   /**< @brief UTF-8 string. */
    WOORT_IRv2_TYPE_DYN,      /**< @brief Boxed dynamic value. */
    WOORT_IRv2_TYPE_VEC,      /**< @brief Vector; elements are dynamic values. */
    WOORT_IRv2_TYPE_MAP,      /**< @brief Map; keys and values are dynamic values. */
    WOORT_IRv2_TYPE_STRUCT,   /**< @brief Struct, tuple or union; fields are stored as given. */
    WOORT_IRv2_TYPE_CLOSURE,  /**< @brief Callable closure. */
    WOORT_IRv2_TYPE_GCHANDLE, /**< @brief GC-managed handle to an external resource. */
    WOORT_IRv2_TYPE_PVALUE,   /**< @brief Pointer to a heap cell holding one value. */

} woort_IRv2Type;

/** @brief Comparison performed by woort_IRv2_cmp(). */
typedef enum woort_IRv2Predicate
{
    WOORT_IRv2_PRED_LT, /**< @brief a < b */
    WOORT_IRv2_PRED_LE, /**< @brief a <= b */
    WOORT_IRv2_PRED_GT, /**< @brief a > b */
    WOORT_IRv2_PRED_GE, /**< @brief a >= b */
    WOORT_IRv2_PRED_EQ, /**< @brief a == b */
    WOORT_IRv2_PRED_NE, /**< @brief a != b */

} woort_IRv2Predicate;

/** @brief Opaque handle to an IRv2 compiler. Owns everything built with it. */
typedef struct woort_IRv2Compiler woort_IRv2Compiler;

/** @brief Opaque handle to a function being built. */
typedef struct woort_IRv2Function woort_IRv2Function;

/** @brief Opaque handle to a basic block of a function. */
typedef struct woort_IRv2Block woort_IRv2Block;

/** @brief Opaque handle to an SSA value. */
typedef struct woort_IRv2Value woort_IRv2Value;

/** @brief Opaque handle to a mutable local variable. */
typedef struct woort_IRv2Variable woort_IRv2Variable;

/** @brief Opaque handle to a static storage slot. */
typedef struct woort_IRv2Global woort_IRv2Global;

/** @brief Opaque handle to a native function used as a call target. */
typedef struct woort_IRv2Native woort_IRv2Native;

/**
 * @brief How a function responds to inlining. See woort_IRv2_function_set_inline().
 */
typedef enum woort_IRv2InlineMode
{
    WOORT_IRv2_INLINE_DEFAULT, /**< @brief No annotation: the runtime setting decides. */
    WOORT_IRv2_INLINE_MARKED,   /**< @brief Inline calls to it at levels 1 and 2. */
    WOORT_IRv2_INLINE_ALWAYS,   /**< @brief Inline calls to it at every level, 0 included. */
    WOORT_IRv2_INLINE_NEVER,    /**< @brief Never inline calls to it. */

} woort_IRv2InlineMode;

/* ========== Compiler ========== */

/**
 * @brief How much debug information the CodeEnv of a compiler carries.
 * See woort_IRv2_compiler().
 */
typedef enum woort_IRv2DebugLevel
{
    WOORT_IRv2_DEBUG_DEFAULT,   /**< @brief The runtime setting decides. */

    WOORT_IRv2_DEBUG_NONE,      /**< @brief None. */
    WOORT_IRv2_DEBUG_FUNCTIONS, /**< @brief Function names. */
    WOORT_IRv2_DEBUG_LOCATIONS, /**< @brief Function names and source locations. */
    WOORT_IRv2_DEBUG_FULL,      /**< @brief All: the above, variable names and static slot names. */

} woort_IRv2DebugLevel;

/**
 * @brief Create an IRv2 compiler.
 *
 * @p debug_level decides which debug information finish() puts into the
 * CodeEnv:
 *
 * - WOORT_IRv2_DEBUG_NONE: none. The CodeEnv carries no function names, no
 *   source locations and no variable names; a backtrace reports `<unknown>`
 *   for script frames. Function boundaries are still recorded (without a
 *   name): the JIT enumerates the functions through them.
 * - WOORT_IRv2_DEBUG_FUNCTIONS: the function names (woort_IRv2_function()).
 *   A backtrace names the function of every frame, without file and line.
 * - WOORT_IRv2_DEBUG_LOCATIONS: the function names and the source locations
 *   (woort_IRv2_push_srcloc()). A backtrace names the function of every frame
 *   with its file and line; the debugger gets no variables.
 * - WOORT_IRv2_DEBUG_FULL: all of the above, where named variables, parameters
 *   and captured values reside (woort_IRv2_variable(), woort_IRv2_set_debug_name())
 *   and the names of static slots (woort_IRv2_global()).
 * - WOORT_IRv2_DEBUG_DEFAULT: the runtime setting decides, the command line
 *   option `--woort-debug-level <0|1|2|3|4>` of woort_init(); the values are
 *   the enumeration values and 0 selects the build's default. That default is
 *   WOORT_IRv2_DEBUG_FULL in Debug builds and WOORT_IRv2_DEBUG_LOCATIONS in
 *   Release builds (NDEBUG).
 *
 * The level decides only what is recorded. The IR is built the same way at
 * every level (naming a function, a variable or a parameter stays valid), and
 * the instructions are the same.
 *
 * Native functions are not debug information: the library and symbol names
 * given to woort_IRv2_native() and woort_IRv2_const_native_closure() stay with
 * their constants at every level, so a saved CodeEnv resolves its native
 * functions when it is loaded whatever the level.
 *
 * @param debug_level  The debug level of the compiler.
 * @return The new compiler, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Compiler* woort_IRv2_compiler(
    woort_IRv2DebugLevel debug_level);

/**
 * @brief Close a compiler and release everything it owns.
 *
 * Every handle obtained from @p c (functions, blocks, values, ...) becomes
 * invalid. A CodeEnv produced by woort_IRv2_finish() is not affected.
 *
 * @param c  The compiler. Must not be NULL.
 */
WOORT_LIB_API void woort_IRv2_close(
    woort_IRv2Compiler* c);

/**
 * @brief Choose how variables reach the final code.
 *
 * When disabled (the default), finish() promotes variables to SSA: each write
 * starts a new value and block parameters are created only where a variable
 * is read after a merge. At the debug level WOORT_IRv2_DEBUG_FULL
 * (woort_IRv2_compiler()), non-NULL named variables are tracked by per-PC
 * location ranges covering where their live value resides (stack slot or
 * constant pool), so the debugger can inspect them wherever they remain live,
 * while values not read again or overwritten are reported as optimized out.
 *
 * When enabled, every variable occupies one frame slot for its whole
 * lifetime, exactly like a low-level virtual register. Reads and writes
 * become direct register accesses and no block parameters are created for
 * variables. The debug information can then map each variable name to its
 * slot across the entire function, again at WOORT_IRv2_DEBUG_FULL. No call is
 * inlined in this mode and a direct self-tail call keeps its frame, so that
 * the stack looks as written.
 *
 * A read still yields the value at its read point (see
 * woort_IRv2_load_var()). A read is taken by the instruction that uses it,
 * so when the slot can be overwritten before one of its uses, finish()
 * copies the value into a temporary register at the read point; the other
 * reads access the slot directly.
 *
 * @param c        The compiler. Must not be NULL.
 * @param enabled  True to give each variable a single frame slot.
 */
WOORT_LIB_API void woort_IRv2_set_debug_variables(
    woort_IRv2Compiler* c,
    bool enabled);

/**
 * @brief Name a parameter or a captured value for the debugger.
 *
 * The debug information then maps @p name to the frame slot the value
 * arrives in. The caller fills that slot before the first instruction of the
 * function and no instruction of the function writes it, so the debugger
 * reads the value as soon as the function is entered. Naming costs no
 * instruction and takes effect in every mode; the debug information keeps it
 * at the debug level WOORT_IRv2_DEBUG_FULL only (woort_IRv2_compiler()).
 * Local variables with a non-NULL name are tracked by per-PC location ranges
 * in SSA mode, and only need woort_IRv2_set_debug_variables() to pin every
 * variable to a dedicated frame slot across the entire function.
 *
 * After the tail recursion elimination of a direct self-tail call, a named
 * parameter no longer keeps a fixed frame slot across iterations (its entry
 * slot holds the argument of the first call only), so it is recorded in the
 * variable location table instead (mapping function entry to the parameter
 * slot and the loop body to each iteration's slot or constant). A captured
 * value that does not fit the frame is moved by the prologue and is not
 * recorded.
 *
 * @param f      The function. Must not be NULL.
 * @param value  A value of woort_IRv2_param() or woort_IRv2_capture() of
 *               @p f. Must not be NULL.
 * @param name   The name for the debug information. Must not be NULL. Copied
 *               into the compiler's internal string pool; calling again on
 *               the same @p value overwrites its previous name (the last
 *               successful call wins).
 * @return true on success, false on out-of-memory.
 * @note Call it before woort_IRv2_finish().
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_set_debug_name(
    woort_IRv2Function* f,
    const woort_IRv2Value* value,
    const char* name);

/**
 * @brief Mark the entry function of the compiler.
 *
 * The entry function is published as the extern constant named
 * WOORT_DEFAULT_ENTRY, which is what woort_bootup() invokes.
 *
 * @param c  The compiler. Must not be NULL.
 * @param f  The entry function. Must not be NULL and must not have captures.
 * @return true on success, false if @p f has captures or on out-of-memory.
 * @note Call it at most once per compiler, before woort_IRv2_finish().
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_set_entry(
    woort_IRv2Compiler* c,
    woort_IRv2Function* f);

/**
 * @brief Compile everything and produce a CodeEnv.
 *
 * For every function the IR is verified, lowered onto the low-level IR of
 * woort_ir.h, and compiled by woort_IRCompiler_finish(). The constant pool
 * of the result is then filled in: every constant, script function, closure
 * and extern symbol referenced through this compiler.
 *
 * On the way, finish() runs the optional optimizations of IRv2, each in its
 * own slot: it inlines direct calls, simplifies, turns direct self-tail calls
 * into backedges and rotates loops, and while lowering it prunes, merges,
 * fuses and hoists. Every slot is switched by its own runtime option
 * `--woort-optimize-<name> <0|1>`, and the overall option
 * `--woort-optimize <0|1|2|3>` sets a preset of the slots and the inline
 * level; inlining takes the level described at
 * woort_IRv2_function_set_inline(). All slots are on by default in Release
 * builds and off by default in Debug builds. A slot
 * that is off does nothing and the code takes the plain path, so IR must not
 * depend on an optimization to be correct: with every slot off a program
 * computes the same result, only with more instructions.
 *
 * Once this function returns, @p c is read-only: nothing more can be built
 * with it.
 *
 * @param c              The compiler. Must not be NULL.
 * @param[out] out_cenv  Pointer that receives the CodeEnv. Must not be NULL.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_finish(
    woort_IRv2Compiler* c,
    woort_CodeEnv** out_cenv);

/* ========== Constants ========== */

/** @name Constants
 * @brief Constant values, interned per compiler: equal values share one entry.
 *
 * A constant is an immutable value that may be used anywhere in any function.
 * The constant pool entry is created by finish().
 *
 * The returned pointers stay valid until woort_IRv2_close().
 * @{
 */

/**
 * @brief Get the INT constant @p value.
 *
 * @param c      The compiler. Must not be NULL.
 * @param value  The value of the constant.
 * @return The constant, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_int(
    woort_IRv2Compiler* c,
    woort_Int value);

/**
 * @brief Get the REAL constant @p value.
 *
 * @param c      The compiler. Must not be NULL.
 * @param value  The value of the constant.
 * @return The constant, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_real(
    woort_IRv2Compiler* c,
    woort_Real value);

/**
 * @brief Get the BOOL constant @p value.
 *
 * @param c      The compiler. Must not be NULL.
 * @param value  The value of the constant.
 * @return The constant, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_bool(
    woort_IRv2Compiler* c,
    bool value);

/**
 * @brief Get the NIL constant.
 *
 * @param c  The compiler. Must not be NULL.
 * @return The constant, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_nil(
    woort_IRv2Compiler* c);

/**
 * @brief Get the STRING constant holding @p byte_length bytes copied from @p utf8.
 *
 * The string needs not be null-terminated; the data is copied.
 *
 * @param c            The compiler. Must not be NULL.
 * @param utf8         The UTF-8 bytes. May be NULL if @p byte_length is 0.
 * @param byte_length  Number of bytes.
 * @return The constant, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_string(
    woort_IRv2Compiler* c,
    /* OPTIONAL: byte_length == 0 */ const void* utf8,
    size_t byte_length);

/**
 * @brief Get the DYN constant that is @p value boxed.
 *
 * INT, REAL and BOOL get a constant of their own. NIL, STRING, STRUCT and
 * closure constants are their own box: the result is the same constant pool
 * slot seen as a DYN value, no constant is added, and the same value is
 * returned every time.
 *
 * @param c      The compiler. Must not be NULL.
 * @param value  An INT, REAL, BOOL, NIL, STRING or STRUCT constant, or a
 *               closure constant. It must not be boxed already. Must not be
 *               NULL.
 * @return The constant of type DYN, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_box(
    woort_IRv2Compiler* c,
    const woort_IRv2Value* value);

/**
 * @brief Get the STRUCT constant whose fields are @p fields, in order.
 *
 * A field is a constant: the result of one of the woort_IRv2_const_*()
 * functions, closures included, or a nested STRUCT constant.
 *
 * @param c            The compiler. Must not be NULL.
 * @param fields       The field constants, field 0 first. May be NULL if
 *                     @p field_count is 0.
 * @param field_count  Number of fields.
 * @return The constant of type STRUCT, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_struct(
    woort_IRv2Compiler* c,
    /* OPTIONAL: field_count == 0 */ const woort_IRv2Value* const* fields,
    uint32_t field_count);

/**
 * @brief Get the CLOSURE constant of a function that captures nothing.
 *
 * The constant gets its pool slot here, so that it can be a field of a
 * woort_IRv2_const_struct() struct.
 *
 * @param c         The compiler. Must not be NULL.
 * @param function  A function of @p c with no captures. Must not be NULL.
 * @return The constant of type CLOSURE, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_closure(
    woort_IRv2Compiler* c,
    const woort_IRv2Function* function);

/**
 * @brief Declare a native function as a call target.
 *
 * The function is put into the constant pool by woort_IRv2_finish(), as a
 * native function: call it with woort_IRv2_call_native(). To use it as a
 * value, see woort_IRv2_const_native_closure().
 *
 * @p library_name and @p symbol_name are recorded with the constant, so that
 * a saved CodeEnv resolves the function by name again when it is loaded: the
 * library is looked up among the ones registered under @p library_name
 * (woort_dylib_load(), woort_dylib_fake()) and, failing that, searched under
 * that name, and @p symbol_name is looked up in it. The names are not debug
 * information: the debug level of the compiler (woort_IRv2_compiler()) keeps
 * them at every level. Pass NULL to omit either.
 *
 * Calls declaring the same function with the same names share one constant
 * pool slot.
 *
 * @param c             The compiler. Must not be NULL.
 * @param function      The native function. Must not be NULL.
 * @param return_type   The type of the value the function leaves in its
 *                      return slot. May be NULL if it leaves none.
 * @param library_name  Library name recorded for serialization. May be NULL.
 * @param symbol_name   Function name recorded for serialization. May be NULL.
 * @return The handle, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Native* woort_IRv2_native(
    woort_IRv2Compiler* c,
    woort_NativeFunction function,
    /* OPTIONAL */ const woort_IRv2Type* return_type,
    /* OPTIONAL */ const char* library_name,
    /* OPTIONAL */ const char* symbol_name);

/**
 * @brief Get the CLOSURE constant that wraps the native function @p function.
 *
 * The constant can be called with woort_IRv2_call_value(). The names mean
 * what they mean for woort_IRv2_native(), which calls the function directly.
 *
 * @param c             The compiler. Must not be NULL.
 * @param function      The native function. Must not be NULL.
 * @param library_name  Library name recorded for serialization. May be NULL.
 * @param symbol_name   Function name recorded for serialization. May be NULL.
 * @return The constant of type CLOSURE, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_native_closure(
    woort_IRv2Compiler* c,
    woort_NativeFunction function,
    /* OPTIONAL */ const char* library_name,
    /* OPTIONAL */ const char* symbol_name);

/**
 * @brief Get the CLOSURE constant of a function that lives in another CodeEnv.
 *
 * @p address is the bytecode address of that function, as obtained from
 * woort_IRv2_function_address() of the compiler that produced its CodeEnv;
 * a REPL uses this to call the functions of an earlier evaluation. The
 * closure belongs to that CodeEnv.
 *
 * @param c        The compiler. Must not be NULL.
 * @param address  The bytecode address of the function. Must not be NULL.
 * @return The constant of type CLOSURE, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_const_closure_at(
    woort_IRv2Compiler* c,
    const woort_Bytecode* address);

/**@}*/

/* ========== Static Storage ========== */

/**
 * @brief Allocate a static storage slot.
 *
 * Slots are allocated in the order of creation. The slot starts out nil.
 *
 * @param c     The compiler. Must not be NULL.
 * @param type  The type of the value kept in the slot.
 * @param name  Variable name, kept in the debug information at the debug
 *              level WOORT_IRv2_DEBUG_FULL only (woort_IRv2_compiler()).
 *              May be NULL.
 * @return The slot handle, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Global* woort_IRv2_global(
    woort_IRv2Compiler* c,
    woort_IRv2Type type,
    /* OPTIONAL */ const char* name);

/**
 * @brief Get the index of a static storage slot.
 *
 * The index is what woort_CodeEnv_set_static_value() and
 * woort_CodeEnv_get_static_value() take, for example to carry slot values
 * from one CodeEnv to the next.
 *
 * @param g  The slot. Must not be NULL.
 * @return The index of the slot in the CodeEnv produced by finish().
 */
WOORT_NODISCARD WOORT_LIB_API woort_IRStaticIndex woort_IRv2_global_index(
    const woort_IRv2Global* g);

/**
 * @brief Read a static storage slot.
 *
 * @param b  The block the read is appended to. Must not be NULL.
 * @param g  The slot. Must not be NULL.
 * @return The value read, of the slot's type, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_load(
    woort_IRv2Block* b,
    const woort_IRv2Global* g);

/**
 * @brief Write a static storage slot.
 *
 * @param b      The block the write is appended to. Must not be NULL.
 * @param g      The slot. Must not be NULL.
 * @param value  The value to store. Its type must equal the slot's type. Must not be NULL.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_store(
    woort_IRv2Block* b,
    const woort_IRv2Global* g,
    const woort_IRv2Value* value);

/* ========== Functions ========== */

/**
 * @brief Add a function.
 *
 * The function starts with a single empty block, its entry block. It owns no
 * code until instructions are appended to its blocks.
 *
 * @param c                     The compiler. Must not be NULL.
 * @param name                  Function name, kept in the debug information
 *                              at every level except WOORT_IRv2_DEBUG_NONE
 *                              (woort_IRv2_compiler()). May be NULL.
 * @param param_types           The type of each parameter. May be NULL if
 *                              @p param_count is 0.
 * @param param_count           Number of parameters.
 * @param variadic              True if the function accepts further arguments
 *                              beyond its parameters.
 * @param captured_types        The type of each captured value. May be NULL if
 *                              @p captured_count is 0.
 * @param captured_count        Number of captured values. At most 1023.
 * @param return_type           The type of the value the function returns.
 *                              May be NULL if it returns nothing.
 * @param[out] out_entry_block  Pointer that receives the entry block. Must not be NULL.
 * @return The function, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Function* woort_IRv2_function(
    woort_IRv2Compiler* c,
    /* OPTIONAL */ const char* name,
    /* OPTIONAL: param_count == 0 */ const woort_IRv2Type* param_types,
    uint32_t param_count,
    bool variadic,
    /* OPTIONAL: captured_count == 0 */ const woort_IRv2Type* captured_types,
    uint32_t captured_count,
    /* OPTIONAL */ const woort_IRv2Type* return_type,
    woort_IRv2Block** out_entry_block);

/**
 * @brief Get a parameter of the function being built.
 *
 * The result is available in every block of the function.
 *
 * @param f      The function. Must not be NULL.
 * @param index  Zero-based parameter index.
 * @return The value of the parameter.
 */
WOORT_NODISCARD WOORT_LIB_API const woort_IRv2Value* woort_IRv2_param(
    const woort_IRv2Function* f,
    uint32_t index);

/**
 * @brief Get a value captured by the function being built.
 *
 * The result is the value that was passed as capture @p index to
 * woort_IRv2_mk_closure() when the closure was created.
 *
 * @param f      The function. Must not be NULL.
 * @param index  Zero-based capture index.
 * @return The captured value.
 */
WOORT_NODISCARD WOORT_LIB_API const woort_IRv2Value* woort_IRv2_capture(
    const woort_IRv2Function* f,
    uint32_t index);

/**
 * @brief Get a value of @p type that is never read.
 *
 * Some positions need a value of a given type although nothing reads it: the
 * return that ends a block after woort_IRv2_panic(), for example. This creates
 * such a value. The result is available in every block of the function. Its
 * content is unspecified: reading it is a misuse.
 *
 * @param f      The function. Must not be NULL.
 * @param type   The type of the value.
 * @return The value, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_never_read_value(
    woort_IRv2Function* f,
    woort_IRv2Type type);

/**
 * @brief Publish a function as an extern constant.
 *
 * After finish() the CodeEnv exposes a closure of @p f under the name @p
 * symbol, where other code can load it with woort_load_extern_const() or call
 * it through a constant of its own. The name is copied.
 *
 * @param f       The function. Must not be NULL and must not have captures.
 * @param symbol  The extern name. Must not be NULL and must be unique within
 *                the compiler.
 * @return true on success, false if @p f has captures or on out-of-memory.
 * @note Call it at most once per function, before woort_IRv2_finish().
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_function_export(
    woort_IRv2Function* f,
    const char* symbol);

/**
 * @brief Get the bytecode address of a lowered function.
 *
 * The address another compiler needs to call @p f: pass it to
 * woort_IRv2_const_closure_at() there, as a REPL does for the functions of
 * an earlier evaluation.
 *
 * @param f  The function. Must not be NULL.
 * @return The address of the function's first instruction in the CodeEnv.
 * @note Call it after a successful woort_IRv2_finish() and before
 *       woort_IRv2_close().
 */
WOORT_NODISCARD WOORT_LIB_API const woort_Bytecode* woort_IRv2_function_address(
    const woort_IRv2Function* f);

/**
 * @brief Annotate how calls to a function are inlined.
 *
 * finish() may replace a direct call (woort_IRv2_call()) by the body of the
 * callee, which removes the call's frame, its entry stack check and the
 * returns, and lets the caller's other optimizations see through the call.
 * The runtime option `--woort-optimize-inline-call <0|1|2>` selects the
 * level: 0 never inlines, 1 inlines only functions marked with this function,
 * 2 additionally lets IRv2 decide by a size heuristic. The default is 2 in
 * Release builds and 0 in Debug builds. The overall option
 * `--woort-optimize <0|1|2|3>` sets it to 0, 0, 1, 2 respectively.
 *
 * @p mode overrides the level per function:
 *
 * - WOORT_IRv2_INLINE_ALWAYS inlines at every level, 0 included.
 * - WOORT_IRv2_INLINE_MARKED inlines at levels 1 and 2.
 * - WOORT_IRv2_INLINE_NEVER prevents inlining calls to the function.
 * - WOORT_IRv2_INLINE_DEFAULT (the initial state) leaves the decision to the
 *   level: not inlined at 0 and 1, decided by the heuristic at 2.
 *
 * The annotation is a wish, not a guarantee. A call is never inlined when
 * doing so would change behaviour or could not stop: a call that would
 * inline a function into itself. The inliner keeps a chain on every call it
 * carries into a caller (the chain names the functions whose bodies were
 * expanded to produce that call); a call is left alone when the callee is
 * the caller itself or is already on the call's chain. For example, inlining
 * a call to down(50) into main can leave a call to down(49), while two
 * ordinary calls to the same callee can both be inlined. Turning a direct
 * self-tail call into a loop is a separate pass, controlled by
 * `--woort-optimize-tail-recursion <0|1>`. Calls to variadic callees, to
 * callees with captures, calls with spread arguments, and calls in a
 * compiler built in debug-variable mode are never inlined either. At level 2
 * a callee that contains a once guard or a debug trap is left alone as well.
 * The callee itself always stays in the module, so its address
 * (woort_IRv2_function_address()), its closure constant and its export are
 * not affected.
 *
 * @param f     The function. Must not be NULL.
 * @param mode  The annotation.
 * @note Call it before woort_IRv2_finish(). The last call wins.
 */
WOORT_LIB_API void woort_IRv2_function_set_inline(
    woort_IRv2Function* f,
    woort_IRv2InlineMode mode);

/* ========== Variables ========== */

/**
 * @brief Declare a mutable local variable.
 *
 * A variable is a cell that holds one value of its type. Creating it emits no
 * code. When @p name is non-NULL and the debug level is
 * WOORT_IRv2_DEBUG_FULL (woort_IRv2_compiler()), default SSA mode records
 * per-PC location ranges where the variable's live value resides (or an empty
 * range if none), whereas woort_IRv2_set_debug_variables() assigns a dedicated
 * frame slot for the entire function.
 *
 * @param f     The function the variable belongs to. Must not be NULL.
 * @param type  The type of the values stored in it.
 * @param name  Variable name for debug information. May be NULL. Copied into
 *              the compiler's internal string pool.
 * @return The variable, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Variable* woort_IRv2_variable(
    woort_IRv2Function* f,
    woort_IRv2Type type,
    /* OPTIONAL */ const char* name);

/**
 * @brief Read a variable.
 *
 * The result is the value of the last woort_IRv2_store_var() earlier in @p b,
 * or the value that reaches @p b from its predecessors when there is none.
 *
 * @param b  The block the read belongs to. Must not be NULL.
 * @param v  The variable. Must belong to the function of @p b. Must not be NULL.
 * @return The current value of the variable, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_load_var(
    woort_IRv2Block* b,
    const woort_IRv2Variable* v);

/**
 * @brief Write a variable.
 *
 * @param b      The block the write is appended to. Must not be NULL.
 * @param v      The variable. Must belong to the function of @p b. Must not be NULL.
 * @param value  The value to store. Its type must equal the variable's type. Must not be NULL.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_store_var(
    woort_IRv2Block* b,
    const woort_IRv2Variable* v,
    const woort_IRv2Value* value);

/* ========== Blocks and Control Flow ========== */

/*
 * A block is a straight-line list of instructions ending in exactly one
 * terminator (woort_IRv2_br(), woort_IRv2_cond_br() or woort_IRv2_ret()).
 * Nothing can be appended to a terminated block, and a block that is not
 * terminated must be unreachable when finish() runs.
 *
 * A value may be used by an instruction only when its definition dominates
 * that instruction: every path from the entry block to the instruction passes
 * through the definition. Constants, parameters and captures are defined at
 * function entry; a block parameter at the start of its block.
 */

/**
 * @brief Add a basic block to a function.
 *
 * Blocks are laid out in the order they are created, unless @p insert_before
 * places the new block ahead of another one. The parameter list is fixed at
 * creation: every branch to the block must pass one argument per parameter.
 *
 * @param f              The function. Must not be NULL.
 * @param param_types    The type of each block parameter. May be NULL if
 *                       @p param_count is 0.
 * @param param_count    Number of block parameters.
 * @param insert_before  An existing block of @p f that the new block should
 *                       precede. May be NULL to append at the end.
 * @return The new block, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Block* woort_IRv2_block(
    woort_IRv2Function* f,
    /* OPTIONAL: param_count == 0 */ const woort_IRv2Type* param_types,
    uint32_t param_count,
    /* OPTIONAL */ woort_IRv2Block* insert_before);

/**
 * @brief Get a parameter of a block.
 *
 * @param b      The block. Must not be NULL.
 * @param index  Zero-based parameter index.
 * @return The value of the parameter.
 */
WOORT_NODISCARD WOORT_LIB_API const woort_IRv2Value* woort_IRv2_block_param(
    const woort_IRv2Block* b,
    uint32_t index);

/**
 * @brief Terminate a block with an unconditional branch.
 *
 * @param b          The block to terminate. Must not be NULL.
 * @param target     The block to jump to. It must not be an entry block. Must not be NULL.
 * @param args       The arguments of @p target, one per parameter. Each one
 *                   must be available at the end of @p b and have the type of
 *                   the matching parameter. May be NULL if @p arg_count is 0.
 * @param arg_count  Number of arguments. Must equal the parameter count of @p target.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_br(
    woort_IRv2Block* b,
    woort_IRv2Block* target,
    /* OPTIONAL: arg_count == 0 */ const woort_IRv2Value* const* args,
    uint32_t arg_count);

/**
 * @brief Terminate a block with a conditional branch.
 *
 * Control goes to @p if_true when @p cond is true and to @p if_false otherwise.
 * Both targets receive their own arguments, with the same rules as
 * woort_IRv2_br(). The condition is a BOOL value: an INT that means true when
 * not zero takes woort_IRv2_cast(b, value, WOORT_IRv2_TYPE_BOOL) first.
 *
 * @param b               The block to terminate. Must not be NULL.
 * @param cond            The condition: a BOOL value. Must not be NULL.
 * @param if_true         The target taken when @p cond is true. Must not be an entry block. Must not be NULL.
 * @param true_args       The arguments of @p if_true. May be NULL if @p true_arg_count is 0.
 * @param true_arg_count  Number of arguments. Must equal the parameter count of @p if_true.
 * @param if_false        The target taken when @p cond is false. Must not be an entry block. Must not be NULL.
 * @param false_args      The arguments of @p if_false. May be NULL if @p false_arg_count is 0.
 * @param false_arg_count Number of arguments. Must equal the parameter count of @p if_false.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_cond_br(
    woort_IRv2Block* b,
    const woort_IRv2Value* cond,
    woort_IRv2Block* if_true,
    /* OPTIONAL: true_arg_count == 0 */ const woort_IRv2Value* const* true_args,
    uint32_t true_arg_count,
    woort_IRv2Block* if_false,
    /* OPTIONAL: false_arg_count == 0 */ const woort_IRv2Value* const* false_args,
    uint32_t false_arg_count);

/**
 * @brief Terminate a block with a return.
 *
 * @param b      The block to terminate. Must not be NULL.
 * @param value  The value to return. Its type must equal the return type of
 *               the function; it is NULL exactly when the function returns
 *               nothing. After a woort_IRv2_panic() the block still ends with
 *               a return: take its value from woort_IRv2_never_read_value().
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_ret(
    woort_IRv2Block* b,
    /* OPTIONAL: the function returns nothing */ const woort_IRv2Value* value);

/* ========== Memory ========== */

/** @name Memory
 * @brief Heap cells reached through a PVALUE.
 *
 * A cell is created by woort_IRv2_mk_pvalue() and holds one value. The cell
 * has no declared type, by design: as with the members of a struct, IRv2
 * leaves the complete type checking to the front-end and relies on it to
 * state the type of the content at each access. Nothing checks at run time
 * that the value read has the type given to woort_IRv2_load_pvalue().
 * @{
 */

/**
 * @brief Allocate a cell holding @p value.
 * @param b      The block the instruction is appended to. Must not be NULL.
 * @param value  The initial content of the cell. Must not be NULL.
 * @return The PVALUE pointing to the cell, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_mk_pvalue(
    woort_IRv2Block* b,
    const woort_IRv2Value* value);

/**
 * @brief Read the cell a PVALUE points to.
 * @param b     The block the instruction is appended to. Must not be NULL.
 * @param ptr   The PVALUE. Must not be NULL.
 * @param type  The type of the value kept in the cell, as the front-end knows it.
 * @return The value read, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_load_pvalue(
    woort_IRv2Block* b,
    const woort_IRv2Value* ptr,
    woort_IRv2Type type);

/**
 * @brief Overwrite the cell a PVALUE points to.
 * @param b      The block the instruction is appended to. Must not be NULL.
 * @param ptr    The PVALUE. Must not be NULL.
 * @param value  The new content. Must not be NULL.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_store_pvalue(
    woort_IRv2Block* b,
    const woort_IRv2Value* ptr,
    const woort_IRv2Value* value);

/**@}*/

/* ========== Arithmetic ========== */

/** @name Arithmetic
 * @brief Numeric operators.
 *
 * Both operands must have the same type, and the result has that type.
 *
 * | function | INT | REAL | STRING |
 * |----------|-----|------|--------|
 * | add      | yes | yes  | yes (concatenation) |
 * | sub      | yes | yes  |   |
 * | mul      | yes | yes  |   |
 * | div      | yes | yes  |   |
 * | mod      | yes | yes  |   |
 * | neg      | yes | yes  |   |
 *
 * Integer division and remainder are preceded by a check, unless the divisor
 * is a constant other than 0 and -1. The check panics (integer division
 * failure) on a zero divisor and on INT64_MIN divided by -1. Division of REAL
 * values is not checked.
 *
 * The operands are passed as @p lhs and @p rhs; woort_IRv2_neg() takes
 * @p value.
 * @{
 */

/**
 * @brief Add: result = lhs + rhs.
 * @param b    The block the instruction is appended to. Must not be NULL.
 * @param lhs  The left operand. Must not be NULL.
 * @param rhs  The right operand. Must not be NULL.
 * @return The result, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_add(
    woort_IRv2Block* b,
    const woort_IRv2Value* lhs,
    const woort_IRv2Value* rhs);

/**
 * @brief Subtract: result = lhs - rhs.
 * @param b    The block the instruction is appended to. Must not be NULL.
 * @param lhs  The left operand. Must not be NULL.
 * @param rhs  The right operand. Must not be NULL.
 * @return The result, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_sub(
    woort_IRv2Block* b,
    const woort_IRv2Value* lhs,
    const woort_IRv2Value* rhs);

/**
 * @brief Multiply: result = lhs * rhs.
 * @param b    The block the instruction is appended to. Must not be NULL.
 * @param lhs  The left operand. Must not be NULL.
 * @param rhs  The right operand. Must not be NULL.
 * @return The result, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_mul(
    woort_IRv2Block* b,
    const woort_IRv2Value* lhs,
    const woort_IRv2Value* rhs);

/**
 * @brief Divide: result = lhs / rhs.
 * @param b    The block the instruction is appended to. Must not be NULL.
 * @param lhs  The left operand. Must not be NULL.
 * @param rhs  The right operand. Must not be NULL.
 * @return The result, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_div(
    woort_IRv2Block* b,
    const woort_IRv2Value* lhs,
    const woort_IRv2Value* rhs);

/**
 * @brief Remainder: result = lhs mod rhs.
 * @param b    The block the instruction is appended to. Must not be NULL.
 * @param lhs  The left operand. Must not be NULL.
 * @param rhs  The right operand. Must not be NULL.
 * @return The result, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_mod(
    woort_IRv2Block* b,
    const woort_IRv2Value* lhs,
    const woort_IRv2Value* rhs);

/**
 * @brief Negate: result = -value.
 * @param b      The block the instruction is appended to. Must not be NULL.
 * @param value  The operand. Must not be NULL.
 * @return The result, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_neg(
    woort_IRv2Block* b,
    const woort_IRv2Value* value);

/**@}*/

/* ========== Comparison and Logic ========== */

/** @name Comparison and Logic
 * @brief The result of every function in this group is a BOOL.
 * @{
 */

/**
 * @brief Compare two values.
 *
 * @p lhs and @p rhs must have the same type, and it must be INT, REAL, STRING
 * or BOOL. INT compares as a signed 64-bit integer, REAL as doubles and
 * STRING by their contents; all six predicates apply to them. BOOL supports
 * EQ and NE only.
 *
 * @param b          The block the instruction is appended to. Must not be NULL.
 * @param predicate  The comparison.
 * @param lhs        The left operand. Must not be NULL.
 * @param rhs        The right operand. Must not be NULL.
 * @return The BOOL result, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_cmp(
    woort_IRv2Block* b,
    woort_IRv2Predicate predicate,
    const woort_IRv2Value* lhs,
    const woort_IRv2Value* rhs);

/**
 * @brief Logical conjunction: result = lhs && rhs.
 *
 * Both operands are BOOL values that have already been computed; the
 * operation does not short-circuit.
 *
 * @param b    The block the instruction is appended to. Must not be NULL.
 * @param lhs  The left operand. Must not be NULL.
 * @param rhs  The right operand. Must not be NULL.
 * @return The BOOL result, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_and(
    woort_IRv2Block* b,
    const woort_IRv2Value* lhs,
    const woort_IRv2Value* rhs);

/**
 * @brief Logical disjunction: result = lhs || rhs.
 *
 * Operands are BOOL values that have already been computed.
 *
 * @param b    The block the instruction is appended to. Must not be NULL.
 * @param lhs  The left operand. Must not be NULL.
 * @param rhs  The right operand. Must not be NULL.
 * @return The BOOL result, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_or(
    woort_IRv2Block* b,
    const woort_IRv2Value* lhs,
    const woort_IRv2Value* rhs);

/**
 * @brief Logical negation: result = !value.
 *
 * The operand is a BOOL value.
 *
 * @param b      The block the instruction is appended to. Must not be NULL.
 * @param value  The operand. Must not be NULL.
 * @return The BOOL result, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_not(
    woort_IRv2Block* b,
    const woort_IRv2Value* value);

/**@}*/

/* ========== Conversion and Dynamic Typing ========== */

/**
 * @brief Convert a value to another type.
 *
 * Converting to the value's own type is free: the result is the same value
 * under the same type. The other conversions are:
 *
 * | from \ to | INT | BOOL | REAL | STRING | DYN |
 * |-----------|-----|------|------|--------|-----|
 * | INT       |     | NEI  | ITOR | ITOS   | BOXDYN |
 * | BOOL      | no code |   | ITOR | CASTSFROM | BOXDYN |
 * | NIL       | not allowed | not allowed | not allowed | CASTSFROM | no code |
 * | REAL      | RTOI | NER  |      | RTOS   | BOXDYN |
 * | STRING    | CASTSTO | CASTSTO | CASTSTO |     | no code |
 * | VEC, MAP, STRUCT, GCHANDLE, CLOSURE | not allowed | not allowed | not allowed | CASTSFROM | no code |
 * | DYN       | CASTDYN | CASTDYN | CASTDYN | CASTDYN |     |
 *
 * A cell names the VM instruction (see doc/opcodes.md) the conversion lowers
 * to; NEI and NER compare with zero. "no code" means the result is the same
 * value under the target type: only INT, BOOL and REAL take an encoding when
 * boxed, NIL already is the boxed nil and a GC reference is its own box.
 *
 * NIL converts to STRING and DYN only: a nil is neither a number nor a truth
 * value. A value of some type that nothing reads does not come from a cast:
 * see woort_IRv2_never_read_value().
 *
 * RTOI truncates. CASTSTO with BOOL yields true exactly for the string
 * "true".
 *
 * From DYN to NIL, VEC, MAP, STRUCT, GCHANDLE or CLOSURE the dynamic value is
 * unboxed by the CASTDYN instruction, which panics (bad cast) unless its
 * content has exactly that type. Nor does a dynamic value holding nil convert
 * to INT, BOOL or REAL: that panics (bad cast) too. The only other type it
 * converts to is STRING, giving "nil".
 *
 * A value of type PVALUE can only be converted to PVALUE.
 *
 * @param b      The block the instruction is appended to. Must not be NULL.
 * @param value  The value to convert. Must not be NULL.
 * @param type   The target type.
 * @return The converted value, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_cast(
    woort_IRv2Block* b,
    const woort_IRv2Value* value,
    woort_IRv2Type type);

/**
 * @brief Extract the content of a DYN value, requiring a given type.
 *
 * Unlike woort_IRv2_cast(), this never converts: it panics (bad type) unless
 * the dynamic value holds a value of exactly @p type.
 *
 * @param b     The block the instruction is appended to. Must not be NULL.
 * @param value  The dynamic value. Must be of type DYN. Must not be NULL.
 * @param type  The type the content must have. Any type but DYN and PVALUE.
 * @return The content, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_unbox(
    woort_IRv2Block* b,
    const woort_IRv2Value* value,
    woort_IRv2Type type);

/**
 * @brief Test the content type of a DYN value.
 *
 * @param b     The block the instruction is appended to. Must not be NULL.
 * @param value  The dynamic value. Must be of type DYN. Must not be NULL.
 * @param type  The type to test for. Any type but DYN and PVALUE.
 * @return A BOOL that is true when the dynamic value holds a value of exactly
 *         @p type, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_check(
    woort_IRv2Block* b,
    const woort_IRv2Value* value,
    woort_IRv2Type type);

/**
 * @brief Assert the content type of a DYN value.
 *
 * Execution panics (bad type) when the dynamic value does not hold a value of
 * exactly @p type.
 *
 * @param b     The block the instruction is appended to. Must not be NULL.
 * @param value  The dynamic value. Must be of type DYN. Must not be NULL.
 * @param type  The type the content must have. Any type but DYN and PVALUE.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_assert_type(
    woort_IRv2Block* b,
    const woort_IRv2Value* value,
    woort_IRv2Type type);

/* ========== Indexing ========== */

/**
 * @brief Read a vector element. An out-of-range index panics.
 *
 * INT, REAL and BOOL are unboxed; all other types use the stored bits as-is.
 * This does not convert the element or check its type at runtime.
 *
 * @param b          The block the instruction is appended to. Must not be NULL.
 * @param vec        The vector. Must be of type VEC. Must not be NULL.
 * @param index      The index. Must be of type INT. Must not be NULL.
 * @param value_type The element type guaranteed by the caller, or DYN to
 *                   read the box. Must not be PVALUE.
 * @return The element as @p value_type, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_index_vec(
    woort_IRv2Block* b,
    const woort_IRv2Value* vec,
    const woort_IRv2Value* index,
    woort_IRv2Type value_type);

/**
 * @brief Read a map value. A missing key panics (index out of range).
 *
 * As with woort_IRv2_index_vec(), the value is not converted or type-checked
 * at runtime. INT, REAL and BOOL are unboxed; other types are copied.
 *
 * @param b          The block the instruction is appended to. Must not be NULL.
 * @param map        The map. Must be of type MAP. Must not be NULL.
 * @param key        The key. Any type but PVALUE. Must not be NULL.
 * @param value_type The value type guaranteed by the caller, or DYN to
 *                   read the box. Must not be PVALUE.
 * @return The value as @p value_type, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_index_map(
    woort_IRv2Block* b,
    const woort_IRv2Value* map,
    const woort_IRv2Value* key,
    woort_IRv2Type value_type);

/**
 * @brief Read a string code point as INT. An out-of-range index panics.
 * @param b      The block the instruction is appended to. Must not be NULL.
 * @param string The string. Must be of type STRING. Must not be NULL.
 * @param index  The index. Must be of type INT. Must not be NULL.
 * @return The INT code point, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_index_string(
    woort_IRv2Block* b,
    const woort_IRv2Value* string,
    const woort_IRv2Value* index);

/**
 * @brief Read a struct field as stored, without converting or unboxing it.
 * @param b         The block the instruction is appended to. Must not be NULL.
 * @param structure The struct. Must be of type STRUCT. Must not be NULL.
 * @param field     The immediate field index, 0..8388607 (INT24_MAX). It must exist in the struct.
 * @param type      The stored field's type, as the front-end knows it.
 * @return The field value, or NULL on out-of-memory.
 * @note The field's existence and type are not checked at runtime.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_index_struct(
    woort_IRv2Block* b,
    const woort_IRv2Value* structure,
    uint32_t field,
    woort_IRv2Type type);

/**
 * @brief Overwrite a vector element. An out-of-range index panics (index out
 * of range).
 *
 * INT, REAL and BOOL are boxed; other types are stored as their box. A PVALUE
 * cannot be stored.
 *
 * @param b      The block the instruction is appended to. Must not be NULL.
 * @param vec    The vector. Must be of type VEC. Must not be NULL.
 * @param index  The index. Must be of type INT. Must not be NULL.
 * @param value  The value to store. Must not be NULL.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_set_vec(
    woort_IRv2Block* b,
    const woort_IRv2Value* vec,
    const woort_IRv2Value* index,
    const woort_IRv2Value* value);

/**
 * @brief Overwrite the value under a map key. A missing key panics (index
 * out of range).
 *
 * @p value is stored like the elements of a vector: INT, REAL and BOOL are
 * boxed, other types are stored as their box. To store under a key that may
 * be missing, use woort_IRv2_set_or_insert_map().
 *
 * @param b      The block the instruction is appended to. Must not be NULL.
 * @param map    The map. Must be of type MAP. Must not be NULL.
 * @param key    The key. Any type but PVALUE. Must not be NULL.
 * @param value  The value to store. Must not be NULL.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_set_map(
    woort_IRv2Block* b,
    const woort_IRv2Value* map,
    const woort_IRv2Value* key,
    const woort_IRv2Value* value);

/**
 * @brief Store a value under a map key, adding the pair when the key is missing.
 *
 * @p value is stored like the values of a vector: INT, REAL and BOOL are
 * boxed, other types are stored as their box. A PVALUE cannot be stored.
 *
 * @param b      The block the instruction is appended to. Must not be NULL.
 * @param map    The map. Must be of type MAP. Must not be NULL.
 * @param key    The key. Any type but PVALUE. Must not be NULL.
 * @param value  The value to store. Must not be NULL.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_set_or_insert_map(
    woort_IRv2Block* b,
    const woort_IRv2Value* map,
    const woort_IRv2Value* key,
    const woort_IRv2Value* value);

/**
 * @brief Overwrite a struct field, storing @p value as given.
 *
 * @param b         The block the instruction is appended to. Must not be NULL.
 * @param structure The struct. Must be of type STRUCT. Must not be NULL.
 * @param field     The immediate field index, 0..8388607 (INT24_MAX). It must exist in the struct.
 * @param value     The value to store. Must not be NULL.
 * @return true on success, false on out-of-memory.
 * @note The field index is not checked at runtime.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_set_struct(
    woort_IRv2Block* b,
    const woort_IRv2Value* structure,
    uint32_t field,
    const woort_IRv2Value* value);

/* ========== Containers ========== */

/** @name Containers
 * @brief Build a container from a list of values.
 *
 * Element lists may contain spread values (see Spreads).
 * @{
 */

/**
 * @brief Create a vector.
 *
 * Element @p i of the vector is @p elements[i]. INT, REAL and BOOL values
 * are boxed; NIL values and GC references are stored as their box. A PVALUE
 * cannot be stored.
 *
 * @param b        The block the instruction is appended to. Must not be NULL.
 * @param elements The elements, element 0 first. May be NULL if @p count is 0.
 * @param count    Number of elements.
 * @return The new vector of type VEC, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_mk_vec(
    woort_IRv2Block* b,
    /* OPTIONAL: count == 0 */ const woort_IRv2Value* const* elements,
    uint32_t count);

/**
 * @brief Create a map.
 *
 * @p items holds the keys and values one after the other: k0, v0, k1, v1, ...
 * Keys and values are stored like the elements of a vector. After expanding
 * the spread values among them, the number of items must be even. When a key
 * appears more than once, the last pair wins.
 *
 * @param b      The block the instruction is appended to. Must not be NULL.
 * @param items  The keys and values. May be NULL if @p count is 0.
 * @param count  Number of items in @p items.
 * @return The new map of type MAP, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_mk_map(
    woort_IRv2Block* b,
    /* OPTIONAL: count == 0 */ const woort_IRv2Value* const* items,
    uint32_t count);

/**
 * @brief Create a struct.
 *
 * Field @p i of the struct is @p fields[i], stored as given.
 *
 * @param b        The block the instruction is appended to. Must not be NULL.
 * @param fields   The field values, field 0 first. May be NULL if @p count is 0.
 * @param count    Number of fields.
 * @return The new struct of type STRUCT, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_mk_struct(
    woort_IRv2Block* b,
    /* OPTIONAL: count == 0 */ const woort_IRv2Value* const* fields,
    uint32_t count);

/**
 * @brief Create a tagged union value.
 *
 * The result is a struct with two fields: field 0 holds @p tag as an INT and
 * field 1 holds @p payload. woort_IRv2_index_struct() reads them back.
 *
 * @param b        The block the instruction is appended to. Must not be NULL.
 * @param payload  The value carried by this variant. Use a NIL value for a
 *                 variant without one. Must not be NULL.
 * @param tag      The number identifying the variant.
 * @return The new value of type STRUCT, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_mk_union(
    woort_IRv2Block* b,
    const woort_IRv2Value* payload,
    uint32_t tag);

/**@}*/

/* ========== Calls and Closures ========== */

/**
 * @brief Call a function of this compiler.
 *
 * After expansion, each ordinary argument must have the type of its parameter
 * and be available at the call. The expanded count must equal the parameter
 * count of @p callee, or be at least that count when @p callee is variadic.
 * Ordinary extra arguments must be DYN. Spread items follow the caller-supplied
 * representation contract (see Spreads).
 *
 * The result has the return type of @p callee.
 *
 * Placing the arguments on the VM stack is handled by the lowering; see
 * doc/irv2.md.
 *
 * @param b                The block the call is appended to. Must not be NULL.
 * @param callee           The function to call. Must not be NULL.
 * @param args             The arguments. May be NULL if @p arg_count is 0.
 * @param arg_count        Number of arguments.
 * @param[out] out_result  Receives the return value. May be NULL exactly when
 *                         @p callee returns nothing.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_call(
    woort_IRv2Block* b,
    const woort_IRv2Function* callee,
    /* OPTIONAL: arg_count == 0 */ const woort_IRv2Value* const* args,
    uint32_t arg_count,
    /* OPTIONAL: the callee returns nothing */ woort_IRv2Value** out_result);

/**
 * @brief Call a closure.
 *
 * The callee is a CLOSURE value, for example the result of
 * woort_IRv2_mk_closure(), woort_IRv2_const_closure() or
 * woort_IRv2_const_native_closure().
 * Its signature is not known here, so the type of the result is given by the
 * caller and the arguments are not checked.
 *
 * @param b                The block the call is appended to. Must not be NULL.
 * @param callee           The closure to call. Must be of type CLOSURE. Must not be NULL.
 * @param result_type      The type of the return value. May be NULL if the
 *                         closure returns nothing.
 * @param args             The arguments. May be NULL if @p arg_count is 0.
 * @param arg_count        Number of arguments.
 * @param[out] out_result  Receives the return value. May be NULL exactly when
 *                         @p result_type is NULL.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_call_value(
    woort_IRv2Block* b,
    const woort_IRv2Value* callee,
    /* OPTIONAL: the closure returns nothing */ const woort_IRv2Type* result_type,
    /* OPTIONAL: arg_count == 0 */ const woort_IRv2Value* const* args,
    uint32_t arg_count,
    /* OPTIONAL: result_type == NULL */ woort_IRv2Value** out_result);

/**
 * @brief Call a native function.
 *
 * The arguments are not checked: a native function has no signature in IRv2.
 * The result has the return type declared by woort_IRv2_native().
 *
 * @param b                The block the call is appended to. Must not be NULL.
 * @param callee           The native function. Must not be NULL.
 * @param args             The arguments. May be NULL if @p arg_count is 0.
 * @param arg_count        Number of arguments.
 * @param[out] out_result  Receives the return value. May be NULL exactly when
 *                         @p callee returns nothing.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_call_native(
    woort_IRv2Block* b,
    const woort_IRv2Native* callee,
    /* OPTIONAL: arg_count == 0 */ const woort_IRv2Value* const* args,
    uint32_t arg_count,
    /* OPTIONAL: the callee returns nothing */ woort_IRv2Value** out_result);

/**
 * @brief Create a closure of @p function.
 *
 * @p captures[i] becomes the value that woort_IRv2_capture() with index @p i
 * yields inside @p function. Captures are copied into the closure by value.
 *
 * @param b              The block the instruction is appended to. Must not be NULL.
 * @param function       The function to close over. Must not be NULL.
 * @param captures       The captured values, capture 0 first. May be NULL if
 *                       @p capture_count is 0.
 * @param capture_count  Number of list entries. After expansion the count must
 *                       equal the captured value count of @p function.
 * @return The new closure of type CLOSURE, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_mk_closure(
    woort_IRv2Block* b,
    const woort_IRv2Function* function,
    /* OPTIONAL: capture_count == 0 */ const woort_IRv2Value* const* captures,
    uint32_t capture_count);

/**
 * @brief Collect the extra arguments of the current function into a vector.
 *
 * Only valid in a variadic function. The result holds the arguments beyond
 * the declared parameters, in order, each as a DYN value.
 *
 * @param b  The block the instruction is appended to. Must not be NULL.
 * @return The vector of extra arguments, of type VEC, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_pack_args(
    woort_IRv2Block* b);

/* ========== Spreads ========== */

/** @name Spreads
 * @brief Values that stand for several arguments or elements.
 *
 * A spread is created in a block but is not a value of its own: it may only
 * appear in the argument or element list of woort_IRv2_call(),
 * woort_IRv2_call_value(), woort_IRv2_call_native(), woort_IRv2_mk_vec(),
 * woort_IRv2_mk_map(), woort_IRv2_mk_struct() and woort_IRv2_mk_closure(), where
 * it is replaced by the values it stands for. Using one anywhere else is an
 * error.
 *
 * The caller is responsible for matching the representation of expanded items
 * to the consumer. Spread does not check item types against the destination
 * or select conversions based on it. Ordinary arguments are still checked.
 * @{
 */

/**
 * @brief The first @p count elements of a vector, as separate values.
 *
 * @param b       The block the spread belongs to. Must not be NULL.
 * @param vector  The vector to take the elements from. Must be of type VEC. Must not be NULL.
 * @param count   Number of elements. At most 255.
 * @param boxed   False to pass each element unboxed, true to pass each
 *                element as its DYN box. Unboxing uses the stored tag,
 *                without checking an expected type.
 * @return The spread, or NULL on out-of-memory.
 * @note A vector shorter than @p count panics (index out of range) when the
 *       spread is used.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_spread(
    woort_IRv2Block* b,
    const woort_IRv2Value* vector,
    uint32_t count,
    bool boxed);

/**
 * @brief All the elements of a vector, as separate values.
 *
 * The number of elements is known only at run time. With @p boxed false,
 * the first @p fixed_count elements are passed unboxed and the rest as DYN;
 * with @p boxed true, all elements are passed as DYN. A
 * run-time spread must be the last element of an argument list and the only
 * one in it; it cannot be used in an element list.
 *
 * @param b            The block the spread belongs to. Must not be NULL.
 * @param vector       The vector to take the elements from. Must be of type VEC. Must not be NULL.
 * @param fixed_count  Minimum number of elements, and unboxed prefix length
 *                     when @p boxed is false. At most 255.
 * @param boxed        True to preserve every element as DYN.
 * @return The spread, or NULL on out-of-memory.
 * @note A vector shorter than @p fixed_count panics (index out of range).
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_spread_rest(
    woort_IRv2Block* b,
    const woort_IRv2Value* vector,
    uint32_t fixed_count,
    bool boxed);

/** @brief Explicit representation of a field in a struct spread. */
typedef enum woort_IRv2SpreadFieldMode
{
    WOORT_IRv2_SPREAD_FIELD_COPY,     /**< Copy the field word unchanged. */
    WOORT_IRv2_SPREAD_FIELD_BOX_INT,  /**< Box an INT field. */
    WOORT_IRv2_SPREAD_FIELD_BOX_REAL, /**< Box a REAL field. */
    WOORT_IRv2_SPREAD_FIELD_BOX_BOOL, /**< Box a BOOL field. */

} woort_IRv2SpreadFieldMode;

/**
 * @brief The fields of a struct, as separate values.
 *
 * Field @p i is passed according to @p field_modes[i]. DYN and GC reference
 * fields can be copied unchanged. No implicit boxing is performed.
 *
 * @param b            The block the spread belongs to. Must not be NULL.
 * @param structure    The struct to take the fields from. Must be of type STRUCT. Must not be NULL.
 * @param field_modes  The representation of each field, field 0 first. May be NULL if
 *                     @p field_count is 0.
 * @param field_count  Number of fields. At most 255.
 * @return The spread, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_spread_struct(
    woort_IRv2Block* b,
    const woort_IRv2Value* structure,
    /* OPTIONAL: field_count == 0 */ const woort_IRv2SpreadFieldMode* field_modes,
    uint32_t field_count);

/**
 * @brief The number of elements of a run-time spread.
 *
 * @param b       The block the value is used in. Must not be NULL.
 * @param spread  A spread created by woort_IRv2_spread_rest(). Must not be NULL.
 * @return The number of elements, as an INT value, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const woort_IRv2Value* woort_IRv2_spread_count(
    woort_IRv2Block* b,
    const woort_IRv2Value* spread);

/**@}*/

/* ========== Atomics and Once ========== */

/** @name Atomics and Once
 * @brief Operations on INT static storage slots that several threads share.
 * @{
 */

/**
 * @brief Read a slot with acquire semantics.
 * @param b  The block the instruction is appended to. Must not be NULL.
 * @param g  An INT slot. Must not be NULL.
 * @return The value read, of type INT, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_a_load(
    woort_IRv2Block* b,
    const woort_IRv2Global* g);

/**
 * @brief Write a slot with release semantics.
 * @param b      The block the instruction is appended to. Must not be NULL.
 * @param g      An INT slot. Must not be NULL.
 * @param value  An INT value. Must not be NULL.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_a_store(
    woort_IRv2Block* b,
    const woort_IRv2Global* g,
    const woort_IRv2Value* value);

/**
 * @brief Compare a slot with @p expected and swap in @p desired when they are equal.
 * @param b         The block the instruction is appended to. Must not be NULL.
 * @param g         An INT slot. Must not be NULL.
 * @param expected  An INT value. Must not be NULL.
 * @param desired   An INT value. Must not be NULL.
 * @return The value the slot had before the operation, so @p expected itself
 *         when the swap happened, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_IRv2Value* woort_IRv2_cas(
    woort_IRv2Block* b,
    const woort_IRv2Global* g,
    const woort_IRv2Value* expected,
    const woort_IRv2Value* desired);

/**
 * @brief Thread-safe once-only initialization guard.
 *
 * @p flag is an INT slot used as a tri-state: 0 stands for uninitialized, 1
 * for being initialized by another thread and 2 for initialized.
 *
 * - flag == 2: control jumps to @p target.
 * - flag == 0: the flag is atomically changed to 1 and control continues with
 *   the next instruction of @p b, which is expected to perform the
 *   initialization and end with storing 2 into @p flag.
 * - flag == 1, or the change failed because another thread won: the thread
 *   waits until the flag becomes 2, then control jumps to @p target.
 *
 * The instructions that follow in @p b therefore only run on the thread that
 * claimed the initialization.
 *
 * @param b       The block the instruction is appended to. It must not be terminated yet. Must not be NULL.
 * @param flag    An INT slot. Must not be NULL.
 * @param target  The block reached once initialization is complete. It takes no parameters. Must not be NULL.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_once(
    woort_IRv2Block* b,
    const woort_IRv2Global* flag,
    woort_IRv2Block* target);

/**@}*/

/* ========== Traps ========== */

/**
 * @brief Abort the program with a message.
 *
 * The block still ends with a terminator. A return after the panic takes
 * woort_IRv2_never_read_value() as its value.
 *
 * @param b        The block the instruction is appended to. Must not be NULL.
 * @param message  The message, of type STRING. Must not be NULL.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_panic(
    woort_IRv2Block* b,
    const woort_IRv2Value* message);

/**
 * @brief Emit a debug trap (breakpoint).
 *
 * With a debugger attached, execution stops here. Without one, the
 * instruction does nothing.
 *
 * @param b  The block the instruction is appended to. Must not be NULL.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_debug_trap(
    woort_IRv2Block* b);

/**
 * @brief Deprecated. No-operation: retained for compatibility, emits no instruction.
 *
 * The NOP instruction has been removed. This function does nothing and
 * always returns true.
 *
 * @param b  The block. Must not be NULL.
 * @return Always true.
 */
WOORT_NODISCARD WOORT_DEPRECATED WOORT_LIB_API bool woort_IRv2_nop(
    woort_IRv2Block* b);

/* ========== Introspection and Debug Information ========== */

/**
 * @brief Get the type of a value.
 * @param value  The value. Must not be NULL.
 * @return Its type.
 */
WOORT_NODISCARD WOORT_LIB_API woort_IRv2Type woort_IRv2_type_of(
    const woort_IRv2Value* value);

/**
 * @brief Push a source location onto the function's source location stack.
 *
 * Instructions appended afterwards to any block of the function are
 * associated with the top of that stack. The locations reach the CodeEnv from
 * the debug level WOORT_IRv2_DEBUG_LOCATIONS on (woort_IRv2_compiler()).
 *
 * @param f             The function. Must not be NULL.
 * @param filepath      Path of the source file. May be NULL.
 * @param begin_line    Start line number (0-based).
 * @param begin_column  Start column number (0-based).
 * @param end_line      End line number (0-based).
 * @param end_column    End column number (0-based).
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_IRv2_push_srcloc(
    woort_IRv2Function* f,
    /* OPTIONAL */ const char* filepath,
    uint32_t begin_line,
    uint32_t begin_column,
    uint32_t end_line,
    uint32_t end_column);

/**
 * @brief Pop the top of the function's source location stack.
 *
 * The stack must not be empty, otherwise an assert is triggered.
 *
 * @param f  The function. Must not be NULL.
 */
WOORT_LIB_API void woort_IRv2_pop_srcloc(
    woort_IRv2Function* f);

#ifdef __cplusplus
}
#endif
