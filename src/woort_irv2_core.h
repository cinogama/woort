#pragma once

/*
 * woort_irv2_core.h
 *
 * IRv2 的内部表示：编译器、函数、基本块、值与指令。
 * 公共接口见 include/woort_irv2.h。构建这些结构的 API 在 woort_irv2.c；
 * finish()（校验、变量提升、操作数窗口规划、lowering 到 LIR）在 woort_irv2_lower.c。
 */

#include "woort.h"
#include "woort_ir.h"

#include "woort_irv2.h"

#include "woort_ir_srcloc.h"
#include "woort_linklist.h"
#include "woort_vector.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ========== 常量 ========== */

/*
 * 常量的种类，同时决定 finish 时填写常量池的接口：
 * INT / BOOL / NIL → set_const_int（NIL 存的是零字），REAL → set_const_real，STRING → set_const_buffer，
 * 装箱的标量 → set_const_box_*，STRUCT → set_const_struct，
 * 函数与闭包 → set_const_script_function / set_const_script_closure，
 * 原生函数 → set_const_extern_function / set_const_extern_closure。
 */
typedef enum woort_IRv2ConstKind_t
{
    WOORT_IRV2_CONST_INT,
    WOORT_IRV2_CONST_BOOL,
    WOORT_IRV2_CONST_NIL,       /* 零字；装箱就是它自己 */
    WOORT_IRV2_CONST_REAL,
    WOORT_IRV2_CONST_STRING,
    WOORT_IRV2_CONST_BOX_INT,
    WOORT_IRV2_CONST_BOX_REAL,
    WOORT_IRV2_CONST_BOX_BOOL,
    WOORT_IRV2_CONST_STRUCT,    /* 成员是常量表里的下标 */
    WOORT_IRV2_CONST_FUNCTION,  /* 脚本函数的入口地址：近调用的目标 */
    WOORT_IRV2_CONST_CLOSURE,   /* 脚本函数的闭包：作为值、模板与导出使用 */
    WOORT_IRV2_CONST_NATIVE,        /* 原生函数：近调用的目标，不是值 */
    WOORT_IRV2_CONST_NATIVE_CLOSURE, /* 原生函数的闭包：作为值 */
    WOORT_IRV2_CONST_CLOSURE_AT,     /* 别的 CodeEnv 里函数的闭包：按字节码地址 */

} woort_IRv2ConstKind_t;

typedef struct woort_IRv2Constant_t
{
    woort_IRv2ConstKind_t m_kind;
    woort_IRv2Type m_type;  /* 值的 IRv2 类型；原生函数常量不是值，没有类型（0） */
    uint32_t m_pool_index;  /* 常量池下标，即常量表里的下标 */

    /* 去重用的哈希：种类加上值的全部字节 */
    uint64_t m_hash;
    union
    {
        woort_Int m_int;    /* INT / BOOL / NIL / BOX_INT / BOX_BOOL */
        woort_Real m_real;  /* REAL / BOX_REAL */
        struct
        {
            /* OPTIONAL: m_length == 0 */ void* m_data;
            size_t m_length;
        } m_string;
        struct
        {
            uint32_t m_count;
            /* OPTIONAL: m_count == 0 */ uint32_t* m_members;
        } m_struct;
        const woort_IRv2Function* m_function;                /* FUNCTION / CLOSURE */
        struct
        {
            woort_NativeFunction m_function;            /* NATIVE / NATIVE_CLOSURE */
            /* OPTIONAL */ const char* m_library_name;  /* 字符串池里的 */
            /* OPTIONAL */ const char* m_symbol_name;
        } m_native;
        const woort_Bytecode* m_address;                /* CLOSURE_AT */
    };

    /*
     * 交给调用方的值；常量由编译器独占，在所有函数里通用。
     * 近调用的目标常量、闭包常量没有值：闭包的值记在函数的 m_closure_value 上
     */
    /* OPTIONAL */ const woort_IRv2Value* m_value;

    /* OPTIONAL: 同一个常量的 DYN 视图——装箱就是原件的常量（NIL、STRING、STRUCT、闭包）经 woort_IRv2_const_box
     * 得到的值：同一个常量池槽，值的类型是 DYN，按需创建 */
    const woort_IRv2Value* m_dyn_value;

} woort_IRv2Constant_t;

/* ========== 值 ========== */

/*
 * 值的种类。只有值才有类型：展开值、不返回值的调用的结果都不是值，它们没有类型（m_type 为 0，不读），
 * 也不能当操作数（_woort_IRv2_use 按种类断言）。IRv2 的类型只有运行时实际存在的那些，
 * 没有表示「无值」的类型。
 */
typedef enum woort_IRv2ValueKind_t
{
    WOORT_IRv2_VALUE_CONST,         /* 常量，m_function 为 NULL */
    WOORT_IRv2_VALUE_PARAM,         /* 函数参数 */
    WOORT_IRv2_VALUE_CAPTURE,       /* 捕获值 */
    WOORT_IRv2_VALUE_BLOCK_PARAM,   /* 块参数：声明的，或变量提升时生成的 */
    WOORT_IRv2_VALUE_RESULT,        /* 指令的结果 */
    WOORT_IRv2_VALUE_NO_RESULT,     /* 不返回值的调用的结果：不是值，只是这条调用的身份（内联链的键） */
    WOORT_IRv2_VALUE_VAR_REF,       /* 变量读取：提升时解析成对应的值；调试模式读变量的寄存器 */
    WOORT_IRv2_VALUE_SPREAD,        /* woort_IRv2_spread：不是值，只出现在实参或元素列表里 */
    WOORT_IRv2_VALUE_SPREAD_REST,   /* woort_IRv2_spread_rest：同上 */
    WOORT_IRv2_VALUE_SPREAD_STRUCT, /* woort_IRv2_spread_struct：同上 */
    WOORT_IRv2_VALUE_NEVER_READ,    /* 不会被读到的值：自己的类型，没有定义点；lowering 时是零字 */
    WOORT_IRv2_VALUE_DEAD,          /* 已被折叠、传播或参数削减替换并退场的旧值 */

} woort_IRv2ValueKind_t;

/* woort_IRv2Value::m_flags */
#define WOORT_IRV2_VALUE_SPREAD_BOXED 0x01 /* SPREAD / SPREAD_REST：元素以 DYN 装箱传入 */
#define WOORT_IRV2_VALUE_HAS_LIR      0x02 /* lowering：m_lir 已经确定 */
#define WOORT_IRV2_VALUE_SUNK         0x04 /* lowering：结果直接写进窗口槽，没有自己的寄存器 */
#define WOORT_IRV2_VALUE_DIRECT       0x08 /* lowering：结果直接写进块参数的寄存器，m_extra 是那个参数 */
#define WOORT_IRV2_VALUE_SNAPSHOT     0x10 /* lowering（调试模式）：变量读取在读取点读出来，m_lir 是读出来的值 */

/*
 * 调试模式的变量读取直接读变量独占的寄存器（m_lir 就是它）；读取点之后、某个用途之前寄存器会被改写的
 * 读取另设有 SNAPSHOT：m_lir 是发射到读取位置时从寄存器里读出来的值，使用处读的是它。
 */

struct woort_IRv2Value
{
    woort_IRv2ValueKind_t m_kind;
    woort_IRv2Type m_type; /* 值的类型；展开值与不返回值的调用的结果（NO_RESULT）不是值，没有类型（0），不读 */
    uint8_t m_flags;     /* 掩码：WOORT_IRV2_VALUE_* */

    /* 被用作操作数的次数 */
    uint32_t m_use_count;

    /* 其中作为 cond_br 条件的次数：比较与分支融合的依据 */
    uint32_t m_cond_use_count;

    /*
     * CONST：常量表里的下标；
     * PARAM / CAPTURE / BLOCK_PARAM：所在位置；
     * SPREAD / SPREAD_REST / SPREAD_STRUCT：展开出的值的个数；
     * VAR_REF（调试模式，直接读寄存器的）：本块里读取点之后对变量的第一次写的位置，没有则 UINT32_MAX
     */
    uint32_t m_index;

    /* 所属函数；常量为 NULL */
    /* OPTIONAL */ woort_IRv2Function* m_function;

    /* RESULT：定义它的指令；BLOCK_PARAM：参数所在的块 */
    /* OPTIONAL */ woort_IRv2Block* m_def_block;
    uint32_t m_def_op;

    /*
     * VAR_REF：读的变量；BLOCK_PARAM（变量提升生成的）：所属的变量，出 SSA 据此让同一个变量的
     * 两个块参数在互不干扰时共用寄存器；
     * SPREAD_REST：它的元素个数（由消费它的指令定义）；SPREAD_STRUCT：字段展开方式数组；
     * RESULT（DIRECT）：结果直接写进的块参数；其余为 NULL
     */
    /* OPTIONAL */ const void* m_extra;

    /* SPREAD*：被展开的向量或结构体 */
    /* OPTIONAL */ const woort_IRv2Value* m_a;

    /* lowering：对应的 LIR 值（寄存器、参数、捕获、常量，或直写的目标） */
    /* OPTIONAL */ woort_IRValue* m_lir;

    /* PARAM / CAPTURE：调试信息里的名字（woort_IRv2_set_debug_name），其余的值为 NULL */
    /* OPTIONAL */ const char* m_debug_name;

    /* lowering：块参数在活性分析里的下标（出 SSA 用），其余的值为 0 */
    uint32_t m_live;

};

/* ========== 指令 ========== */

typedef enum woort_IRv2OpKind_t
{
    /* 变量。读变量不是指令：woort_IRv2_load_var() 只给出一个 VAR_REF 值 */
    WOORT_IRV2_OP_STORE_VAR,

    /* 静态存储与内存 */
    WOORT_IRV2_OP_LOAD,
    WOORT_IRV2_OP_STORE,
    WOORT_IRV2_OP_MKPVALUE,
    WOORT_IRV2_OP_LOADPVALUE,
    WOORT_IRV2_OP_STOREPVALUE,

    /* 运算 */
    WOORT_IRV2_OP_ADD,
    WOORT_IRV2_OP_SUB,
    WOORT_IRV2_OP_MUL,
    WOORT_IRV2_OP_DIV,
    WOORT_IRV2_OP_MOD,
    WOORT_IRV2_OP_NEG,

    /* 比较与逻辑 */
    WOORT_IRV2_OP_CMP,
    WOORT_IRV2_OP_AND,
    WOORT_IRV2_OP_OR,
    WOORT_IRV2_OP_NOT,

    /* 转换与动态类型 */
    WOORT_IRV2_OP_COPY,
    WOORT_IRV2_OP_CAST,
    WOORT_IRV2_OP_UNBOX,
    WOORT_IRV2_OP_CHECK,
    WOORT_IRV2_OP_ASSERT_TYPE,

    /* 索引 */
    WOORT_IRV2_OP_GET,
    WOORT_IRV2_OP_SET,
    WOORT_IRV2_OP_SET_OR_INSERT,

    /* 容器 */
    WOORT_IRV2_OP_MKVEC,
    WOORT_IRV2_OP_MKMAP,
    WOORT_IRV2_OP_MKSTRUCT,
    WOORT_IRV2_OP_MKUNION,
    /* 内部指令，由内置调用替换插槽产生（woort_irv2_builtin_call.c）：容器的长度（结果 INT）与是否为空（结果 BOOL），
       以及整数位运算 BIT_*（结果 INT，移位量取低 6 位） */
    WOORT_IRV2_OP_LEN,
    WOORT_IRV2_OP_EMPTY,
    WOORT_IRV2_OP_BIT_OR,
    WOORT_IRV2_OP_BIT_AND,
    WOORT_IRV2_OP_BIT_XOR,
    WOORT_IRV2_OP_BIT_NOT,
    WOORT_IRV2_OP_BIT_SHL,
    WOORT_IRV2_OP_BIT_SHR,
    WOORT_IRV2_OP_BIT_ASHR,

    /* 调用与闭包 */
    WOORT_IRV2_OP_CALL,
    WOORT_IRV2_OP_CALL_VALUE,
    WOORT_IRV2_OP_CALL_NATIVE,
    WOORT_IRV2_OP_MKCLOSURE,
    WOORT_IRV2_OP_PACKARGS,

    /* 原子操作 */
    WOORT_IRV2_OP_ALOAD,
    WOORT_IRV2_OP_ASTORE,
    WOORT_IRV2_OP_CAS,

    /* 一次性初始化 */
    WOORT_IRV2_OP_ONCE,

    /* 陷阱 */
    WOORT_IRV2_OP_PANIC,
    WOORT_IRV2_OP_DEBUGTRAP,

} woort_IRv2OpKind_t;

/*
 * 指令。按种类使用操作数：
 *
 *   STORE_VAR    m_a = 值，m_extra = 变量
 *   LOAD         m_result，m_aux = 槽；STORE  m_aux = 槽，m_a = 值
 *   MKPVALUE     m_result，m_a；LOADPVALUE  m_result，m_a = 指针，m_type = 值的类型
 *   STOREPVALUE  m_a = 指针，m_b = 值
 *   ADD..MOD     m_result，m_a，m_b；NEG  m_result，m_a
 *   CMP          m_result，m_a，m_b，m_predicate；AND / OR  m_result，m_a，m_b；NOT  m_result，m_a
 *   COPY         m_result，m_a = 源值（按位复制，结果类型可与源不同）
 *   CAST         m_result，m_a，m_type = 目标类型
 *   UNBOX        m_result，m_a，m_type；CHECK  同；ASSERT_TYPE  m_a，m_type
 *   GET          m_result，m_a = 容器，m_b = 下标（STRUCT 用 m_immediate = 字段号，m_b 为 NULL）
 *   SET / SET_OR_INSERT  m_a = 容器，m_b = 下标（STRUCT 同 GET），m_c = 值
 *   LEN          m_result，m_a = 容器；EMPTY  同（lowering 按容器的类型选指令）
 *   BIT_OR 等    m_result，m_a，m_b（整数位运算）；BIT_NOT  m_result，m_a
 *   MKVEC / MKMAP / MKSTRUCT / MKCLOSURE / CALL*   m_result，m_args[0..m_argc)，见下
 *   MKUNION      m_result，m_a = 负载，m_immediate = 标签
 *   PACKARGS     m_result
 *   ALOAD        m_result，m_aux = 槽；ASTORE  m_aux = 槽，m_a = 值
 *   CAS          m_result，m_aux = 槽，m_a = expected，m_b = desired
 *   ONCE         m_aux = 标志槽，m_target = 目标块
 *   PANIC        m_a = 消息；DEBUGTRAP 无
 *
 * 调用与构造从 m_args 读取值的列表；MKCLOSURE 的 m_aux 是模板函数，
 * CALL 的 m_aux 是被调函数，CALL_NATIVE 的 m_aux 是 woort_IRv2Native。
 */
typedef struct woort_IRv2Op_t
{
    woort_IRv2OpKind_t m_kind;
    woort_IRv2Type m_type;              /* 需要一个类型参数的指令 */
    woort_IRv2Predicate m_predicate;    /* CMP */

    /* 源码位置在所属函数 m_source_locations 里的下标，无源码信息时为 WOORT_SRCLOC_INVALID_INDEX */
    uint32_t m_srcloc;

    /* 调用与构造：本指令之前最近一条调用 / 构造，以及最近一条可能写内存或陷入的指令在块内的下标，没有则 UINT32_MAX */
    uint32_t m_prev_consumer;
    uint32_t m_prev_effect;

    /* 展开出的值的总个数；含运行期展开（个数到运行时才知道）时为 UINT32_MAX */
    uint32_t m_static_count;

    /* 按指令种类使用（见上），没有的为 NULL */
    /* OPTIONAL */ woort_IRv2Value* m_result;
    /* OPTIONAL */ const woort_IRv2Value* m_a;
    /* OPTIONAL */ const woort_IRv2Value* m_b;
    /* OPTIONAL */ const woort_IRv2Value* m_c;

    /* OPTIONAL */ const void* m_aux;

    uint32_t m_immediate;

    /* OPTIONAL: m_argc == 0 */ const woort_IRv2Value* const* m_args;
    uint32_t m_argc;

    /* OPTIONAL: m_argc2 == 0 */ const woort_IRv2Value* const* m_args2;
    uint32_t m_argc2;

    /* OPTIONAL */ woort_IRv2Block* m_target;      /* ONCE */
    /* OPTIONAL */ woort_IRv2Block* m_if_true;     /* COND_BR */
    /* OPTIONAL */ woort_IRv2Block* m_if_false;    /* COND_BR */

} woort_IRv2Op_t;

/* 块的终结指令 */
typedef enum woort_IRv2Terminator_t
{
    WOORT_IRv2_TERM_NONE,
    WOORT_IRv2_TERM_BR,
    WOORT_IRv2_TERM_COND_BR,
    WOORT_IRv2_TERM_RET,

} woort_IRv2Terminator_t;

/* ========== 块 ========== */

struct woort_IRv2Block
{
    woort_IRv2Function* m_function;

    /* 在函数块列表里的下标 */
    uint32_t m_index;

    /* 参数：声明的在前，变量提升时追加的在后 */
    woort_Vector_t /* woort_IRv2Value* */ m_params;

    woort_Vector_t /* woort_IRv2Op_t */ m_ops;

    /*
     * 终结指令（不是 m_ops 里的指令）：
     *   BR        m_target，m_args[0..m_argc)
     *   COND_BR   m_a = 条件，m_if_true 与 m_args / m_argc，m_if_false 与 m_args2 / m_argc2
     *   RET       m_a = 返回值（函数不返回值时为 NULL）
     */
    woort_IRv2Terminator_t m_terminator;
    woort_IRv2Op_t m_term;

    /* 最近一条调用 / 构造、最近一条可能写内存的指令在 m_ops 里的下标，没有则 UINT32_MAX */
    uint32_t m_last_consumer;
    uint32_t m_last_effect;

    /* lowering */
    /* OPTIONAL */ woort_IRLabel* m_lir_label;
};

/* ========== 变量 / 静态存储槽 / 原生函数 ========== */

struct woort_IRv2Variable
{
    woort_IRv2Function* m_function;
    woort_IRv2Type m_type;
    uint32_t m_index; /* 在函数变量表里的下标 */

    /* OPTIONAL */ const char* m_name;

    /* lowering：调试模式下变量独占的寄存器 */
    /* OPTIONAL */ woort_IRValue* m_home;
};

struct woort_IRv2Global
{
    woort_IRv2Compiler* m_compiler;
    woort_IRv2Type m_type;
    uint32_t m_index; /* 静态存储区的下标，即创建顺序 */

    /* OPTIONAL */ const char* m_name;
};

/* 函数的内联标注 woort_IRv2InlineMode 在公共头里（include/woort_irv2.h） */

struct woort_IRv2Native
{
    woort_IRv2Compiler* m_compiler;
    bool m_returns_value;          /* 返回一个值；为假时没有返回类型，m_return_type 不读 */
    woort_IRv2Type m_return_type;  /* 返回值的类型 */
    uint32_t m_pool_index; /* 原生函数常量在常量池里的下标 */
};

/* ========== 函数 ========== */

struct woort_IRv2Function
{
    woort_IRv2Compiler* m_compiler;

    /* OPTIONAL */ const char* m_name;

    bool m_variadic;
    bool m_returns_value;           /* 返回一个值；为假时没有返回类型，m_return_type 不读 */
    woort_IRv2Type m_return_type;   /* 返回值的类型 */
    bool m_exported;
    bool m_used_as_template;        /* 被 mk_closure 当作模板：finish 时要给它分配闭包常量 */
    woort_IRv2InlineMode m_inline;  /* 调用方对它的内联标注 */
    uint32_t m_param_count;
    uint32_t m_captured_count;

    /* 在编译器函数表里的下标 */
    uint32_t m_index;

    /* 参数与捕获值的类型数组（长度分别是 m_param_count、m_captured_count） */
    /* OPTIONAL: m_param_count == 0 */ woort_IRv2Type* m_param_types;
    /* OPTIONAL: m_captured_count == 0 */ woort_IRv2Type* m_captured_types;

    /* OPTIONAL: 没有导出时 */ const char* m_export_name;

    /* 块，按排布顺序；第一个是入口块 */
    woort_Vector_t /* woort_IRv2Block* */ m_blocks;

    /* 值、块、变量的池；LinkList 保证地址稳定 */
    woort_LinkList_t /* woort_IRv2Value */ m_values;
    woort_LinkList_t /* woort_IRv2Block */ m_block_pool;
    woort_LinkList_t /* woort_IRv2Variable */ m_variable_pool;
    uint32_t m_variable_count;

    /* 源码位置 */
    woort_SourceLocationStack_t m_srcloc_stack;
    woort_Vector_t /* woort_SourceLocation */ m_source_locations;

    /* lowering */
    /* OPTIONAL */ woort_IRFunction* m_lir;
    /* OPTIONAL: m_param_count == 0 */ woort_IRv2Value** m_param_values;
    /* OPTIONAL: m_captured_count == 0 */ woort_IRv2Value** m_capture_values;

    /* OPTIONAL: lowering 留给变量位置表的注记（woort_irv2_debugloc.c），LIR 的 finish 用完，随函数释放 */
    struct woort_IRv2DebugInfo_t* m_debug;

    /*
     * 函数的两种常量，下标都是常量表里的：
     * - 近调用的目标（函数入口地址），lowering 需要时才创建；
     * - 闭包（作为值、模板、导出）：woort_IRv2_const_closure() 建值时就分配常量池槽，
     *   结构常量要记成员的下标，成员可以是闭包；没有建过值的导出、模板与入口函数
     *   在 finish 时补上。
     */
    uint32_t m_raw_const;      /* UINT32_MAX：没有 */
    uint32_t m_closure_const;  /* UINT32_MAX：没有 */
    /* OPTIONAL */ const woort_IRv2Value* m_closure_value;
};

/* ========== 编译器 ========== */

struct woort_IRv2Compiler
{
    /*
     * 调试等级（公共接口的 woort_IRv2DebugLevel）：finish 往 CodeEnv 里记多少调试信息。
     * 构造时就定下来，WOORT_IRv2_DEBUG_DEFAULT 在那里换成运行期设置，之后不再是它。
     * 只决定记什么：函数名、源码位置、变量位置表、调试名、静态变量名；不改指令。
     */
    woort_IRv2DebugLevel m_debug_level;
    bool m_debug_variables;
    bool m_finished;

    /* OPTIONAL */ woort_IRv2Function* m_entry;

    woort_Vector_t /* woort_IRv2Function* */ m_functions;
    woort_Vector_t /* woort_IRv2Global* */ m_globals;

    /* 常量表，下标即常量池下标 */
    woort_Vector_t /* woort_IRv2Constant_t */ m_constants;

    /* 常量表里参与去重的条数 */
    uint32_t m_interned_count;

    /* 去重表之外单独分配的对象：woort_IRv2_native() 的句柄 */
    woort_Vector_t /* woort_IRv2Native* */ m_natives;

    /* 常量去重：开放寻址，存常量表下标 + 1，0 为空；容量是 2 的幂 */
    woort_Vector_t /* uint32_t */ m_const_slots;

    /* 名字与源码路径的字符串池 */
    woort_StringPool_t m_strings;

    /* finish 期间：lowering 的目标 */
    /* OPTIONAL */ woort_IRCompiler* m_lir;

    /* finish 的产物；之后 m_lir 里各函数的地址都要经它查询 */
    /* OPTIONAL */ woort_CodeEnv* m_cenv;
};

/* ========================================================================
 * 构建侧的内部接口（woort_irv2.c）
 * ======================================================================== */

/* 常量表里下标为 index 的常量 */
WOORT_NODISCARD const woort_IRv2Constant_t* _woort_IRv2_constant_at(
    const woort_IRv2Compiler* c,
    uint32_t index);

/*
 * 得到 function 的近调用目标常量（常量池里放函数入口地址），没有则新建。
 * 返回 UINT32_MAX 表示 OOM。
 */
WOORT_NODISCARD uint32_t _woort_IRv2_function_raw_const(
    woort_IRv2Compiler* c,
    const woort_IRv2Function* function);

/*
 * 在 f 里创建一个值。def_block / def_op / m_index 等由调用方按种类填写。
 * 不是值的种类（展开值、NO_RESULT）没有类型，type 传 0。
 * 返回 NULL 表示 OOM。
 */
WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* _woort_IRv2_new_value(
    woort_IRv2Function* f,
    woort_IRv2ValueKind_t kind,
    woort_IRv2Type type);

/*
 * 在 f 里声明一个变量（不带名字）。finish 之后（m_finished 为真）公共接口不再允许建变量，
 * 内联器用这个给克隆进来的指令建变量。
 */
WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Variable* _woort_IRv2_new_variable(
    woort_IRv2Function* f,
    woort_IRv2Type type);

/*
 * 类型在枚举范围之内：IRv2 的类型只有运行时实际存在的那些。
 * 公共接口收到的类型、以及当作操作数的值的类型，都经过它；Release 构建不检查。
 */
void _woort_IRv2_check_type(woort_IRv2Type type);

/*
 * 记一次对 value 的使用。value 属于另一个函数、不是值（展开值、
 * 不返回值的调用的结果）、类型越界，都是误用。
 */
void _woort_IRv2_use(
    const woort_IRv2Function* f,
    const woort_IRv2Value* value);

/*
 * 把一条指令（terminator 为 WOORT_IRv2_TERM_NONE 时是普通指令，否则是块的终结指令）
 * 的全部操作数追加到 out（元素为 const woort_IRv2Value*）：展开值给被展开的容器。
 * 返回 false 表示 OOM。
 */
WOORT_NODISCARD bool _woort_IRv2_operands(
    const woort_IRv2Op_t* op,
    woort_IRv2Terminator_t terminator,
    woort_Vector_t* out);

/*
 * 一条指令（或终结指令）读 value 的次数（操作数里出现几次）。operands 是调用方的缓冲区，
 * 会被清空。返回 -1 表示 OOM。
 */
WOORT_NODISCARD int _woort_IRv2_count_reads(
    const woort_IRv2Op_t* op,
    woort_IRv2Terminator_t terminator,
    const woort_IRv2Value* value,
    woort_Vector_t* operands);

/* 块列表里第 i 个块（下标必须有效） */
WOORT_NODISCARD woort_IRv2Block* _woort_IRv2_block_at(
    const woort_IRv2Function* f,
    uint32_t i);

/* 块里第 i 条指令 */
WOORT_NODISCARD const woort_IRv2Op_t* _woort_IRv2_op_at(
    const woort_IRv2Block* b,
    size_t i);

/* 块里第 i 条指令，可写的（改指令不改块） */
WOORT_NODISCARD woort_IRv2Op_t* _woort_IRv2_op_at_mutable(
    const woort_IRv2Block* b,
    size_t i);

/*
 * 往块里追加一条指令并清零，填好种类、源码位置，以及它之前的调用与内存写位置。
 * 块已经终结时 assert。返回 NULL 表示 OOM。
 */
WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Op_t* _woort_IRv2_emit(
    woort_IRv2Block* b,
    woort_IRv2OpKind_t kind);

/* 创建一个块但不放进函数的块列表；返回 NULL 表示 OOM */
WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Block* _woort_IRv2_new_block(
    woort_IRv2Function* f,
    /* OPTIONAL: param_count == 0 */ const woort_IRv2Type* param_types,
    uint32_t param_count);

/* 把值列表复制一份留给指令自己持有；count 为 0 时 *out_copy 为 NULL */
WOORT_NODISCARD bool _woort_IRv2_copy_args(
    /* OPTIONAL: count == 0 */ const woort_IRv2Value* const* args,
    uint32_t count,
    const woort_IRv2Value* const** out_copy);

/* 当前栈顶源码位置在 f->m_source_locations 里的下标（去重），栈为空时为 WOORT_SRCLOC_INVALID_INDEX */
WOORT_NODISCARD uint32_t _woort_IRv2_current_srcloc(
    woort_IRv2Function* f);

/* 指令是否是消费指令：从操作数窗口读值的调用与构造 */
WOORT_NODISCARD bool _woort_IRv2_is_consumer(woort_IRv2OpKind_t kind);

/* 是否是展开值（静态向量展开、运行期向量展开或结构体展开） */
WOORT_NODISCARD bool _woort_IRv2_is_spread(const woort_IRv2Value* value);

/*
 * 指令是否可能写内存或者陷入。下沉的定义不能跨过这样的指令：
 * 调用的先后不能变，陷入之前已经发生的副作用也不能变。
 */
WOORT_NODISCARD bool _woort_IRv2_is_barrier(const woort_IRv2Op_t* op);

/* 在不产生字节码的表示层上等价的类型转换（BOOL -> INT，GC 引用 / NIL -> DYN，同类型） */
WOORT_NODISCARD bool _woort_IRv2_cast_is_free(
    woort_IRv2Type from,
    woort_IRv2Type to);

/*
 * 追加一条内部复制指令 WOORT_IRV2_OP_COPY，结果类型为 type（可与源不同，按位复制）。
 * 返回 NULL 表示 OOM
 */
WOORT_NODISCARD /* OPTIONAL */ woort_IRv2Value* _woort_IRv2_copy(
    woort_IRv2Block* b,
    const woort_IRv2Value* value,
    woort_IRv2Type type);
