#pragma once

/** @brief Woort version encoded as (major, minor, patch, tweak). */
#define WOORT_VERSION WOORT_VERSION_WRAP(1, 0, 9, 0)

#ifndef WOORT_MSVC_RC_INCLUDE

#ifdef __cplusplus
#   include <cstddef>
#   include <cstdint>
#   include <clocale>
extern "C" {
#else
#   include <stdbool.h>
#   include <stddef.h>
#   include <stdint.h>
#   include <locale.h>
#endif /* __cplusplus */

#ifdef __cplusplus
#   if __has_cpp_attribute(nodiscard)
#       define WOORT_NODISCARD [[nodiscard]]
#   endif
#   if __has_cpp_attribute(deprecated)
#       define WOORT_DEPRECATED [[deprecated]]
#   endif
#else
#   if __has_c_attribute(nodiscard)
#       define WOORT_NODISCARD [[nodiscard]]
#   endif
#   if __has_c_attribute(deprecated)
#       define WOORT_DEPRECATED [[deprecated]]
#   endif
#endif

#if defined(_MSC_VER)
#   ifndef WOORT_NODISCARD
#       define WOORT_NODISCARD _Check_return_
#   endif
#   ifndef WOORT_DEPRECATED
#       define WOORT_DEPRECATED __declspec(deprecated)
#   endif
#elif defined(__clang__) || defined(__GNUC__)
#   ifndef WOORT_NODISCARD
#       ifdef __GNUC__
#           define WOORT_NODISCARD /* GCC cannot suppress warnings, ignore. */
#       else
#           define WOORT_NODISCARD __attribute__((warn_unused_result))
#       endif
#   endif
#   ifndef WOORT_DEPRECATED
#       define WOORT_DEPRECATED __attribute__((deprecated))
#   endif
#else
#   ifndef WOORT_NODISCARD
#       define WOORT_NODISCARD
#   endif
#   ifndef WOORT_DEPRECATED
#       define WOORT_DEPRECATED
#   endif
#endif

#ifdef _WIN32
#   define WOORT_IMPORT __declspec(dllimport)
#   define WOORT_EXPORT __declspec(dllexport)
#else
#   define WOORT_IMPORT extern
#   define WOORT_EXPORT extern
#endif

#ifdef WOORT_STATIC_LIB
#   define WOORT_LIB_API
#else
#   ifdef WOORT_IMPL
#       define WOORT_LIB_API WOORT_EXPORT
#   else
#       define WOORT_LIB_API WOORT_IMPORT
#   endif
#endif

/* ========== Version API ========== */

/**
 * @brief Get the woort runtime version string.
 * @return A version string in the form "major.minor.patch.tweak" (e.g. "1.0.5.1").
 */
WOORT_NODISCARD WOORT_LIB_API const char* woort_version(void);

/**
 * @brief Get the woort runtime version as a packed 64-bit integer.
 *
 * Each 16-bit slot holds one component (major, minor, patch, tweak),
 * from most-significant to least-significant.
 *
 * @return The version encoded as a 64-bit integer.
 */
WOORT_NODISCARD WOORT_LIB_API uint64_t woort_version_int(void);

/**
 * @brief Initialize the Woolang runtime.
 *
 * Must be called once before using any other woort API functions.
 * Must be paired with a corresponding woort_shutdown() call.
 *
 * Arguments starting with "--woort-" are runtime options (see
 * woort_print_runtime_help()). A missing or invalid option value, or an
 * unknown runtime option, is reported to stderr and the option is ignored:
 * the corresponding setting keeps its default and startup continues.
 *
 * @param argc  Command-line argument count (as passed to main).
 * @param argv  Command-line argument vector (as passed to main). May be NULL when argc is 0.
 */
WOORT_LIB_API void woort_init(int argc, /* OPTIONAL: argc == 0 */ char** argv);
#define woort_init(argc, argv)                          \
    do                                                  \
    {                                                   \
        woort_init(argc, argv);                         \
        setlocale(LC_CTYPE, woort_env_locale_name());   \
    } while (0)

typedef void(*woort_ShutdownPostCallback)(void*);

/**
 * @brief Shut down the Woolang runtime.
 *
 * Releases all runtime resources. No woort API functions may be called
 * after this function returns. Must be paired with a prior woort_init() call.
 *
 * @param do_after_shutdown  OPTIONAL callback invoked after the GC and the
 *                           other core subsystems are released; NULL to skip.
 * @param custom_data        Opaque data passed to do_after_shutdown.
 *                           May be NULL.
 */
WOORT_LIB_API void woort_shutdown(
    /* OPTIONAL */ woort_ShutdownPostCallback do_after_shutdown,
    /* OPTIONAL */ void* custom_data);

/* ========== Runtime Options Help API ========== */

/**
 * @brief Print the available woort runtime command-line options to stdout.
 *
 * Lists every --woort-* option recognized by woort_init(), with accepted
 * values and defaults.
 */
WOORT_LIB_API void woort_print_runtime_help(void);

/* ========== Console I/O API ========== */

/**
 * @brief Read a line of UTF-8 text from the console (stdin).
 *
 * On Windows, reads UTF-16 from the console and converts to UTF-8.
 * On POSIX, reads from stdin (which is assumed to be UTF-8 after locale setup).
 *
 * The returned string is null-terminated (without the trailing newline).
 * Must be freed with woort_free().
 *
 * @return A malloc-allocated UTF-8 string, or NULL on EOF or read error.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ char* woort_console_readline(void);

/**
 * @brief Free a buffer.
 * @param buf  The buffer to free (may be NULL).
 */
WOORT_LIB_API void woort_free(/* OPTIONAL */ void* buf);

/**
 * @brief Test whether stdin is an interactive console (terminal).
 *
 * Windows: checks the input handle is a character device (console).
 * POSIX: wraps isatty() on stdin.
 *
 * @return 1 if stdin is an interactive console, 0 otherwise.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_stdin_isatty(void);

/**
 * @brief Read one raw UTF-8 byte from the console (char-at-a-time stream).
 *
 * Intended for key-event / live line-editor consumers. Independent from
 * woort_console_readline(): it does not wait for a full line.
 *
 * Windows: a real console is read with ReadConsoleW (UTF-16) and converted to
 *          UTF-8; redirected stdin (pipe/file) is byte-passthrough.
 * POSIX:   read(2) directly (NOT stdio), so it is safe under termios raw mode
 *          and never entangles with the libc stdin buffer.
 *
 * A Ctrl+C interrupt on Windows (ReadConsoleW failing with
 * ERROR_OPERATION_ABORTED) is delivered as the byte 0x03 (ETX) so callers can
 * map it to a "cancel" key event.
 *
 * Console input is a single OS stream; do not mix concurrent callers.
 *
 * @return The next byte (0-255), or EOF (-1) on end-of-stream / read error.
 */
WOORT_NODISCARD WOORT_LIB_API int woort_console_getc(void);

/**
 * @brief Push back one byte (1-deep) onto the console byte stream.
 *
 * Re-read by the next woort_console_getc(). Only one byte of pushback is
 * supported; pushing EOF or calling twice without an intervening getc is
 * undefined beyond the 1-deep slot.
 *
 * @param ch  The byte (0-255) to push back; EOF is ignored.
 * @return The pushed byte, or EOF if @p ch was EOF.
 */
WOORT_NODISCARD WOORT_LIB_API int woort_console_ungetc(int ch);

/**
 * @brief Get the default locale name for the current platform.
 *
 * Returns a platform-appropriate UTF-8 locale name string
 * (e.g. ".UTF-8" on Windows, "en_US.UTF-8" on macOS, "C.UTF-8" on Linux).
 * The returned string is statically allocated and must not be freed.
 *
 * @return A null-terminated locale name string (never NULL).
 */
WOORT_NODISCARD WOORT_LIB_API const char* woort_env_locale_name(void);

/**
 * @brief Status codes returned by VM call dispatch operations.
 *
 * When invoking or dispatching a function, the result may be one of the following statuses.
 */
typedef enum woort_VmCallStatus
{
    /**
     * @brief The target function returned normally with no special conditions to handle.
     */
    WOORT_VM_CALL_STATUS_NORMAL,

    /**
     * @brief The VM requests to suspend execution at the current state.
     *
     * If possible, execution can be resumed later.
     * YIELD is only returned when interpreted execution receives an interrupt request.
     * External dispatch operations may end with this status.
     * If an invoke operation attempts to end with YIELD, a PANIC is triggered.
     */
    WOORT_VM_CALL_STATUS_YIELD,

    /**
     * @brief The program has been terminated. The VM cannot continue executing.
     *
     * The VM will also be marked as aborted and will refuse to execute
     * any further operations.
     * 
     * You can get error describe message by `woort_VMRuntime_get_runtime_error_msg`.
     */
    WOORT_VM_CALL_STATUS_ABORTED,

    /**
     * @brief The next call stack level involves VM state changes requiring resync.
     *
     * The next level requests the previous level to perform reverse synchronization
     * or a checkpoint to restore to a normal state.
     *
     * Interpreted execution never ends with RESYNC.
     *
     * When JIT calls a native function and RESYNC occurs:
     *     Restore to post-call state, then execute a checkpoint.
     * When JIT calls a JIT function and RESYNC occurs:
     *     Do not synchronize, immediately end the current JIT function with RESYNC.
     * When interpreted execution calls a native function and RESYNC occurs:
     *     Restore to post-call state, then execute a checkpoint.
     * When interpreted execution calls a JIT function and RESYNC occurs:
     *     Perform a desynchronization, then execute a checkpoint.
     *
     * External invoke or dispatch operations may target external or JIT functions.
     * If this occurs, _woort_VMRuntime_dispatch must be called again to obtain the
     * accurate result.
     */
    WOORT_VM_CALL_STATUS_RESYNC,
} woort_VmCallStatus, woort_api;

/**
 * @brief Type tags for boxed dynamic values.
 */
typedef enum woort_BoxValueType
{
    WOORT_BOX_VALUE_TYPE_GCUNIT = 0b000,    /**< @brief GC-managed unit. */
    WOORT_BOX_VALUE_TYPE_REAL = 0b001,      /**< @brief Boxed double-precision float. */
    WOORT_BOX_VALUE_TYPE_INT = 0b010,       /**< @brief Boxed 64-bit signed integer. */
    WOORT_BOX_VALUE_TYPE_BOOL = 0b100,      /**< @brief Boxed boolean. */

    /* ---- */
    WOORT_BOX_VALUE_TYPE_NIL = 0b1000,      /**< @brief Nil value. */
    WOORT_BOX_VALUE_TYPE_STRING,            /**< @brief String value. */
    WOORT_BOX_VALUE_TYPE_VEC,               /**< @brief Vector (dynamic array) value. */
    WOORT_BOX_VALUE_TYPE_MAP,               /**< @brief Map (hash table) value. */
    WOORT_BOX_VALUE_TYPE_STRUCT,            /**< @brief Struct value. */
    WOORT_BOX_VALUE_TYPE_GCHANDLE,          /**< @brief GC handle (external resource). */
    WOORT_BOX_VALUE_TYPE_CLOSURE,           /**< @brief Closure value. */

} woort_BoxValueType;

/** @brief Opaque handle to a VM runtime instance. */
typedef struct woort_VMRuntime woort_VMRuntime;

typedef union woort_Value
#ifndef WOORT_IMPL
{
    char _[8];
}
#endif
woort_Value;

/**
 * @brief Index into the VM evaluation stack.
 *
 * The value n addresses the slot 3 + n slots above the current frame base: argument i of
 * the current function has index i, and negative values (such as WOORT_RETURN_SLOT)
 * address the current frame itself.
 */
typedef int32_t woort_StackValue;

/**
 * @brief Sentinel value for ignoring an output parameter.
 *
 * Can be passed in the following contexts:
 *
 * - As `dst` to woort_bootup / woort_invoke / woort_spawn /
 *   woort_resume to discard the return value.
 * - As `hold` to woort_set_gchandle / woort_set_union_gchandle (and
 *   their option/result macro aliases) to not hold any GC unit.
 * - As `out_key_boxed` or `out_val_boxed` to woort_map_iter to
 *   discard the key or value output.
 */
#define WOORT_IGNORE ((woort_StackValue)-2)

 /**
  * @brief Special stack slot index for the function return value.
  *
  * Pass as `dst` to woort_set_* functions to write a value
  * into the calling function's return slot.
  *
  * Without violating calling conventions, this slot may also be used
  * as a temporary stack location for read/write operations, just like
  * any woort_StackValue obtained via woort_push_reserve.
  */
#define WOORT_RETURN_SLOT ((woort_StackValue)-1)

  /** @brief Default entry point function name. */
#define WOORT_DEFAULT_ENTRY "@entry"

/** @brief Signature for native (C) functions callable from Woolang. */
typedef woort_api(*woort_NativeFunction)(void);

/** @brief Signature for JIT (C) functions callable from Woolang. */
typedef woort_api(*woort_JitFunction)(
    woort_VMRuntime* vm, const woort_Value* bp, const woort_Value* sp);

/** @brief Opaque handle to a compiled code environment containing bytecode and constants. */
typedef struct woort_CodeEnv woort_CodeEnv;

/**
 * @brief Opaque handle to a loaded dynamic library (native or fake).
 */
typedef struct woort_Dylib woort_Dylib;

/**
 * @brief Unload method flags for woort_dylib_unload.
 */
typedef enum woort_DylibUnloadMethod
{
    WOORT_DYLIB_NONE = 0,
    /** Decrement reference count; free when it reaches zero. */
    WOORT_DYLIB_UNREF = 1 << 0,
    /** Remove from the named library registry. */
    WOORT_DYLIB_BURY = 1 << 1,
    /** Combination: unref + bury. */
    WOORT_DYLIB_UNREF_AND_BURY = WOORT_DYLIB_UNREF | WOORT_DYLIB_BURY,
} woort_DylibUnloadMethod;

typedef void (*woort_DylibEntryFunc)(woort_Dylib*);
typedef void (*woort_DylibLeaveFunc)(void);

typedef woort_Dylib* woort_WooDynDylibLoadFunc(
    const char* libname,
    const char* path,
    const char* script_path,
    bool panic_when_fail);
typedef void* woort_WooDynDyFuncLoadFunc(
    woort_Dylib* lib,
    const char* funcname);
typedef void woort_WooDynDylibUnloadFunc(
    woort_Dylib* lib,
    woort_DylibUnloadMethod method);

typedef void (*woort_WooDynEntryFunc)(
    woort_WooDynDylibLoadFunc dylib_load,
    woort_WooDynDyFuncLoadFunc dyfunc_load,
    woort_WooDynDylibUnloadFunc dylib_unload);
typedef woort_DylibLeaveFunc woort_WooDynLeaveFunc;

/**
 * @brief Entry in a fake-library function table.
 */
typedef struct woort_ExternLibFunc
{
    /* OPTIONAL */ const char* m_name;  /**< Function name (NULL = end of table). */
    /* OPTIONAL */ void* m_func_addr;  /**< Function pointer (NULL = end of table). */
} woort_ExternLibFunc;

/** Sentinel to terminate a woort_ExternLibFunc array. */
#define WOORT_EXTERN_LIB_FUNC_END { NULL, NULL }

/** @brief Opaque handle to a streaming file (virtual or disk). */
typedef struct woort_VFile woort_VFile;

/** @brief The Woolang integer type (64-bit signed). */
typedef int64_t woort_Int;

/** @brief The Woolang handle type (64-bit unsigned). */
typedef uint64_t woort_Handle;

/** @brief The Woolang real (floating-point) type (double precision). */
typedef double woort_Real;

/** @brief A Woolang bytecode instruction word. */
typedef uint32_t woort_Bytecode;

/** @brief A UTF-8 encoded, null-terminated C string pointer. */
typedef const char* woort_U8CString;

/** @brief Alias for a const UTF-8 C string (used by the raw UTF-8 helpers). */
typedef const char* woort_string_t;

/*
Ensure char16_t and char32_t are available in pure C mode.
*/
#if !defined(__cplusplus) && !defined(_CHAR16T)
#   if defined(_MSC_VER)
#       ifndef _CHAR16T
#           define _CHAR16T
typedef uint16_t char16_t;
#       endif
#       ifndef _CHAR32T
#           define _CHAR32T
typedef uint32_t char32_t;
#       endif
#   elif defined(__clang__) || defined(__GNUC__)
typedef __CHAR16_TYPE__ char16_t;
typedef __CHAR32_TYPE__ char32_t;
#   else
typedef uint16_t char16_t;
typedef uint32_t char32_t;
#   endif
#endif

/** @brief A Unicode char. */
typedef char32_t woort_Char;

/** @brief Callback to mark GC references reachable from a user GC handle. */
typedef void (*woort_GCHandle_UserMarkFunction)(void*);

/** @brief Callback to destruct a user GC handle when collected. */
typedef void (*woort_GCHandle_UserDestructFunction)(void*);

/**
 * @brief Source location descriptor for debugging and diagnostics.
 */
typedef struct woort_SourceLocation
{
    /* OPTIONAL */ const char* m_filepath; /**< @brief Source file path (may be NULL). */

    uint32_t m_begin_line;   /**< @brief Start line number (0-based). */
    uint32_t m_begin_column; /**< @brief Start column number (0-based). */
    uint32_t m_end_line;     /**< @brief End line number (0-based). */
    uint32_t m_end_column;   /**< @brief End column number (0-based). */

} woort_SourceLocation;

/* ========== VM API ========== */

/**
 * @brief Create a new VM runtime instance.
 * @param[out] out_vm  Pointer to receive the new VM handle. Must not be NULL.
 * @return true on success, false on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_VMRuntime_create(
    woort_VMRuntime** out_vm);

/**
 * @brief Destroy a VM runtime instance and release all associated resources.
 * @param vm  The VM handle to destroy. Must not be NULL.
 */
WOORT_LIB_API void woort_VMRuntime_destroy(
    woort_VMRuntime* vm);

/**
 * @brief Make a VM weak so the GC no longer treats it as a root object.
 *
 * NOTE: Before calling this function, ENSURE that the target VM can be
 * correctly marked by the GC through other means (e.g. by calling
 * woort_GC_mark_weak_vm_manually from a GCHandle mark callback).
 *
 * Once this function is called, the GC will skip automatic marking for
 * this VM. If this function is called recklessly, the VM's GC objects
 * may be collected unexpectedly.
 *
 * When calling this function, for safety reasons, the current VM is briefly
 * switched via woort_vm_swap.
 *
 * @param vm  The VM handle to weaken. Must not be NULL.
 */
WOORT_LIB_API void woort_VMRuntime_weaken(
    woort_VMRuntime* vm);

/**
 * @brief Manually mark a weak VM's stack and env during GC marking.
 *
 * This function marks the VM's env and all values on its stack as GC
 * reachable, keeping the VM's objects alive for the current GC cycle.
 *
 * Must be called during the GC marking phase, typically from a GCHandle
 * mark callback (woort_GCHandle_UserMarkFunction).
 *
 * @param vm  The weak VM handle to mark. Must not be NULL.
 */
WOORT_LIB_API void woort_GC_mark_weak_vm_manually(
    woort_VMRuntime* vm);

/**
 * @brief Manually mark a dropped CodeEnv as GC reachable during the marking phase.
 * @param env  The CodeEnv to mark. Must not be NULL.
 */
WOORT_LIB_API void woort_GC_mark_droped_env_manually(
    const woort_CodeEnv* env);

/**
 * @brief Manually mark a value as GC reachable during the marking phase.
 * @param val  The value to mark. Must not be NULL.
 */
WOORT_LIB_API void woort_GC_mark_internal_value_manually(
    const woort_Value* val);

/**
 * @brief Move a value into a destination with a mixed write barrier.
 *
 * Equivalent to writing *dst = *val with the appropriate GC write barrier.
 * Must be used when writing a GC-managed value into a location that may be
 * observed by the GC.
 *
 * @param dst  Destination address to write into. Must not be NULL.
 * @param val  Source value to read from. Must not be NULL.
 */
WOORT_LIB_API void woort_GC_set_internal_value_with_mixed_write_barrier(
    woort_Value* dst, const woort_Value* val);

/**
 * @brief Issue a delete barrier for a value being overwritten or removed.
 *
 * Must be called before overwriting or removing a GC-managed value reference
 * that is NOT covered by a write barrier. Ensures the GC does not lose track
 * of the old value during the marking phase.
 *
 * @param dst  The value slot being overwritten or removed. Must not be NULL.
 */
WOORT_LIB_API void woort_GC_internal_value_delete_barrier(
    const woort_Value* dst);

/**
 * @brief Flags that control GC allocation behavior.
 */
typedef enum woort_GCAllocate_Flag
{
    WOORT_GCALLOCATE_FLAG_NONE = 0,
    WOORT_GCALLOCATE_FLAG_AUTO_MARK = 1,

}woort_GCAllocate_Flag;

/**
 * @brief Allocate GC-managed memory of a given size.
 * @param sz         Size in bytes to allocate.
 * @param attribute  Allocation flags (see woort_GCAllocate_Flag).
 * @return Pointer to the allocated GC unit.
 */
WOORT_NODISCARD WOORT_LIB_API void* woort_GC_allocate(size_t sz, int attribute);

/**
 * @brief Allocate GC-managed memory and register it as a GC root.
 *
 * The allocated memory acts as a root, keeping itself and all objects
 * reachable(if WOORT_GCALLOCATE_FLAG_AUTO_MARK) from it alive. Use 
 * woort_GC_unregister_root() to remove it from the root set when no 
 * longer needed.
 *
 * @param sz         Size in bytes to allocate.
 * @param attribute  Allocation flags (see woort_GCAllocate_Flag).
 * @return Pointer to the allocated and initialized GC unit.
 */
WOORT_NODISCARD WOORT_LIB_API void* woort_GC_allocate_as_root(size_t sz, int attribute);

/**
 * @brief Remove a previously registered root from the GC root set.
 * @param p  The root pointer to unregister. Must not be NULL.
 */
WOORT_LIB_API void woort_GC_unregister_root(void* p);

/**
 * @brief Manually mark a raw pointer as GC reachable during the marking phase.
 * @param p  The pointer to mark, or NULL.
 */
WOORT_LIB_API void woort_GC_mark_addr_manually(/* OPTIONAL */ void* p);

/**
 * @brief Write a raw pointer into a destination with a mixed write barrier.
 *
 * Must be used when writing a GC-managed pointer into a location that may
 * be observed by the GC, ensuring both the old and new values are properly
 * tracked.
 *
 * @param dst  Destination address to write into. Must not be NULL.
 * @param p    The pointer value to write, or NULL.
 */
WOORT_LIB_API void woort_GC_set_addr_with_mixed_write_barrier(void** dst, /* OPTIONAL */ void* p);

/**
 * @brief Issue a delete barrier for a raw pointer being overwritten or removed.
 * @param p  The pointer slot to issue the barrier for, or NULL.
 */
WOORT_LIB_API void woort_GC_addr_delete_barrier(/* OPTIONAL */ const void* p);

/**
 * @brief Opaque handle to a GC pin that holds an array of values reachable during GC.
 *
 * A GCPin acts as a GC root: all values stored in it are marked, preventing
 * them from being garbage collected.
 */
typedef struct woort_GCPin woort_GCPin;

/**
 * @brief Create a new GC pin capable of holding a fixed number of values.
 *
 * Must be called within a GC scope. When no VM is running, call
 * woort_GC_sync_marking_lock() first.
 *
 * @param count  Number of value slots in the pin.
 * @return Pointer to the created GC pin. Never NULL.
 */
WOORT_NODISCARD WOORT_LIB_API woort_GCPin* woort_GCPin_create(size_t count);

/**
 * @brief Destroy a GC pin and release it from the GC root set.
 *
 * Must be called within a GC scope. When no VM is running, call
 * woort_GC_sync_marking_lock() first.
 *
 * Once destroyed, value references held by the pin may be collected
 * unless they are otherwise reachable.
 *
 * @param pin  The GC pin to destroy. Must not be NULL.
 */
WOORT_LIB_API void woort_GCPin_destroy(woort_GCPin* pin);

/**
 * @brief Set a value in the GC pin from a StackValue, with write barrier.
 *
 * Requires an active VM on the current thread (which provides the GC
 * scope). The value is copied into the pin and becomes GC-reachable.
 *
 * @param pin  The GC pin. Must not be NULL.
 * @param idx  Index within the pin. Must be < count from create.
 * @param val  The StackValue to store.
 */
WOORT_LIB_API void woort_GCPin_set(woort_GCPin* pin, size_t idx, woort_StackValue val);

/**
 * @brief Copy a value from the GC pin into a StackValue.
 *
 * Requires an active VM on the current thread (which provides the GC scope).
 *
 * @param dst  Destination StackValue to write into.
 * @param pin  The GC pin. Must not be NULL.
 * @param idx  Index within the pin. Must be < count from create.
 */
WOORT_LIB_API void woort_GCPin_get(woort_StackValue dst, const woort_GCPin* pin, size_t idx);

/**
 * @brief Set a value in the GC pin, creating a shallow duplicate of boxed values.
 *
 * Unlike woort_GCPin_set, which stores a reference, this creates an
 * independent copy of boxed values (vec/map/struct). Requires an active
 * VM on the current thread (which provides the GC scope).
 *
 * @param pin  The GC pin. Must not be NULL.
 * @param idx  Index within the pin. Must be < count from create.
 * @param val  The StackValue whose boxed content (if any) to shallow-copy.
 */
WOORT_LIB_API void woort_GCPin_set_dup_boxed(woort_GCPin* pin, size_t idx, woort_StackValue val);

/**
 * @brief Set a value in the GC pin from a raw woort_Value, with write barrier.
 *
 * Unlike woort_GCPin_set, this does not require an active VM, but it
 * still requires a GC scope. When no VM is running, call
 * woort_GC_sync_marking_lock() first.
 *
 * @param pin  The GC pin. Must not be NULL.
 * @param idx  Index within the pin. Must be < count from create.
 * @param val  Pointer to the woort_Value to copy from. Must not be NULL.
 */
WOORT_LIB_API void woort_GCPin_set_internal(woort_GCPin* pin, size_t idx, const woort_Value* val);

/**
 * @brief Copy a value from the GC pin into a woort_Value, with write barrier.
 *
 * Safe for writing into GC-observable locations (e.g., struct fields).
 *
 * Must be called within a GC scope. When no VM is running, call
 * woort_GC_sync_marking_lock() first.
 *
 * @param dst  Destination woort_Value to write into. Must not be NULL.
 * @param pin  The GC pin. Must not be NULL.
 * @param idx  Index within the pin. Must be < count from create.
 */
WOORT_LIB_API void woort_GCPin_get_internal(woort_Value* dst, const woort_GCPin* pin, size_t idx);

/**
 * @brief Copy a value from the GC pin into a woort_Value, without write barrier.
 *
 * Only safe when dst points to a stack-local variable or other
 * non-GC-observable location. Use woort_GCPin_get_internal()
 * for GC-observable destinations.
 *
 * Must be called within a GC scope. When no VM is running, call
 * woort_GC_sync_marking_lock() first.
 *
 * @param dst  Destination woort_Value to write into. Must not be NULL.
 * @param pin  The GC pin. Must not be NULL.
 * @param idx  Index within the pin. Must be < count from create.
 */
WOORT_LIB_API void woort_GCPin_get_internal_without_barrier(
    woort_Value* dst, const woort_GCPin* pin, size_t idx);

/**
 * @brief Same as woort_GCPin_set_dup_boxed, but takes a raw woort_Value pointer.
 *
 * Does not require an active VM, but still requires a GC scope. When no
 * VM is running, call woort_GC_sync_marking_lock() first. Creates a shallow
 * duplicate of boxed values (vec/map/struct) so the pin owns an independent copy.
 *
 * @param pin  The GC pin. Must not be NULL.
 * @param idx  Index within the pin. Must be < count from create.
 * @param val  Pointer to the woort_Value whose boxed content to shallow-copy. Must not be NULL.
 */
WOORT_LIB_API void woort_GCPin_set_dup_boxed_internal(
    woort_GCPin* pin, size_t idx, const woort_Value* val);

/**
 * @brief Acquire a GC marking lock with side-effect checkpoint sync.
 *
 * Call this in rare scenarios where the current thread has no running VM
 * (thus no GC checkpoint sync guarantee) but must safely transfer/copy
 * internal values such as woort_Value. GC access must occur between this
 * call and woort_GC_sync_marking_unlock().
 *
 * Once inside a temporary GC scope established by this call, the caller
 * must not use woort_VMRuntime_swap() to switch into another VM's scope,
 * as doing so may cause a deadlock.
 *
 * Writing GC values through a write barrier on a thread without a running
 * VM (for example the constant pool setters, see "CodeEnv Constant Pool
 * Setters" in woort_ir.h) must happen inside this scope.
 *
 * @return true if lock acquired (caller must call woort_GC_sync_marking_unlock),
 *         false if the thread already has a running VM or already holds the
 *         lock (no extra lock needed, do NOT call woort_GC_sync_marking_unlock).
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_GC_sync_marking_lock(void);

/**
 * @brief Release the GC marking lock acquired by woort_GC_sync_marking_lock().
 *
 * Must only be called when woort_GC_sync_marking_lock() returned true.
 */
WOORT_LIB_API void woort_GC_sync_marking_unlock(void);

/**
 * @brief Swap the current thread-local VM instance with a new one.
 * @param vm  The new VM instance to install, or NULL to detach.
 * @return The previously active VM instance, or NULL if none was active.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_VMRuntime* woort_VMRuntime_swap(
    /* OPTIONAL */ woort_VMRuntime* vm);

/**
 * @brief Get the current thread-local VM instance.
 * @return The current VM instance, or NULL if no VM is active on this thread.
 */
WOORT_NODISCARD WOORT_LIB_API  /* OPTIONAL */ woort_VMRuntime* woort_VMRuntime_current(void);

/**
 * @brief Get the runtime error message if the VM has aborted.
 * @param vm  The VM instance. Must not be NULL.
 * @return The error message string, or NULL if the VM has not aborted.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const char* woort_VMRuntime_get_runtime_error_msg(
    const woort_VMRuntime* vm);

/**
 * @brief How a call frame was entered.
 *
 * Every frame records this beside its return address, and the callstack trace
 * reports it for each frame (see woort_VMRuntime_trace_next()).
 */
typedef enum woort_CallWay
{
    /**
     * @brief A script function called another (local) script function.
     */
    WOORT_CALL_WAY_NEAR,

    /**
     * @brief A script function called a script function of another code environment.
     *
     * Returning to the caller requires an extra check.
     */
    WOORT_CALL_WAY_FAR,

    /**
     * @brief The frame was entered from the native side: by a native function
     *        calling back into script, or by the host through
     *        woort_invoke() / woort_spawn().
     *
     * Returning from the callee ends the interpreter run and hands control back
     * to the native caller.
     */
    WOORT_CALL_WAY_FROM_NATIVE,

} woort_CallWay;

typedef struct woort_VMRuntime_TraceCallstack_Iter
{
    woort_VMRuntime* m_vm;

    size_t m_next_tracing_depth;
    size_t m_next_tracing_offset_of_base;

} woort_VMRuntime_TraceCallstack_Iter;

typedef struct woort_VMRuntime_TraceCallstack
{
    size_t m_callstack_depth;

    bool m_has_location;

    /* OPTIONAL */ const char* m_function_name;
    /* OPTIONAL */ const char* m_file_or_lib_name;

    size_t m_location_begin[2];
    size_t m_location_end[2];

    /* OPTIONAL */ const woort_Bytecode* m_code_addr;

    size_t m_callstack_offset_of_base;

    woort_CallWay m_call_way;   /**< @brief How this frame was entered. */

} woort_VMRuntime_TraceCallstack;

/**
 * @brief Begin iterating over the VM callstack for tracing.
 * @param vm  The VM instance. Must not be NULL.
 * @param[out] out_trace_iter  Pointer to receive the trace iterator. Must not be NULL.
 */
WOORT_LIB_API void woort_VMRuntime_trace_begin(
    woort_VMRuntime* vm,
    woort_VMRuntime_TraceCallstack_Iter* out_trace_iter);

/**
 * @brief Advance the trace iterator to the next callstack frame.
 * @param modify_trace_iter  The trace iterator to advance. Must not be NULL.
 * @param[out] out_result  Pointer to receive the trace callstack info, can be NULL.
 * @return true if a frame was retrieved, false if iteration is complete.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_VMRuntime_trace_next(
    woort_VMRuntime_TraceCallstack_Iter* modify_trace_iter,
    /* OPTIONAL */ woort_VMRuntime_TraceCallstack* out_result);

/**
 * @brief Log the information of a trace callstack entry.
 *
 * Outputs only what the entry describes: `func (file:line:column)` for a script
 * location, `func (lib)` for a native function, `func` alone, or `<unknown>` where
 * nothing resolves. No indentation, no `at`, no trailing newline; emit whatever
 * framing the context calls for around this call.
 * @param trace  The trace callstack info to log. Must not be NULL.
 */
WOORT_LIB_API void woort_VMRuntime_log_trace(const woort_VMRuntime_TraceCallstack* trace);

/**
 * @brief Print the full callstack backtrace of a VM.
 * @param vm  The VM instance. Must not be NULL.
 * @param max_depth  Maximum number of frames to print. Use 0 for unlimited.
 */
WOORT_LIB_API void woort_VMRuntime_print_backtrace(
    woort_VMRuntime* vm,
    size_t max_depth);

/* ========== CodeEnv API ========== */

/**
 * @brief Serialize a CodeEnv into a binary buffer.
 * @param code_env    The CodeEnv to serialize. Must not be NULL.
 * @param out_buffer  Receives the allocated binary buffer. Must not be NULL.
 * @param out_len     Receives the size of the binary buffer in bytes. Must not be NULL.
 * @return true on success, false on failure.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_CodeEnv_save_binary(
    woort_CodeEnv* code_env, void** out_buffer, size_t* out_len);

typedef enum woort_CodeEnv_RestoreResult
{
    WOORT_CODEENV_RESTORE_OK = 0,

    /* File I/O errors */
    WOORT_CODEENV_RESTORE_FAIL_READ = 1,  /* Cannot read from vfile */
    WOORT_CODEENV_RESTORE_FAIL_ALLOC = 2,  /* Memory allocation failed */

    /* Header verification errors */
    WOORT_CODEENV_RESTORE_FAIL_MAGIC_DOESNT_MATCH = 3,
    WOORT_CODEENV_RESTORE_FAIL_VERSION_DOESNT_MATCH = 4,

    /* Structural errors */
    WOORT_CODEENV_RESTORE_FAIL_INVALID_CODE_SIZE = 5,  /* Code size exceeds available data */
    WOORT_CODEENV_RESTORE_FAIL_CREATE_CODEENV = 6,  /* Failed to create CodeEnv */

    /* Constant data errors */
    WOORT_CODEENV_RESTORE_FAIL_TRUNCATED_DATA = 7,  /* Data truncated / unterminated */
    WOORT_CODEENV_RESTORE_FAIL_INVALID_CONST_TYPE = 8,  /* Unknown constant type tag */
    WOORT_CODEENV_RESTORE_FAIL_INVALID_OFFSET = 9, /* Invalid offset into pool */
    WOORT_CODEENV_RESTORE_FAIL_EXTERN_RESOLVE = 10, /* Cannot resolve external function/library */
}woort_CodeEnv_RestoreResult;

/**
 * @brief Deserialize a CodeEnv from a binary stream.
 * @param f             The VFile to read binary data from. Must not be NULL.
 * @param out_code_env  Receives the restored CodeEnv. Must not be NULL.
 * @return WOORT_CODEENV_RESTORE_OK on success, or an error code on failure.
 */
WOORT_NODISCARD WOORT_LIB_API woort_CodeEnv_RestoreResult woort_CodeEnv_restore_binary(
    woort_VFile* f, woort_CodeEnv** out_code_env);

/**
 * @brief Get a human-readable description for a restore result code.
 * @param rt  The restore result code returned by woort_CodeEnv_restore_binary.
 * @return A static description string (never NULL).
 */
WOORT_NODISCARD WOORT_LIB_API const char* woort_CodeEnv_restore_failed_desc(
    woort_CodeEnv_RestoreResult rt);

/**
 * @brief Release a hold on a codeenv;
 *      if this codeenv is no longer marked (woort_GC_mark_droped_env_manually),
 *      the GC will take care of releasing it.
 *
 * @param code_env  The CodeEnv to destroy. Must not be NULL.
 */
WOORT_LIB_API void woort_CodeEnv_drop(
    woort_CodeEnv* code_env);

/** @brief Alias for woort_CodeEnv_drop(). */
#define woort_codeenv_drop woort_CodeEnv_drop

/* ============ Runtime API ============ */

/* For ease of writing, aliases for types/methods are provided here. */

typedef woort_VMRuntime woort_vm;
typedef woort_StackValue woort_value;
typedef woort_CodeEnv woort_codeenv;
typedef woort_VmCallStatus woort_callstatus;

/**
 * @brief Create a new VM runtime instance (convenience wrapper).
 *
 * This is a simplified alternative to woort_VMRuntime_create().
 * Instead of using an output-parameter pattern, it returns the new
 * VM handle directly, or NULL on failure.
 *
 * Internally delegates to woort_VMRuntime_create().
 * The caller must destroy the VM with woort_vm_close (alias for
 * woort_VMRuntime_destroy) when done.
 *
 * @return Pointer to the new VM runtime, or NULL on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API
/* OPTIONAL */ woort_VMRuntime* woort_vm_create(void);

#define woort_vm_close woort_VMRuntime_destroy
#define woort_vm_swap woort_VMRuntime_swap
#define woort_vm_get_runtime_error woort_VMRuntime_get_runtime_error_msg

typedef enum woort_PanicReason
{
    WOORT_PANIC_BAD_BYTE_CODE = 0xD001,
    WOORT_PANIC_STACK_OVERFLOW = 0xD002,
    WOORT_PANIC_CODE_NOT_FOUND = 0xD003,
    WOORT_PANIC_BAD_CALLSTACK = 0xD004,
    WOORT_PANIC_BAD_TYPE = 0xD005,
    WOORT_PANIC_BAD_VM_REQUEST = 0xD006,
    WOORT_PANIC_ABORTED = 0xD007,
    WOORT_PANIC_INDEX_OUT_OF_RANGE = 0xD008,
    WOORT_PANIC_USER = 0xD009,
    WOORT_PANIC_INTEGER_DIV_FAIL = 0xD00A,
    WOORT_PANIC_OUT_OF_MEMORY = 0xD00B,
    WOORT_PANIC_ALREADY_CLOSED = 0xD00C,
} woort_PanicReason;

/**
 * @brief Trigger a panic and enter the panic callback handling flow. Users can
 *      register a custom panic callback function via `woort_set_panic_callback`.
 *
 * This is the function behind the woort_panic() macro; call the macro instead
 * of passing __FUNCTION__ / __FILE__ / __LINE__ by hand.
 *
 * @param reason    The panic reason code (see woort_PanicReason).
 * @param funcname  Name of the function where the panic is raised.
 * @param location  File where the panic is raised.
 * @param line      Line where the panic is raised.
 * @param msgfmt    Printf-style format string for the panic message.
 * @param ...       Arguments for the format string.
 *
 * @note Regardless of the user's choice, WooRT makes no guarantees about any
 *      program behavior after a panic occurs.
 *      The program may crash even after the user makes a selection.
 */
WOORT_LIB_API void woort_raise_panic(
    woort_PanicReason reason,
    const char* funcname,
    const char* location,
    int line,
    const char* msgfmt,
    ...);

#define woort_panic(REASON, MSGFMT, ...) \
    woort_raise_panic((woort_PanicReason)(REASON), __FUNCTION__, __FILE__, __LINE__, MSGFMT,##__VA_ARGS__)

/**
 * @brief Reserve space on the VM evaluation stack.
 * @param count      Number of stack slots to reserve.
 * @param[out] out_stack  Pointer to receive the base stack index of the reserved region.
 * @return true on success, false on stack overflow.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_push_reserve(
    size_t count, woort_StackValue* out_stack);

/**
 * @brief Pop (discard) the top count values from the VM evaluation stack.
 * @param count  Number of values to pop.
 */
WOORT_LIB_API void woort_pop(size_t count);

/**
 * @brief Get a direct pointer to a value on the VM evaluation stack.
 * @param src  Stack slot index.
 * @return Pointer to the woort_Value at the given stack slot.
 * @note This is an internal API. The returned pointer is valid until the
 *       stack is resized or the VM enters a GC checkpoint.
 */
WOORT_NODISCARD WOORT_LIB_API woort_Value* woort_internal_value(woort_StackValue src);

/**
 * @brief Import (copy) a value from another VM's stack into the current VM.
 * @param dst        Destination stack slot in the current VM.
 * @param src_vm     Source VM instance.
 * @param src_in_vm  Source stack slot in the source VM.
 */
WOORT_LIB_API void woort_import_value(
    woort_StackValue dst,
    woort_VMRuntime* src_vm,
    woort_StackValue src_in_vm);

/**
 * @brief Load the default entry function from a CodeEnv, optionally
 *        JIT-compile it, and invoke it.
 *
 * When @p jit is true, the code environment is JIT-compiled via
 * _woort_JIT_compile_env() before invocation. Reserves a stack slot,
 * loads the extern constant named WOORT_DEFAULT_ENTRY ("@entry"), and
 * invokes it.
 *
 * @note Passing @p jit = true is a request, not a guarantee: JIT code is
 *       only generated when JIT is actually enabled (e.g. not disabled at
 *       startup) and the running platform supports it. Otherwise the VM
 *       silently falls back to interpreting the bytecode, and the call
 *       proceeds normally.
 *
 * @param dst   Stack slot for the return value, or WOORT_IGNORE to discard.
 * @param cenv  The code environment holding the compiled bytecode. Must not be NULL.
 * @param jit   If true, JIT-compile the code environment before invocation.
 * @return The call status (NORMAL or ABORTED).
 */
WOORT_NODISCARD WOORT_LIB_API woort_VmCallStatus woort_bootup(
    woort_StackValue dst, woort_CodeEnv* cenv, bool jit);

/**
 * @brief Invoke a function value and wait for completion.
 * @param dst  Stack slot for the return value, or WOORT_IGNORE to discard.
 * @param f    Stack slot holding the callable value.
 * @return The call status (NORMAL or ABORTED).
 */
WOORT_NODISCARD WOORT_LIB_API woort_VmCallStatus woort_invoke(
    woort_StackValue dst, woort_StackValue f);

/**
 * @brief Start a call on the current virtual machine; the call may yield.
 * 
 * Note: Once a call is initiated via spawn, unless it returns NORMAL (or 
 *      woort_resume returns NORMAL), the VM will remain in an unfinished
 *      call state until the call completes. During this period, no other 
 *      call operations should be performed on this VM, nor should you attempt
 *      to directly return to the upper call stack to resume execution.
 * 
 * @param dst  Stack slot for the return value, or WOORT_IGNORE to discard.
 * @param f    Stack slot holding the callable value.
 * @return The call status (NORMAL, YIELD or ABORTED).
 */
WOORT_NODISCARD WOORT_LIB_API woort_VmCallStatus woort_spawn(
    woort_StackValue dst, woort_StackValue f);

/**
 * @brief Resume a previously yielded coroutine.
 * @param dst  Stack slot for the return value, or WOORT_IGNORE to discard.
 * @return The call status (NORMAL, YIELD or ABORTED).
 */
WOORT_NODISCARD WOORT_LIB_API woort_VmCallStatus woort_resume(
    woort_StackValue dst);

/**
 * @brief Load an extern constant from a CodeEnv into a stack slot by name.
 *
 * Looks up the extern constant with the given name in the code environment,
 * then copies its value into the destination stack slot.
 *
 * @param dst       Destination stack slot.
 * @param code_env  The code environment holding the constant pool. Must not be NULL.
 * @param name      The name of the extern constant to look up. Must not be NULL.
 * @return true if the extern constant was found and loaded, false otherwise.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_load_extern_const(
    woort_StackValue dst,
    const woort_CodeEnv* code_env,
    const char* name);

/**
 * @name Stack Value Setters
 * @brief Write a typed value into a VM stack slot.
 *
 * @param dst  Target stack slot index.
 * @param src  The value to write (type varies per function).
 * @{
 */

/**
 * @brief Copy a value from one stack slot to another: dst = src.
 * @param dst  Target stack slot index.
 * @param src  Source stack slot to copy from.
 */
WOORT_LIB_API void woort_set_value(
    woort_StackValue dst, woort_StackValue src);

/**
 * @brief Shallow-copy a boxed value: new container for VEC/MAP/STRUCT, direct assign for others.
 * @param boxed_dst  Destination stack slot for the copy.
 * @param boxed_src  Stack slot holding the boxed value to duplicate.
 */
WOORT_LIB_API void woort_set_dup_boxed(
    woort_StackValue boxed_dst, woort_StackValue boxed_src);

/**
 * @brief Set a stack slot to nil.
 * @param dst  Target stack slot index.
 */
WOORT_LIB_API void woort_set_nil(
    woort_StackValue dst);

/** @brief Alias for woort_set_nil — set a void return slot. */
#define woort_set_void woort_set_nil

/**
 * @brief Set a stack slot to an integer value.
 * @param dst  Target stack slot index.
 * @param src  The integer value to write.
 */
WOORT_LIB_API void woort_set_int(
    woort_StackValue dst, woort_Int src);

/** @brief Set a stack slot to an pointer (cast to integer). */
#define woort_set_pointer(dst, src) (woort_set_int(dst, (woort_Int)(intptr_t)(src)))

/** @brief Set a stack slot to a boxed pointer (cast to integer). */
#define woort_set_box_pointer(dst, src) (woort_set_box_int(dst, (woort_Int)(intptr_t)(src)))

/**
 * @brief Set a stack slot to a real (double) value.
 * @param dst  Target stack slot index.
 * @param src  The real value to write.
 */
WOORT_LIB_API void woort_set_real(
    woort_StackValue dst, woort_Real src);

/**
 * @brief Set a stack slot to a single-precision float value.
 * @param dst  Target stack slot index.
 * @param src  The float value to write.
 */
WOORT_LIB_API void woort_set_float(
    woort_StackValue dst, float src);

/**
 * @brief Set a stack slot to a boolean value.
 * @param dst  Target stack slot index.
 * @param src  The boolean value to write.
 */
WOORT_LIB_API void woort_set_bool(
    woort_StackValue dst, bool src);

/**
 * @brief Set a stack slot to a string value (UTF-8, null-terminated).
 * @param dst  Target stack slot index.
 * @param src  The null-terminated UTF-8 string to copy.
 */
WOORT_LIB_API void woort_set_string(
    woort_StackValue dst, woort_U8CString src);

/**
 * @brief Set a stack slot to a string built from a printf-style @p fmt and arguments.
 * @param dst  Target stack slot index.
 * @param fmt  Printf-style format string for the string to build.
 * @param ...  Arguments for the format string.
 */
WOORT_LIB_API void woort_set_string_fmt(
    woort_StackValue dst, woort_U8CString fmt, ...);

/**
 * @brief Set a stack slot to a byte buffer value (copied).
 * @param dst Target stack slot.
 * @param src Pointer to the buffer data; may be NULL if @p len is 0.
 * @param len Length of the buffer in bytes.
 */
WOORT_LIB_API void woort_set_buffer(
    woort_StackValue dst, /* OPTIONAL: len == 0 */ const void* src, size_t len);

/**
 * @brief Set a stack slot to an empty vector.
 * @param dst  Target stack slot index.
 */
WOORT_LIB_API void woort_set_vec(
    woort_StackValue dst);

/**
 * @brief Set a stack slot to an empty map.
 * @param dst  Target stack slot index.
 */
WOORT_LIB_API void woort_set_map(
    woort_StackValue dst);

/**
 * @brief Set a stack slot to an struct with @p cap fields.
 * @param dst  Target stack slot index.
 * @param cap  Number of fields the new struct can hold.
 */
WOORT_LIB_API void woort_set_struct(
    woort_StackValue dst, size_t cap);

/**
 * @brief Set a stack slot to a GC handle (external resource).
 * @param dst    Target stack slot.
 * @param addr   Pointer to the external resource.
 * @param hold   Stack slot holding a reference to prevent premature collection,
 *               or WOORT_IGNORE to not hold any value.
 * @param close  Destructor callback invoked when the handle is collected.
 * @param dylib  Optional dynamic library to keep alive for the lifetime of the handle, or NULL.
 */
WOORT_LIB_API void woort_set_gchandle(
    woort_StackValue dst,
    void* addr,
    woort_StackValue hold,
    woort_GCHandle_UserDestructFunction close,
    /* OPTIONAL */ woort_Dylib* dylib);

/**
 * @brief Set a stack slot to a GC-managed struct (external object with mark callback).
 * @param dst    Target stack slot.
 * @param addr   Pointer to the external object.
 * @param mark   Mark callback to trace GC references within the object.
 * @param close  Destructor callback invoked when collected.
 * @param dylib  Optional dynamic library to keep alive for the lifetime of the handle, or NULL.
 */
WOORT_LIB_API void woort_set_gcstruct(
    woort_StackValue dst,
    void* addr,
    woort_GCHandle_UserMarkFunction mark,
    woort_GCHandle_UserDestructFunction close,
    /* OPTIONAL */ woort_Dylib* dylib);

/**
 * @brief Set a stack slot to a boxed integer.
 * @param dst  Target stack slot index.
 * @param src  The integer value to box.
 */
WOORT_LIB_API void woort_set_box_int(
    woort_StackValue dst, woort_Int src);

/**
 * @brief Set a stack slot to a boxed real.
 * @param dst  Target stack slot index.
 * @param src  The real value to box.
 */
WOORT_LIB_API void woort_set_box_real(
    woort_StackValue dst, woort_Real src);

/** @brief Set a stack slot to a boxed float. */
#define woort_set_box_float(DST, SRC) \
    woort_set_box_real(DST, (woort_Real)SRC)

/**
 * @brief Set a stack slot to a boxed boolean.
 * @param dst  Target stack slot index.
 * @param src  The boolean value to box.
 */
WOORT_LIB_API void woort_set_box_bool(
    woort_StackValue dst, bool src);

/** @} */ /* end Stack Value Setters */

/**
 * @name Union Value Setters
 * @brief Write a tagged union value into a VM stack slot.
 *
 * @param dst  Target stack slot index.
 * @param id   Union variant tag (discriminant).
 * @param src  The value payload (type varies per function).
 * @{
 */

/**
 * @brief Set union to a variant with no inline payload (unit-like).
 * @param dst  Target stack slot.
 * @param id   Variant tag.
 */
WOORT_LIB_API void woort_set_union_without_value(
    woort_StackValue dst, woort_Int id);

/**
 * @brief Set union to a variant carrying a stack value: dst[id] = val.
 * @param dst  Target stack slot.
 * @param id   Variant tag.
 * @param val  Stack slot holding the value to store.
 */
WOORT_LIB_API void woort_set_union_value(
    woort_StackValue dst, woort_Int id, woort_StackValue val);

/**
 * @brief Set union to a nil variant.
 * @param dst  Target stack slot.
 * @param id   Variant tag.
 */
WOORT_LIB_API void woort_set_union_nil(
    woort_StackValue dst, woort_Int id);

/** @brief Alias for woort_set_union_nil — set union to a void variant. */
#define woort_set_union_void woort_set_union_nil

/**
 * @brief Set union to an integer variant.
 * @param dst  Target stack slot.
 * @param id   Variant tag.
 * @param src  The integer value to write.
 */
WOORT_LIB_API void woort_set_union_int(
    woort_StackValue dst, woort_Int id, woort_Int src);

/** @brief Set union to a pointer variant (cast to integer). */
#define woort_set_union_pointer(dst, id, src) (woort_set_union_int(dst, id, (woort_Int)(intptr_t)(src)))

/**
 * @brief Set union to a real variant.
 * @param dst  Target stack slot.
 * @param id   Variant tag.
 * @param src  The real value to write.
 */
WOORT_LIB_API void woort_set_union_real(
    woort_StackValue dst, woort_Int id, woort_Real src);

/**
 * @brief Set union to a float variant.
 * @param dst  Target stack slot.
 * @param id   Variant tag.
 * @param src  The float value to write.
 */
WOORT_LIB_API void woort_set_union_float(
    woort_StackValue dst, woort_Int id, float src);

/**
 * @brief Set union to a bool variant.
 * @param dst  Target stack slot.
 * @param id   Variant tag.
 * @param src  The boolean value to write.
 */
WOORT_LIB_API void woort_set_union_bool(
    woort_StackValue dst, woort_Int id, bool src);

/**
 * @brief Set union to a string variant.
 * @param dst  Target stack slot.
 * @param id   Variant tag.
 * @param src  The null-terminated UTF-8 string to copy.
 */
WOORT_LIB_API void woort_set_union_string(
    woort_StackValue dst, woort_Int id, woort_U8CString src);

/**
 * @brief Set union to a string variant built from a printf-style @p fmt and arguments.
 * @param dst  Target stack slot.
 * @param id   Variant tag.
 * @param fmt  Printf-style format string for the string to build.
 * @param ...  Arguments for the format string.
 */
WOORT_LIB_API void woort_set_union_string_fmt(
    woort_StackValue dst, woort_Int id, woort_U8CString fmt, ...);

/**
 * @brief Set union to a buffer variant (copied).
 * @param dst  Target stack slot.
 * @param id   Variant tag.
 * @param src  Pointer to the buffer data; may be NULL if @p len is 0.
 * @param len  Length of the buffer in bytes.
 */
WOORT_LIB_API void woort_set_union_buffer(
    woort_StackValue dst, woort_Int id, /* OPTIONAL: len == 0 */ const void* src, size_t len);

/**
 * @brief Set union to a vec variant (new GCVec, pre-sized to @p cap).
 * @param dst  Target stack slot.
 * @param id   Variant tag.
 * @param cap  Number of elements to pre-size the vector to.
 */
WOORT_LIB_API void woort_set_union_vec(
    woort_StackValue dst, woort_Int id, size_t cap);

/**
 * @brief Set union to a map variant (new GCMap, pre-reserved to @p reserve).
 * @param dst      Target stack slot.
 * @param id       Variant tag.
 * @param reserve  Number of entries to reserve space for.
 */
WOORT_LIB_API void woort_set_union_map(
    woort_StackValue dst, woort_Int id, size_t reserve);

/**
 * @brief Set union to a struct variant (new GCStruct with @p cap fields).
 * @param dst  Target stack slot.
 * @param id   Variant tag.
 * @param cap  Number of fields the new struct can hold.
 */
WOORT_LIB_API void woort_set_union_struct(
    woort_StackValue dst, woort_Int id, size_t cap);

/**
 * @brief Set union to a GC handle variant.
 * @param dst    Target stack slot.
 * @param id     Variant tag.
 * @param addr   Pointer to the external resource.
 * @param hold   Stack slot holding a reference to prevent premature collection,
 *               or WOORT_IGNORE to not hold any value.
 * @param close  Destructor callback.
 * @param dylib  Optional dynamic library to keep alive for the lifetime of the handle, or NULL.
 */
WOORT_LIB_API void woort_set_union_gchandle(
    woort_StackValue dst,
    woort_Int id,
    void* addr,
    woort_StackValue hold,
    woort_GCHandle_UserDestructFunction close,
    /* OPTIONAL */ woort_Dylib* dylib);

/**
 * @brief Set union to a GC struct variant.
 * @param dst    Target stack slot.
 * @param id     Variant tag.
 * @param addr   Pointer to the external object.
 * @param mark   Mark callback.
 * @param close  Destructor callback.
 * @param dylib  Optional dynamic library to keep alive for the lifetime of the handle, or NULL.
 */
WOORT_LIB_API void woort_set_union_gcstruct(
    woort_StackValue dst,
    woort_Int id,
    void* addr,
    woort_GCHandle_UserMarkFunction mark,
    woort_GCHandle_UserDestructFunction close,
    /* OPTIONAL */ woort_Dylib* dylib);

/**
 * @brief Set union to a boxed integer variant.
 * @param dst  Target stack slot.
 * @param id   Variant tag.
 * @param src  The integer value to box.
 */
WOORT_LIB_API void woort_set_union_box_int(
    woort_StackValue dst, woort_Int id, woort_Int src);

/** @brief Set union to a boxed pointer variant (cast to integer). */
#define woort_set_union_box_pointer(dst, id, src) (woort_set_union_box_int(dst, id, (woort_Int)(intptr_t)(src)))

/**
 * @brief Set union to a boxed real variant.
 * @param dst  Target stack slot.
 * @param id   Variant tag.
 * @param src  The real value to box.
 */
WOORT_LIB_API void woort_set_union_box_real(
    woort_StackValue dst, woort_Int id, woort_Real src);

/**
 * @brief Set union to a boxed boolean variant.
 * @param dst  Target stack slot.
 * @param id   Variant tag.
 * @param src  The boolean value to box.
 */
WOORT_LIB_API void woort_set_union_box_bool(
    woort_StackValue dst, woort_Int id, bool src);

/** @} */ /* end Union Value Setters */

/**
 * @name Option Setters (Union with id=0 for value, id=1 for none)
 * @brief Convenience macros for writing Option<T> values to a stack slot.
 *        id=0 is the value variant, id=1 is the none variant.
 * @{
 */

 /** @brief Set Option to none (no value). */
#define woort_set_option_none(dst) woort_set_union_without_value(dst, 1)

/** @brief Set option::value(stack_value). */
#define woort_set_option_value(dst, src) woort_set_union_value(dst, 0, src)
/** @brief Set option::value(nil). */
#define woort_set_option_nil(dst) woort_set_union_nil(dst, 0)
/** @brief Set option::value(void) — alias for nil. */
#define woort_set_option_void(dst) woort_set_union_void(dst, 0)
/** @brief Set option::value(int). */
#define woort_set_option_int(dst, src) woort_set_union_int(dst, 0, src)
/** @brief Set option::value(pointer). */
#define woort_set_option_pointer(dst, src) woort_set_union_pointer(dst, 0, src)
/** @brief Set option::value(real). */
#define woort_set_option_real(dst, src) woort_set_union_real(dst, 0, src)
/** @brief Set option::value(float). */
#define woort_set_option_float(dst, src) woort_set_union_float(dst, 0, src)
/** @brief Set option::value(bool). */
#define woort_set_option_bool(dst, src) woort_set_union_bool(dst, 0, src)
/** @brief Set option::value(string). */
#define woort_set_option_string(dst, src) woort_set_union_string(dst, 0, src)
/** @brief Set option::value(string) built with format. */
#define woort_set_option_string_fmt(dst, fmt, ...) woort_set_union_string_fmt(dst, 0, fmt,##__VA_ARGS__)
/** @brief Set option::value(buffer). */
#define woort_set_option_buffer(dst, src, len) woort_set_union_buffer(dst, 0, src, len)
/** @brief Set option::value(box_int). */
#define woort_set_option_box_int(dst, src) woort_set_union_box_int(dst, 0, src)
/** @brief Set option::value(box_pointer). */
#define woort_set_option_box_pointer(dst, src) woort_set_union_box_pointer(dst, 0, src)
/** @brief Set option::value(box_real). */
#define woort_set_option_box_real(dst, src) woort_set_union_box_real(dst, 0, src)
/** @brief Set option::value(box_bool). */
#define woort_set_option_box_bool(dst, src) woort_set_union_box_bool(dst, 0, src)
/** @brief Set option::value(gchandle). */
#define woort_set_option_gchandle(dst, addr, hold, close, dylib, ...) \
    woort_set_union_gchandle(dst, 0, addr, hold, close, dylib,##__VA_ARGS__)
/** @brief Set option::value(gcstruct). */
#define woort_set_option_gcstruct(dst, addr, mark, close, dylib, ...) \
    woort_set_union_gcstruct(dst, 0, addr, mark, close, dylib,##__VA_ARGS__)

/** @} */ /* end Option Setters */

/**
 * @name Result Ok Setters (Union with id=0 for Ok)
 * @brief Convenience macros for writing Result<T, E>::Ok values to a stack slot.
 *        Aliases for the corresponding woort_set_option_* macros.
 * @{
 */

 /** @brief Set Result::Ok(stack_value). */
#define woort_set_result_ok_value woort_set_option_value
/** @brief Set Result::Ok(nil). */
#define woort_set_result_ok_nil woort_set_option_nil
/** @brief Set Result::Ok(void). */
#define woort_set_result_ok_void woort_set_option_void
/** @brief Set Result::Ok(int). */
#define woort_set_result_ok_int woort_set_option_int
/** @brief Set Result::Ok(pointer). */
#define woort_set_result_ok_pointer woort_set_option_pointer
/** @brief Set Result::Ok(real). */
#define woort_set_result_ok_real woort_set_option_real
/** @brief Set Result::Ok(float). */
#define woort_set_result_ok_float woort_set_option_float
/** @brief Set Result::Ok(bool). */
#define woort_set_result_ok_bool woort_set_option_bool
/** @brief Set Result::Ok(string). */
#define woort_set_result_ok_string woort_set_option_string
/** @brief Set Result::Ok(string) built with format. */
#define woort_set_result_ok_string_fmt woort_set_option_string_fmt
/** @brief Set Result::Ok(buffer). */
#define woort_set_result_ok_buffer woort_set_option_buffer
/** @brief Set Result::Ok(box_int). */
#define woort_set_result_ok_box_int woort_set_option_box_int
/** @brief Set Result::Ok(box_pointer). */
#define woort_set_result_ok_box_pointer woort_set_option_box_pointer
/** @brief Set Result::Ok(box_real). */
#define woort_set_result_ok_box_real woort_set_option_box_real
/** @brief Set Result::Ok(box_bool). */
#define woort_set_result_ok_box_bool woort_set_option_box_bool
/** @brief Set Result::Ok(gchandle). */
#define woort_set_result_ok_gchandle woort_set_option_gchandle
/** @brief Set Result::Ok(gcstruct). */
#define woort_set_result_ok_gcstruct woort_set_option_gcstruct

/** @} */ /* end Result Ok Setters */

/**
 * @name Result Err Setters (Union with id=1 for Err)
 * @brief Convenience macros for writing Result<T, E>::Err values to a stack slot.
 * @{
 */

 /** @brief Set Result::Err(stack_value). */
#define woort_set_result_err_value(dst, src) woort_set_union_value(dst, 1, src)
/** @brief Set Result::Err(nil). */
#define woort_set_result_err_nil(dst) woort_set_union_nil(dst, 1)
/** @brief Set Result::Err(void). */
#define woort_set_result_err_void(dst) woort_set_union_void(dst, 1)
/** @brief Set Result::Err(int). */
#define woort_set_result_err_int(dst, src) woort_set_union_int(dst, 1, src)
/** @brief Set Result::Err(pointer). */
#define woort_set_result_err_pointer(dst, src) woort_set_union_pointer(dst, 1, src)
/** @brief Set Result::Err(real). */
#define woort_set_result_err_real(dst, src) woort_set_union_real(dst, 1, src)
/** @brief Set Result::Err(float). */
#define woort_set_result_err_float(dst, src) woort_set_union_float(dst, 1, src)
/** @brief Set Result::Err(bool). */
#define woort_set_result_err_bool(dst, src) woort_set_union_bool(dst, 1, src)
/** @brief Set Result::Err(string). */
#define woort_set_result_err_string(dst, src) woort_set_union_string(dst, 1, src)
/** @brief Set Result::Err(string) built with format. */
#define woort_set_result_err_string_fmt(dst, fmt, ...) woort_set_union_string_fmt(dst, 1, fmt,##__VA_ARGS__)
/** @brief Set Result::Err(buffer). */
#define woort_set_result_err_buffer(dst, src, len) woort_set_union_buffer(dst, 1, src, len)
/** @brief Set Result::Err(box_int). */
#define woort_set_result_err_box_int(dst, src) woort_set_union_box_int(dst, 1, src)
/** @brief Set Result::Err(box_pointer). */
#define woort_set_result_err_box_pointer(dst, src) woort_set_union_box_pointer(dst, 1, src)
/** @brief Set Result::Err(box_real). */
#define woort_set_result_err_box_real(dst, src) woort_set_union_box_real(dst, 1, src)
/** @brief Set Result::Err(box_bool). */
#define woort_set_result_err_box_bool(dst, src) woort_set_union_box_bool(dst, 1, src)
/** @brief Set Result::Err(gchandle). */
#define woort_set_result_err_gchandle(dst, addr, hold, close, dylib, ...) \
    woort_set_union_gchandle(dst, 1, addr, hold, close, dylib,##__VA_ARGS__)
/** @brief Set Result::Err(gcstruct). */
#define woort_set_result_err_gcstruct(dst, addr, mark, close, dylib, ...) \
    woort_set_union_gcstruct(dst, 1, addr, mark, close, dylib,##__VA_ARGS__)

/** @} */ /* end Result Err Setters */

/* ========== Return ========== */

/**
 * @name Return Macros (Plain)
 * @brief Set the return slot (WOORT_RETURN_SLOT) and return WOORT_VM_CALL_STATUS_NORMAL.
 *        These macros are intended for use inside native function implementations
 *        to return a typed value to the caller.
 * @{
 */

 /** Return result has been stored into WOORT_RETURN_SLOT, do nothing else. */
#define woort_ret() WOORT_VM_CALL_STATUS_NORMAL
/** @brief Return a stack value: set slot WOORT_RETURN_SLOT and return NORMAL. */
#define woort_ret_value(src) (woort_set_value(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return void (no value). */
#define woort_ret_void() woort_ret()
/** @brief Return nil. */
#define woort_ret_nil() (woort_set_nil(WOORT_RETURN_SLOT), woort_ret())
/** @brief Return an integer. */
#define woort_ret_int(src) (woort_set_int(WOORT_RETURN_SLOT, src), woort_ret())
#define woort_ret_pointer(src) (woort_set_int(WOORT_RETURN_SLOT, (woort_Int)(intptr_t)(src)), woort_ret())
/** @brief Return a real. */
#define woort_ret_real(src) (woort_set_real(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return a float. */
#define woort_ret_float(src) (woort_set_float(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return a boolean. */
#define woort_ret_bool(src) (woort_set_bool(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return a string. */
#define woort_ret_string(src) (woort_set_string(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return a string build with format. */
#define woort_ret_string_fmt(src, ...) (woort_set_string_fmt(WOORT_RETURN_SLOT, src,##__VA_ARGS__), woort_ret())
/** @brief Return a buffer. */
#define woort_ret_buffer(src, len) (woort_set_buffer(WOORT_RETURN_SLOT, src, len), woort_ret())
/** @brief Return a boxed integer. */
#define woort_ret_box_int(src) (woort_set_box_int(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return a boxed pointer. */
#define woort_ret_box_pointer(src) (woort_set_box_int(WOORT_RETURN_SLOT, (woort_Int)(intptr_t)(src)), woort_ret())
/** @brief Return a boxed real. */
#define woort_ret_box_real(src) (woort_set_box_real(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return a boxed boolean. */
#define woort_ret_box_bool(src) (woort_set_box_bool(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return a GC handle. */
#define woort_ret_gchandle(addr, hold, close, dylib, ...) \
    (woort_set_gchandle(WOORT_RETURN_SLOT, addr, hold, close, dylib,##__VA_ARGS__), woort_ret())
/** @brief Return a GC struct. */
#define woort_ret_gcstruct(addr, mark, close, dylib, ...) \
    (woort_set_gcstruct(WOORT_RETURN_SLOT, addr, mark, close, dylib,##__VA_ARGS__), woort_ret())

/** @} */ /* end Return Macros (Plain) */

/**
 * @name Return Union Macros
 * @brief Set return slot (WOORT_RETURN_SLOT) to a tagged union variant and return woort_ret().
 * @{
 */

 /** @brief Return a union with no inline payload. */
#define woort_ret_union_without_value(id) (woort_set_union_without_value(WOORT_RETURN_SLOT, id), woort_ret())
/** @brief Return a union carrying a stack value. */
#define woort_ret_union_value(id, src) (woort_set_union_value(WOORT_RETURN_SLOT, id, src), woort_ret())
/** @brief Return a union with nil payload. */
#define woort_ret_union_nil(id) (woort_set_union_nil(WOORT_RETURN_SLOT, id), woort_ret())
/** @brief Alias for woort_ret_union_nil. */
#define woort_ret_union_void woort_ret_union_nil
/** @brief Return a union with int payload. */
#define woort_ret_union_int(id, src) (woort_set_union_int(WOORT_RETURN_SLOT, id, src), woort_ret())
/** @brief Return a union with pointer payload. */
#define woort_ret_union_pointer(id, src) (woort_set_union_int(WOORT_RETURN_SLOT, id, (woort_Int)(intptr_t)(src)), woort_ret())
/** @brief Return a union with real payload. */
#define woort_ret_union_real(id, src) (woort_set_union_real(WOORT_RETURN_SLOT, id, src), woort_ret())
/** @brief Return a union with float payload. */
#define woort_ret_union_float(id, src) (woort_set_union_float(WOORT_RETURN_SLOT, id, src), woort_ret())
/** @brief Return a union with bool payload. */
#define woort_ret_union_bool(id, src) (woort_set_union_bool(WOORT_RETURN_SLOT, id, src), woort_ret())
/** @brief Return a union with string payload. */
#define woort_ret_union_string(id, src) (woort_set_union_string(WOORT_RETURN_SLOT, id, src), woort_ret())
/** @brief Return a union with string payload built with format. */
#define woort_ret_union_string_fmt(id, fmt, ...) (woort_set_union_string_fmt(WOORT_RETURN_SLOT, id, fmt,##__VA_ARGS__), woort_ret())
/** @brief Return a union with buffer payload. */
#define woort_ret_union_buffer(id, src, len) (woort_set_union_buffer(WOORT_RETURN_SLOT, id, src, len), woort_ret())
/** @brief Return a union with boxed int payload. */
#define woort_ret_union_box_int(id, src) (woort_set_union_box_int(WOORT_RETURN_SLOT, id, src), woort_ret())
/** @brief Return a union with boxed pointer payload. */
#define woort_ret_union_box_pointer(id, src) (woort_set_union_box_int(WOORT_RETURN_SLOT, id, (woort_Int)(intptr_t)(src)), woort_ret())
/** @brief Return a union with boxed real payload. */
#define woort_ret_union_box_real(id, src) (woort_set_union_box_real(WOORT_RETURN_SLOT, id, src), woort_ret())
/** @brief Return a union with boxed bool payload. */
#define woort_ret_union_box_bool(id, src) (woort_set_union_box_bool(WOORT_RETURN_SLOT, id, src), woort_ret())
/** @brief Return a union with GC handle payload. */
#define woort_ret_union_gchandle(id, addr, hold, close, dylib, ...) \
    (woort_set_union_gchandle(WOORT_RETURN_SLOT, id, addr, hold, close, dylib,##__VA_ARGS__), woort_ret())
/** @brief Return a union with GC struct payload. */
#define woort_ret_union_gcstruct(id, addr, mark, close, dylib, ...) \
    (woort_set_union_gcstruct(WOORT_RETURN_SLOT, id, addr, mark, close, dylib,##__VA_ARGS__), woort_ret())

/** @} */ /* end Return Union Macros */

/**
 * @name Return Option Macros
 * @brief Set return slot (WOORT_RETURN_SLOT) to Option<T> (value=0, none=1) and return woort_ret().
 * @{
 */

 /** @brief Return option::none. */
#define woort_ret_option_none() (woort_set_option_none(WOORT_RETURN_SLOT), woort_ret())
/** @brief Return option::value(stack_value). */
#define woort_ret_option_value(src) (woort_set_option_value(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return option::value(nil). */
#define woort_ret_option_nil() (woort_set_option_nil(WOORT_RETURN_SLOT), woort_ret())
/** @brief Return option::value(void). */
#define woort_ret_option_void() (woort_set_option_void(WOORT_RETURN_SLOT), woort_ret())
/** @brief Return option::value(int). */
#define woort_ret_option_int(src) (woort_set_option_int(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return option::value(pointer). */
#define woort_ret_option_pointer(src) (woort_set_option_int(WOORT_RETURN_SLOT, (woort_Int)(intptr_t)(src)), woort_ret())
/** @brief Return option::value(real). */
#define woort_ret_option_real(src) (woort_set_option_real(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return option::value(float). */
#define woort_ret_option_float(src) (woort_set_option_float(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return option::value(bool). */
#define woort_ret_option_bool(src) (woort_set_option_bool(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return option::value(string). */
#define woort_ret_option_string(src) (woort_set_option_string(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return option::value(string) built with format. */
#define woort_ret_option_string_fmt(fmt, ...) (woort_set_option_string_fmt(WOORT_RETURN_SLOT, fmt,##__VA_ARGS__), woort_ret())
/** @brief Return option::value(buffer). */
#define woort_ret_option_buffer(src, len) (woort_set_option_buffer(WOORT_RETURN_SLOT, src, len), woort_ret())
/** @brief Return option::value(box_int). */
#define woort_ret_option_box_int(src) (woort_set_option_box_int(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return option::value(box_pointer). */
#define woort_ret_option_box_pointer(src) (woort_set_option_box_int(WOORT_RETURN_SLOT, (woort_Int)(intptr_t)(src)), woort_ret())
/** @brief Return option::value(box_real). */
#define woort_ret_option_box_real(src) (woort_set_option_box_real(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return option::value(box_bool). */
#define woort_ret_option_box_bool(src) (woort_set_option_box_bool(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return option::value(gchandle). */
#define woort_ret_option_gchandle(addr, hold, close, dylib, ...) \
    (woort_set_option_gchandle(WOORT_RETURN_SLOT, addr, hold, close, dylib,##__VA_ARGS__), woort_ret())
/** @brief Return option::value(gcstruct). */
#define woort_ret_option_gcstruct(addr, mark, close, dylib, ...) \
    (woort_set_option_gcstruct(WOORT_RETURN_SLOT, addr, mark, close, dylib,##__VA_ARGS__), woort_ret())

/** @} */ /* end Return Option Macros */

/**
 * @name Return Result::Ok Macros
 * @brief Set return slot (WOORT_RETURN_SLOT) to Result<T,E>::Ok and return woort_ret().
 *        Aliases for the corresponding woort_ret_option_* macros.
 * @{
 */

 /** @brief Return Result::Ok(stack_value). */
#define woort_ret_result_ok_value(src) (woort_set_result_ok_value(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Ok(nil). */
#define woort_ret_result_ok_nil() (woort_set_result_ok_nil(WOORT_RETURN_SLOT), woort_ret())
/** @brief Return Result::Ok(void). */
#define woort_ret_result_ok_void() (woort_set_result_ok_void(WOORT_RETURN_SLOT), woort_ret())
/** @brief Return Result::Ok(int). */
#define woort_ret_result_ok_int(src) (woort_set_result_ok_int(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Ok(pointer). */
#define woort_ret_result_ok_pointer(src) (woort_set_result_ok_int(WOORT_RETURN_SLOT, (woort_Int)(intptr_t)(src)), woort_ret())
/** @brief Return Result::Ok(real). */
#define woort_ret_result_ok_real(src) (woort_set_result_ok_real(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Ok(float). */
#define woort_ret_result_ok_float(src) (woort_set_result_ok_float(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Ok(bool). */
#define woort_ret_result_ok_bool(src) (woort_set_result_ok_bool(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Ok(string). */
#define woort_ret_result_ok_string(src) (woort_set_result_ok_string(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Ok(string) built with format. */
#define woort_ret_result_ok_string_fmt(fmt, ...) (woort_set_result_ok_string_fmt(WOORT_RETURN_SLOT, fmt,##__VA_ARGS__), woort_ret())
/** @brief Return Result::Ok(buffer). */
#define woort_ret_result_ok_buffer(src, len) (woort_set_result_ok_buffer(WOORT_RETURN_SLOT, src, len), woort_ret())
/** @brief Return Result::Ok(box_int). */
#define woort_ret_result_ok_box_int(src) (woort_set_result_ok_box_int(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Ok(box_pointer). */
#define woort_ret_result_ok_box_pointer(src) (woort_set_result_ok_box_int(WOORT_RETURN_SLOT, (woort_Int)(intptr_t)(src)), woort_ret())
/** @brief Return Result::Ok(box_real). */
#define woort_ret_result_ok_box_real(src) (woort_set_result_ok_box_real(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Ok(box_bool). */
#define woort_ret_result_ok_box_bool(src) (woort_set_result_ok_box_bool(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Ok(gchandle). */
#define woort_ret_result_ok_gchandle(addr, hold, close, dylib, ...) \
    (woort_set_result_ok_gchandle(WOORT_RETURN_SLOT, addr, hold, close, dylib,##__VA_ARGS__), woort_ret())
/** @brief Return Result::Ok(gcstruct). */
#define woort_ret_result_ok_gcstruct(addr, mark, close, dylib, ...) \
    (woort_set_result_ok_gcstruct(WOORT_RETURN_SLOT, addr, mark, close, dylib,##__VA_ARGS__), woort_ret())

/** @} */ /* end Return Result::Ok Macros */

/**
 * @name Return Result::Err Macros
 * @brief Set return slot (WOORT_RETURN_SLOT) to Result<T,E>::Err and return woort_ret().
 * @{
 */

 /** @brief Return Result::Err(stack_value). */
#define woort_ret_result_err_value(src) (woort_set_result_err_value(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Err(nil). */
#define woort_ret_result_err_nil() (woort_set_result_err_nil(WOORT_RETURN_SLOT), woort_ret())
/** @brief Return Result::Err(void). */
#define woort_ret_result_err_void() (woort_set_result_err_void(WOORT_RETURN_SLOT), woort_ret())
/** @brief Return Result::Err(int). */
#define woort_ret_result_err_int(src) (woort_set_result_err_int(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Err(pointer). */
#define woort_ret_result_err_pointer(src) (woort_set_result_err_int(WOORT_RETURN_SLOT, (woort_Int)(intptr_t)(src)), woort_ret())
/** @brief Return Result::Err(real). */
#define woort_ret_result_err_real(src) (woort_set_result_err_real(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Err(float). */
#define woort_ret_result_err_float(src) (woort_set_result_err_float(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Err(bool). */
#define woort_ret_result_err_bool(src) (woort_set_result_err_bool(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Err(string). */
#define woort_ret_result_err_string(src) (woort_set_result_err_string(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Err(string) built with format. */
#define woort_ret_result_err_string_fmt(fmt, ...) (woort_set_result_err_string_fmt(WOORT_RETURN_SLOT, fmt,##__VA_ARGS__), woort_ret())
/** @brief Return Result::Err(buffer). */
#define woort_ret_result_err_buffer(src, len) (woort_set_result_err_buffer(WOORT_RETURN_SLOT, src, len), woort_ret())
/** @brief Return Result::Err(box_int). */
#define woort_ret_result_err_box_int(src) (woort_set_result_err_box_int(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Err(box_pointer). */
#define woort_ret_result_err_box_pointer(src) (woort_set_result_err_box_int(WOORT_RETURN_SLOT, (woort_Int)(intptr_t)(src)), woort_ret())
/** @brief Return Result::Err(box_real). */
#define woort_ret_result_err_box_real(src) (woort_set_result_err_box_real(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Err(box_bool). */
#define woort_ret_result_err_box_bool(src) (woort_set_result_err_box_bool(WOORT_RETURN_SLOT, src), woort_ret())
/** @brief Return Result::Err(gchandle). */
#define woort_ret_result_err_gchandle(addr, hold, close, dylib, ...) \
    (woort_set_result_err_gchandle(WOORT_RETURN_SLOT, addr, hold, close, dylib,##__VA_ARGS__), woort_ret())
/** @brief Return Result::Err(gcstruct). */
#define woort_ret_result_err_gcstruct(addr, mark, close, dylib, ...) \
    (woort_set_result_err_gcstruct(WOORT_RETURN_SLOT, addr, mark, close, dylib,##__VA_ARGS__), woort_ret())

/** @} */ /* end Return Result::Err Macros */

/**
 * @brief Trigger a panic and enter the panic callback handling flow. Users can 
 *      register a custom panic callback function via `woort_set_panic_callback`.
 *
 * @param fmt  Printf-style format string for the panic message.
 * @param ...  Arguments for the format string.
 * @return WOORT_VM_CALL_STATUS_RESYNC; when the panic aborts the VM, the
 *         panic message is placed in the return slot.
 *
 * @note Regardless of the user's choice, WooRT makes no guarantees about any 
 *      program behavior after a panic occurs.
 *      The program may crash even after the user makes a selection.
 */
WOORT_NODISCARD WOORT_LIB_API woort_api woort_ret_panic(const char* fmt, ...);

/**
 * @brief Request to pause VM execution, preserving the state after the current
 *      Native-function call completes. Expects to be resumed later via woort_resume, 
 *      continuing from the preserved state.
 *
 * @return WOORT_VM_CALL_STATUS_RESYNC (arms a YIELD request on the current VM).
 */
WOORT_NODISCARD WOORT_LIB_API woort_api woort_ret_yield(void);

/**
 * @name Stack Value Readers
 * @brief Read a typed value from a VM stack slot.
 *
 * @param src  Source stack slot index.
 * @return     The value read from the slot (type varies per function).
 * @{
 */

/**
 * @brief Read a raw integer from a stack slot.
 * @param src  Source stack slot index.
 * @return The raw integer stored in the slot.
 */
WOORT_NODISCARD WOORT_LIB_API woort_Int woort_int(woort_StackValue src);
/** @brief Read a raw pointer from a stack slot (integer cast to void*). */
#define woort_pointer(src) ((void*)woort_int(src))
/**
 * @brief Read a raw real (double) from a stack slot.
 * @param src  Source stack slot index.
 * @return The raw real value stored in the slot.
 */
WOORT_NODISCARD WOORT_LIB_API woort_Real woort_real(woort_StackValue src);
/**
 * @brief Read a single-precision float from a stack slot.
 * @param src  Source stack slot index.
 * @return The real stored in the slot, narrowed to float.
 */
WOORT_NODISCARD WOORT_LIB_API float woort_float(woort_StackValue src);
/**
 * @brief Read a boolean from a stack slot.
 * @param src  Source stack slot index.
 * @return true if the slot holds a non-zero integer, false otherwise.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_bool(woort_StackValue src);
/**
 * @brief Read a string pointer from a stack slot.
 * @param src  Source stack slot index.
 * @return Pointer to the string's null-terminated UTF-8 content.
 */
WOORT_NODISCARD WOORT_LIB_API woort_U8CString woort_string(woort_StackValue src);
/**
 * @brief Read a buffer pointer and its length from a stack slot.
 * @param src      Source stack slot index.
 * @param out_len  Receives the buffer length in bytes. Must not be NULL.
 * @return Pointer to the buffer data.
 */
WOORT_NODISCARD WOORT_LIB_API const void* woort_buffer(
    woort_StackValue src, size_t* out_len);
/**
 * @brief Read a raw GC pointer from a stack slot.
 * @param src  Source stack slot index.
 * @return The user pointer held by the GC handle. Panics if the handle
 *         has already been closed.
 */
WOORT_NODISCARD WOORT_LIB_API void* woort_gcpointer(woort_StackValue src);
/**
 * @brief Unbox and read an integer from a boxed stack slot.
 * @param src  Source stack slot index.
 * @return The unboxed integer value. Panics if the slot does not hold a
 *         boxed int.
 */
WOORT_NODISCARD WOORT_LIB_API woort_Int woort_unbox_int(woort_StackValue src);
/**
 * @brief Unbox and read a real from a boxed stack slot.
 * @param src  Source stack slot index.
 * @return The unboxed real value. Panics if the slot does not hold a
 *         boxed real.
 */
WOORT_NODISCARD WOORT_LIB_API woort_Real woort_unbox_real(woort_StackValue src);
/** @brief Unbox and read a float from a boxed stack slot. */
#define woort_unbox_float(SRC) ((float)woort_unbox_real(SRC))
/** @brief Unbox and read a pointer from a boxed stack slot. */
#define woort_unbox_pointer(SRC) ((void*)woort_unbox_int(SRC))
/**
 * @brief Unbox and read a boolean from a boxed stack slot.
 * @param src  Source stack slot index.
 * @return The unboxed boolean value. Panics if the slot does not hold a
 *         boxed bool.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_unbox_bool(woort_StackValue src);
/**
 * @brief Query the type tag of a boxed dynamic value.
 * @param src  Source stack slot index.
 * @return The WOORT_BOX_VALUE_TYPE_* tag of the boxed value.
 */
WOORT_NODISCARD WOORT_LIB_API woort_BoxValueType woort_unbox_type(
    woort_StackValue src);
/**
 * @brief Unbox a dynamic value, writing the inner value to dst.
 * @param dst  Destination stack slot for the unboxed value.
 * @param src  Source stack slot holding the boxed value.
 * @return The type tag of the unboxed value.
 */
WOORT_NODISCARD WOORT_LIB_API woort_BoxValueType woort_unbox(
    woort_StackValue dst,
    woort_StackValue src);

/** @} */ /* end Stack Value Readers */

/**
 * @brief Get the union variant from a stack slot and copy the payload.
 * @param dst  Destination stack slot for the payload value.
 * @param src  Source stack slot holding the union.
 * @return The union discriminant (variant id).
 */
WOORT_NODISCARD WOORT_LIB_API woort_Int woort_union_get(
    woort_StackValue dst, woort_StackValue src);

/**
 * @name Option / Result Access Macros
 * @brief Check if an Option or Result is the "success" variant (id=0).
 * @{
 */

 /** @brief Check if Option is value. Returns true if the union id == 0 (value), copies payload to dst. */
#define woort_option_get(dst, src) \
    (0 == woort_union_get(dst, src))
/** @brief Check if Result is Ok. Returns true if the union id == 0 (Ok), copies payload to dst. */
#define woort_result_get(dst, src) \
    (0 == woort_union_get(dst, src))

/** @} */

/* ========== Vector ========== */

/** @name Vector Capacity */
/**@{*/

/**
 * @brief Get the number of elements in a vector.
 * @param src  Stack slot holding the vector.
 * @return Number of elements.
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_vec_len(
    woort_StackValue src);

/**
 * @brief Resize a vector to the given number of elements.
 * @param src       Stack slot holding the vector.
 * @param new_size  Desired number of elements.
 */
WOORT_LIB_API void woort_vec_resize(
    woort_StackValue src, size_t new_size);

/**
 * @brief Resize a vector to the given number of elements, filling new slots
 *        with an explicit initial value.
 * @param src       Stack slot holding the vector.
 * @param new_size  Desired number of elements.
 * @param init_val  Stack slot holding the value to use for new elements.
 */
WOORT_LIB_API void woort_vec_resize_with(
    woort_StackValue src, size_t new_size, woort_StackValue init_val);

/**
 * @brief Shrink a vector to the given number of elements.
 * @param src       Stack slot holding the vector.
 * @param new_size  Desired number of elements (must be <= current size).
 * @return true on success, false if new_size exceeds current size.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_vec_shrink(
    woort_StackValue src, size_t new_size);


/**@}*/

/** @name Vector Element Access */
/**@{*/

/**
 * @brief Read an element from a vector (boxed).
 * @param dst_boxed  Destination stack slot for the boxed element.
 * @param src        Stack slot holding the vector.
 * @param index      Zero-based element index.
 * @return true if the index was in range, false if out of range.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_vec_get(
    woort_StackValue dst_boxed,
    woort_StackValue src,
    size_t index);

/**@}*/

/** @name Vector Modifiers */
/**@{*/

/**
 * @brief Write an element to a vector position.
 * @param src        Stack slot holding the vector.
 * @param index      Zero-based element index.
 * @param boxed_elem Stack slot holding the boxed element to write.
 * @return true if the index was in range, false if out of range.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_vec_set(
    woort_StackValue src,
    size_t index,
    woort_StackValue boxed_elem);

/**
 * @brief Append an element to the end of a vector.
 * @param src        Stack slot holding the vector.
 * @param boxed_elem Stack slot holding the boxed element to append.
 */
WOORT_LIB_API void woort_vec_push(
    woort_StackValue src,
    woort_StackValue boxed_elem);

/**
 * @brief Remove the last element from a vector.
 * @param src  Stack slot holding the vector.
 * @return true on success, false if the vector is empty.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_vec_pop(woort_StackValue src);

/**
 * @brief Insert an element at the given index, shifting subsequent elements.
 * @param src        Stack slot holding the vector.
 * @param index      Zero-based insertion position.
 * @param boxed_elem Stack slot holding the boxed element to insert.
 * @return true on success, false if index is out of range.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_vec_insert(
    woort_StackValue src,
    size_t index,
    woort_StackValue boxed_elem);

/**
 * @brief Remove the element at the given index, shifting subsequent elements.
 * @param src    Stack slot holding the vector.
 * @param index  Zero-based position of the element to remove.
 * @return true on success, false if index is out of range.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_vec_erase(
    woort_StackValue src,
    size_t index);

/**
 * @brief Remove all elements from a vector.
 * @param src  Stack slot holding the vector.
 */
WOORT_LIB_API void woort_vec_clear(woort_StackValue src);

/**
 * @brief Copy all elements from src vector into dst vector.
 *
 * dst is cleared first, then all elements from src are copied.
 * @param dst  Stack slot holding the destination vector.
 * @param src  Stack slot holding the source vector.
 */
WOORT_LIB_API void woort_vec_copy(
    woort_StackValue dst,
    woort_StackValue src);

/**
 * @brief Swap the contents of two vectors.
 * @param a  Stack slot holding the first vector.
 * @param b  Stack slot holding the second vector.
 */
WOORT_LIB_API void woort_vec_swap(
    woort_StackValue a,
    woort_StackValue b);

/**@}*/

/* ========== Mapping ========== */

/** @name Mapping Capacity */
/**@{*/

/**
 * @brief Get the number of key-value pairs in a map.
 * @param src  Stack slot holding the map.
 * @return Number of entries.
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_map_len(woort_StackValue src);

/**
 * @brief Reserve capacity for at least the given number of entries.
 * @param src      Stack slot holding the map.
 * @param reserve  Minimum number of entries to reserve space for.
 */
WOORT_LIB_API void woort_map_reserve(
    woort_StackValue src,
    size_t reserve);

/**@}*/

/** @name Mapping Lookup */
/**@{*/

/**
 * @brief Lookup key in map. If found, write boxed value to dst and return true.
 * If not found, return false (dst is unmodified).
 * @param dst         Destination stack slot for the boxed value.
 * @param src         Stack slot holding the map.
 * @param key_boxed   Stack slot holding the boxed key.
 * @return true if the key was found.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_get(
    woort_StackValue dst,
    woort_StackValue src,
    woort_StackValue key_boxed);

/**
 * @brief Lookup by int key. If found, write boxed value to dst and return true.
 * @param dst   Destination stack slot.
 * @param src   Stack slot holding the map.
 * @param key   Integer key to look up.
 * @return true if the key was found.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_get_by_int(
    woort_StackValue dst,
    woort_StackValue src,
    woort_Int key);

/**
 * @brief Lookup by real key. If found, write boxed value to dst and return true.
 * @param dst   Destination stack slot.
 * @param src   Stack slot holding the map.
 * @param key   Real key to look up.
 * @return true if the key was found.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_get_by_real(
    woort_StackValue dst,
    woort_StackValue src,
    woort_Real key);

/**
 * @brief Lookup by bool key. If found, write boxed value to dst and return true.
 * @param dst   Destination stack slot.
 * @param src   Stack slot holding the map.
 * @param key   Boolean key to look up.
 * @return true if the key was found.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_get_by_bool(
    woort_StackValue dst,
    woort_StackValue src,
    bool key);

/**
 * @brief Lookup by string key. If found, write boxed value to dst and return true.
 * @param dst   Destination stack slot.
 * @param src   Stack slot holding the map.
 * @param key   String key to look up.
 * @return true if the key was found.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_get_by_string(
    woort_StackValue dst,
    woort_StackValue src,
    woort_U8CString key);

/**@}*/

/** @name Mapping Insert / Update */
/**@{*/

/**
 * @brief Insert or update: map[key] = val.
 * @param src        Stack slot holding the map.
 * @param key_boxed  Stack slot holding the boxed key.
 * @param val_boxed  Stack slot holding the boxed value.
 * @return true if the key was newly inserted, false if an existing key was updated.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_set(
    woort_StackValue src,
    woort_StackValue key_boxed,
    woort_StackValue val_boxed);

/**
 * @brief Insert/update with int key. Returns true if newly inserted.
 * @param src        Stack slot holding the map.
 * @param key        Integer key to look up.
 * @param val_boxed  Stack slot holding the boxed value.
 * @return true if the key was newly inserted, false if an existing key was updated.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_set_by_int(
    woort_StackValue src,
    woort_Int key,
    woort_StackValue val_boxed);

/** @brief Insert/update with pointer key. Returns true if newly inserted. */
#define woort_map_set_by_pointer(src, ptr, val_boxed) \
    woort_map_set_by_int((src), (woort_Int)(intptr_t)(ptr), (val_boxed))

/**
 * @brief Insert/update with real key. Returns true if newly inserted.
 * @param src        Stack slot holding the map.
 * @param key        Real key to look up.
 * @param val_boxed  Stack slot holding the boxed value.
 * @return true if the key was newly inserted, false if an existing key was updated.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_set_by_real(
    woort_StackValue src,
    woort_Real key,
    woort_StackValue val_boxed);

/**
 * @brief Insert/update with bool key. Returns true if newly inserted.
 * @param src        Stack slot holding the map.
 * @param key        Boolean key to look up.
 * @param val_boxed  Stack slot holding the boxed value.
 * @return true if the key was newly inserted, false if an existing key was updated.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_set_by_bool(
    woort_StackValue src,
    bool key,
    woort_StackValue val_boxed);

/**
 * @brief Insert/update with string key. Returns true if newly inserted.
 * @param src        Stack slot holding the map.
 * @param key        String key to look up.
 * @param val_boxed  Stack slot holding the boxed value.
 * @return true if the key was newly inserted, false if an existing key was updated.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_set_by_string(
    woort_StackValue src,
    woort_U8CString key,
    woort_StackValue val_boxed);

/**
 * @brief Insert only if absent: if the key already exists, do nothing and
 * return false (the existing value is left unmodified).
 * @param src        Stack slot holding the map.
 * @param key_boxed  Stack slot holding the boxed key.
 * @param val_boxed  Stack slot holding the boxed value.
 * @return true if the key was newly inserted, false if the key already existed.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_insert(
    woort_StackValue src,
    woort_StackValue key_boxed,
    woort_StackValue val_boxed);

/**
 * @brief Insert-only with int key. Returns true if newly inserted,
 *  false if the key already existed (map unmodified).
 * @param src        Stack slot holding the map.
 * @param key        Integer key to look up.
 * @param val_boxed  Stack slot holding the boxed value.
 * @return true if the key was newly inserted, false if the key already existed.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_insert_by_int(
    woort_StackValue src,
    woort_Int key,
    woort_StackValue val_boxed);

/** @brief Insert-only with pointer key. Returns true if newly inserted,
 *  false if the key already existed (map unmodified). */
#define woort_map_insert_by_pointer(src, ptr, val_boxed) \
    woort_map_insert_by_int((src), (woort_Int)(intptr_t)(ptr), (val_boxed))

/**
 * @brief Insert-only with real key. Returns true if newly inserted,
 *  false if the key already existed (map unmodified).
 * @param src        Stack slot holding the map.
 * @param key        Real key to look up.
 * @param val_boxed  Stack slot holding the boxed value.
 * @return true if the key was newly inserted, false if the key already existed.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_insert_by_real(
    woort_StackValue src,
    woort_Real key,
    woort_StackValue val_boxed);

/**
 * @brief Insert-only with bool key. Returns true if newly inserted,
 *  false if the key already existed (map unmodified).
 * @param src        Stack slot holding the map.
 * @param key        Boolean key to look up.
 * @param val_boxed  Stack slot holding the boxed value.
 * @return true if the key was newly inserted, false if the key already existed.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_insert_by_bool(
    woort_StackValue src,
    bool key,
    woort_StackValue val_boxed);

/**
 * @brief Insert-only with string key. Returns true if newly inserted,
 *  false if the key already existed (map unmodified).
 * @param src        Stack slot holding the map.
 * @param key        String key to look up.
 * @param val_boxed  Stack slot holding the boxed value.
 * @return true if the key was newly inserted, false if the key already existed.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_insert_by_string(
    woort_StackValue src,
    woort_U8CString key,
    woort_StackValue val_boxed);

/**@}*/

/** @name Mapping Erase */
/**@{*/

/**
 * @brief Erase a key-value pair from the map.
 * @param src        Stack slot holding the map.
 * @param key_boxed  Stack slot holding the boxed key.
 * @return true if the key existed and was removed.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_erase(
    woort_StackValue src,
    woort_StackValue key_boxed);

/**
 * @brief Erase by int key. Returns true if found and removed.
 * @param src  Stack slot holding the map.
 * @param key  Integer key to look up.
 * @return true if the key existed and was removed.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_erase_by_int(
    woort_StackValue src,
    woort_Int key);

/**
 * @brief Erase by real key. Returns true if found and removed.
 * @param src  Stack slot holding the map.
 * @param key  Real key to look up.
 * @return true if the key existed and was removed.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_erase_by_real(
    woort_StackValue src,
    woort_Real key);

/**
 * @brief Erase by bool key. Returns true if found and removed.
 * @param src  Stack slot holding the map.
 * @param key  Boolean key to look up.
 * @return true if the key existed and was removed.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_erase_by_bool(
    woort_StackValue src,
    bool key);

/**
 * @brief Erase by string key. Returns true if found and removed.
 * @param src  Stack slot holding the map.
 * @param key  String key to look up.
 * @return true if the key existed and was removed.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_erase_by_string(
    woort_StackValue src,
    woort_U8CString key);

/**
 * @brief Clear all key-value pairs from the map.
 * @param src  Stack slot holding the map.
 */
WOORT_LIB_API void woort_map_clear(woort_StackValue src);

/**
 * @brief Copy all key-value pairs from src map into dst map.
 *
 * dst is cleared first, then all entries from src are copied.
 * @param dst  Stack slot holding the destination map.
 * @param src  Stack slot holding the source map.
 */
WOORT_LIB_API void woort_map_copy(
    woort_StackValue dst,
    woort_StackValue src);

/**
 * @brief Swap the contents of two maps.
 * @param a  Stack slot holding the first map.
 * @param b  Stack slot holding the second map.
 */
WOORT_LIB_API void woort_map_swap(
    woort_StackValue a,
    woort_StackValue b);

/**@}*/

/** @name Mapping Contains */
/**@{*/

/**
 * @brief Check if a boxed key exists in the map.
 * @param src        Stack slot holding the map.
 * @param key_boxed  Stack slot holding the boxed key.
 * @return true if the key exists in the map.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_contains(
    woort_StackValue src,
    woort_StackValue key_boxed);

/**
 * @brief Check if an int key exists in the map.
 * @param src  Stack slot holding the map.
 * @param key  Integer key to look up.
 * @return true if the key exists in the map.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_contains_int(
    woort_StackValue src,
    woort_Int key);

/**
 * @brief Check if a real key exists in the map.
 * @param src  Stack slot holding the map.
 * @param key  Real key to look up.
 * @return true if the key exists in the map.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_contains_real(
    woort_StackValue src,
    woort_Real key);

/**
 * @brief Check if a bool key exists in the map.
 * @param src  Stack slot holding the map.
 * @param key  Boolean key to look up.
 * @return true if the key exists in the map.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_contains_bool(
    woort_StackValue src,
    bool key);

/**
 * @brief Check if a string key exists in the map.
 * @param src  Stack slot holding the map.
 * @param key  String key to look up.
 * @return true if the key exists in the map.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_contains_string(
    woort_StackValue src,
    woort_U8CString key);

/**@}*/

/** @name Mapping Iteration */
/**@{*/

/**
 * @brief Retrieve the key-value pair at the given iterator index.
 *
 * Returns false if the index is out of range.
 * On success, writes key to out_key_boxed and value to out_val_boxed.
 *
 * @param src            Stack slot holding the map.
 * @param index          Zero-based iterator index.
 * @param out_key_boxed  Destination for the boxed key, or WOORT_IGNORE to discard.
 * @param out_val_boxed  Destination for the boxed value, or WOORT_IGNORE to discard.
 * @return true if a valid entry was found at the given index.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_map_iter(
    woort_StackValue src,
    size_t index,
    woort_StackValue out_key_boxed,
    woort_StackValue out_val_boxed);

/**@}*/

/* ========== Serialize ========== */

/**
 * @brief Flags for controlling serialization behavior.
 *
 * Combine flags with bitwise OR. Default (0) produces compact output and
 * represents recursive structures as placeholder literals.
 */
typedef enum woort_SerializeFlag
{
    /** No flags: compact output, recursive structures output {...} / [...]. */
    WOORT_SERIALIZE_FLAG_NONE = 0,

    /** Pretty-print: produce indented output with newlines. */
    WOORT_SERIALIZE_FLAG_PRETTY = 1 << 0,

    /** Fail with error instead of outputting placeholder literals for non-deserializeable types. */
    WOORT_SERIALIZE_FLAG_STRICT = 1 << 1,

    /** Emit "null" instead of "nil" for NIL values. */
    WOORT_SERIALIZE_FLAG_USE_NULL = 1 << 2,

} woort_SerializeFlag;

/** @name Serialize */
/**@{*/

/**
 * @brief Serialize a boxed dynamic value to its Woolang literal string.
 *
 * The returned string is heap-allocated and must be freed by the caller with woort_free().
 *
 * @param src    Source stack slot holding the boxed value.
 * @param flags  Bitmask of woort_SerializeFlag values.
 * @return NUL-terminated string on success, NULL on failure.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ char* woort_serialize_dynbox(
    woort_StackValue src, uint32_t flags);

/**
 * @brief Serialize a map to its Woolang literal string.
 *
 * The returned string is heap-allocated and must be freed by the caller with woort_free().
 *
 * @param src    Source stack slot holding the map.
 * @param flags  Bitmask of woort_SerializeFlag values.
 * @return NUL-terminated string on success, NULL on failure.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ char* woort_serialize_map(
    woort_StackValue src, uint32_t flags);

/**
 * @brief Serialize a vec to its Woolang literal string.
 *
 * The returned string is heap-allocated and must be freed by the caller with woort_free().
 *
 * @param src    Source stack slot holding the vec.
 * @param flags  Bitmask of woort_SerializeFlag values.
 * @return NUL-terminated string on success, NULL on failure.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ char* woort_serialize_vec(
    woort_StackValue src, uint32_t flags);

/**@}*/

/** @name Deserialize */
/**@{*/

/**
 * @brief Parse a Woolang literal string into a boxed dynamic value.
 *
 * Supports nil/null, true/false, integers, reals, strings, arrays, and maps.
 *
 * @param dst  Destination stack slot for the boxed value.
 * @param str  NUL-terminated Woolang literal string.
 * @return true on success, false on parse error or OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_deserialize_dynbox(
    woort_StackValue dst, const char* str);

/**
 * @brief Parse a Woolang literal string into a map.
 *
 * The input must be a valid map literal `{...}`.
 *
 * @param dst  Destination stack slot for the map.
 * @param str  NUL-terminated Woolang literal string.
 * @return true on success, false on parse error, wrong type, or OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_deserialize_map(
    woort_StackValue dst, const char* str);

/**
 * @brief Parse a Woolang literal string into a vec.
 *
 * The input must be a valid array literal `[...]`.
 *
 * @param dst  Destination stack slot for the vec.
 * @param str  NUL-terminated Woolang literal string.
 * @return true on success, false on parse error, wrong type, or OOM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_deserialize_vec(
    woort_StackValue dst, const char* str);

/**@}*/

/* ========== Struct ========== */

/** @name Struct Capacity */
/**@{*/

/**
 * @brief Get the number of fields in a struct.
 * @param src  Stack slot holding the struct.
 * @return Number of fields.
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_struct_len(
    woort_StackValue src);

/**@}*/

/** @name Struct Field Access */
/**@{*/

/**
 * @brief Read a field from a struct.
 * @param dst    Destination stack slot.
 * @param src    Stack slot holding the struct.
 * @param index  Zero-based field index.
 */
WOORT_LIB_API void woort_struct_get(
    woort_StackValue dst,
    woort_StackValue src,
    size_t index);

/**
 * @brief Write a field in a struct.
 * @param src    Stack slot holding the struct.
 * @param index  Zero-based field index.
 * @param val    Stack slot holding the value to write.
 */
WOORT_LIB_API void woort_struct_set(
    woort_StackValue src,
    size_t index,
    woort_StackValue val);

/**
 * @brief Read an int field from a struct.
 * @param src    Stack slot holding the struct.
 * @param index  Zero-based field index.
 * @return The int value.
 */
WOORT_NODISCARD WOORT_LIB_API woort_Int woort_struct_get_int(
    woort_StackValue src,
    size_t index);

/**
 * @brief Read a real field from a struct.
 * @param src    Stack slot holding the struct.
 * @param index  Zero-based field index.
 * @return The real value.
 */
WOORT_NODISCARD WOORT_LIB_API woort_Real woort_struct_get_real(
    woort_StackValue src,
    size_t index);

/**
 * @brief Read a string field from a struct.
 * @param src    Stack slot holding the struct.
 * @param index  Zero-based field index.
 * @return The string value.
 */
WOORT_NODISCARD WOORT_LIB_API woort_U8CString woort_struct_get_string(
    woort_StackValue src,
    size_t index);

/**
 * @brief Read a bool field from a struct.
 * @param src    Stack slot holding the struct.
 * @param index  Zero-based field index.
 * @return The bool value.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_struct_get_bool(
    woort_StackValue src,
    size_t index);

/**
 * @brief Write an int field in a struct.
 * @param src    Stack slot holding the struct.
 * @param index  Zero-based field index.
 * @param val    The int value to write.
 */
WOORT_LIB_API void woort_struct_set_int(
    woort_StackValue src,
    size_t index,
    woort_Int val);

/**
 * @brief Write a real field in a struct.
 * @param src    Stack slot holding the struct.
 * @param index  Zero-based field index.
 * @param val    The real value to write.
 */
WOORT_LIB_API void woort_struct_set_real(
    woort_StackValue src,
    size_t index,
    woort_Real val);

/**
 * @brief Write a string field in a struct.
 * @param src    Stack slot holding the struct.
 * @param index  Zero-based field index.
 * @param val    The string value to write.
 */
WOORT_LIB_API void woort_struct_set_string(
    woort_StackValue src,
    size_t index,
    woort_U8CString val);

/**
 * @brief Write a bool field in a struct.
 * @param src    Stack slot holding the struct.
 * @param index  Zero-based field index.
 * @param val    The bool value to write.
 */
WOORT_LIB_API void woort_struct_set_bool(
    woort_StackValue src,
    size_t index,
    bool val);

#define woort_struct_get_float(src, index) \
    ((float)woort_struct_get_real((src), (index)))

#define woort_struct_set_float(src, index, val) \
    woort_struct_set_real((src), (index), (woort_Real)(val))

#define woort_struct_get_pointer(src, index) \
    ((void*)woort_struct_get_int((src), (index)))

#define woort_struct_set_pointer(src, index, val) \
    woort_struct_set_int((src), (index), (woort_Int)(val))

/**@}*/

/* ================================================================
 * Path utilities
 * ================================================================ */

/**
 * @brief Get the directory containing the executable.
 *
 * The result is cached after the first call. Fills @p buf following the
 * bounded-fill contract (shared by every string-buffer API in this header):
 *  - Returns the path length EXCLUDING the NUL terminator.
 *  - If @p buf is NULL, nothing is written; @p bufsz must be 0 and only
 *    the required length is returned.
 *  - Otherwise at most @p bufsz bytes of the result are written. The NUL
 *    terminator is appended iff @p bufsz is greater than the returned
 *    length, so truncated output is NOT NUL-terminated.
 *  - The output is complete and NUL-terminated iff the returned value is
 *    less than @p bufsz.
 *  - Returns 0 on failure (unsupported platform or OS error).
 *
 * Typical usage:
 * @code
 *   size_t need = woort_exe_path(NULL, 0) + 1;   // +1 for NUL
 *   char* path = (char*)malloc(need);
 *   woort_exe_path(path, need);
 *   ...
 *   free(path);
 * @endcode
 *
 * @param buf   Destination buffer. May be NULL (with @p bufsz 0) to query
 *              the required length.
 * @param bufsz Capacity of @p buf in bytes.
 * @return The path length excluding the NUL terminator; 0 on failure.
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_exe_path(/* OPTIONAL */ char* buf, size_t bufsz);

/**
 * @brief Set the directory containing the executable.
 *
 * Overrides the auto-detected value used by @ref woort_exe_path. @p path must
 * be a directory (not an executable file path) and must not be NULL.
 *
 * @param path  The directory containing the executable. Must not be NULL.
 * @return true on success, false on failure (e.g. out of memory).
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_set_exe_path(const char* path);

/**
 * @brief Get the current working directory.
 *
 * Fills @p buf following the bounded-fill contract (shared by every
 * string-buffer API in this header):
 *  - Returns the path length EXCLUDING the NUL terminator.
 *  - If @p buf is NULL, nothing is written; @p bufsz must be 0 and only
 *    the required length is returned.
 *  - Otherwise at most @p bufsz bytes of the result are written. The NUL
 *    terminator is appended iff @p bufsz is greater than the returned
 *    length, so truncated output is NOT NUL-terminated.
 *  - The output is complete and NUL-terminated iff the returned value is
 *    less than @p bufsz.
 *  - Returns 0 on failure (unsupported platform or OS error).
 *
 * Typical usage:
 * @code
 *   size_t need = woort_work_path(NULL, 0) + 1;   // +1 for NUL
 *   char* path = (char*)malloc(need);
 *   woort_work_path(path, need);
 *   ...
 *   free(path);
 * @endcode
 *
 * @param buf   Destination buffer. May be NULL (with @p bufsz 0) to query
 *              the required length.
 * @param bufsz Capacity of @p buf in bytes.
 * @return The path length excluding the NUL terminator; 0 on failure.
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_work_path(/* OPTIONAL */ char* buf, size_t bufsz);

/**
 * @brief Set the current working directory.
 * @param path  The new working directory path.
 * @return true on success, false on failure.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_set_work_path(const char* path);

/**
 * @brief Get the directory part of a file path.
 *
 * Fills @p buf with everything before the last directory separator
 * (after normalization), following the bounded-fill contract (shared by
 * every string-buffer API in this header):
 *  - Returns the directory length EXCLUDING the NUL terminator.
 *  - If @p buf is NULL, nothing is written; @p bufsz must be 0 and only
 *    the required length is returned.
 *  - Otherwise at most @p bufsz bytes of the result are written. The NUL
 *    terminator is appended iff @p bufsz is greater than the returned
 *    length, so truncated output is NOT NUL-terminated.
 *  - The output is complete and NUL-terminated iff the returned value is
 *    less than @p bufsz.
 *  - Returns 0 if @p path is NULL or contains no directory separator.
 *
 * @par Guarantee
 *  When @p path is non-empty, the returned length is always strictly less than
 *  @c strlen(path), so passing @c bufsz = @c strlen(path)+1 is always
 *  sufficient. @p buf may alias @p path for in-place stripping:
 *  @code
 *  woort_get_file_loc(path, path, strlen(path) + 1);   // in-place
 *  @endcode
 *
 * @param path  The file path to extract the directory from. May be NULL.
 * @param buf   Destination buffer. May be NULL (with @p bufsz 0) to query
 *              the required length. May alias @p path for in-place operation.
 * @param bufsz Capacity of @p buf in bytes.
 * @return Directory length excluding NUL (always < @c strlen(path) for
 *         non-empty @p path); 0 for NULL @p path.
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_get_file_loc(
    /* OPTIONAL */ const char* path,
    /* OPTIONAL */ char* buf,
    size_t bufsz);

/**
 * @brief Normalize path separators in-place.
 *
 * On Windows: replaces '\\' with '/' and uppercases the drive letter.
 * On other platforms: no-op.
 *
 * @param path  The path string to normalize in-place. May be NULL (no-op).
 */
WOORT_LIB_API void woort_normalize_path(/* OPTIONAL */ char* path);

/* ================================================================
 * Virtual File System
 * ================================================================ */

 /** @brief Virtual file scheme prefix ("woovf://"). */
#define WOORT_VFS_SCHEME      "woovf://"
#define WOORT_VFS_SCHEME_LEN  8

/**
 * @brief Create or overwrite a virtual file.
 *
 * If a file with the same path already exists and has enable_modify set,
 * its content is replaced.  Otherwise the call fails.
 *
 * @param filepath      The virtual file path (without scheme prefix).
 * @param data          Raw content buffer.
 * @param length        Size of the buffer in bytes.
 * @param enable_modify Whether the file can be removed or overwritten later.
 * @return true on success.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_vfs_create(
    const char* filepath,
    /* OPTIONAL */ const void* data,
    size_t length,
    bool enable_modify);

/**
 * @brief Remove a virtual file.
 *
 * The file must have been created with enable_modify = true.
 *
 * @param filepath  The virtual file path (without scheme prefix).
 * @return true if the file was found and removed.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_vfs_remove(const char* filepath);

/**
 * @brief Check whether a URI uses the virtual file scheme ("woovf://").
 *
 * @param uri  The URI to check.
 * @return true if the URI starts with the virtual file scheme.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_vfs_is_virtual_uri(
    /* OPTIONAL */ const char* uri);

/**
 * @brief Check whether a virtual file exists.
 *
 * The path may be supplied with or without the "woovf://" prefix.
 *
 * @param filepath  The virtual file path.
 * @return true if the file exists in the VFS registry.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_vfs_exists(const char* filepath);

/**
 * @brief Get all registered virtual file paths.
 *
 * Returns a malloc'd NULL-terminated array of malloc'd strings.
 * The caller must free each string and then the array itself.
 * Alternatively, call with out_paths = NULL to just get the count.
 *
 * @param out_paths  Receives the string array (may be NULL to get count only).
 * @return The number of entries.
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_vfs_get_all_paths(
    /* OPTIONAL */ char*** out_paths);

/**
 * @brief Check whether a real file on disk exists and is readable.
 *
 * @param path  The file system path to check.
 * @return true if the path points to a readable file.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_fs_is_file_readable(
    /* OPTIONAL */ const char* path);

/**
 * @brief Resolve a file path by searching through virtual and real filesystems.
 *
 * Searches in the following order:
 *   1. If filepath is already a virtual URI ("woovf://..."), returns it.
 *   2. For each caller-supplied search directory, try dir + "/" + filepath.
 *   3. Current working directory + "/" + filepath.
 *   4. Executable directory + "/" + filepath.
 *   5. filepath as-is (real filesystem).
 *   6. "woovf://" + filepath (virtual filesystem only).
 *
 * The result is normalize'd (backslash → slash on Windows).
 *
 * @param filepath         The file path to resolve.
 * @param search_dirs      Optional list of directories to search first.
 * @param search_dir_count Number of entries in search_dirs.
 * @param out_resolved_path Receives the malloc'd resolved path (may be NULL).
 * @return true if the file was found (virtual or real).
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_vfs_resolve_path(
    const char* filepath,
    /* OPTIONAL */ const char* const* search_dirs,
    size_t search_dir_count,
    /* OPTIONAL */ char** out_resolved_path);

/**
 * @brief Open a file for streaming read (virtual or disk).
 *
 * If the path starts with "woovf://" the VFS is queried; otherwise the
 * file is opened from disk via fopen.  The returned woort_VFile* must
 * be closed with woort_vfile_close().
 *
 * @param filepath  The file path or virtual URI.
 * @param out_file  Receives the opened file handle.
 * @return true on success.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_vfile_open(
    const char* filepath,
    woort_VFile** out_file);

/**
 * @brief Wrap an external memory buffer as a read-only VFile.
 *
 * The returned VFile reads from @p buf without copying, owning, or
 * freeing it.  The caller must keep @p buf alive for the lifetime of
 * the VFile and call woort_vfile_close() when done.
 *
 * @param buf       Pointer to the buffer (may be NULL if buflen == 0).
 * @param buflen    Number of bytes in the buffer.
 * @param out_file  Receives the new VFile handle.
 * @return true on success.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_vfile_open_reader(
    /* OPTIONAL */ const void* buf,
    size_t buflen,
    woort_VFile** out_file);

/**
 * @brief Read up to @p size bytes from a streaming file handle.
 *
 * @param file    The file handle.
 * @param buffer  Destination buffer.
 * @param size    Maximum number of bytes to read.
 * @return The actual number of bytes read.
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_vfile_read(
    woort_VFile* file,
    /* OPTIONAL: size == 0 */ void* buffer,
    size_t size);

/**
 * @brief Seek to a position within a streaming file handle.
 *
 * @param file    The file handle.
 * @param offset  Byte offset.
 * @param whence  SEEK_SET, SEEK_CUR, or SEEK_END.
 * @return true on success.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_vfile_seek(
    woort_VFile* file,
    int64_t offset,
    int whence);

/**
 * @brief Get the current read position of a file handle.
 *
 * @param file  The file handle.
 * @return The current byte offset, or -1 on error.
 */
WOORT_NODISCARD WOORT_LIB_API int64_t woort_vfile_tell(
    woort_VFile* file);

/**
 * @brief Get the total size of a file handle.
 *
 * @param file  The file handle.
 * @return The file size in bytes, or -1 on error.
 */
WOORT_NODISCARD WOORT_LIB_API int64_t woort_vfile_size(
    woort_VFile* file);

/**
 * @brief Close a streaming file handle and release all resources.
 *
 * @param file  The file handle.
 */
WOORT_LIB_API void woort_vfile_close(woort_VFile* file);


/* ================================================================
 * Dynamic library loading
 * ================================================================ */

 /**
  * @brief Register a "fake" library backed by a user-supplied function table.
  *
  * The library is registered under the given name in the global library
  * registry.  Subsequent lookups with woort_dylib_load_func will search the
  * function table linearly.
  *
  * @param libname           Unique name for this library.
  * @param funcs             NULL-terminated array of name/function pairs.
  * @param dependence_dylib  Optional library that this fake lib depends on.
  *                          Its reference count is incremented.
  * @return A handle to the fake library, or NULL if the name is already taken
  *         or memory allocation fails.
  */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_Dylib* woort_dylib_fake(
    const char* libname,
    const woort_ExternLibFunc* funcs,
    /* OPTIONAL */ woort_Dylib* dependence_dylib);

/**
 * @brief Load a native dynamic library.
 *
 * The library is searched for in this order:
 *   1. Relative to script_path (if provided)
 *   2. Relative to the current working directory
 *   3. Relative to the executable directory
 *   4. The given path exactly as-is
 *   5. OS default library search path (only if script_path is NULL)
 *
 * A platform-specific extension is appended in steps 1-3.
 *
 * @param libname          Unique name under which to register the library.
 * @param path             Library file path or base name.
 * @param script_path      Optional script path for relative resolution.
 * @param panic_when_fail  If true, panics on failure instead of returning NULL.
 * @return A handle to the loaded library, or NULL on failure.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_Dylib* woort_dylib_load(
    const char* libname,
    const char* path,
    /* OPTIONAL */ const char* script_path,
    bool panic_when_fail);

/**
 * @brief Look up a function by name in a loaded library.
 *
 * For native libraries, this uses the platform's symbol lookup
 * (GetProcAddress / dlsym).  For fake libraries, the function table
 * is searched linearly.
 *
 * @param lib       Library handle obtained from woort_dylib_load or woort_dylib_fake.
 * @param funcname  Name of the function to look up.
 * @return The function pointer, or NULL if not found.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ void* woort_dylib_load_func(
    woort_Dylib* lib,
    const char* funcname);

/**
 * @brief Reverse-lookup a function name by its address.
 *
 * Searches the internal resolved-function table (populated by prior
 * woort_dylib_load_func calls on the same dylib) for an entry whose
 * address matches @p func_addr.  The returned pointer is valid as long
 * as the dylib is not freed; it points to internally managed memory.
 *
 * @param lib       Library handle obtained from woort_dylib_load or woort_dylib_fake.
 * @param func_addr Function address to look up.
 * @return The function name if found in the resolved table, or NULL.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ const char* woort_dylib_get_func_name(
    woort_Dylib* lib,
    /* OPTIONAL */ const void* func_addr);

/**
 * @brief Unload a dynamic library.
 *
 * Reference counting and registry removal are controlled by the method flags:
 *   - WOORT_DYLIB_UNREF: decrements the reference count; the library is
 *     actually freed when the count reaches zero.
 *   - WOORT_DYLIB_BURY: removes the library from the global name registry
 *     without changing the reference count.
 *
 * @param lib     The library handle to unload.
 * @param method  Bitmask of WOORT_DYLIB_UNREF and/or WOORT_DYLIB_BURY.
 */
WOORT_LIB_API void woort_dylib_unload(
    woort_Dylib* lib,
    woort_DylibUnloadMethod method);

/**
 * @brief Increase the reference count of a dynamic library.
 *
 * Keeps the library alive even after callers that previously loaded it
 * call woort_dylib_unload with WOORT_DYLIB_UNREF.  Each call to
 * woort_dylib_keep must be matched by a corresponding
 * woort_dylib_unload(..., WOORT_DYLIB_UNREF) to eventually release the library.
 *
 * @param lib  The library handle to retain.
 */
WOORT_LIB_API void woort_dylib_keep(woort_Dylib* lib);

/**
 * @brief Get the handle of the built-in "woolang" fake library.
 *
 * This library is automatically registered during woort_init() and contains
 * the core runtime native functions.  The returned handle is valid until 
 * woort_shutdown() is called.
 *
 * @return The library handle, or NULL if woort_init has not been called.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_Dylib* woort_get_builtin_lib(void);

/* ========== WAIPO Debugger ========== */

/**
 * @brief Result of an attempt to attach a debugger.
 */
typedef enum woort_DebuggerAttachResult {
    WOORT_DEBUGGER_ATTACH_RESULT_SUCCESS,           /* the debugger was attached      */
    WOORT_DEBUGGER_ATTACH_RESULT_FAILED,            /* OOM or other failure          */
    WOORT_DEBUGGER_ATTACH_RESULT_ALREADY_ATTACHED,  /* a debugger was already attached */

} woort_DebuggerAttachResult;

/**
 * @brief What the engine should do with a VM after a trap callback returns.
 *
 * Returned by woort_WAIPO_Debugger_TrapCallback.  CONTINUE releases the VM
 * back to normal execution; every other value makes the engine arm the
 * matching one-shot step breakpoint and let the VM run until it traps again.
 */
typedef enum woort_WAIPO_TrapEndBehavior
{
    WOORT_WAIPO_TRAP_CONTINUE,  /* resume normal execution                       */
    WOORT_WAIPO_TRAP_STEPIR,    /* stop again after one IR instruction           */
    WOORT_WAIPO_TRAP_STEPIN,    /* stop at the next source line, entering calls  */
    WOORT_WAIPO_TRAP_STEPOVER,  /* stop at the next source line in the current
                                   frame, skipping over calls                   */
    WOORT_WAIPO_TRAP_STEPOUT,   /* stop when the current function returns        */

}woort_WAIPO_TrapEndBehavior;

/**
 * @brief Opaque handle to a WAIPO (Watch And Inspect Program Operation)
 * debugger session.
 */
typedef struct woort_WAIPO_Debugger woort_WAIPO_Debugger;

/**
 * @brief Handler invoked whenever the attached WAIPO debugger stops a VM.
 *
 * The debugger engine decides on its own when to stop a VM (a user
 * breakpoint was hit, a step/next/return operation finished, or a
 * debug-break request arrived, e.g. via CTRL+C or panic); this callback only
 * handles the resulting stop.  Passing NULL to woort_WAIPO_Debugger_attach()
 * selects the default handler, an interactive command-line REPL.
 *
 * @param debugger_instance The debugger session that trapped.
 * @param vm                The VM runtime that hit the trap.
 */
typedef woort_WAIPO_TrapEndBehavior(*woort_WAIPO_Debugger_TrapCallback)(
    woort_WAIPO_Debugger*, woort_VMRuntime*);

/**
 * @brief Detach the currently attached debugger, without waiting.
 *
 * Removes whatever debugger woort_WAIPO_Debugger_attach() installed and
 * drops the runtime's own reference to it; a no-op when no debugger is
 * attached.  New VM traps no longer reach the debugger, but VMs already
 * stopped inside a trap callback keep it alive: its context destroy
 * callback runs only after the last such trap callback returns.
 */
WOORT_LIB_API void woort_VMRuntime_Debugger_detach(void);

/**
 * @brief Detach the currently attached debugger and wait for its release.
 *
 * Like woort_VMRuntime_Debugger_detach(), but blocks until every in-flight
 * trap callback has returned, so the debugger and its context destroy
 * callback are fully finished when this function returns.  Must not be
 * called from inside a trap callback of the debugger being detached.
 */
WOORT_LIB_API void woort_VMRuntime_Debugger_detach_and_drain(void);

/**
 * @brief Attach a WAIPO (Watch And Inspect Program Operation) debugger to woort.
 *
 * Allocates a debugger instance and registers it into whole woort.
 * The engine itself decides when to stop a VM: on user breakpoints, on
 * finished step operations (step/next/return) and on debug-break requests
 * (e.g. CTRL+C or panic).  Whenever a VM actually traps, breakdown_callback
 * is invoked to handle the stop; the engine-side breakpoint and step
 * bookkeeping always runs regardless of the callback.
 *
 * If a debugger is already attached, the new instance is released (its
 * destroy callback, if any, is invoked) and WOORT_DEBUGGER_ATTACH_RESULT_ALREADY_ATTACHED
 * is returned; the previously-attached debugger remains active.
 *
 * @param breakdown_callback  OPTIONAL custom handler invoked whenever a VM
 *                            traps; NULL selects the interactive
 *                            command-line REPL.
 * @param out_debugger        OPTIONAL receives the new debugger handle on
 *                            success; ignored on failure.
 * @return WOORT_DEBUGGER_ATTACH_RESULT_SUCCESS on a new attachment,
 *         WOORT_DEBUGGER_ATTACH_RESULT_ALREADY_ATTACHED if one was already attached,
 *         WOORT_DEBUGGER_ATTACH_RESULT_FAILED on out-of-memory.
 */
WOORT_NODISCARD WOORT_LIB_API woort_DebuggerAttachResult woort_WAIPO_Debugger_attach(
    /* OPTIONAL */ woort_WAIPO_Debugger_TrapCallback breakdown_callback,
    /* OPTIONAL */ woort_WAIPO_Debugger** out_debugger);

/**
 * @brief Where a variable's value slot lives.
 *
 * Which member applies depends on VariableInfo.m_is_local (which selects the
 * storage area, not variable scope): frame locals living on the stack use the
 * stack offset; slots in the CodeEnv data area (statics, and locals whose
 * current value is a constant) use the data-area index.
 */
typedef union woort_WAIPO_Debugger_VariableLocation
{
    /** @brief Local: stack slot offset relative to the owning frame's base pointer. */
    int32_t         m_stack_frame_bp_offset;
    /** @brief Index into the CodeEnv data area (m_data_begin: constants first, then statics). */
    uint32_t        m_static_constant_index;

}woort_WAIPO_Debugger_VariableLocation;

/**
 * @brief Description of one variable visible to the debugger.
 *
 * Filled by woort_WAIPO_Debugger_do_query_local() and
 * woort_WAIPO_Debugger_do_get_variable_by_name().  m_value is a borrowed
 * pointer to the live value slot, in the stopped VM's stack (local on stack)
 * or in the CodeEnv's data area (static, or a local whose value is a constant),
 * and stays valid only while the debugger keeps the VM stopped (see the
 * do_ series note).  When m_is_local is false and the variable is a local
 * whose value resides in the CodeEnv constant pool, callers must treat
 * *m_value as a read-only borrow and must not mutate it.
 *
 * A local is reported only where its location covers the stop point: the
 * optimizer reuses stack slots, so a variable whose value is not stored
 * anywhere at the stop point (optimized out there) is not enumerated.
 */
typedef struct woort_WAIPO_Debugger_VariableInfo
{
    /** @brief Variable name. */
    const char*     m_name;
    /** @brief true when stored in a stack frame slot, false when stored in the CodeEnv data area. */
    bool            m_is_local;
    /** @brief Where the value slot is stored (member selection depends on m_is_local). */
    woort_WAIPO_Debugger_VariableLocation
                    m_location;
    /** @brief Borrowed pointer to the live value slot (read-only if in constant pool; valid while stopped). */
    woort_Value*    m_value;

} woort_WAIPO_Debugger_VariableInfo;

/**
 * @brief Stable identifier of a user breakpoint.
 *
 * Assigned at creation (1-based, ever increasing) and never reused, so
 * deleting other breakpoints never renumbers a surviving one.
 */
typedef uint64_t woort_WAIPO_Debugger_BreakpointId;

/**
 * @brief Identifies a frame of the stopped VM's callstack.
 *
 * 0 is the innermost (top) frame; larger ids walk outwards towards the
 * outermost caller.  The command-line debugger's backtrace labels each
 * frame with this id ("#0", "#1", ...), and its `frame` command selects
 * a frame by it.
 */
typedef uint64_t woort_WAIPO_Debugger_FrameId;

#define WOORT_WAIPO_DEBUGGER_BREAKPOINT_INFO_NAME_LEN 256
#define WOORT_WAIPO_DEBUGGER_BREAKPOINT_NO_LINE SIZE_MAX

/**
 * @brief User-breakpoint descriptor filled by the breakpoint query interfaces.
 */
typedef struct woort_WAIPO_Debugger_BreakpointInfo
{
    /** @brief Stable breakpoint identifier. */
    woort_WAIPO_Debugger_BreakpointId   m_id;
    /**< @brief Source file path (source breakpoint) or function name (function breakpoint) */
    char m_name[WOORT_WAIPO_DEBUGGER_BREAKPOINT_INFO_NAME_LEN]; 
    /* 
    0-based source line; WOORT_WAIPO_DEBUGGER_BREAKPOINT_NO_LINE = no line 
    info (function breakpoint) 
    */
    size_t                              m_line;

}woort_WAIPO_Debugger_BreakpointInfo;

/**
 * @brief Invoked by woort_WAIPO_Debugger_do_get_variable_by_name() for every
 *        variable matching the requested name.
 * @return false to stop the enumeration early.
 */
typedef bool (*woort_WAIPO_Debugger_QueryVariableCallback)(
    const woort_WAIPO_Debugger_VariableInfo*, void*);

/**
 * @brief Invoked by woort_WAIPO_Debugger_query_breakpoints() for every user
 *        breakpoint, in creation order.
 * @return false to stop the enumeration early.
 *
 * @note Runs on the caller's thread while the breakpoint collection is
 *       read-locked, and that lock is not recursive: while inside the
 *       callback, the calling thread must not call any other breakpoint
 *       interface (set / delete / clear / query / get_breakpoint_info,
 *       directly or indirectly).  A write interface would wait forever for
 *       the caller's own read lock to release (guaranteed deadlock); a read
 *       interface can also deadlock whenever another thread is concurrently
 *       waiting to write.  Perform any other breakpoint work only before or
 *       after the enumeration returns.
 */
typedef bool (*woort_WAIPO_Debugger_QueryBreakpointCallback)(
    const woort_WAIPO_Debugger_BreakpointInfo*, void*);

/*
 * The do_ series inspects the debugger's current stop state: the VM the
 * debugger has stopped and the callstack frame currently selected for
 * inspection.  That state only exists while the debugger is responding to a
 * trap, so every do_ interface may ONLY be used inside the
 * woort_WAIPO_Debugger_TrapCallback invocation (directly or indirectly);
 * outside that window using them is invalid.
 */

/**
 * @brief Get the VM the debugger is currently stopped on.
 *
 * @note do_ series: only valid during a debugger-response callback.
 *
 * @param debugger  The debugger session. Must not be NULL.
 * @return The trapped VM, or NULL when the debugger is not handling a stop.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ woort_VMRuntime* woort_WAIPO_Debugger_do_get_current_vm(
    const woort_WAIPO_Debugger* debugger);

/**
 * @brief Get the callstack frame currently selected for inspection.
 *
 * @note do_ series: only valid during a debugger-response callback.
 *
 * @param debugger  The debugger session. Must not be NULL.
 * @return The selected frame id (0 = innermost frame).
 */
WOORT_NODISCARD WOORT_LIB_API
woort_WAIPO_Debugger_FrameId woort_WAIPO_Debugger_do_get_current_frame(
    const woort_WAIPO_Debugger* debugger);

/**
 * @brief Select the callstack frame inspected by the other do_ queries.
 *
 * @note do_ series: only valid during a debugger-response callback.
 *
 * @param debugger       The debugger session. Must not be NULL.
 * @param frame_id       Frame to select (0 = innermost frame, growing
 *                       outwards towards the outermost caller).
 * @param[out] out_tracestack  OPTIONAL trace info of the selected frame.
 * @return true on success, false when the stopped VM has no such frame.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_WAIPO_Debugger_do_switch_trace_frame(
    woort_WAIPO_Debugger* debugger,
    woort_WAIPO_Debugger_FrameId frame_id,
    /* OPTIONAL */ woort_VMRuntime_TraceCallstack* out_tracestack);

/**
 * @brief Get the number of local variables readable in the selected frame.
 *
 * A local counts only when its value is stored somewhere at the stop point;
 * one that the optimizer has no location for there is left out (see
 * woort_WAIPO_Debugger_VariableInfo).
 *
 * @note do_ series: only valid during a debugger-response callback.
 *
 * @param debugger  The debugger session. Must not be NULL.
 * @return The local count, or 0 when the frame's function has no debug info.
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_WAIPO_Debugger_do_get_local_count(
    woort_WAIPO_Debugger* debugger);

/**
 * @brief Query one local variable of the selected frame by index.
 *
 * @note do_ series: only valid during a debugger-response callback.
 *
 * @param debugger            The debugger session. Must not be NULL.
 * @param index               Local index, in [0, do_get_local_count()).
 * @param[out] out_local_info  Receives the variable description. Must not be
 *                             NULL.
 * @return true on success, false when the frame has no debug info or
 *         @p index is out of range.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_WAIPO_Debugger_do_query_local(
    woort_WAIPO_Debugger* debugger,
    size_t index,
    woort_WAIPO_Debugger_VariableInfo* out_local_info);

/**
 * @brief Find variables by name in the selected frame.
 *
 * Searches the selected frame's locals readable at the stop point, then the
 * CodeEnv's static variables; a name may match more than once and every
 * match is reported through @p callback, which stops the enumeration by
 * returning false.  A local of that name that has no location at the stop
 * point (optimized out there) is not reported.
 *
 * A local matches when its name is @p name or ends in "::" followed by it:
 * the variables of a function that was inlined into this one are named
 * after their function ("callee::x"), and a short name finds them too, so
 * "x" may report both the frame's own x and "callee::x".
 *
 * @note do_ series: only valid during a debugger-response callback.
 *
 * @param debugger  The debugger session. Must not be NULL.
 * @param name      Variable name to look for. Must not be NULL.
 * @param callback  Invoked per matching variable. Must not be NULL.
 * @param userdata  Opaque data passed to the callback. May be NULL.
 * @return true when the enumeration ran to the end (even with no match),
 *         false when the callback aborted it early.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_WAIPO_Debugger_do_get_variable_by_name(
    woort_WAIPO_Debugger* debugger,
    const char* name,
    woort_WAIPO_Debugger_QueryVariableCallback callback,
    void* userdata);

/* ============================================= */

/**
 * @brief Set a user breakpoint on a source line.
 *
 * Searches every loaded CodeEnv for code belonging to @p path at @p line; a
 * line compiling to multiple instructions (e.g. a 'for' header) is covered
 * completely as a single breakpoint.  Unlike the do_ series, this may be
 * called at any time while the debugger is attached.
 *
 * @param debugger      The debugger session. Must not be NULL.
 * @param path          Source file path. Must not be NULL.
 * @param line          Source line number (0-based).
 * @param[out] out_id   OPTIONAL receives the new stable breakpoint id.
 * @return true on success, false when no loaded code matches the line.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_WAIPO_Debugger_set_source_breakpoint(
    woort_WAIPO_Debugger* debugger,
    const char* path,
    uint32_t line,
    /* OPTIONAL */ woort_WAIPO_Debugger_BreakpointId* out_id);

/**
 * @brief Set a user breakpoint at function entries.
 *
 * Every loaded function whose name contains @p function_name as a substring
 * is trapped at its entry, and all matches share one breakpoint id.  Unlike
 * the do_ series, this may be called at any time while the debugger is
 * attached.
 *
 * @param debugger       The debugger session. Must not be NULL.
 * @param function_name  Substring matched against function names. Must not
 *                       be NULL.
 * @param[out] out_id    OPTIONAL receives the new stable breakpoint id.
 * @return true on success, false when no function name matches.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_WAIPO_Debugger_set_function_breakpoint(
    woort_WAIPO_Debugger* debugger,
    const char* function_name,
    /* OPTIONAL */ woort_WAIPO_Debugger_BreakpointId* out_id);

/**
 * @brief Enumerate the current user breakpoints in creation order.
 *
 * @note The callback runs under the breakpoint collection's read lock; per
 *       the note on woort_WAIPO_Debugger_QueryBreakpointCallback, no
 *       breakpoint interface may be called from inside the callback on the
 *       calling thread.
 *
 * @param debugger  The debugger session. Must not be NULL.
 * @param callback  Invoked once per breakpoint. Must not be NULL.
 * @param userdata  Opaque data passed to the callback. May be NULL.
 * @return true when the enumeration ran to the end, false when the callback
 *         aborted it early.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_WAIPO_Debugger_query_breakpoints(
    woort_WAIPO_Debugger* debugger,
    woort_WAIPO_Debugger_QueryBreakpointCallback callback,
    /* OPTIONAL */ void* userdata);

/**
 * @brief Look up one user breakpoint by its stable id.
 *
 * @param debugger           The debugger session. Must not be NULL.
 * @param breakpoint_id      Stable id of the breakpoint to look up.
 * @param[out] out_breakinfo  Receives the breakpoint description. Must not
 *                            be NULL.
 * @return true when found, false when no breakpoint carries
 *         @p breakpoint_id.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_WAIPO_Debugger_get_breakpoint_info(
    woort_WAIPO_Debugger* debugger,
    woort_WAIPO_Debugger_BreakpointId breakpoint_id,
    woort_WAIPO_Debugger_BreakpointInfo* out_breakinfo);

/**
 * @brief Remove one user breakpoint by its stable id.
 *
 * Cancels every trap address the breakpoint holds; addresses shared with
 * other breakpoints keep trapping for those.  Remaining breakpoints keep
 * their ids: ids are never reused, even after deletion.  Unlike the do_
 * series, this may be called at any time while the debugger is attached.
 *
 * @param debugger        The debugger session. Must not be NULL.
 * @param breakpoint_id   Stable id of the breakpoint to remove.
 * @return true when the breakpoint was found and removed, false when no
 *         breakpoint carries @p breakpoint_id.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_WAIPO_Debugger_delete_breakpoint(
    woort_WAIPO_Debugger* debugger,
    woort_WAIPO_Debugger_BreakpointId breakpoint_id);

/**
 * @brief Remove every user breakpoint.
 *
 * Equivalent to deleting each breakpoint one by one.  The id allocator is
 * not reset, so breakpoints set afterwards never reuse ids of deleted ones.
 * Unlike the do_ series, this may be called at any time while the debugger
 * is attached.
 *
 * @param debugger  The debugger session. Must not be NULL.
 */
WOORT_LIB_API void woort_WAIPO_Debugger_clear_breakpoint(
    woort_WAIPO_Debugger* debugger);

/**
 * @brief Query the VMs that are currently alive (registered as GC roots).
 *
 * Walks the root VMs known to the GC at the moment of the call and copies up
 * to vms_buffer_count of them into out_vms.  Works whether or not a debugger
 * is attached.
 *
 * The returned VMs must not be operated on directly: their pointers may be
 * freed at any moment.  Pass them only to the other debugger interfaces,
 * which validate the VM, for queries and other debug operations.
 *
 * @param out_vms           OPTIONAL buffer receiving the live VMs; NULL to
 *                          only obtain the count, in which case
 *                          vms_buffer_count must be 0.
 * @param vms_buffer_count  Number of entries out_vms can hold; must be 0
 *                          when out_vms is NULL.
 * @return The number of live VMs observed during the call, which may exceed
 *         vms_buffer_count when the buffer is too small.
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_VMRuntime_Debugger_query_vms(
    /* OPTIONAL */ woort_VMRuntime** out_vms,
    size_t vms_buffer_count);

/**
 * @brief Request that one of the running VMs stops in the attached debugger.
 *
 * Best-effort and fully asynchronous: the call only arms a one-shot flag and
 * wakes the background GC thread, returning without waiting for the GC round
 * to happen (the CTRL+C handler relies on this).  At the start of that round
 * every registered root VM receives a
 * WOORT_VMRUNTIME_CHECK_REQUEST_EXTERNAL_DEBUG_BREAK request; the first VM to
 * reach a checkpoint wins the race, gets the other VMs' requests cancelled
 * and traps into the debugger, so at most one VM stops per call.  With no
 * debugger attached the requests are consumed and every VM keeps running.
 */
WOORT_LIB_API void woort_VMRuntime_Debugger_try_breakdown_any_vm(void);

/**
 * @brief Request that one specific VM stops in the attached debugger.
 *
 * Unlike try_breakdown_any_vm, where the running VMs race for the stop, the
 * target is chosen by the caller: typically a pointer previously returned by
 * woort_VMRuntime_Debugger_query_vms, which may have been freed since.  The
 * pointer is therefore validated against the registered root VMs under the
 * GC root lock, and a stale pointer is safely rejected with false (that
 * locking also makes this call, unlike try_breakdown_any_vm, unsafe to use
 * from a signal handler).  A live VM gets a direct debug-break request and
 * traps into the debugger at its next checkpoint; with no debugger attached
 * the request stays armed and is retried at each further checkpoint until a
 * debugger takes it.
 *
 * @param vm_may_invalid  VM to stop; typically obtained from
 *                        woort_VMRuntime_Debugger_query_vms and may be stale,
 *                        in which case the call is a no-op.
 * @return true when the VM is still a registered root VM and the debug-break
 *         request was armed for it, false when the pointer denotes no live
 *         VM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_VMRuntime_Debugger_try_breakdown_vm(
    woort_VMRuntime* vm_may_invalid);

/**
 * @brief Request that every registered root VM terminates.
 *
 * Asynchronous and best-effort: each live VM merely receives a terminate
 * request and stops at its next checkpoint; the call returns without waiting
 * for any VM to actually finish.
 */
WOORT_LIB_API void woort_VMRuntime_Debugger_terminate_all_vm(void);

/**
 * @brief Request that one specific VM terminates.
 *
 * The target is chosen by the caller, typically a pointer previously returned
 * by woort_VMRuntime_Debugger_query_vms, which may have been freed since.  The
 * pointer is validated against the registered root VMs under the GC root
 * lock, and a stale pointer is safely rejected with false (that locking also
 * makes this call unsafe to use from a signal handler).  Like
 * woort_VMRuntime_Debugger_terminate_all_vm, the call is asynchronous and
 * best-effort: a live VM merely receives a terminate request and stops at its
 * next checkpoint, and the call returns without waiting for the VM to
 * actually finish.
 *
 * @param vm_may_invalid  VM to terminate; typically obtained from
 *                        woort_VMRuntime_Debugger_query_vms and may be stale,
 *                        in which case the call is a no-op.
 * @return true when the VM is still a registered root VM and the terminate
 *         request was armed for it, false when the pointer denotes no live
 *         VM.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_VMRuntime_Debugger_try_terminate_vm(
    woort_VMRuntime* vm_may_invalid);

/**
 * @brief Serialize a script value into its human-readable debug form.
 *
 * Produces the same rendering the debugger `print` command uses for a
 * variable: nested vectors/maps/structs are expanded (with cycle detection),
 * and a slot whose raw bits are not a well-formed dynamic box falls back to
 * the raw integer/float interpretation.  Safe to call from a debugger trap
 * callback on values obtained there (e.g. VariableInfo.m_value).
 *
 * Fills @p out_value_content following the bounded-fill contract (shared by
 * every string-buffer API in this header):
 *  - Returns the content length EXCLUDING the NUL terminator.
 *  - If @p out_value_content is NULL, nothing is written;
 *    @p value_content_buf_len must be 0 and only the required length is
 *    returned.
 *  - Otherwise at most @p value_content_buf_len bytes of the result are
 *    written.  The NUL terminator is appended iff @p value_content_buf_len is
 *    greater than the returned length, so truncated output is NOT
 *    NUL-terminated.
 *  - The output is complete and NUL-terminated iff the returned value is
 *    less than @p value_content_buf_len.
 *  - Returns 0 on failure (Out of memory).
 *
 * @param value                     Script value to serialize.  Must not be
 *                                  NULL.
 * @param out_value_content         OPTIONAL buffer receiving the description;
 *                                  NULL to only query the required length.
 * @param value_content_buf_len     Size of out_value_content; must be 0 when
 *                                  out_value_content is NULL.
 * @return The content length excluding the NUL terminator; 0 on failure
 *         (out of memory).
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_VMRuntime_Debugger_serialize_value(
    const woort_Value* value,
    /* OPTIONAL */ char* out_value_content,
    size_t value_content_buf_len);

/* ========== Ctrl+C Signal Handling ========== */

/**
 * @brief Register the Ctrl+C (SIGINT) signal handler.
 *
 * On the first SIGINT the WAIPO debugger is attached and every registered
 * root VM receives a debug-callback request.  Consecutive SIGINT within a
 * 2‑second window are counted; after 5 hits the process logs a message and
 * calls abort().
 *
 * Call once during program startup (after woort_init) to enable interactive
 * debugging via Ctrl+C.  Call woort_ctrlc_teardown() during shutdown to
 * restore the default signal disposition.
 */
WOORT_LIB_API void woort_ctrlc_setup(void);

/**
 * @brief Restore the default SIGINT disposition (SIG_DFL).
 */
WOORT_LIB_API void woort_ctrlc_teardown(void);

/**
 * @brief Action returned by a panic handler to control what happens next.
 */
typedef enum woort_PanicHandler_Action
{
    /** Go ahead with program termination (abort). */
    WOORT_PANIC_HANDLER_ACTION_ABORT,
    /** Continue execution, suppressing the panic. */
    WOORT_PANIC_HANDLER_ACTION_CONTINUE,
    /** Delegate to the default handler (print error, trace, and abort). */
    WOORT_PANIC_HANDLER_ACTION_USE_DEFAULT_HANDLER,
}woort_PanicHandler_Action;

/**
 * @brief Prototype of a user-supplied panic-handler callback.
 * @param vm        The VM instance where the panic occurred, or NULL if no VM running.
 * @param funcname  Name of the function where the panic was raised.
 * @param location  File where the panic was raised.
 * @param line      Line where the panic was raised.
 * @param reason    The panic reason code (see woort_PanicReason enum).
 * @param message   A human-readable description of the panic.
 * @return          A woort_PanicHandler_Action indicating how to proceed.
 */
typedef woort_PanicHandler_Action(*woort_PanicHandlerFunction)(
    /* OPTIONAL */ woort_VMRuntime* vm,
    const char* funcname,
    const char* location,
    int line,
    int reason,
    const char* message);

/**
 * @brief Install a custom panic-handler callback and return the previous one.
 * @param callback  The new panic-handler callback, or NULL to unregister.
 * @return The previously installed callback, or NULL if none was set.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */  woort_PanicHandlerFunction woort_set_panic_callback(
    /* OPTIONAL */ woort_PanicHandlerFunction callback);

/* ========== String / Unicode Conversion API ========== */

/**
 * @brief Get the Unicode code point at a character index in a UTF-8 string.
 * @param str    The UTF-8 string.
 * @param index  Byte offset into the string.
 * @param out_ch Receives the Unicode code point on success.
 * @return true on success, false if index is out of range.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_str_get_char(
    const char* str, size_t index, char32_t* out_ch);

/**
 * @brief Get the Unicode code point at a character index in a UTF-8 string 
        with explicit length.
 * @param str    The UTF-8 string.
 * @param size   Length of the string in bytes.
 * @param index  Byte offset into the string.
 * @param out_ch Receives the Unicode code point on success.
 * @return true on success, false if index is out of range.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_strn_get_char(
    const char* str, size_t size, size_t index, char32_t* out_ch);

/**
 * @brief Convert a UTF-8 string to a wide-character string.
 *
 * Fills @p outbuf following the bounded-fill contract (shared by every
 * string-buffer API in this header):
 *  - Returns the number of wchar_t units in the conversion result,
 *    EXCLUDING the NUL terminator.
 *  - If @p outbuf is NULL, nothing is written; @p buflen must be 0 and
 *    only the required length is returned.
 *  - Otherwise at most @p buflen wchar_t units of the result are written.
 *    The NUL terminator is appended iff @p buflen is greater than the
 *    returned length, so truncated output is NOT NUL-terminated.
 *  - The output is complete and NUL-terminated iff the returned value is
 *    less than @p buflen. Truncation happens at code-point boundaries,
 *    so possibly fewer than @p buflen units are written.
 *
 * @param str    The UTF-8 input string.
 * @param outbuf Output buffer for the wide-character result. May be NULL
 *               (with @p buflen 0) to query the required length.
 * @param buflen Capacity of @p outbuf in wchar_t units.
 * @return The number of wchar_t units in the conversion result (excluding
 *         NUL terminator).
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_str_to_wstr(
    const char* str, /* OPTIONAL */ wchar_t* outbuf, size_t buflen);

/**
 * @brief Convert a UTF-8 string (with explicit length) to a wide-character string.
 *
 * Fills @p outbuf following the bounded-fill contract (shared by every
 * string-buffer API in this header):
 *  - Returns the number of wchar_t units in the conversion result,
 *    EXCLUDING the NUL terminator.
 *  - If @p outbuf is NULL, nothing is written; @p buflen must be 0 and
 *    only the required length is returned.
 *  - Otherwise at most @p buflen wchar_t units of the result are written.
 *    The NUL terminator is appended iff @p buflen is greater than the
 *    returned length, so truncated output is NOT NUL-terminated.
 *  - The output is complete and NUL-terminated iff the returned value is
 *    less than @p buflen. Truncation happens at code-point boundaries,
 *    so possibly fewer than @p buflen units are written.
 *
 * @param str    The UTF-8 input string.
 * @param size   Length of the string in bytes.
 * @param outbuf Output buffer for the wide-character result. May be NULL
 *               (with @p buflen 0) to query the required length.
 * @param buflen Capacity of @p outbuf in wchar_t units.
 * @return The number of wchar_t units in the conversion result (excluding
 *         NUL terminator).
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_strn_to_wstr(
    const char* str, size_t size, /* OPTIONAL */ wchar_t* outbuf, size_t buflen);

/**
 * @brief Convert a wide-character string to a UTF-8 string.
 *
 * Fills @p outbuf following the bounded-fill contract (shared by every
 * string-buffer API in this header):
 *  - Returns the number of bytes in the conversion result, EXCLUDING the
 *    NUL terminator.
 *  - If @p outbuf is NULL, nothing is written; @p buflen must be 0 and
 *    only the required length is returned.
 *  - Otherwise at most @p buflen bytes of the result are written. The NUL
 *    terminator is appended iff @p buflen is greater than the returned
 *    length, so truncated output is NOT NUL-terminated.
 *  - The output is complete and NUL-terminated iff the returned value is
 *    less than @p buflen. Truncation happens at code-point boundaries,
 *    so possibly fewer than @p buflen bytes are written.
 *
 * @param str    The wide-character input string.
 * @param outbuf Output buffer for the UTF-8 result. May be NULL (with
 *               @p buflen 0) to query the required length.
 * @param buflen Capacity of @p outbuf in bytes.
 * @return The number of bytes in the conversion result (excluding NUL
 *         terminator).
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_wstr_to_str(
    const wchar_t* str, /* OPTIONAL */ char* outbuf, size_t buflen);

/**
 * @brief Convert a wide-character string (with explicit length) to a UTF-8 string.
 *
 * Fills @p outbuf following the bounded-fill contract (shared by every
 * string-buffer API in this header):
 *  - Returns the number of bytes in the conversion result, EXCLUDING the
 *    NUL terminator.
 *  - If @p outbuf is NULL, nothing is written; @p buflen must be 0 and
 *    only the required length is returned.
 *  - Otherwise at most @p buflen bytes of the result are written. The NUL
 *    terminator is appended iff @p buflen is greater than the returned
 *    length, so truncated output is NOT NUL-terminated.
 *  - The output is complete and NUL-terminated iff the returned value is
 *    less than @p buflen. Truncation happens at code-point boundaries,
 *    so possibly fewer than @p buflen bytes are written.
 *
 * @param str    The wide-character input string.
 * @param size   Length of the string in wide characters.
 * @param outbuf Output buffer for the UTF-8 result. May be NULL (with
 *               @p buflen 0) to query the required length.
 * @param buflen Capacity of @p outbuf in bytes.
 * @return The number of bytes in the conversion result (excluding NUL
 *         terminator).
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_wstrn_to_str(
    const wchar_t* str, size_t size, /* OPTIONAL */ char* outbuf, size_t buflen);

/**
 * @brief Convert a UTF-8 string to a UTF-16 string.
 *
 * Fills @p outbuf following the bounded-fill contract (shared by every
 * string-buffer API in this header):
 *  - Returns the number of char16_t units in the conversion result,
 *    EXCLUDING the NUL terminator.
 *  - If @p outbuf is NULL, nothing is written; @p buflen must be 0 and
 *    only the required length is returned.
 *  - Otherwise at most @p buflen char16_t units of the result are written.
 *    The NUL terminator is appended iff @p buflen is greater than the
 *    returned length, so truncated output is NOT NUL-terminated.
 *  - The output is complete and NUL-terminated iff the returned value is
 *    less than @p buflen. Truncation happens at code-point boundaries
 *    (surrogate pairs are never split), so possibly fewer than @p buflen
 *    units are written.
 *
 * @param str    The UTF-8 input string.
 * @param outbuf Output buffer for the UTF-16 result. May be NULL (with
 *               @p buflen 0) to query the required length.
 * @param buflen Capacity of @p outbuf in char16_t units.
 * @return The number of char16_t units in the conversion result (excluding
 *         NUL terminator).
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_str_to_u16str(
    const char* str, /* OPTIONAL */ char16_t* outbuf, size_t buflen);

/**
 * @brief Convert a UTF-8 string (with explicit length) to a UTF-16 string.
 *
 * Fills @p outbuf following the bounded-fill contract (shared by every
 * string-buffer API in this header):
 *  - Returns the number of char16_t units in the conversion result,
 *    EXCLUDING the NUL terminator.
 *  - If @p outbuf is NULL, nothing is written; @p buflen must be 0 and
 *    only the required length is returned.
 *  - Otherwise at most @p buflen char16_t units of the result are written.
 *    The NUL terminator is appended iff @p buflen is greater than the
 *    returned length, so truncated output is NOT NUL-terminated.
 *  - The output is complete and NUL-terminated iff the returned value is
 *    less than @p buflen. Truncation happens at code-point boundaries
 *    (surrogate pairs are never split), so possibly fewer than @p buflen
 *    units are written.
 *
 * @param str    The UTF-8 input string.
 * @param size   Length of the string in bytes.
 * @param outbuf Output buffer for the UTF-16 result. May be NULL (with
 *               @p buflen 0) to query the required length.
 * @param buflen Capacity of @p outbuf in char16_t units.
 * @return The number of char16_t units in the conversion result (excluding
 *         NUL terminator).
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_strn_to_u16str(
    const char* str, size_t size, /* OPTIONAL */ char16_t* outbuf, size_t buflen);

/**
 * @brief Convert a UTF-16 string to a UTF-8 string.
 *
 * Fills @p outbuf following the bounded-fill contract (shared by every
 * string-buffer API in this header):
 *  - Returns the number of bytes in the conversion result, EXCLUDING the
 *    NUL terminator.
 *  - If @p outbuf is NULL, nothing is written; @p buflen must be 0 and
 *    only the required length is returned.
 *  - Otherwise at most @p buflen bytes of the result are written. The NUL
 *    terminator is appended iff @p buflen is greater than the returned
 *    length, so truncated output is NOT NUL-terminated.
 *  - The output is complete and NUL-terminated iff the returned value is
 *    less than @p buflen. Truncation happens at code-point boundaries,
 *    so possibly fewer than @p buflen bytes are written.
 *
 * @param str    The UTF-16 input string.
 * @param outbuf Output buffer for the UTF-8 result. May be NULL (with
 *               @p buflen 0) to query the required length.
 * @param buflen Capacity of @p outbuf in bytes.
 * @return The number of bytes in the conversion result (excluding NUL
 *         terminator).
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_u16str_to_str(
    const char16_t* str, /* OPTIONAL */ char* outbuf, size_t buflen);

/**
 * @brief Convert a UTF-16 string (with explicit length) to a UTF-8 string.
 *
 * Fills @p outbuf following the bounded-fill contract (shared by every
 * string-buffer API in this header):
 *  - Returns the number of bytes in the conversion result, EXCLUDING the
 *    NUL terminator.
 *  - If @p outbuf is NULL, nothing is written; @p buflen must be 0 and
 *    only the required length is returned.
 *  - Otherwise at most @p buflen bytes of the result are written. The NUL
 *    terminator is appended iff @p buflen is greater than the returned
 *    length, so truncated output is NOT NUL-terminated.
 *  - The output is complete and NUL-terminated iff the returned value is
 *    less than @p buflen. Truncation happens at code-point boundaries,
 *    so possibly fewer than @p buflen bytes are written.
 *
 * @param str    The UTF-16 input string.
 * @param size   Length of the string in UTF-16 code units.
 * @param outbuf Output buffer for the UTF-8 result. May be NULL (with
 *               @p buflen 0) to query the required length.
 * @param buflen Capacity of @p outbuf in bytes.
 * @return The number of bytes in the conversion result (excluding NUL
 *         terminator).
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_u16strn_to_str(
    const char16_t* str, size_t size, /* OPTIONAL */ char* outbuf, size_t buflen);

/**
 * @brief Convert a UTF-8 string to a UTF-32 string.
 *
 * Fills @p outbuf following the bounded-fill contract (shared by every
 * string-buffer API in this header):
 *  - Returns the number of char32_t units in the conversion result,
 *    EXCLUDING the NUL terminator.
 *  - If @p outbuf is NULL, nothing is written; @p buflen must be 0 and
 *    only the required length is returned.
 *  - Otherwise at most @p buflen char32_t units of the result are written.
 *    The NUL terminator is appended iff @p buflen is greater than the
 *    returned length, so truncated output is NOT NUL-terminated.
 *  - The output is complete and NUL-terminated iff the returned value is
 *    less than @p buflen.
 *
 * @param str    The UTF-8 input string.
 * @param outbuf Output buffer for the UTF-32 result. May be NULL (with
 *               @p buflen 0) to query the required length.
 * @param buflen Capacity of @p outbuf in char32_t units.
 * @return The number of char32_t units in the conversion result (excluding
 *         NUL terminator).
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_str_to_u32str(
    const char* str, /* OPTIONAL */ char32_t* outbuf, size_t buflen);

/**
 * @brief Convert a UTF-8 string (with explicit length) to a UTF-32 string.
 *
 * Fills @p outbuf following the bounded-fill contract (shared by every
 * string-buffer API in this header):
 *  - Returns the number of char32_t units in the conversion result,
 *    EXCLUDING the NUL terminator.
 *  - If @p outbuf is NULL, nothing is written; @p buflen must be 0 and
 *    only the required length is returned.
 *  - Otherwise at most @p buflen char32_t units of the result are written.
 *    The NUL terminator is appended iff @p buflen is greater than the
 *    returned length, so truncated output is NOT NUL-terminated.
 *  - The output is complete and NUL-terminated iff the returned value is
 *    less than @p buflen.
 *
 * @param str    The UTF-8 input string.
 * @param size   Length of the string in bytes.
 * @param outbuf Output buffer for the UTF-32 result. May be NULL (with
 *               @p buflen 0) to query the required length.
 * @param buflen Capacity of @p outbuf in char32_t units.
 * @return The number of char32_t units in the conversion result (excluding
 *         NUL terminator).
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_strn_to_u32str(
    const char* str, size_t size, /* OPTIONAL */ char32_t* outbuf, size_t buflen);

/**
 * @brief Convert a UTF-32 string to a UTF-8 string.
 *
 * Fills @p outbuf following the bounded-fill contract (shared by every
 * string-buffer API in this header):
 *  - Returns the number of bytes in the conversion result, EXCLUDING the
 *    NUL terminator.
 *  - If @p outbuf is NULL, nothing is written; @p buflen must be 0 and
 *    only the required length is returned.
 *  - Otherwise at most @p buflen bytes of the result are written. The NUL
 *    terminator is appended iff @p buflen is greater than the returned
 *    length, so truncated output is NOT NUL-terminated.
 *  - The output is complete and NUL-terminated iff the returned value is
 *    less than @p buflen. Truncation happens at code-point boundaries,
 *    so possibly fewer than @p buflen bytes are written.
 *
 * @param str    The UTF-32 input string.
 * @param outbuf Output buffer for the UTF-8 result. May be NULL (with
 *               @p buflen 0) to query the required length.
 * @param buflen Capacity of @p outbuf in bytes.
 * @return The number of bytes in the conversion result (excluding NUL
 *         terminator).
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_u32str_to_str(
    const char32_t* str, /* OPTIONAL */ char* outbuf, size_t buflen);

/**
 * @brief Convert a UTF-32 string (with explicit length) to a UTF-8 string.
 *
 * Fills @p outbuf following the bounded-fill contract (shared by every
 * string-buffer API in this header):
 *  - Returns the number of bytes in the conversion result, EXCLUDING the
 *    NUL terminator.
 *  - If @p outbuf is NULL, nothing is written; @p buflen must be 0 and
 *    only the required length is returned.
 *  - Otherwise at most @p buflen bytes of the result are written. The NUL
 *    terminator is appended iff @p buflen is greater than the returned
 *    length, so truncated output is NOT NUL-terminated.
 *  - The output is complete and NUL-terminated iff the returned value is
 *    less than @p buflen. Truncation happens at code-point boundaries,
 *    so possibly fewer than @p buflen bytes are written.
 *
 * @param str    The UTF-32 input string.
 * @param size   Length of the string in UTF-32 code units.
 * @param outbuf Output buffer for the UTF-8 result. May be NULL (with
 *               @p buflen 0) to query the required length.
 * @param buflen Capacity of @p outbuf in bytes.
 * @return The number of bytes in the conversion result (excluding NUL
 *         terminator).
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_u32strn_to_str(
    const char32_t* str, size_t size, /* OPTIONAL */ char* outbuf, size_t buflen);

/* ========== Raw UTF-8 Helpers ========== */

/*
 * Low-level UTF-8 / UTF-16 / UTF-32 conversion primitives.
 *
 * These are the raw building blocks used internally by woort. Unlike the
 * buffer-based woort_strn_to_* / woort_*strn_to_str family above (which write
 * into a caller-supplied buffer), several helpers here return freshly
 * malloc-allocated buffers that MUST be released with woort_free().
 */

 /** @brief Maximum byte length of a single UTF-8 code point. */
#define WOORT_UTF8MAXLEN 6
/** @brief Maximum unit length of a single UTF-16 code point. */
#define WOORT_UTF16MAXLEN 2

/**
 * @brief Length (in bytes) of the UTF-8 character starting at @p u8charp.
 * @param u8charp  Pointer to the first byte of the UTF-8 character.
 * @param bytelen  Number of bytes available at @p u8charp.
 * @return The length of the character in bytes (1 to WOORT_UTF8MAXLEN),
 *         or 0 if @p bytelen is 0.
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_u8charnlen(const char* u8charp, size_t bytelen);

/**
 * @brief Count the number of UTF-8 characters in a byte range.
 * @param u8str    Pointer to the first byte of the range.
 * @param bytelen  Length of the range in bytes.
 * @return The number of UTF-8 characters in the range.
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_u8strnlen(const char* u8str, size_t bytelen);

/**
 * @brief Inspect the first UTF-8 character in a byte range.
 * @param u8str       Pointer to the first byte of the range.
 * @param bytelen     Number of bytes available at @p u8str.
 * @param out_charsz  Receives the byte length of the character.
 * @return true if the character is well-formed, false if it is an invalid lead byte.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_u8strnchar(
    const char* u8str, size_t bytelen, size_t* out_charsz);

/**
 * @brief Advance @p from UTF-8 characters into @p u8str, returning the sub-pointer and remaining length.
 * @param u8str    Pointer to the first byte of the range.
 * @param bytelen  Length of the range in bytes.
 * @param from     Number of characters to advance.
 * @param out_len  Receives the remaining length in bytes after advancing.
 * @return Pointer into @p u8str at the @p from-th character.
 */
WOORT_NODISCARD WOORT_LIB_API const char* woort_u8substr(
    const char* u8str, size_t bytelen, size_t from, size_t* out_len);

/**
 * @brief Extract the UTF-8 substring [from, tail].
 * @param u8str    Pointer to the first byte of the range.
 * @param bytelen  Length of the range in bytes.
 * @param from     Zero-based character index of the first character.
 * @param tail     Zero-based character index of the last character (inclusive).
 * @param out_len  Receives the substring length in bytes (0 when @p tail
 *                 is before @p from).
 * @return Pointer into @p u8str at the start of the substring.
 */
WOORT_NODISCARD WOORT_LIB_API const char* woort_u8substrr(
    const char* u8str, size_t bytelen, size_t from, size_t tail, size_t* out_len);

/**
 * @brief Extract @p length UTF-8 characters starting at @p from.
 * @param u8str    Pointer to the first byte of the range.
 * @param bytelen  Length of the range in bytes.
 * @param from     Zero-based character index to start at.
 * @param length   Number of characters to extract.
 * @param out_len  Receives the substring length in bytes.
 * @return Pointer into @p u8str at the start of the substring.
 */
WOORT_NODISCARD WOORT_LIB_API const char* woort_u8substrn(
    const char* u8str, size_t bytelen, size_t from, size_t length, size_t* out_len);

/**
 * @brief Decode the UTF-8 character at @p u8charp into a code point.
 * @param u8charp  Pointer to the first byte of the UTF-8 character.
 * @param bytelen  Number of bytes available at @p u8charp.
 * @param out_c32  Receives the decoded code point.
 * @return The byte length consumed (0 if @p bytelen is 0).
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_u8combineu32(
    const char* u8charp, size_t bytelen, char32_t* out_c32);

/**
 * @brief Encode a Unicode code point as UTF-8.
 *
 * Writes at most WOORT_UTF8MAXLEN bytes into @p out_c8 and stores the number
 * of bytes written (1-6) in @p out_u8len. The full WOORT_UTF8MAXLEN range is
 * covered: code points up to U+7FFFFFFF encode as extended (5/6-byte) UTF-8,
 * mirroring what woort_u8combineu32 decodes. Code points above U+7FFFFFFF
 * are not representable and are replaced with U+FFFD (REPLACEMENT CHARACTER).
 * @param ch32      The code point to encode.
 * @param out_c8    Output buffer of at least WOORT_UTF8MAXLEN bytes.
 * @param out_u8len Receives the number of bytes written.
 */
WOORT_LIB_API void woort_u32exractu8(
    char32_t ch32, char out_c8[WOORT_UTF8MAXLEN], size_t* out_u8len);

/**
 * @brief Decode the UTF-8 character at @p u8charp into UTF-16.
 *
 * A supplementary code point (above U+FFFF) is emitted as a surrogate pair
 * of 2 units; every other code point fits in a single unit.
 * @param u8charp    Pointer to the first byte of the UTF-8 character.
 * @param bytelen    Number of bytes available at @p u8charp.
 * @param out_c16    Output buffer of at least WOORT_UTF16MAXLEN units.
 * @param out_u16len Receives the number of UTF-16 units written (1 or 2).
 * @return The byte length of the decoded character, or 0 if @p bytelen is 0
 *         (in which case @p out_u16len is set to 0).
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_u8combineu16(
    const char* u8charp, size_t bytelen,
    char16_t out_c16[WOORT_UTF16MAXLEN], size_t* out_u16len);

/**
 * @brief Encode the UTF-16 character at @p u16charp as UTF-8.
 *
 * A well-formed high+low surrogate pair is combined into a single
 * supplementary code point; any other unit (including an unpaired surrogate)
 * is encoded on its own.
 * @param u16charp  Pointer to the first UTF-16 unit of the character.
 * @param charcount Number of units available at @p u16charp.
 * @param out_c8    Output buffer of at least WOORT_UTF8MAXLEN bytes.
 * @param out_u8len Receives the number of bytes written (1-4).
 * @return The number of UTF-16 units consumed: 2 when a surrogate pair was
 *         combined, 1 otherwise, or 0 if @p charcount is 0.
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_u16exractu8(
    const char16_t* u16charp, size_t charcount,
    char out_c8[WOORT_UTF8MAXLEN], size_t* out_u8len);

/**
 * @brief Return true if @p ch is a UTF-16 high (leading) surrogate.
 * @param ch  The UTF-16 code unit to test.
 * @return true if @p ch is in [0xD800, 0xDBFF], false otherwise.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_u16hisurrogate(char16_t ch);

/**
 * @brief Return true if @p ch is a UTF-16 low (trailing) surrogate.
 * @param ch  The UTF-16 code unit to test.
 * @return true if @p ch is in [0xDC00, 0xDFFF], false otherwise.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_u16losurrogate(char16_t ch);

/**
 * @brief Escape a UTF-8 string into a quoted Woolang string literal.
 *
 * The returned buffer is malloc-allocated and must be freed with woort_free().
 *
 * @param u8str          The UTF-8 input string.
 * @param bytelen        Length of the input string in bytes.
 * @param force_unicode  If non-zero, always emit \uXXXX escapes for non-print
 *                       character.
 * @return NUL-terminated quoted string literal, or NULL on allocation failure.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ char* woort_u8enstring(
    const char* u8str, size_t bytelen, int force_unicode);

/**
 * @brief Unescape a Woolang string literal (with or without surrounding quotes).
 *
 * The returned buffer is malloc-allocated and must be freed with woort_free().
 *
 * @param enu8str_zero_term  NUL-terminated escaped string to decode; a
 *                           surrounding quote pair is optional.
 * @param out_len  Optional receiver for the decoded byte length.
 * @return NUL-terminated decoded string, or NULL on allocation failure.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ char* woort_u8destring(
    const char* enu8str_zero_term, /* OPTIONAL */ size_t* out_len);

/**
 * @brief Convert a UTF-8 string to a UTF-32 string.
 *
 * The returned buffer is malloc-allocated (count units + NUL) and must be
 * freed with woort_free().
 *
 * @param u8str    The UTF-8 input string.
 * @param bytelen  Length of the input string in bytes.
 * @param out_len  Receives the number of char32_t units written (excluding
 *                 the terminator).
 * @return The allocated UTF-32 string, or NULL on allocation failure.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ char32_t* woort_u8strtou32(
    const char* u8str, size_t bytelen, size_t* out_len);

/**
 * @brief Convert a UTF-32 string to a UTF-8 string.
 *
 * The returned buffer is malloc-allocated and must be freed with woort_free().
 *
 * @param u32charp  The UTF-32 input string.
 * @param u32len    Number of char32_t units in the input.
 * @param out_len   Receives the UTF-8 length in bytes (excluding the
 *                  terminator).
 * @return The allocated UTF-8 string, or NULL on allocation failure.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ char* woort_u32strtou8(
    const char32_t* u32charp, size_t u32len, size_t* out_len);

/**
 * @brief Convert a UTF-8 string to a UTF-16 string.
 *
 * The returned buffer is malloc-allocated and must be freed with woort_free().
 *
 * @param u8str    The UTF-8 input string.
 * @param bytelen  Length of the input string in bytes.
 * @param out_len  Receives the number of char16_t units written (excluding
 *                 the terminator).
 * @return The allocated UTF-16 string, or NULL on allocation failure.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ char16_t* woort_u8strtou16(
    const char* u8str, size_t bytelen, size_t* out_len);

/**
 * @brief Convert a UTF-16 string to a UTF-8 string.
 *
 * The returned buffer is malloc-allocated and must be freed with woort_free().
 *
 * @param u16charp  The UTF-16 input string.
 * @param u16len    Number of char16_t units in the input.
 * @param out_len   Receives the UTF-8 length in bytes (excluding the
 *                  terminator).
 * @return The allocated UTF-8 string, or NULL on allocation failure.
 */
WOORT_NODISCARD WOORT_LIB_API /* OPTIONAL */ char* woort_u16strtou8(
    const char16_t* u16charp, size_t u16len, size_t* out_len);

/**
 * @brief Count code units in a NUL-terminated UTF-16 string.
 * @param u16str  The NUL-terminated UTF-16 string.
 * @return The number of char16_t units before the terminator.
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_u16strcount(const char16_t* u16str);

/**
 * @brief Count code units in a NUL-terminated UTF-32 string.
 * @param u32str  The NUL-terminated UTF-32 string.
 * @return The number of char32_t units before the terminator.
 */
WOORT_NODISCARD WOORT_LIB_API size_t woort_u32strcount(const char32_t* u32str);

/**
 * @brief Return true if @p ch32 fits in a single UTF-16 unit (BMP).
 * @param ch32  The code point to test.
 * @return true if @p ch32 is at most 0xFFFF, false otherwise.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_u32isu16(char32_t ch32);

/**
 * @brief Get the Unicode code point at a character index in a UTF-8 string.
 * @param str     The UTF-8 string.
 * @param size    Length of the string in bytes.
 * @param index   Zero-based character index.
 * @param out_ch  Receives the Unicode code point on success.
 * @return true on success, false if @p index is out of range.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_u8stridx(
    const char* str, size_t size, size_t index, char32_t* out_ch);

/* ========== REPL support ========== */

/** @brief Opaque handle to a REPL printer that buffers serialized Woolang values and flushes them as UTF-8 text. */
typedef struct woort_REPLPrinter woort_REPLPrinter;

/** @brief Callback invoked by woort_REPLPrinter_flush() to deliver flushed UTF-8 text.
 *         Parameters are the NUL-terminated text buffer, its length in bytes (excluding the terminator),
 *         and the user pointer given as @p param to woort_REPLPrinter_create(). */
typedef void(*woort_REPLPrinter_ResultCallback)(const char*, size_t, void*);

/** @brief Outcome codes returned by woort_REPLPrinter_flush(). */
typedef enum woort_REPLPrinter_FlushResult
{
    WOORT_REPL_PRINTER_FLUSH_OK,      /**< @brief The buffered output was flushed successfully. */
    WOORT_REPL_PRINTER_FLUSH_NOTHING, /**< @brief Nothing to flush; the print buffer was empty. */

    WOORT_REPL_PRINTER_FLUSH_FAILED,  /**< @brief The flush failed (e.g. allocation failure). */

} woort_REPLPrinter_FlushResult;

/**
 * @brief Create a new REPL printer.
 * @param callback   Optional callback invoked on flush; if NULL, flushed text is written to stdout.
 * @param param      User pointer stored in the printer and passed back as the callback's third argument; never dereferenced.
 * @param out_printer Output handle receiving the newly created printer.
 * @return true on success, false on allocation failure.
 */
WOORT_NODISCARD WOORT_LIB_API bool woort_REPLPrinter_create(
    /* OPTIONAL */ woort_REPLPrinter_ResultCallback callback,
    /* OPTIONAL */ void* param,
    woort_REPLPrinter** out_printer);

/**
 * @brief Destroy a REPL printer and release all associated resources.
 * @param printer  The printer to destroy. Must not be NULL.
 */
WOORT_LIB_API void woort_REPLPrinter_destroy(woort_REPLPrinter* printer);

/**
 * @brief Flush the buffered output of a REPL printer.
 *
 * Writes the buffered UTF-8 text to the result callback (or stdout when no callback was set) and clears the buffer.
 * @param printer The printer whose buffer to flush.
 * @return A woort_REPLPrinter_FlushResult indicating the outcome of the flush.
 */
WOORT_NODISCARD WOORT_LIB_API woort_REPLPrinter_FlushResult woort_REPLPrinter_flush(
    woort_REPLPrinter* printer);

/* ========== ANSI Escape Code Macros ========== */

/**
 * @name ANSI Terminal Control
 * @brief Macros for ANSI escape code sequences.
 *
 * You can use these macros to specify ANSI_XXX as a wide character string.
 * NOTE: After use, you MUST re-define them as nothing to avoid collisions.
 * @{
 */

 /** @brief ANSI escape sequence introducer. */
#   define WOORT_ANSI_ESC "\033["
/** @brief ANSI sequence terminator. */
#   define WOORT_ANSI_END "m"
/** @brief Reset all attributes. */
#   define WOORT_ANSI_RST WOORT_ANSI_ESC "0m"
/** @brief Bold / increased intensity. */
#   define WOORT_ANSI_HIL WOORT_ANSI_ESC "1m"
/** @brief Faint / decreased intensity. */
#   define WOORT_ANSI_FAINT WOORT_ANSI_ESC "2m"
/** @brief Italic. */
#   define WOORT_ANSI_ITALIC WOORT_ANSI_ESC "3m"
/** @brief Underline. */
#   define WOORT_ANSI_UNDERLNE WOORT_ANSI_ESC "4m"
/** @brief No underline. */
#   define WOORT_ANSI_NUNDERLNE WOORT_ANSI_ESC "24m"
/** @brief Slow blink. */
#   define WOORT_ANSI_SLOW_BLINK WOORT_ANSI_ESC "5m"
/** @brief Fast blink. */
#   define WOORT_ANSI_FAST_BLINK WOORT_ANSI_ESC "6m"
/** @brief Inverse / reverse video. */
#   define WOORT_ANSI_INV WOORT_ANSI_ESC "7m"
/** @brief Conceal / fade. */
#   define WOORT_ANSI_FADE WOORT_ANSI_ESC "8m"

/** @name Foreground Colors */
/**@{*/
/** @brief Black foreground. */
#   define WOORT_ANSI_BLK WOORT_ANSI_ESC "30m"
/** @brief Gray foreground (bright black). */
#   define WOORT_ANSI_GRY WOORT_ANSI_ESC "1;30m"
/** @brief Red foreground. */
#   define WOORT_ANSI_RED WOORT_ANSI_ESC "31m"
/** @brief Bright red foreground. */
#   define WOORT_ANSI_HIR WOORT_ANSI_ESC "1;31m"
/** @brief Green foreground. */
#   define WOORT_ANSI_GRE WOORT_ANSI_ESC "32m"
/** @brief Bright green foreground. */
#   define WOORT_ANSI_HIG WOORT_ANSI_ESC "1;32m"
/** @brief Yellow foreground. */
#   define WOORT_ANSI_YEL WOORT_ANSI_ESC "33m"
/** @brief Bright yellow foreground. */
#   define WOORT_ANSI_HIY WOORT_ANSI_ESC "1;33m"
/** @brief Blue foreground. */
#   define WOORT_ANSI_BLU WOORT_ANSI_ESC "34m"
/** @brief Bright blue foreground. */
#   define WOORT_ANSI_HIB WOORT_ANSI_ESC "1;34m"
/** @brief Magenta foreground. */
#   define WOORT_ANSI_MAG WOORT_ANSI_ESC "35m"
/** @brief Bright magenta foreground. */
#   define WOORT_ANSI_HIM WOORT_ANSI_ESC "1;35m"
/** @brief Cyan foreground. */
#   define WOORT_ANSI_CLY WOORT_ANSI_ESC "36m"
/** @brief Bright cyan foreground. */
#   define WOORT_ANSI_HIC WOORT_ANSI_ESC "1;36m"
/** @brief White foreground. */
#   define WOORT_ANSI_WHI WOORT_ANSI_ESC "37m"
/** @brief Bright white foreground. */
#   define WOORT_ANSI_HIW WOORT_ANSI_ESC "1;37m"
/**@}*/

/** @name Background Colors */
/**@{*/
/** @brief Black background. */
#   define WOORT_ANSI_BBLK WOORT_ANSI_ESC "40m"
/** @brief Gray background (bright black). */
#   define WOORT_ANSI_BGRY WOORT_ANSI_ESC "1;40m"
/** @brief Red background. */
#   define WOORT_ANSI_BRED WOORT_ANSI_ESC "41m"
/** @brief Bright red background. */
#   define WOORT_ANSI_BHIR WOORT_ANSI_ESC "1;41m"
/** @brief Green background. */
#   define WOORT_ANSI_BGRE WOORT_ANSI_ESC "42m"
/** @brief Bright green background. */
#   define WOORT_ANSI_BHIG WOORT_ANSI_ESC "1;42m"
/** @brief Yellow background. */
#   define WOORT_ANSI_BYEL WOORT_ANSI_ESC "43m"
/** @brief Bright yellow background. */
#   define WOORT_ANSI_BHIY WOORT_ANSI_ESC "1;43m"
/** @brief Blue background. */
#   define WOORT_ANSI_BBLU WOORT_ANSI_ESC "44m"
/** @brief Bright blue background. */
#   define WOORT_ANSI_BHIB WOORT_ANSI_ESC "1;44m"
/** @brief Magenta background. */
#   define WOORT_ANSI_BMAG WOORT_ANSI_ESC "45m"
/** @brief Bright magenta background. */
#   define WOORT_ANSI_BHIM WOORT_ANSI_ESC "1;45m"
/** @brief Cyan background. */
#   define WOORT_ANSI_BCLY WOORT_ANSI_ESC "46m"
/** @brief Bright cyan background. */
#   define WOORT_ANSI_BHIC WOORT_ANSI_ESC "1;46m"
/** @brief White background. */
#   define WOORT_ANSI_BWHI WOORT_ANSI_ESC "47m"
/** @brief Bright white background. */
#   define WOORT_ANSI_BHIW WOORT_ANSI_ESC "1;47m"
/**@}*/

/** @} */ /* end ANSI Terminal Control group */

/** @brief Backward-compatible aliases for the original ANSI macro names. */
#   define ANSI_ESC WOORT_ANSI_ESC
#   define ANSI_END WOORT_ANSI_END
#   define ANSI_RST WOORT_ANSI_RST
#   define ANSI_HIL WOORT_ANSI_HIL
#   define ANSI_FAINT WOORT_ANSI_FAINT
#   define ANSI_ITALIC WOORT_ANSI_ITALIC
#   define ANSI_UNDERLNE WOORT_ANSI_UNDERLNE
#   define ANSI_NUNDERLNE WOORT_ANSI_NUNDERLNE
#   define ANSI_SLOW_BLINK WOORT_ANSI_SLOW_BLINK
#   define ANSI_FAST_BLINK WOORT_ANSI_FAST_BLINK
#   define ANSI_INV WOORT_ANSI_INV
#   define ANSI_FADE WOORT_ANSI_FADE
#   define ANSI_BLK WOORT_ANSI_BLK
#   define ANSI_GRY WOORT_ANSI_GRY
#   define ANSI_RED WOORT_ANSI_RED
#   define ANSI_HIR WOORT_ANSI_HIR
#   define ANSI_GRE WOORT_ANSI_GRE
#   define ANSI_HIG WOORT_ANSI_HIG
#   define ANSI_YEL WOORT_ANSI_YEL
#   define ANSI_HIY WOORT_ANSI_HIY
#   define ANSI_BLU WOORT_ANSI_BLU
#   define ANSI_HIB WOORT_ANSI_HIB
#   define ANSI_MAG WOORT_ANSI_MAG
#   define ANSI_HIM WOORT_ANSI_HIM
#   define ANSI_CLY WOORT_ANSI_CLY
#   define ANSI_HIC WOORT_ANSI_HIC
#   define ANSI_WHI WOORT_ANSI_WHI
#   define ANSI_HIW WOORT_ANSI_HIW
#   define ANSI_BBLK WOORT_ANSI_BBLK
#   define ANSI_BGRY WOORT_ANSI_BGRY
#   define ANSI_BRED WOORT_ANSI_BRED
#   define ANSI_BHIR WOORT_ANSI_BHIR
#   define ANSI_BGRE WOORT_ANSI_BGRE
#   define ANSI_BHIG WOORT_ANSI_BHIG
#   define ANSI_BYEL WOORT_ANSI_BYEL
#   define ANSI_BHIY WOORT_ANSI_BHIY
#   define ANSI_BBLU WOORT_ANSI_BBLU
#   define ANSI_BHIB WOORT_ANSI_BHIB
#   define ANSI_BMAG WOORT_ANSI_BMAG
#   define ANSI_BHIM WOORT_ANSI_BHIM
#   define ANSI_BCLY WOORT_ANSI_BCLY
#   define ANSI_BHIC WOORT_ANSI_BHIC
#   define ANSI_BWHI WOORT_ANSI_BWHI
#   define ANSI_BHIW WOORT_ANSI_BHIW

/* ---------------------------- */

/**
 * @brief Define WOORT_API for dllexport.
 *
 * This definition is only active after the public API declarations are closed,
 * and is used by the woolang implementation source files.
 */
#ifdef _WIN32
#   ifdef __cplusplus
#       define WOORT_API extern "C" WOORT_EXPORT
#   else
#       define WOORT_API WOORT_EXPORT
#   endif
#else
#   ifdef __cplusplus
#       define WOORT_API extern "C"
#   else
#       define WOORT_API WOORT_EXPORT
#   endif
#endif

#ifdef __cplusplus
}
#endif /* __cplusplus */

#endif /* WOORT_MSVC_RC_INCLUDE */
