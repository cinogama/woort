/*
 * IRv2 白盒测试：lowering 的产物。
 *
 *   1. sp       —— 模拟每个函数的字节码：入口 PUSHRCHK 之后 sp 在函数体里不再升高（不会越过帧去写
 *                  调用者的栈），每条跳转的目标处深度与发跳转时一致，RET 处回到入口预留之后的深度；
 *                  运行期压入（UNPACKVECALL）与弹回（POPRS）配对
 *   2. counts   —— doc/irv2.md「生成的代码」那张表：几段小程序的指令逐条对照，
 *                  函数体里没有带栈检查的压栈，入口只有一条 PUSHRCHK；
 *                  调用与构造的值落在读序槽上，窗口是预留区里最深的一段
 *   2b. nested  —— 作为实参的内层构造直接构造在它在外层窗口里的槽上（MK*NP 先读完元素才写目的槽，
 *                  目的槽可以是内层自己占用的槽）：向量、嵌套的向量、map、struct、闭包，逐条对照指令序列，
 *                  并在解释器与 JIT 下核对结果
 *   2c. fold    —— IRv2 不下沉的指令（除法、下标读取、不重新发射的内层调用）的结果由 LIR 直接写进窗口槽：
 *                  逐条对照指令序列与目的槽，并在解释器与 JIT 下核对结果（边界情形在 test_ir_mov_fold.c）
 *   2d. atomics —— ALOAD 不下沉到后续普通读取之后，前面的调用也不能下沉越过 ALOAD
 *   3. limits   —— 放不进窗口的消费者走压栈路径（超过 32 个值的、带运行期展开的）：每个值一条带栈检查的
 *                  压栈，消费指令自己弹栈，入口窗口仍是 32；130 个参数的函数、130 个捕获的闭包
 *                  （窗口落到 -129 之下）里再做调用
 *   4. fusion   —— 比较与条件跳转融合、真目标是下一个块时只发一条跳转、br 到下一个块不发指令
 *   5. debug    —— 调试模式下的变量：登记进调试信息、各占一个槽；读取点先读出来的副本
 *                  不把前面的写并走，槽里始终是变量当前的值
 *   5b. names   —— 取了调试名的参数与捕获值：登记的是调用方填好的槽，SSA 模式与调试变量模式下
 *                  相同、不多出指令；尾递归消除后的参数与被序言搬走的捕获值不登记
 *   5c. locations —— SSA 模式下的变量位置表：区间在函数里、排好并合并，栈上的位置是有人写的槽，
 *                  没有人读的值没有区间；取名不多出指令；内联进来的函数的变量叫「被调方::原名」
 *   6. ssa exit —— 出 SSA：循环体与三层循环的循环体里没有搬运，新值就地写进循环体参数的寄存器；
 *                  fannkuch 的两种形状：手写的 fk，与 woolang 生成的 fk2（回边隔着两个空块，fk2 还要运行）；
 *                  CAS 的结果是参数的新值时，desired 就在那个寄存器里的不直接写（回边搬一次），expected 在的照旧直接写
 *
 * 除 counts / fusion / ssa exit 的小程序只解码不运行之外，其余程序都在解释器与 JIT 下运行并核对结果。
 * 解码要在 JIT 改写字节码之前做，所以每个用例编译两遍：一遍解码，一遍运行。
 */

#include "test_irv2_common.h"

#include "woort_disassembly.h"
#include "woort_ir_function.h"
#include "woort_irv2_core.h"
#include "woort_opcode.h"
#include "woort_opcode_formal.h"
#include "woort_setting.h"

#include <inttypes.h>

#define MAX_INSTRUCTIONS 8192
#define MAX_FUNCTIONS 16
#define N40 40u
#define N130 130u

/* ========== 解码一个函数 ========== */

typedef struct Ins
{
    const woort_Bytecode* m_code;   /* 指令的首字 */
    uint32_t m_offset;              /* 首字在代码区里的字偏移 */
    char m_text[128];               /* 反汇编文本 */

} Ins;

typedef struct Fn
{
    const woort_IRv2Function* m_function;
    Ins* m_ins;
    size_t m_count;

} Fn;

typedef struct Module
{
    woort_IRv2Compiler* m_compiler;
    woort_CodeEnv* m_cenv;
    Fn m_functions[MAX_FUNCTIONS];
    size_t m_count;

} Module;

static char s_text[128];
static size_t s_text_length;

WOORT_NODISCARD static int _text_callback(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(s_text + s_text_length, sizeof(s_text) - s_text_length, fmt, ap);
    va_end(ap);

    if (n > 0)
    {
        s_text_length += (size_t)n;
        if (s_text_length >= sizeof(s_text))
            s_text_length = sizeof(s_text) - 1;
    }

    return n;
}

/* 把函数的字节码解码成指令列表（首字、偏移、反汇编文本） */
static void _decode(const woort_CodeEnv* cenv, const woort_IRv2Function* f, Fn* fn)
{
    const woort_Bytecode* p = cenv->m_code_begin + f->m_lir->m_code_offset;
    const woort_Bytecode* const end = p + f->m_lir->m_code_length;

    fn->m_function = f;
    fn->m_count = 0;

    while (p < end && fn->m_count < MAX_INSTRUCTIONS)
    {
        s_text_length = 0;
        s_text[0] = '\0';

        const woort_Bytecode* const next = _woort_disassembly(p, &_text_callback);

        Ins* const ins = &fn->m_ins[fn->m_count++];
        ins->m_code = p;
        ins->m_offset = (uint32_t)(p - cenv->m_code_begin);
        memcpy(ins->m_text, s_text, s_text_length + 1);

        p = next;
    }
}

WOORT_NODISCARD static uint32_t _op(const Ins* ins)
{
    return WOORT_BYTECODE(OP6, ins->m_code[0]);
}

WOORT_NODISCARD static uint32_t _mode(const Ins* ins)
{
    return WOORT_BYTECODE(M2, ins->m_code[0]);
}

/* 助记符：反汇编文本的第一个词，拷进 out */
WOORT_NODISCARD static const char* _mnemonic(const Ins* ins, char* out, size_t size)
{
    const char* const text = ins->m_text;
    size_t length = 0;

    while (text[length] != '\0' && text[length] != ' ' && text[length] != '\t' && text[length] != '\n')
        ++length;

    if (length >= size)
        length = size - 1;

    memcpy(out, text, length);
    out[length] = '\0';
    return out;
}

WOORT_NODISCARD static bool _is_mnemonic(const Ins* ins, const char* mnemonic)
{
    const size_t length = strlen(mnemonic);
    const char* const text = ins->m_text;

    return strncmp(text, mnemonic, length) == 0 &&
        (text[length] == ' ' || text[length] == '\t' || text[length] == '\0');
}

WOORT_NODISCARD static size_t _count_op(const Fn* fn, uint32_t opcode)
{
    size_t count = 0;

    for (size_t i = 0; i < fn->m_count; ++i)
        count += _op(&fn->m_ins[i]) == opcode;

    return count;
}

WOORT_NODISCARD static size_t _count_mode(const Fn* fn, uint32_t opcode, uint32_t mode)
{
    size_t count = 0;

    for (size_t i = 0; i < fn->m_count; ++i)
        count += _op(&fn->m_ins[i]) == opcode && _mode(&fn->m_ins[i]) == mode;

    return count;
}

WOORT_NODISCARD static size_t _count_mnemonic(const Fn* fn, const char* mnemonic)
{
    size_t count = 0;

    for (size_t i = 0; i < fn->m_count; ++i)
        count += _is_mnemonic(&fn->m_ins[i], mnemonic);

    return count;
}

/* 反汇编文本里第 which 个「[SB n]」的 n（which 从 0 数） */
WOORT_NODISCARD static bool _sb_offset(const Ins* ins, uint32_t which, int32_t* out)
{
    const char* p = ins->m_text;

    for (uint32_t found = 0;; ++found)
    {
        p = strstr(p, "[SB ");
        if (p == NULL)
            return false;

        p += 4;
        if (found == which)
        {
            *out = (int32_t)strtol(p, NULL, 10);
            return true;
        }
    }
}

/* 反汇编文本里最后一个「[SB n]」的 n */
WOORT_NODISCARD static bool _last_sb_offset(const Ins* ins, int32_t* out)
{
    int32_t value = 0;
    bool found = false;

    for (uint32_t which = 0;; ++which)
    {
        int32_t next = 0;
        if (!_sb_offset(ins, which, &next))
            break;

        value = next;
        found = true;
    }

    *out = value;
    return found;
}

/*
 * 写槽指令的目的地：MOV / LOAD 的目的地是文本里第一个 [SB n]，
 * 算术与装箱的是最后一个（CADDI 这种复合形式只有一处，两种取法相同）。
 */
WOORT_NODISCARD static bool _dst_offset(const Ins* ins, int32_t* out)
{
    const uint32_t opcode = _op(ins);

    return opcode == WOORT_OPCODE_MOV || opcode == WOORT_OPCODE_LOAD || opcode == WOORT_OPCODE_LDSTEX
        ? _sb_offset(ins, 0, out)
        : _last_sb_offset(ins, out);
}

WOORT_NODISCARD static const char* _name(const Fn* fn)
{
    return fn->m_function->m_name != NULL ? fn->m_function->m_name : "?";
}

/* 设置环境变量 IRV2_DUMP（函数名，或 all）后，把解码出来的同名函数逐条打印出来 */
static void _dump(const Fn* fn)
{
    const char* const which = getenv("IRV2_DUMP");
    if (which == NULL)
        return;

    const char* const name = _name(fn);
    if (strcmp(which, "all") != 0 && strcmp(which, name) != 0)
        return;

    (void)printf("--- %s: %u instructions\n", name, (unsigned)fn->m_count);
    for (size_t i = 0; i < fn->m_count; ++i)
        (void)printf("%5u  %s", fn->m_ins[i].m_offset, fn->m_ins[i].m_text);
}

/* ========== 模块：编译、解码、释放 ========== */

/* 建程序并 finish，把每个函数解码出来；不解码的函数（超过 MAX_FUNCTIONS 个）记一次失败 */
static void _compile(Build build, Module* m)
{
    memset(m, 0, sizeof(*m));

    m->m_compiler = woort_IRv2_compiler(WOORT_IRv2_DEBUG_FULL);
    if (m->m_compiler == NULL)
    {
        _fail("compiler: out of memory");
        return;
    }

    build(m->m_compiler);

    if (!woort_IRv2_finish(m->m_compiler, &m->m_cenv))
    {
        _fail("finish failed");
        return;
    }

    for (size_t i = 0; i < _woort_vector_size(&m->m_compiler->m_functions); ++i)
    {
        const woort_IRv2Function* const f =
            *(const woort_IRv2Function* const*)_woort_vector_at(&m->m_compiler->m_functions, i);

        if (m->m_count == MAX_FUNCTIONS)
        {
            _fail("too many functions for the decoder");
            break;
        }

        Fn* const fn = &m->m_functions[m->m_count++];
        fn->m_ins = (Ins*)malloc(MAX_INSTRUCTIONS * sizeof(Ins));
        if (fn->m_ins == NULL)
        {
            _fail("decoder: out of memory");
            break;
        }

        _decode(m->m_cenv, f, fn);
        _dump(fn);

        if (f->m_lir->m_code_length != 0 && fn->m_count == MAX_INSTRUCTIONS)
            _fail("function %s has more than %d instructions", f->m_name != NULL ? f->m_name : "?",
                MAX_INSTRUCTIONS);
    }
}

static void _dispose(Module* m)
{
    for (size_t i = 0; i < m->m_count; ++i)
        free(m->m_functions[i].m_ins);

    if (m->m_cenv != NULL)
        woort_CodeEnv_drop(m->m_cenv);
    if (m->m_compiler != NULL)
        woort_IRv2_close(m->m_compiler);
}

WOORT_NODISCARD static const Fn* _decoded(const Module* m, const char* name)
{
    for (size_t i = 0; i < m->m_count; ++i)
    {
        const char* const other = m->m_functions[i].m_function->m_name;
        if (other != NULL && strcmp(other, name) == 0)
            return &m->m_functions[i];
    }

    return NULL;
}

/* ========== 1. sp 模拟 ========== */

/*
 * 模拟一个函数的 sp。depth 是相对函数入口的深度（负数往栈底走）。
 * 入口 PUSHRCHK 之后的深度记为 base：每条跳转的目标处深度都要与发跳转时一致；函数体里 sp 不高于 base
 * （不会越过帧去写调用者的栈）；RET 处回到 base（入口的预留由 RET 自己收回）。
 * 运行期展开压入的一段元素个数未知，只记期间不动深度，到配对的 POPRS 弹回；这期间不允许跳转。
 */
/* 指令在代码区里的偏移 offset 是第几条指令；不是任何一条的起点时返回 SIZE_MAX */
WOORT_NODISCARD static size_t _index_at(const Fn* fn, uint32_t offset)
{
    size_t low = 0;
    size_t high = fn->m_count;

    while (low < high)
    {
        const size_t middle = low + (high - low) / 2;
        if (fn->m_ins[middle].m_offset < offset)
            low = middle + 1;
        else
            high = middle;
    }

    return low < fn->m_count && fn->m_ins[low].m_offset == offset ? low : SIZE_MAX;
}

static void _simulate_sp(const Fn* fn)
{
    char tag[64];
    (void)snprintf(tag, sizeof(tag), "sp(%s)", _name(fn));

    int32_t depth = 0;
    int32_t base = 0;
    int32_t unpacked_depth = 0; /* 运行期展开压入之前的深度 */
    bool dynamic = false;       /* 运行期展开的元素还压在栈上 */
    bool have_base = false;

    /* 每条指令处的深度，给跳向前面（已经走过）的跳转核对 */
    int32_t* const depth_at = (int32_t*)malloc((fn->m_count + 1) * sizeof(int32_t));
    if (depth_at == NULL)
    {
        _fail("%s: out of memory", tag);
        return;
    }

    uint32_t target_offset[256]; /* 跳向后面的跳转：目标处应有的深度 */
    int32_t target_depth[256];
    size_t targets = 0;

    for (size_t i = 0; i < fn->m_count; ++i)
    {
        const Ins* const ins = &fn->m_ins[i];
        const uint32_t op = _op(ins);
        const uint32_t mode = _mode(ins);
        const woort_Bytecode code = ins->m_code[0];

        depth_at[i] = depth;

        for (size_t k = 0; k < targets; ++k)
        {
            if (target_offset[k] != ins->m_offset)
                continue;

            if (target_depth[k] != depth || dynamic)
                _fail("%s: offset %u reached at depth %d%s, the jump there expects %d",
                    tag, ins->m_offset, depth, dynamic ? " (run-time pushes pending)" : "",
                    target_depth[k]);
        }

        if (have_base && depth > base)
            _fail("%s: depth %d above the entry depth %d at offset %u", tag, depth, base, ins->m_offset);

        int64_t jump = -1;

        switch (op)
        {
        case WOORT_OPCODE_PUSHCHK:
            depth -= mode == 0 ? (int32_t)WOORT_BYTECODE(ABC24, code) : 1;
            break;

        case WOORT_OPCODE_POP:
            depth += mode == 0 ? (int32_t)WOORT_BYTECODE(ABC24, code) : 1;
            break;

        case WOORT_OPCODE_CALL:
            /* RESULT 弹出 n 个实参；RESULTNP 不动 */
            depth += mode == 2 ? (int32_t)WOORT_BYTECODE(A8, code) : 0;
            break;

        case WOORT_OPCODE_RET:
            if (mode == 3)
            {
                /* POPRS：弹回运行期压入的那一段 */
                if (!dynamic)
                    _fail("%s: POPRS at offset %u with nothing pushed at run time", tag, ins->m_offset);

                depth = unpacked_depth;
                dynamic = false;
            }
            else if (depth != base || dynamic)
            {
                _fail("%s: RET at offset %u with depth %d%s, expected %d", tag, ins->m_offset, depth,
                    dynamic ? " (run-time pushes pending)" : "", base);
            }
            break;

        case WOORT_OPCODE_UNPACK:
            if (mode < 2)
            {
                depth -= (int32_t)WOORT_BYTECODE(A8, code);
            }
            else
            {
                if (dynamic)
                    _fail("%s: UNPACKVECALL at offset %u inside another run-time spread", tag, ins->m_offset);

                unpacked_depth = depth;
                dynamic = true;
            }
            break;

        case WOORT_OPCODE_CONS:
            depth += mode == 3 ? 0 : (int32_t)WOORT_BYTECODE(A8, code) * (mode == 1 ? 2 : 1);
            break;

        case WOORT_OPCODE_CONSEX:
            depth += mode == 3 ? 0 : (int32_t)ins->m_code[1] * (mode == 1 ? 2 : 1);
            break;

        case WOORT_OPCODE_MKCLOSURE:
            depth += (int32_t)WOORT_BYTECODE(MA10, code);
            break;

        case WOORT_OPCODE_JFWD:
        case WOORT_OPCODE_JBCK:
        case WOORT_OPCODE_JIFINITED:
            jump = (int64_t)WOORT_BYTECODE(MABC26, code);
            break;

        /*
         * 相对跳转的位移从跳转指令自己的首字算起。条件跳转按一个寄存器是否为零来跳（模式 0、1）时
         * 位移是 16 位的 BC16；比较两个寄存器（EQ / NEQ，模式 2、3）时操作数占去两位，位移是 8 位的 C8。
         */
        case WOORT_OPCODE_JFWDCND:
            jump = (int64_t)ins->m_offset +
                (int64_t)(mode >= 2 ? WOORT_BYTECODE(C8, code) : WOORT_BYTECODE(BC16, code));
            break;

        case WOORT_OPCODE_JBCKCND:
            jump = (int64_t)ins->m_offset -
                (int64_t)(mode >= 2 ? WOORT_BYTECODE(C8, code) : WOORT_BYTECODE(BC16, code));
            break;

        case WOORT_OPCODE_JFDCMP:
            jump = (int64_t)ins->m_offset + (int64_t)WOORT_BYTECODE(C8, code);
            break;

        case WOORT_OPCODE_JBCKCMP:
            jump = (int64_t)ins->m_offset - (int64_t)WOORT_BYTECODE(C8, code);
            break;

        default:
            /* 其余指令不动 sp（CALLN* 自己压的两字在返回时由被调方弹回） */
            break;
        }

        if (dynamic && depth != unpacked_depth)
        {
            /* 展开的元素个数未知：压栈路径上的深度变化不跟踪，只要求配对的 POPRS 收回 */
            depth = unpacked_depth;
        }

        if (!have_base)
        {
            /* 入口预留（如果有）之后的深度是函数体里的基准 */
            base = depth;
            have_base = true;
        }

        if (jump >= 0)
        {
            if (dynamic)
                _fail("%s: jump at offset %u with run-time pushes pending", tag, ins->m_offset);

            const size_t target = _index_at(fn, (uint32_t)jump);
            if (target == SIZE_MAX)
            {
                _fail("%s: jump at offset %u targets %u, which is not an instruction of this function",
                    tag, ins->m_offset, (uint32_t)jump);
            }
            else if (target <= i)
            {
                /* 跳向前面（或自己）：来的时候经过它，那里的深度必须与现在相同 */
                if (depth_at[target] != depth)
                    _fail("%s: jump at offset %u (depth %d) goes back to offset %u, reached at depth %d",
                        tag, ins->m_offset, depth, (uint32_t)jump, depth_at[target]);
            }
            else
            {
                /* 跳向后面：走到那里时再核对 */
                if (targets == 256)
                {
                    _fail("%s: too many jumps", tag);
                    break;
                }

                target_offset[targets] = (uint32_t)jump;
                target_depth[targets] = depth;
                ++targets;
            }
        }
    }

    free(depth_at);
}

/* 模块里的每个函数都过一遍 sp 模拟 */
static void _simulate_all(const Module* m)
{
    for (size_t i = 0; i < m->m_count; ++i)
        _simulate_sp(&m->m_functions[i]);
}

/*
 * 预留的形态：入口恰好一条 PUSHRCHK（reserves 为 0 的函数连它也没有，比如只有 RET 的空函数），
 * 函数体里另外的 PUSHRCHK（给大消费者临时补差额的）条数是 extra，每条都有 POPR 收回；
 * 带栈检查的单个压栈一共 pushes 条（只有运行期展开的压栈路径才有）。
 */
static void _check_reserves(const Fn* fn, size_t reserves, size_t extra, size_t pushes)
{
    const size_t found = _count_mode(fn, WOORT_OPCODE_PUSHCHK, 0);
    const size_t pops = _count_mode(fn, WOORT_OPCODE_POP, 0);

    if (found != reserves || pops != extra)
        _fail("reserve(%s): %u PUSHRCHK / %u POPR, expected %u / %u", _name(fn),
            (unsigned)found, (unsigned)pops, (unsigned)reserves, (unsigned)extra);

    if (reserves != 0 && (fn->m_count == 0 || _op(&fn->m_ins[0]) != WOORT_OPCODE_PUSHCHK ||
        _mode(&fn->m_ins[0]) != 0))
    {
        _fail("reserve(%s): the entry reserve is not the first instruction", _name(fn));
    }

    const size_t checked = _count_mode(fn, WOORT_OPCODE_PUSHCHK, 1) +
        _count_mode(fn, WOORT_OPCODE_PUSHCHK, 2) + _count_mode(fn, WOORT_OPCODE_PUSHCHK, 3);

    if (checked != pushes)
        _fail("reserve(%s): %u stack-checked pushes, expected %u", _name(fn), (unsigned)checked,
            (unsigned)pushes);
}

/* 指令序列与 expected 逐条相同（助记符） */
static void _expect_sequence(const Fn* fn, const char* const* expected, size_t count)
{
    bool same = fn->m_count == count;

    for (size_t i = 0; same && i < count; ++i)
    {
        char word[32];
        same = strcmp(_mnemonic(&fn->m_ins[i], word, sizeof(word)), expected[i]) == 0;
    }

    if (!same)
    {
        char got[512];
        size_t length = 0;

        got[0] = '\0';
        for (size_t i = 0; i < fn->m_count && length < sizeof(got); ++i)
        {
            char word[32];
            length += (size_t)snprintf(got + length, sizeof(got) - length, "%s%s",
                i != 0 ? " " : "", _mnemonic(&fn->m_ins[i], word, sizeof(word)));
        }

        char want[256];
        size_t wanted = 0;

        want[0] = '\0';
        for (size_t i = 0; i < count && wanted < sizeof(want); ++i)
            wanted += (size_t)snprintf(want + wanted, sizeof(want) - wanted, "%s%s",
                i != 0 ? " " : "", expected[i]);

        _fail("sequence(%s): got \"%s\", expected \"%s\"", _name(fn), got, want);
    }
}

/* ========== 2. 指令数 ========== */

/* func f(a: int) {}；main(x: int) { f(x); } —— 不返回值的调用，没有结果可取 */
static void _build_discard(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function_void(c, "f", WOORT_ONE_INT, 1, &entry);
    if (f != NULL)
        (void)woort_IRv2_ret(entry, NULL);

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _function_void(c, "main", WOORT_ONE_INT, 1, &e);
    if (main == NULL)
        return;

    (void)woort_IRv2_set_entry(c, main);
    _call1_none(e, f, woort_IRv2_param(main, 0));
    (void)woort_IRv2_ret(e, NULL);
}

/* func f(a: int, b: int) -> int { return a + b; }；main(a, b) = f(a, b) */
static void _build_two(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const f = _binary(c, "f", &_add2);

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _function(c, "main", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &e);
    if (main == NULL)
        return;

    (void)woort_IRv2_set_entry(c, main);
    (void)woort_IRv2_ret(e, _call2(e, f, woort_IRv2_param(main, 0), woort_IRv2_param(main, 1)));
}

/* main(a, b, c) = f(a + b, c) */
static void _build_arith(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[3] = {
        WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT
    };

    woort_IRv2Function* const f = _binary(c, "f", &_add2);

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _function(c, "main", params, 3, WOORT_IRv2_TYPE_INT, &e);
    if (main == NULL)
        return;

    (void)woort_IRv2_set_entry(c, main);
    (void)woort_IRv2_ret(e, _call2(e, f,
        _add2(e, woort_IRv2_param(main, 0), woort_IRv2_param(main, 1)), woort_IRv2_param(main, 2)));
}

/* func g(x: int) -> int { return x + 1; }；main(x, y) = f(g(x), y) */
static void _build_nested(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const f = _binary(c, "f", &_add2);

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const g = _function(c, "g", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &entry);
    if (g != NULL)
        (void)woort_IRv2_ret(entry, _add2(entry, woort_IRv2_param(g, 0), _int(c, 1)));

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _function(c, "main", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &e);
    if (main == NULL)
        return;

    (void)woort_IRv2_set_entry(c, main);

    const woort_IRv2Value* const inner = _call1(e, g, woort_IRv2_param(main, 0));
    (void)woort_IRv2_ret(e, _call2(e, f, inner, woort_IRv2_param(main, 1)));
}

/* main(a: int, b: int) = [a, b] */
static void _build_vector(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _function(c, "main", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_VEC, &e);
    if (main == NULL)
        return;

    (void)woort_IRv2_set_entry(c, main);

    const woort_IRv2Value* const items[2] = { woort_IRv2_param(main, 0), woort_IRv2_param(main, 1) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, items, 2));
}

/*
 * func f(i: int) {}；main() { i = 0; while (i < 10) { f(i); ++i; } return i; }
 * result 为 VEC 时返回 [i]（给要运行的用例）。
 */
static void _build_loop_ex(woort_IRv2Compiler* c, woort_IRv2Type result)
{
    woort_IRv2Block* f_entry = NULL;
    woort_IRv2Function* const f = _function_void(c, "f", WOORT_ONE_INT, 1, &f_entry);
    if (f != NULL)
        (void)woort_IRv2_ret(f_entry, NULL);

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _function(c, "main", NULL, 0, result, &e);
    if (main == NULL)
        return;

    (void)woort_IRv2_set_entry(c, main);

    woort_IRv2Variable* const i = _variable(main, "i");
    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* const one = _int(c, 1);
    const woort_IRv2Value* const ten = _int(c, 10);

    _store(e, i, zero);

    woort_IRv2Block* const loop = _block(main);
    woort_IRv2Block* const body = _block(main);
    woort_IRv2Block* const exit_block = _block(main);

    (void)woort_IRv2_br(e, loop, NULL, 0);
    (void)woort_IRv2_cond_br(loop, _less(loop, _load(loop, i), ten), body, NULL, 0, exit_block, NULL, 0);

    _call1_none(body, f, _load(body, i));
    _store(body, i, _add2(body, _load(body, i), one));
    (void)woort_IRv2_br(body, loop, NULL, 0);

    const woort_IRv2Value* const last = _load(exit_block, i);
    if (result == WOORT_IRv2_TYPE_VEC)
    {
        const woort_IRv2Value* const results[1] = { last };
        (void)woort_IRv2_ret(exit_block, woort_IRv2_mk_vec(exit_block, results, 1));
    }
    else
    {
        (void)woort_IRv2_ret(exit_block, last);
    }
}

static void _build_loop(woort_IRv2Compiler* c)
{
    _build_loop_ex(c, WOORT_IRv2_TYPE_INT);
}

static void _build_loop_vec(woort_IRv2Compiler* c)
{
    _build_loop_ex(c, WOORT_IRv2_TYPE_VEC);
}

static const char* const WOORT_SEQ_DISCARD[] = { "PUSHRCHK", "MOV", "CALLNWO", "RET" };
static const char* const WOORT_SEQ_TWO[] = { "PUSHRCHK", "MOV", "MOV", "CALLNWO", "RESULT", "RETVS" };
static const char* const WOORT_SEQ_ARITH[] = { "PUSHRCHK", "MOV", "ADDI", "CALLNWO", "RESULT", "RETVS" };
static const char* const WOORT_SEQ_NESTED[] =
    { "PUSHRCHK", "MOV", "MOV", "CALLNWO", "RESULT", "CALLNWO", "RESULT", "RETVS" };
static const char* const WOORT_SEQ_VECTOR[] = { "PUSHRCHK", "BOXDYN", "BOXDYN", "MKVECNP", "RETVS" };

/*
 * 写进窗口的槽（按发射顺序，先写读序靠后的）：读序 0 是 -(reserve - 1)，读序每靠后一格浅一格。
 * 没有寄存器时窗口从 [SB +0] 起，有一个寄存器时从 [SB -1] 起。
 * f(g(x), y)：x 写进读序 0 的槽给 g 用；g 的结果只有一个用途，RESULT 直接把它写回同一个槽
 * （现在是外层调用的读序 0），所以这个槽写了两次。
 */
static const int32_t WOORT_WRITTEN_DISCARD[] = { 0, INT32_MIN };
static const int32_t WOORT_WRITTEN_CALL[] = { -1, -2, INT32_MIN };
static const int32_t WOORT_WRITTEN_NESTED[] = { -1, -2, -2, INT32_MIN };

/* 表里的五行：指令序列逐条对照，外加窗口槽的位置 */
static void _check_counts(void)
{
    static const struct
    {
        const char* m_name;
        Build m_build;
        const char* const* m_sequence;
        size_t m_count;
        uint32_t m_window;                  /* 最大的静态操作数个数 */
        uint32_t m_reserve;                 /* 入口 PUSHRCHK 的槽数：寄存器 + 窗口 */
        const int32_t* m_written;           /* 写进窗口的槽，按发射顺序；以 INT32_MIN 结尾 */
    } rows[] = {
        { "discard", &_build_discard, WOORT_SEQ_DISCARD, 4, 1, 1, WOORT_WRITTEN_DISCARD },
        { "two", &_build_two, WOORT_SEQ_TWO, 6, 2, 3, WOORT_WRITTEN_CALL },
        { "arith", &_build_arith, WOORT_SEQ_ARITH, 6, 2, 3, WOORT_WRITTEN_CALL },
        { "nested", &_build_nested, WOORT_SEQ_NESTED, 8, 2, 3, WOORT_WRITTEN_NESTED },
        { "vector", &_build_vector, WOORT_SEQ_VECTOR, 5, 2, 3, WOORT_WRITTEN_CALL },
    };

    for (size_t r = 0; r < sizeof(rows) / sizeof(rows[0]); ++r)
    {
        char tag[64];
        (void)snprintf(tag, sizeof(tag), "counts(%s)", rows[r].m_name);
        WOORT_RUN_TAG = tag;

        const int failures_before = s_failures;
        Module module;
        _compile(rows[r].m_build, &module);

        const Fn* const main = _decoded(&module, "main");
        if (main == NULL)
        {
            _fail("main not decoded");
        }
        else
        {
            /* 函数体里一条带栈检查的指令都没有：入口的 PUSHRCHK 除外 */
            _check_reserves(main, 1, 0, 0);
            _expect_sequence(main, rows[r].m_sequence, rows[r].m_count);
            _simulate_all(&module);

            const uint32_t reserve = (uint32_t)WOORT_BYTECODE(ABC24, main->m_ins[0].m_code[0]);
            if (reserve != rows[r].m_reserve)
                _fail("reserve %u, expected %u (registers + window %u)", reserve, rows[r].m_reserve,
                    rows[r].m_window);

            /* 窗口在指令里的范围：寄存器之下，从 -(reserve - window) 到 -(reserve - 1) */
            const int32_t window_top = -(int32_t)(reserve - rows[r].m_window);

            size_t writes = 0;
            for (size_t i = 1; i < main->m_count; ++i)
            {
                const Ins* const ins = &main->m_ins[i];
                const uint32_t opcode = _op(ins);

                /* 写进窗口的指令：MOV / ADDI / BOXDYN，以及把调用结果直接写进窗口槽的 RESULT */
                int32_t offset = 0;
                const bool write = opcode == WOORT_OPCODE_MOV || opcode == WOORT_OPCODE_OPIASMD ||
                    opcode == WOORT_OPCODE_DYN ||
                    (opcode == WOORT_OPCODE_CALL && _dst_offset(ins, &offset) && offset <= window_top);

                if (!write)
                    continue;

                if (!_dst_offset(ins, &offset))
                    _fail("no destination slot in \"%s\"", ins->m_text);
                else if (rows[r].m_written[writes] == INT32_MIN)
                    _fail("window write to [SB %d] at \"%s\": more than expected", offset, ins->m_text);
                else if (offset != rows[r].m_written[writes])
                    _fail("window write %u goes to [SB %d], expected [SB %d]",
                        (unsigned)writes, offset, rows[r].m_written[writes]);

                ++writes;
            }

            if (rows[r].m_written[writes] != INT32_MIN)
                _fail("only %u window writes, expected more", (unsigned)writes);

            /* 最后写的是读序 0：预留区里最深的一个槽，sp 停在它下面一格 */
            if (writes != 0 && rows[r].m_written[writes - 1] != -(int32_t)(rows[r].m_reserve - 1))
                _fail("read slot 0 is [SB %d], expected [SB %d]",
                    rows[r].m_written[writes - 1], -(int)(rows[r].m_reserve - 1));
        }

        _report(tag, failures_before, 0);
        _dispose(&module);
    }
}

/* ========== 2b. 内层的构造直接写进它在外层窗口里的槽 ========== */

static const woort_IRv2Type WOORT_ONE_VEC[1] = { WOORT_IRv2_TYPE_VEC };
static const woort_IRv2Type WOORT_TWO_VECS[2] = { WOORT_IRv2_TYPE_VEC, WOORT_IRv2_TYPE_VEC };
static const woort_IRv2Type WOORT_MAP_LAST_PARAMS[4] = {
    WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_MAP
};
static const woort_IRv2Type WOORT_STRUCT_MID_PARAMS[3] = {
    WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_STRUCT, WOORT_IRv2_TYPE_INT
};
static const woort_IRv2Type WOORT_CALLC2_PARAMS[2] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_CLOSURE };

/* x * k */
WOORT_NODISCARD static const woort_IRv2Value* _scaled(
    woort_IRv2Block* b, woort_IRv2Compiler* c, const woort_IRv2Value* x, woort_Int k)
{
    return woort_IRv2_mul(b, x, _int(c, k));
}

/* v[k]，v 的元素是装箱的整数 */
WOORT_NODISCARD static const woort_IRv2Value* _at(woort_IRv2Block* b, woort_IRv2Compiler* c,
    const woort_IRv2Value* v, woort_Int k)
{
    return woort_IRv2_unbox(b, woort_IRv2_index_vec(b, v, _int(c, k), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT);
}

/* func vec2(a: vec, b: vec) -> int { return a[0] * 1000 + a[1] * 100 + b[0] * 10 + b[1]; } */
WOORT_NODISCARD static woort_IRv2Function* _make_vec2(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "vec2", WOORT_TWO_VECS, 2, WOORT_IRv2_TYPE_INT, &entry);
    if (f != NULL)
    {
        const woort_IRv2Value* const a = woort_IRv2_param(f, 0);
        const woort_IRv2Value* const b = woort_IRv2_param(f, 1);
        const woort_IRv2Value* const thousands = _scaled(entry, c, _at(entry, c, a, 0), 1000);
        const woort_IRv2Value* const hundreds = _scaled(entry, c, _at(entry, c, a, 1), 100);
        const woort_IRv2Value* const tens = _scaled(entry, c, _at(entry, c, b, 0), 10);
        const woort_IRv2Value* const ones = _at(entry, c, b, 1);
        (void)woort_IRv2_ret(entry, _add2(entry, _add2(entry, thousands, hundreds), _add2(entry, tens, ones)));
    }
    return f;
}

/* func one(a: vec) -> int { return a[0] * 10 + a[1]; } */
WOORT_NODISCARD static woort_IRv2Function* _make_one(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "one", WOORT_ONE_VEC, 1, WOORT_IRv2_TYPE_INT, &entry);
    if (f != NULL)
    {
        const woort_IRv2Value* const a = woort_IRv2_param(f, 0);
        (void)woort_IRv2_ret(entry, _add2(entry, _scaled(entry, c, _at(entry, c, a, 0), 10), _at(entry, c, a, 1)));
    }
    return f;
}

/* func first(a: vec) -> int { return a[0]; } */
WOORT_NODISCARD static woort_IRv2Function* _make_first(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "first", WOORT_ONE_VEC, 1, WOORT_IRv2_TYPE_INT, &entry);
    if (f != NULL)
        (void)woort_IRv2_ret(entry, _at(entry, c, woort_IRv2_param(f, 0), 0));
    return f;
}

/* func map_last(a: int, b: int, c: int, m: map) -> int { return m[10] * 10 + m[20] + a + b + c; } */
WOORT_NODISCARD static woort_IRv2Function* _make_map_last(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "map_last", WOORT_MAP_LAST_PARAMS, 4, WOORT_IRv2_TYPE_INT, &entry);
    if (f != NULL)
    {
        const woort_IRv2Value* const m = woort_IRv2_param(f, 3);
        const woort_IRv2Value* const v10 =
            woort_IRv2_unbox(entry, woort_IRv2_index_map(entry, m, _int(c, 10), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT);
        const woort_IRv2Value* const tens = _scaled(entry, c, v10, 10);
        const woort_IRv2Value* const v20 =
            woort_IRv2_unbox(entry, woort_IRv2_index_map(entry, m, _int(c, 20), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT);
        const woort_IRv2Value* const sum =
            _add2(entry, _add2(entry, tens, v20),
                _add2(entry, _add2(entry, woort_IRv2_param(f, 0), woort_IRv2_param(f, 1)), woort_IRv2_param(f, 2)));
        (void)woort_IRv2_ret(entry, sum);
    }
    return f;
}

/* func struct_mid(a: int, s: struct, b: int) -> int { return a + s[0] + s[1] + b; } */
WOORT_NODISCARD static woort_IRv2Function* _make_struct_mid(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "struct_mid", WOORT_STRUCT_MID_PARAMS, 3, WOORT_IRv2_TYPE_INT, &entry);
    if (f != NULL)
    {
        const woort_IRv2Value* const s = woort_IRv2_param(f, 1);
        const woort_IRv2Value* const a = woort_IRv2_index_struct(entry, s, 0, WOORT_IRv2_TYPE_INT);
        const woort_IRv2Value* const b = woort_IRv2_index_struct(entry, s, 1, WOORT_IRv2_TYPE_INT);
        const woort_IRv2Value* const sum =
            _add2(entry, _add2(entry, woort_IRv2_param(f, 0), a),
                _add2(entry, b, woort_IRv2_param(f, 2)));
        (void)woort_IRv2_ret(entry, sum);
    }
    return f;
}

/* func add(捕获 x: int, y: int) -> int { return x + y; } */
WOORT_NODISCARD static woort_IRv2Function* _make_add(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f =
        woort_IRv2_function(c, "add", NULL, 0, false, WOORT_TWO_INTS, 2, &WOORT_TYPE_INT, &entry);
    _NOT_NULL(f);
    if (f != NULL)
        (void)woort_IRv2_ret(entry, _add2(entry, woort_IRv2_capture(f, 0), woort_IRv2_capture(f, 1)));
    return f;
}

/* func callc2(k: int, c: closure) -> int { return k + c(); } */
WOORT_NODISCARD static woort_IRv2Function* _make_callc2(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "callc2", WOORT_CALLC2_PARAMS, 2, WOORT_IRv2_TYPE_INT, &entry);
    if (f != NULL)
    {
        const woort_IRv2Value* const called =
            _call_value(entry, woort_IRv2_param(f, 1), WOORT_IRv2_TYPE_INT, NULL, 0);
        (void)woort_IRv2_ret(entry, _add2(entry, woort_IRv2_param(f, 0), called));
    }
    return f;
}

/*
 * 探针函数都返回一个 INT。作为实参的容器各建在各条语句里（同一条表达式里几个调用的先后次序不确定）。
 */
#define NESTED_PROBES 6

/* p_vec: return vec2([1, 2], [3, 4]);                                                        1234 */
WOORT_NODISCARD static woort_IRv2Function* _build_p_vec(woort_IRv2Compiler* c, const woort_IRv2Function* vec2)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "p_vec", NULL, 0, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const first[2] = { _int(c, 1), _int(c, 2) };
    const woort_IRv2Value* const second[2] = { _int(c, 3), _int(c, 4) };
    woort_IRv2Value* const a = woort_IRv2_mk_vec(e, first, 2);
    woort_IRv2Value* const b = woort_IRv2_mk_vec(e, second, 2);
    const woort_IRv2Value* const args[2] = { a, b };
    (void)woort_IRv2_ret(e, _call(e, vec2, args, 2));
    return f;
}

/* p_nested: outer = [[1, 2], [3, 4]]; return one(outer[0]);                                      12 */
WOORT_NODISCARD static woort_IRv2Function* _build_p_nested(woort_IRv2Compiler* c, const woort_IRv2Function* one)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "p_nested", NULL, 0, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const inner0[2] = { _int(c, 1), _int(c, 2) };
    const woort_IRv2Value* const inner1[2] = { _int(c, 3), _int(c, 4) };
    woort_IRv2Value* const v0 = woort_IRv2_mk_vec(e, inner0, 2);
    woort_IRv2Value* const v1 = woort_IRv2_mk_vec(e, inner1, 2);
    const woort_IRv2Value* const outer_items[2] = { v0, v1 };
    woort_IRv2Value* const outer = woort_IRv2_mk_vec(e, outer_items, 2);
    const woort_IRv2Value* const first = woort_IRv2_unbox(e, woort_IRv2_index_vec(e, outer, _int(c, 0), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_VEC);
    const woort_IRv2Value* const args[1] = { first };
    (void)woort_IRv2_ret(e, _call(e, one, args, 1));
    return f;
}

/* p_map: return map_last(7, 8, 9, [10: 5, 20: 6]);                                             80 */
WOORT_NODISCARD static woort_IRv2Function* _build_p_map(woort_IRv2Compiler* c, const woort_IRv2Function* map_last)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "p_map", NULL, 0, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return NULL;

    /* 键、值、键、值 */
    const woort_IRv2Value* const pairs[4] = { _int(c, 10), _int(c, 5), _int(c, 20), _int(c, 6) };
    woort_IRv2Value* const m = woort_IRv2_mk_map(e, pairs, 4);
    const woort_IRv2Value* const args[4] = { _int(c, 7), _int(c, 8), _int(c, 9), m };
    (void)woort_IRv2_ret(e, _call(e, map_last, args, 4));
    return f;
}

/* p_struct: return struct_mid(7, {3, 4}, 8);                                                   22 */
WOORT_NODISCARD static woort_IRv2Function* _build_p_struct(woort_IRv2Compiler* c, const woort_IRv2Function* struct_mid)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "p_struct", NULL, 0, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const fields[2] = { _int(c, 3), _int(c, 4) };
    woort_IRv2Value* const s = woort_IRv2_mk_struct(e, fields, 2);
    const woort_IRv2Value* const args[3] = { _int(c, 7), s, _int(c, 8) };
    (void)woort_IRv2_ret(e, _call(e, struct_mid, args, 3));
    return f;
}

/* p_closure: return callc2(7, add(40, 2));                                                     49 */
WOORT_NODISCARD static woort_IRv2Function* _build_p_closure(woort_IRv2Compiler* c, const woort_IRv2Function* callc2,
    const woort_IRv2Function* add)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "p_closure", NULL, 0, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const captures[2] = { _int(c, 40), _int(c, 2) };
    woort_IRv2Value* const closure = woort_IRv2_mk_closure(e, add, captures, 2);
    const woort_IRv2Value* const args[2] = { _int(c, 7), closure };
    (void)woort_IRv2_ret(e, _call(e, callc2, args, 2));
    return f;
}

/* p_first: return first([9]);                                                                   9 */
WOORT_NODISCARD static woort_IRv2Function* _build_p_first(woort_IRv2Compiler* c, const woort_IRv2Function* first)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "p_first", NULL, 0, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const items[1] = { _int(c, 9) };
    woort_IRv2Value* const v = woort_IRv2_mk_vec(e, items, 1);
    const woort_IRv2Value* const args[1] = { v };
    (void)woort_IRv2_ret(e, _call(e, first, args, 1));
    return f;
}

/* 被调函数、六个探针，以及把它们的结果收成一个向量的入口 */
static void _build_nested_constructs(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const vec2 = _make_vec2(c);
    woort_IRv2Function* const one = _make_one(c);
    woort_IRv2Function* const first = _make_first(c);
    woort_IRv2Function* const map_last = _make_map_last(c);
    woort_IRv2Function* const struct_mid = _make_struct_mid(c);
    woort_IRv2Function* const add = _make_add(c);
    woort_IRv2Function* const callc2 = _make_callc2(c);

    woort_IRv2Function* const p_vec = _build_p_vec(c, vec2);
    woort_IRv2Function* const p_nested = _build_p_nested(c, one);
    woort_IRv2Function* const p_map = _build_p_map(c, map_last);
    woort_IRv2Function* const p_struct = _build_p_struct(c, struct_mid);
    woort_IRv2Function* const p_closure = _build_p_closure(c, callc2, add);
    woort_IRv2Function* const p_first = _build_p_first(c, first);

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Function* const probes[NESTED_PROBES] = {
        p_vec, p_nested, p_map, p_struct, p_closure, p_first
    };

    const woort_IRv2Value* results[NESTED_PROBES];
    for (size_t k = 0; k < NESTED_PROBES; ++k)
        results[k] = _call(e, probes[k], NULL, 0);

    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, NESTED_PROBES));
}

static const long long WOORT_EXPECTED_NESTED[NESTED_PROBES] = { 1234, 12, 80, 22, 49, 9 };

/*
 * 指令序列逐条对照。下沉的那条 MK*NP（m_sunk）的目的槽是外层给这个实参的读序槽 m_slot，
 * 它落在内层自己占用的 [0, m_inner) 里：读序靠后的槽写起，轮到它时读序更大的槽都已经写好，
 * 内层的元素只能用 [0, m_inner)，而目的槽要等元素读完才写。
 * 窗口 m_window 格，入口 PUSHRCHK 预留 m_reserve 格（寄存器 + 窗口；先后活着的寄存器共用槽位）。
 */
static const char* const WOORT_SEQ_P_VEC[] =
    { "PUSHRCHK", "LOAD", "LOAD", "MKVECNP", "LOAD", "LOAD", "MKVECNP", "MOV", "CALLNWO", "RESULT", "RETVS" };
/* p_nested 的向量副本先构造进寄存器、再 MOV 进外层的读序 0；拆箱结果直接写进 one 的实参槽 */
static const char* const WOORT_SEQ_P_NESTED[] =
    { "PUSHRCHK", "LOAD", "LOAD", "LOAD", "MKVECNP", "LOAD", "LOAD", "MKVECNP", "MOV", "MKVECNP", "LDIDVECX",
      "UNBOXDYN", "CALLNWO", "RESULT", "RETVS" };
static const char* const WOORT_SEQ_P_MAP[] =
    { "PUSHRCHK", "LOAD", "LOAD", "LOAD", "LOAD", "MKMAPNP", "LOAD", "LOAD", "LOAD", "CALLNWO", "RESULT",
      "RETVS" };
static const char* const WOORT_SEQ_P_STRUCT[] =
    { "PUSHRCHK", "LOAD", "LOAD", "LOAD", "MKSTRUCTNP", "LOAD", "CALLNWO", "RESULT", "RETVS" };
static const char* const WOORT_SEQ_P_CLOSURE[] =
    { "PUSHRCHK", "LOAD", "LOAD", "MKCLOSURENP", "LOAD", "CALLNWO", "RESULT", "RETVS" };
static const char* const WOORT_SEQ_P_FIRST[] = { "PUSHRCHK", "LOAD", "MKVECNP", "CALLNWO", "RESULT", "RETVS" };

static void _check_nested_constructs(void)
{
    static const struct
    {
        const char* m_name;
        const char* const* m_sequence;
        size_t m_count;
        uint32_t m_window;
        uint32_t m_reserve;
        size_t m_sunk;      /* 下沉的那条 MK*NP 在序列里的下标 */
        uint32_t m_slot;    /* 它的目的槽（读序） */
        uint32_t m_inner;   /* 它自己占用的槽数 */
    } rows[] = {
        { "p_vec",     WOORT_SEQ_P_VEC,     sizeof(WOORT_SEQ_P_VEC) / sizeof(char*),     2, 3, 6, 1, 2 },
        { "p_nested",  WOORT_SEQ_P_NESTED,  sizeof(WOORT_SEQ_P_NESTED) / sizeof(char*),  2, 4, 7, 1, 2 },
        { "p_map",     WOORT_SEQ_P_MAP,     sizeof(WOORT_SEQ_P_MAP) / sizeof(char*),     4, 5, 5, 3, 4 },
        { "p_struct",  WOORT_SEQ_P_STRUCT,  sizeof(WOORT_SEQ_P_STRUCT) / sizeof(char*),  3, 4, 4, 1, 2 },
        { "p_closure", WOORT_SEQ_P_CLOSURE, sizeof(WOORT_SEQ_P_CLOSURE) / sizeof(char*), 2, 3, 3, 1, 2 },
        { "p_first",   WOORT_SEQ_P_FIRST,   sizeof(WOORT_SEQ_P_FIRST) / sizeof(char*),   1, 2, 2, 0, 1 },
    };

    WOORT_RUN_TAG = "nested";
    const int failures_before = s_failures;

    Module module;
    _compile(&_build_nested_constructs, &module);

    if (module.m_count == 0)
        _fail("nested: the module was not compiled");

    for (size_t r = 0; r < sizeof(rows) / sizeof(rows[0]); ++r)
    {
        const Fn* const fn = _decoded(&module, rows[r].m_name);
        if (fn == NULL)
            continue;

        /* 函数体里一条带栈检查的指令都没有 */
        _check_reserves(fn, 1, 0, 0);
        _expect_sequence(fn, rows[r].m_sequence, rows[r].m_count);

        const uint32_t reserve = (uint32_t)WOORT_BYTECODE(ABC24, fn->m_ins[0].m_code[0]);
        if (reserve != rows[r].m_reserve)
            _fail("reserve(%s): %u slots, expected %u (registers + window %u)", rows[r].m_name,
                (unsigned)reserve, (unsigned)rows[r].m_reserve, (unsigned)rows[r].m_window);

        /* 窗口在指令里的范围：寄存器之下，读序 k 的槽在 [SB -(reserve - 1) + k]，读序 0 最深 */
        const Ins* const sunk = &fn->m_ins[rows[r].m_sunk];
        int32_t offset = 0;
        if (rows[r].m_sunk >= fn->m_count)
            _fail("nested(%s): no instruction %u for the sunk constructor", rows[r].m_name,
                (unsigned)rows[r].m_sunk);
        else if (strncmp(sunk->m_text, "MK", 2) != 0)
            _fail("nested(%s): instruction %u is \"%s\", expected the sunk constructor", rows[r].m_name,
                (unsigned)rows[r].m_sunk, sunk->m_text);
        else if (!_dst_offset(sunk, &offset))
            _fail("nested(%s): \"%s\" has no destination slot", rows[r].m_name, sunk->m_text);
        else
        {
            const int32_t expected = -(int32_t)(rows[r].m_reserve - 1) + (int32_t)rows[r].m_slot;
            if (offset != expected)
                _fail("nested(%s): the sunk constructor writes [SB %d], expected [SB %d] (read slot %u of its own window)",
                    rows[r].m_name, (int)offset, (int)expected, (unsigned)rows[r].m_slot);
        }

        _dump(fn);
    }

    _simulate_all(&module);

    _report("nested", failures_before, 0);
    _dispose(&module);

    _run_both("nested(run)", &_build_nested_constructs, NULL, NULL, WOORT_EXPECTED_NESTED, NESTED_PROBES);
}

/* ========== 2c. 单用途结果的 MOV 并进生产者（LIR 的 Phase 5，IRv2 的形态） ========== */

/*
 * IRv2 不下沉会陷入的指令（除法、下标读取），也不把带两个以上实参的内层调用再发射一遍，
 * 它们的结果原本留在寄存器里，由一条 MOV 写进窗口槽；LIR 在栈槽分配之后把这条 MOV 并进
 * 生产者（见 doc/ir.md）。直接用 LIR 接口构造的各种边界情形在 test_ir_mov_fold.c 里。
 *
 *   q_args   bar3(v[1], v[2] / 3, pair2(w[2], w[1] % 5))
 *            w[2] 与 w[1] % 5 直接写进 pair2 的实参槽；v[1] 与 v[2] / 3 排在 pair2 的调用之前，
 *            调用会把窗口槽当实参读走，它们的结果仍然经 MOV 进 bar3 的实参槽
 *   q_chain  bar3(pair2(1, 2), 3, 4)
 *            pair2 的结果（RESULT）直接写进 bar3 的第 0 个实参槽
 */

/* func bar3(a: int, b: int, c: int) -> int { return a * 100 + b * 10 + c; } */
WOORT_NODISCARD static woort_IRv2Function* _make_bar3(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[3] = {
        WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT
    };

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "bar3", params, 3, WOORT_IRv2_TYPE_INT, &entry);
    if (f != NULL)
    {
        const woort_IRv2Value* const hundreds = _scaled(entry, c, woort_IRv2_param(f, 0), 100);
        const woort_IRv2Value* const tens = _scaled(entry, c, woort_IRv2_param(f, 1), 10);
        (void)woort_IRv2_ret(entry, _add2(entry, _add2(entry, hundreds, tens), woort_IRv2_param(f, 2)));
    }
    return f;
}

/* func pair2(a: int, b: int) -> int { return a * 10 + b; } */
WOORT_NODISCARD static woort_IRv2Function* _make_pair2(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "pair2", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &entry);
    if (f != NULL)
    {
        const woort_IRv2Value* const tens = _scaled(entry, c, woort_IRv2_param(f, 0), 10);
        (void)woort_IRv2_ret(entry, _add2(entry, tens, woort_IRv2_param(f, 1)));
    }
    return f;
}

/*
 * q_args: v = [10, 11, 12]; w = [20, 21, 22]; return bar3(v[1], v[2] / 3, pair2(w[2], w[1] % 5));   1361
 * 除法与取余的被除数读自向量：常量会被化简在编译时算掉，这里要的是运行期的指令。
 */
WOORT_NODISCARD static woort_IRv2Function* _build_q_args(
    woort_IRv2Compiler* c, const woort_IRv2Function* bar3, const woort_IRv2Function* pair2)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "q_args", NULL, 0, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const v_items[3] = { _int(c, 10), _int(c, 11), _int(c, 12) };
    const woort_IRv2Value* const w_items[3] = { _int(c, 20), _int(c, 21), _int(c, 22) };
    woort_IRv2Value* const v = woort_IRv2_mk_vec(e, v_items, 3);
    woort_IRv2Value* const w = woort_IRv2_mk_vec(e, w_items, 3);

    const woort_IRv2Value* const a0 = woort_IRv2_unbox(e, woort_IRv2_index_vec(e, v, _int(c, 1), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT); /* 11 */
    const woort_IRv2Value* const a1 = woort_IRv2_div(e,
        woort_IRv2_unbox(e, woort_IRv2_index_vec(e, v, _int(c, 2), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT), _int(c, 3)); /* 12 / 3 = 4 */
    const woort_IRv2Value* const p0 = woort_IRv2_unbox(e, woort_IRv2_index_vec(e, w, _int(c, 2), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT); /* 22 */
    const woort_IRv2Value* const p1 = woort_IRv2_mod(e,
        woort_IRv2_unbox(e, woort_IRv2_index_vec(e, w, _int(c, 1), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT), _int(c, 5)); /* 21 % 5 = 1 */
    const woort_IRv2Value* const inner[2] = { p0, p1 };
    const woort_IRv2Value* const a2 = _call(e, pair2, inner, 2);                 /* 221 */

    const woort_IRv2Value* const args[3] = { a0, a1, a2 };
    (void)woort_IRv2_ret(e, _call(e, bar3, args, 3));
    return f;
}

/* q_chain: return bar3(pair2(1, 2), 3, 4);                                                 1234 */
WOORT_NODISCARD static woort_IRv2Function* _build_q_chain(
    woort_IRv2Compiler* c, const woort_IRv2Function* bar3, const woort_IRv2Function* pair2)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "q_chain", NULL, 0, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const inner[2] = { _int(c, 1), _int(c, 2) };
    const woort_IRv2Value* const p = _call(e, pair2, inner, 2); /* 12 */
    const woort_IRv2Value* const args[3] = { p, _int(c, 3), _int(c, 4) };
    (void)woort_IRv2_ret(e, _call(e, bar3, args, 3));
    return f;
}

static void _build_fold(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const bar3 = _make_bar3(c);
    woort_IRv2Function* const pair2 = _make_pair2(c);

    woort_IRv2Function* const q_args = _build_q_args(c, bar3, pair2);
    woort_IRv2Function* const q_chain = _build_q_chain(c, bar3, pair2);

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (e == NULL)
        return;

    const woort_IRv2Function* const probes[2] = { q_args, q_chain };
    const woort_IRv2Value* results[2];
    for (size_t k = 0; k < 2; ++k)
        results[k] = _call(e, probes[k], NULL, 0);

    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

static const long long WOORT_EXPECTED_FOLD[2] = { 1361, 1234 };

/*
 * q_args（入口预留 10 格：7 个寄存器 + 3 格窗口，读序 k 的槽在 [SB -9 + k]）：
 *   两个向量各构造进一个寄存器；v[1]、v[2] / 3 的结果留在寄存器 [SB -6]、[SB -4]；
 *   w[2]、w[1] % 5 直接写进 pair2 的实参槽 [SB -9]、[SB -8]；pair2 的结果写进 bar3 的读序 2；
 *   v[1]、v[2] / 3 的结果经两条 MOV 进 bar3 的读序 0、1。
 *   被除数是只读一次的寄存器，除法就地做（CDIVI）。
 */
static const char* const WOORT_SEQ_Q_ARGS[] =
    { "PUSHRCHK", "LOAD", "LOAD", "LOAD", "LOAD", "LOAD", "LOAD", "LOAD", "MKVECNP", "LOAD", "LOAD",
      "LOAD", "MKVECNP", "LDIDVECX", "UNBOXDYN", "LDIDVECX", "UNBOXDYN", "CDIVI", "LDIDVECX", "UNBOXDYN",
      "LDIDVECX", "UNBOXDYN", "MODI", "CALLNWO", "RESULT", "MOV", "MOV", "CALLNWO", "RESULT", "RETVS" };

/* q_chain（预留 4 格：2 个寄存器 + 2 格窗口）：pair2 的 RESULT 直接写进 bar3 的读序 0 [SB -3] */
static const char* const WOORT_SEQ_Q_CHAIN[] =
    { "PUSHRCHK", "LOAD", "LOAD", "CALLNWO", "RESULT", "LOAD", "LOAD", "CALLNWO", "RESULT", "RETVS" };

/* 第 index 条指令是 mnemonic，它的目的槽（文本里最后一个 [SB n]）是 slot */
static void _expect_dst(const Fn* fn, size_t index, const char* mnemonic, int32_t slot)
{
    int32_t offset = 0;

    if (index >= fn->m_count)
    {
        _fail("%s: no instruction %u", _name(fn), (unsigned)index);
        return;
    }

    if (!_is_mnemonic(&fn->m_ins[index], mnemonic))
    {
        _fail("%s: instruction %u is \"%s\", expected %s", _name(fn), (unsigned)index,
            fn->m_ins[index].m_text, mnemonic);
        return;
    }

    if (!_dst_offset(&fn->m_ins[index], &offset))
        _fail("%s: \"%s\" has no destination slot", _name(fn), fn->m_ins[index].m_text);
    else if (offset != slot)
        _fail("%s: instruction %u (\"%s\") writes [SB %d], expected [SB %d]", _name(fn), (unsigned)index,
            fn->m_ins[index].m_text, (int)offset, (int)slot);
}

static void _check_fold(void)
{
    WOORT_RUN_TAG = "fold";
    const int failures_before = s_failures;

    Module module;
    _compile(&_build_fold, &module);

    if (module.m_count == 0)
        _fail("fold: the module was not compiled");

    {
        const Fn* const fn = _decoded(&module, "q_args");
        if (fn == NULL)
        {
            _fail("fold: q_args not decoded");
        }
        else
        {
            _check_reserves(fn, 1, 0, 0);
            _expect_sequence(fn, WOORT_SEQ_Q_ARGS, sizeof(WOORT_SEQ_Q_ARGS) / sizeof(char*));

            /* v[1] 拆箱后留在寄存器，w[2] 拆箱时直接写进 pair2 的实参槽。 */
            _expect_dst(fn, 14, "UNBOXDYN", -6);

            /* CDIVI 就地做：被除数所在的寄存器就是结果（目的地是第一个槽，不是最后一个） */
            int32_t quotient = 0;
            if (!_is_mnemonic(&fn->m_ins[17], "CDIVI") || !_sb_offset(&fn->m_ins[17], 0, &quotient) || quotient != -4)
                _fail("fold: %s: instruction 17 is \"%s\", expected CDIVI with the quotient in [SB -4]",
                    _name(fn), fn->m_ins[17].m_text);

            _expect_dst(fn, 19, "UNBOXDYN", -9);
            _expect_dst(fn, 22, "MODI", -8);
            _expect_dst(fn, 25, "MOV", -8);
            _expect_dst(fn, 26, "MOV", -9);

            if (_count_mnemonic(fn, "MOV") != 2)
                _fail("fold(q_args): %u MOV, expected 2 (only the two results that precede pair2's call)",
                    (unsigned)_count_mnemonic(fn, "MOV"));

            _dump(fn);
        }
    }

    {
        const Fn* const fn = _decoded(&module, "q_chain");
        if (fn == NULL)
        {
            _fail("fold: q_chain not decoded");
        }
        else
        {
            _check_reserves(fn, 1, 0, 0);
            _expect_sequence(fn, WOORT_SEQ_Q_CHAIN, sizeof(WOORT_SEQ_Q_CHAIN) / sizeof(char*));

            _expect_dst(fn, 4, "RESULT", -3);

            if (_count_mnemonic(fn, "MOV") != 0)
                _fail("fold(q_chain): %u MOV, expected none", (unsigned)_count_mnemonic(fn, "MOV"));

            _dump(fn);
        }
    }

    _simulate_all(&module);

    _report("fold", failures_before, 0);
    _dispose(&module);

    _run_both("fold(run)", &_build_fold, NULL, NULL, WOORT_EXPECTED_FOLD, 2);
}

/* ========== 3. 上限与深帧：被调函数 ========== */

/* func mix(a: int, b: real, c: bool) -> int { return a + int(b) + int(c); } */
WOORT_NODISCARD static woort_IRv2Function* _make_mix(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[3] = {
        WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_REAL, WOORT_IRv2_TYPE_BOOL
    };

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "mix", params, 3, WOORT_IRv2_TYPE_INT, &entry);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const sum = _add2(entry,
        _add2(entry, woort_IRv2_param(f, 0), _to_int(entry, woort_IRv2_param(f, 1))),
        _to_int(entry, woort_IRv2_param(f, 2)));
    (void)woort_IRv2_ret(entry, sum);
    return f;
}

/* func sum(n 个 INT 参数) -> int：全部相加 */
WOORT_NODISCARD static woort_IRv2Function* _make_sum(woort_IRv2Compiler* c, const char* name, uint32_t count)
{
    woort_IRv2Type* const types = (woort_IRv2Type*)malloc(count * sizeof(woort_IRv2Type));
    if (types == NULL)
    {
        _fail("%s: out of memory", name);
        return NULL;
    }

    for (uint32_t k = 0; k < count; ++k)
        types[k] = WOORT_IRv2_TYPE_INT;

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f =
        woort_IRv2_function(c, name, types, count, false, NULL, 0, &WOORT_TYPE_INT, &entry);
    free(types);

    if (f == NULL)
        return NULL;

    const woort_IRv2Value* acc = woort_IRv2_param(f, 0);
    for (uint32_t k = 1; k < count; ++k)
        acc = _add2(entry, acc, woort_IRv2_param(f, k));

    (void)woort_IRv2_ret(entry, acc);
    return f;
}

/* func caps_sum(p: int; 捕获 130 个 INT) -> int：p 加上全部捕获，每一步都经一次调用 */
WOORT_NODISCARD static woort_IRv2Function* _make_caps_sum(woort_IRv2Compiler* c, const woort_IRv2Function* add2)
{
    static const woort_IRv2Type params[1] = { WOORT_IRv2_TYPE_INT };

    woort_IRv2Type* const types = (woort_IRv2Type*)malloc(N130 * sizeof(woort_IRv2Type));
    if (types == NULL)
    {
        _fail("caps_sum: out of memory");
        return NULL;
    }

    for (uint32_t k = 0; k < N130; ++k)
        types[k] = WOORT_IRv2_TYPE_INT;

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f =
        woort_IRv2_function(c, "caps_sum", params, 1, false, types, N130, &WOORT_TYPE_INT, &entry);
    free(types);

    if (f == NULL)
        return NULL;

    const woort_IRv2Value* acc = woort_IRv2_param(f, 0);
    for (uint32_t k = 0; k < N130; ++k)
        acc = _call2(entry, add2, acc, woort_IRv2_capture(f, k));

    (void)woort_IRv2_ret(entry, acc);
    return f;
}

/* ========== 4. 融合用的小函数 ========== */

/*
 * func max(a: int, b: int) -> int { if (a < b) { return b; } return a; }
 * 块按创建顺序：entry、then、merge(v)。
 */
WOORT_NODISCARD static woort_IRv2Function* _make_max(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "max", WOORT_TWO_INTS, 2, WOORT_IRv2_TYPE_INT, &entry);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const a = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const b = woort_IRv2_param(f, 1);

    woort_IRv2Block* const then_block = _block(f);
    woort_IRv2Block* const merge = _int_block(f);
    if (then_block == NULL || merge == NULL)
        return f;

    const woort_IRv2Value* const a_arg[1] = { a };
    const woort_IRv2Value* const b_arg[1] = { b };
    (void)woort_IRv2_cond_br(entry, _less(entry, a, b), then_block, NULL, 0, merge, a_arg, 1);
    (void)woort_IRv2_br(then_block, merge, b_arg, 1);
    (void)woort_IRv2_ret(merge, woort_IRv2_block_param(merge, 0));
    return f;
}

/*
 * func countdown(n: int) -> int { return n + (n - 1) + ... + 1; }
 * entry → loop(v, sum)；loop：v > 0 时 body 带着 (v - 1, sum + v) 回到 loop，否则 exit(sum)。
 */
WOORT_NODISCARD static woort_IRv2Function* _make_countdown(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type loop_types[2] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT };

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const f = _function(c, "countdown", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &entry);
    if (f == NULL)
        return NULL;

    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* const one = _int(c, 1);

    woort_IRv2Block* const loop = woort_IRv2_block(f, loop_types, 2, NULL);
    _NOT_NULL(loop);
    woort_IRv2Block* const body = _block(f);
    woort_IRv2Block* const exit_block = _int_block(f);
    if (loop == NULL || body == NULL || exit_block == NULL)
        return f;

    const woort_IRv2Value* const start[2] = { n, zero };
    (void)woort_IRv2_br(entry, loop, start, 2);

    const woort_IRv2Value* const v = woort_IRv2_block_param(loop, 0);
    const woort_IRv2Value* const sum = woort_IRv2_block_param(loop, 1);

    const woort_IRv2Value* const result[1] = { sum };
    (void)woort_IRv2_cond_br(loop, _less(loop, zero, v), body, NULL, 0, exit_block, result, 1);

    const woort_IRv2Value* const next[2] = { _sub2(body, v, one), _add2(body, sum, v) };
    (void)woort_IRv2_br(body, loop, next, 2);

    (void)woort_IRv2_ret(exit_block, woort_IRv2_block_param(exit_block, 0));
    return f;
}

/* ========== 3（续）. 大程序 ========== */

/* 原生函数：第 0 个参数是其后实参的个数（变参约定的计数槽），其后是装箱的整数 */
static woort_api _sink_native(void)
{
    const woort_Int count = woort_int(0);
    woort_Int total = 0;

    for (woort_StackValue k = 1; k <= count; ++k)
        total += woort_unbox_int(k);

    return woort_ret_int(total);
}

/*
 * main 里按顺序放着 lowering 的各种情形。块按创建顺序：
 *   e → w → w_body → w_exit → c1 → f → f_body → f_even → f_merge → f_exit → c2 → pick → c3 → after
 *
 *   e         嵌套调用、向量 / map / struct、把 struct 的字段展开成实参；带变量的循环（w）
 *   c1        菱形：两个分支里再分岔，f_even 的 cond_br 两个目标都是 f_merge
 *   c2        自循环（带着 v + 1 跳回自己）
 *   c3        超过窗口的消费者：40 个装箱常量的向量、130 个捕获的闭包、40 个与 130 个实参的调用；
 *             运行期展开的原生调用；max；once
 *   after     读 once 初始化出来的槽，返回全部结果
 */
static void _build_sink(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const mix = _make_mix(c);
    woort_IRv2Function* const add2 = _binary(c, "add2", &_add2);
    woort_IRv2Function* const max = _make_max(c);
    woort_IRv2Function* const countdown = _make_countdown(c);
    woort_IRv2Function* const sum40 = _make_sum(c, "sum40", N40);
    woort_IRv2Function* const sum130 = _make_sum(c, "sum130", N130);
    woort_IRv2Function* caps_sum = NULL;
    if (add2 != NULL)
        caps_sum = _make_caps_sum(c, add2);

    if (mix == NULL || add2 == NULL || max == NULL || countdown == NULL || sum40 == NULL ||
        sum130 == NULL || caps_sum == NULL)
    {
        _fail("sink: a function could not be built");
        return;
    }

    woort_IRv2Global* const counter = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "counter");
    woort_IRv2Global* const inited = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "inited");
    woort_IRv2Global* const flag = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "flag");

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (counter == NULL || inited == NULL || flag == NULL || e == NULL)
    {
        _fail("sink: out of memory");
        return;
    }

    woort_IRv2Block* const w = _block(main);
    woort_IRv2Block* const w_body = _block(main);
    woort_IRv2Block* const w_exit = _block(main);
    woort_IRv2Block* const c1 = _block(main);
    woort_IRv2Block* const f = _block(main);
    woort_IRv2Block* const f_body = _block(main);
    woort_IRv2Block* const f_even = _block(main);
    woort_IRv2Block* const f_merge = _int_block(main);
    woort_IRv2Block* const f_exit = _int_block(main);
    woort_IRv2Block* const c2 = _int_block(main);
    woort_IRv2Block* const pick = _int_block(main);
    woort_IRv2Block* const c3 = _block(main);
    woort_IRv2Block* const after = _block(main);

    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* const one = _int(c, 1);
    const woort_IRv2Value* const two = _int(c, 2);
    const woort_IRv2Value* const three = _int(c, 3);
    const woort_IRv2Value* const four = _int(c, 4);
    const woort_IRv2Value* const five = _int(c, 5);
    const woort_IRv2Value* const seven = _int(c, 7);
    const woort_IRv2Value* const ten = _int(c, 10);
    const woort_IRv2Value* const eleven = _int(c, 11);
    const woort_IRv2Value* const twenty = _int(c, 20);
    const woort_IRv2Value* const thirty = _int(c, 30);

    (void)woort_IRv2_store(e, counter, five);

    /* 嵌套调用：mix(1 + 2, 2.5, true) */
    const woort_IRv2Value* const mix_args[3] = { _add2(e, one, two), _real(c, 2.5), _bool(c, true) };
    const woort_IRv2Value* const r_nested = _call(e, mix, mix_args, 3);             /* 6 */

    /* 向量与 map */
    const woort_IRv2Value* const v_items[3] = { one, two, three };
    woort_IRv2Value* const v = woort_IRv2_mk_vec(e, v_items, 3);
    const woort_IRv2Value* const r_vec = woort_IRv2_unbox(e, woort_IRv2_index_vec(e, v, two, WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT); /* 3 */

    const woort_IRv2Value* const map_items[4] = { one, ten, two, twenty };
    woort_IRv2Value* const m = woort_IRv2_mk_map(e, map_items, 4);
    const woort_IRv2Value* const r_map = woort_IRv2_unbox(e, woort_IRv2_index_map(e, m, two, WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT); /* 20 */

    /* struct 的字段展开成 mix 的三个实参 */
    static const woort_IRv2SpreadFieldMode field_modes[3] = {
        WOORT_IRv2_SPREAD_FIELD_COPY, WOORT_IRv2_SPREAD_FIELD_COPY, WOORT_IRv2_SPREAD_FIELD_COPY
    };
    const woort_IRv2Value* const fields[3] = { seven, _real(c, 2.5), _bool(c, true) };
    woort_IRv2Value* const s = woort_IRv2_mk_struct(e, fields, 3);
    const woort_IRv2Value* const unpacked[1] = { woort_IRv2_spread_struct(e, s, field_modes, 3) };
    const woort_IRv2Value* const r_fields = _call(e, mix, unpacked, 1);             /* 10 */

    /* 带变量的循环：i 从 0 到 4，acc 累加 countdown(i) */
    woort_IRv2Variable* const i = _variable(main, "i");
    woort_IRv2Variable* const acc = _variable(main, "acc");
    _store(e, i, zero);
    _store(e, acc, zero);
    (void)woort_IRv2_br(e, w, NULL, 0);

    (void)woort_IRv2_cond_br(w, _less(w, _load(w, i), five), w_body, NULL, 0, w_exit, NULL, 0);

    _store(w_body, acc, _add2(w_body, _load(w_body, acc), _call1(w_body, countdown, _load(w_body, i))));
    _store(w_body, i, _add2(w_body, _load(w_body, i), one));
    (void)woort_IRv2_br(w_body, w, NULL, 0);

    /* 循环里最后的两个值：留到 after 再读（变量在 after 没有支配性写入，所以在这里读出来） */
    const woort_IRv2Value* const r_acc = _load(w_exit, acc);                                 /* 20 */
    const woort_IRv2Value* const r_i = _load(w_exit, i);                                     /* 5 */
    (void)woort_IRv2_br(w_exit, c1, NULL, 0);

    /* 菱形：实际走的路径是 c1 → f → f_even → f_merge(20) → f_exit(21) */
    const woort_IRv2Value* const zero_arg[1] = { zero };
    const woort_IRv2Value* const ten_arg[1] = { ten };
    const woort_IRv2Value* const twenty_arg[1] = { twenty };
    const woort_IRv2Value* const thirty_arg[1] = { thirty };

    (void)woort_IRv2_cond_br(c1, _less(c1, two, three), f, NULL, 0, f_exit, zero_arg, 1);
    (void)woort_IRv2_cond_br(f, _less(f, two, one), f_body, NULL, 0, f_even, NULL, 0);
    (void)woort_IRv2_br(f_body, f_merge, ten_arg, 1);
    (void)woort_IRv2_cond_br(f_even, _less(f_even, four, five), f_merge, twenty_arg, 1, f_merge, thirty_arg, 1);

    const woort_IRv2Value* const plus_one[1] = { _add2(f_merge, woort_IRv2_block_param(f_merge, 0), one) };
    (void)woort_IRv2_br(f_merge, f_exit, plus_one, 1);

    /* 自循环：v < 3 时带着 v + 1 回到 c2，否则把 v 交给 pick */
    const woort_IRv2Value* const v0 = woort_IRv2_block_param(c2, 0);
    const woort_IRv2Value* const next_arg[1] = { _add2(c2, v0, one) };
    const woort_IRv2Value* const same_arg[1] = { v0 };

    (void)woort_IRv2_br(f_exit, c2, zero_arg, 1);
    (void)woort_IRv2_cond_br(c2, _less(c2, v0, three), c2, next_arg, 1, pick, same_arg, 1);

    const woort_IRv2Value* const r_diamond = woort_IRv2_block_param(f_exit, 0);               /* 21 */
    const woort_IRv2Value* const r_self = woort_IRv2_block_param(pick, 0);                    /* 3 */
    (void)woort_IRv2_br(pick, c3, NULL, 0);

    /* 40 个装箱的常量元素：超出窗口的 8 个槽临时预留 */
    const woort_IRv2Value* big_items[N40];
    for (uint32_t k = 0; k < N40; ++k)
        big_items[k] = woort_IRv2_const_box(c, _int(c, (woort_Int)k + 1));

    woort_IRv2Value* const big = woort_IRv2_mk_vec(c3, big_items, N40);
    const woort_IRv2Value* const r_big =
        woort_IRv2_unbox(c3, woort_IRv2_index_vec(c3, big, _int(c, (woort_Int)N40 - 1), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT); /* 40 */

    /* 运行期展开：元素个数、计数槽都到运行时才知道 */
    woort_IRv2Native* const native = woort_IRv2_native(c, &_sink_native, &WOORT_TYPE_INT, NULL, NULL);
    _NOT_NULL(native);

    const woort_IRv2Value* const rest_args[1] = { woort_IRv2_spread_rest(c3, v, 0, false) };
    const woort_IRv2Value* const r_rest = _call_native(c3, native, rest_args, 1);   /* 6 */

    /* 130 个捕获的闭包：超出窗口的 98 个槽临时预留 */
    const woort_IRv2Value* captures[N130];
    for (uint32_t k = 0; k < N130; ++k)
        captures[k] = _int(c, (woort_Int)k);

    woort_IRv2Value* const closure = woort_IRv2_mk_closure(c3, caps_sum, captures, N130);
    const woort_IRv2Value* const hundred[1] = { _int(c, 100) };
    const woort_IRv2Value* const r_caps =
        _call_value(c3, closure, WOORT_IRv2_TYPE_INT, hundred, 1);                  /* 8485 */

    /* 40 个常量实参 */
    const woort_IRv2Value* args40[N40];
    for (uint32_t k = 0; k < N40; ++k)
        args40[k] = _int(c, (woort_Int)k + 1);

    const woort_IRv2Value* const r_sum40 = _call(c3, sum40, args40, N40);           /* 820 */

    /* 130 个算出来的实参：每个都读一次全局槽再加常量 */
    const woort_IRv2Value* args130[N130];
    for (uint32_t k = 0; k < N130; ++k)
        args130[k] = _add2(c3, woort_IRv2_load(c3, counter), _int(c, (woort_Int)k));

    const woort_IRv2Value* const r_sum130 = _call(c3, sum130, args130, N130);       /* 9035 */

    const woort_IRv2Value* const low[2] = { three, ten };
    const woort_IRv2Value* const r_max1 = _call(c3, max, low, 2);                  /* 10 */
    const woort_IRv2Value* const high[2] = { twenty, eleven };
    const woort_IRv2Value* const r_max2 = _call(c3, max, high, 2);                 /* 20 */

    /* once：抢到初始化的线程接着执行，把 inited 置成 7、flag 置成 2，再去 after */
    (void)woort_IRv2_once(c3, flag, after);
    (void)woort_IRv2_store(c3, inited, seven);
    (void)woort_IRv2_a_store(c3, flag, two);
    (void)woort_IRv2_br(c3, after, NULL, 0);

    const woort_IRv2Value* const results[16] = {
        r_nested, r_vec, r_map, r_fields, r_acc, r_i, r_diamond, r_self,
        r_big, r_rest, r_caps, r_sum40, r_sum130, r_max1, r_max2, woort_IRv2_load(after, inited),
    };
    (void)woort_IRv2_ret(after, woort_IRv2_mk_vec(after, results, 16));
}

/* ===== 第二段（续）：大程序的检查 ===== */

static const long long WOORT_EXPECTED_SINK[16] = {
    6, 3, 20, 10, 20, 5, 21, 3, 40, 6, 8485, 820, 9035, 10, 20, 7
};

/* 第 index 条指令前面紧挨着的带栈检查的压栈的条数 */
WOORT_NODISCARD static size_t _pushes_before(const Fn* fn, size_t index)
{
    size_t count = 0;

    while (index-- > 0 &&
        _op(&fn->m_ins[index]) == WOORT_OPCODE_PUSHCHK && _mode(&fn->m_ins[index]) != 0)
    {
        ++count;
    }

    return count;
}

/* 助记符是 mnemonic、文本里含 text 的第一条指令；找不到返回 SIZE_MAX */
WOORT_NODISCARD static size_t _find_text(const Fn* fn, const char* mnemonic, const char* text)
{
    for (size_t i = 0; i < fn->m_count; ++i)
    {
        if (_is_mnemonic(&fn->m_ins[i], mnemonic) && strstr(fn->m_ins[i].m_text, text) != NULL)
            return i;
    }

    return SIZE_MAX;
}

/* acquire 读之后的普通读取即使留在原位，也不能跑到 acquire 前面。 */
static void _build_acquire_then_load(woort_IRv2Compiler* c)
{
    const woort_IRv2Global* const flag = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "flag");
    const woort_IRv2Global* const data = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "data");
    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);

    const woort_IRv2Value* const acquired = woort_IRv2_a_load(e, flag);
    const woort_IRv2Value* const loaded = woort_IRv2_load(e, data);
    /* 普通 LOAD 用两次，排除它自己下沉对检查的影响。这里只检查字节码，不执行。 */
    const woort_IRv2Value* const values[] = { acquired, loaded, loaded };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, values, 3));
}

/* 前面的调用改写同一个槽；若调用下沉越过 acquire，单线程就会读到旧值。 */
static void _build_call_then_acquire(woort_IRv2Compiler* c)
{
    const woort_IRv2Global* const flag = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "flag");
    const woort_IRv2Value* const ten = _int(c, 10);
    const woort_IRv2Value* const twenty = _int(c, 20);
    woort_IRv2Block* body = NULL;
    woort_IRv2Function* const write = _function(c, "write_flag", NULL, 0, WOORT_IRv2_TYPE_INT, &body);
    woort_IRv2_function_set_inline(write, WOORT_IRv2_INLINE_NEVER);
    (void)woort_IRv2_a_store(body, flag, twenty);
    (void)woort_IRv2_ret(body, twenty);

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    (void)woort_IRv2_a_store(e, flag, ten);
    const woort_IRv2Value* const written = _call(e, write, NULL, 0);
    const woort_IRv2Value* const acquired = woort_IRv2_a_load(e, flag);
    /* 先填 acquire 的槽，再填调用结果；两个值都只用一次。 */
    const woort_IRv2Value* const values[] = { acquired, written };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, values, 2));
}

static void _check_atomics(void)
{
    WOORT_RUN_TAG = "ALOAD before LOAD";
    const int failures = s_failures;
    Module m;
    _compile(&_build_acquire_then_load, &m);
    const Fn* const fn = _decoded(&m, "main");
    if (fn == NULL)
        _fail("ALOAD before LOAD: main not decoded");
    else
    {
        const size_t acquire = _find_text(fn, "ALOAD", "");
        const size_t load = _find_text(fn, "LOAD", "");
        if (acquire == SIZE_MAX || load == SIZE_MAX || acquire >= load)
            _fail("ALOAD before LOAD: the ordinary read must follow the acquire read");
    }
    _report("ALOAD before LOAD", failures, 0);
    _dispose(&m);

    static const long long expected[] = { 20, 20 };
    _run_both("call before ALOAD", &_build_call_then_acquire, NULL, NULL, expected, 2);
}

/* 走压栈路径的消费者：紧挨在它前面的正好是 pushes 条带栈检查的压栈 */
static void _check_push_consumer(const Fn* fn, size_t consumer, size_t pushes)
{
    if (consumer == SIZE_MAX)
    {
        _fail("limits(%s): the consumer was not found", _name(fn));
        return;
    }

    const size_t found = _pushes_before(fn, consumer);
    if (found != pushes)
        _fail("limits(%s): instruction %u is preceded by %u stack-checked pushes, expected %u",
            _name(fn), fn->m_ins[consumer].m_offset, (unsigned)found, (unsigned)pushes);
}

/*
 * 放不进窗口的消费者（值超过 32 个，或者带运行期展开）走压栈路径：入口的窗口仍是 32 格，
 * 函数体里没有别的 PUSHRCHK、没有 POPR，每个值一条带栈检查的压栈，消费指令自己弹栈，
 * sp 回到窗口底。被调的深函数（130 个参数、130 个捕获，窗口落到 -129 之下）照样只有入口一条 PUSHRCHK。
 */
static void _check_limits(void)
{
    WOORT_RUN_TAG = "limits";
    const int failures_before = s_failures;

    Module module;
    _compile(&_build_sink, &module);

    const Fn* const main = _decoded(&module, "main");
    const Fn* const caps_sum = _decoded(&module, "caps_sum");
    const Fn* const sum130 = _decoded(&module, "sum130");
    if (main == NULL || caps_sum == NULL || sum130 == NULL)
    {
        _fail("a function of the sink program was not decoded");
    }
    else
    {
        /* 入口一条 PUSHRCHK，没有 POPR；压栈路径上一共压了 40 + 130 + 1 + 40 + 130 次 */
        _check_reserves(main, 1, 0, 2 * (size_t)(N40 + N130) + 1);
        _check_reserves(caps_sum, 1, 0, 0);
        _check_reserves(sum130, 1, 0, 0);

        const uint32_t reserve = WOORT_BYTECODE(ABC24, main->m_ins[0].m_code[0]);
        if (reserve < 32)
            _fail("limits(main): the entry reserve is %u slots, less than the window alone", reserve);

        _check_push_consumer(main, _find_text(main, "MKVEC", "40 ->"), N40);
        _check_push_consumer(main, _find_text(main, "MKCLOSURE", "130 ->"), N130);

        /* 40 个与 130 个实参的调用：实参个数写在紧随其后的 RESULT 里 */
        static const char* const pops[2] = { "POP 40", "POP 130" };
        static const size_t args[2] = { N40, N130 };

        for (size_t k = 0; k < 2; ++k)
        {
            const size_t result = _find_text(main, "RESULT", pops[k]);
            if (result == SIZE_MAX)
                _fail("limits(main): no RESULT \"%s\"", pops[k]);
            else
                _check_push_consumer(main, result - 1, args[k]);
        }

        /* 运行期展开：UNPACKVECALL 压入元素，其后只压了计数 */
        const size_t native = _find_text(main, "CALLNFP", "");
        _check_push_consumer(main, native, 1);
        if (native != SIZE_MAX && native >= 2 && !_is_mnemonic(&main->m_ins[native - 2], "UNPACKVECALL"))
            _fail("limits(main): the pushed count of the run-time spread does not follow UNPACKVECALL");

        /* 130 个捕获的函数体里做 130 次调用 */
        const size_t calls = _count_op(caps_sum, WOORT_OPCODE_CALLNWO);
        if (calls != N130)
            _fail("limits(caps_sum): %u CALLNWO, expected %u", (unsigned)calls, N130);

        _simulate_all(&module);
    }

    _report("limits", failures_before, 0);
    _dispose(&module);

    _run_both("sink", &_build_sink, NULL, NULL, WOORT_EXPECTED_SINK, 16);
}

/* ===== 第二段（续）：融合与调试模式 ===== */

/* ========== 5. 融合 ========== */

/* main() = [max(3, 9), max(20, 11)] */
static void _build_fusion(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const max = _make_max(c);

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (max == NULL || e == NULL)
        return;

    const woort_IRv2Value* const low[2] = { _int(c, 3), _int(c, 9) };
    const woort_IRv2Value* const high[2] = { _int(c, 20), _int(c, 11) };
    const woort_IRv2Value* const results[2] = {
        _call(e, max, low, 2),
        _call(e, max, high, 2),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

/*
 * nonzero(x: int) = x != 0 ? 1 : 0，条件写成 INT 转 BOOL 的 cast；main = [nonzero(5), nonzero(0)]。
 * cast 只给 cond_br 用一次：融进条件跳转，跳转直接看 x 的寄存器（非零为真），不另外生成布尔值。
 */
static void _build_cast_cond(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const nonzero =
        _function(c, "nonzero", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &entry);
    _NOT_NULL(nonzero);

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);
    if (nonzero == NULL || e == NULL)
        return;

    woort_IRv2Block* const yes = _block(nonzero);
    woort_IRv2Block* const no = _block(nonzero);
    _NOT_NULL(yes);
    _NOT_NULL(no);

    if (yes == NULL || no == NULL)
        return;

    (void)woort_IRv2_cond_br(entry,
        woort_IRv2_cast(entry, woort_IRv2_param(nonzero, 0), WOORT_IRv2_TYPE_BOOL),
        yes, NULL, 0, no, NULL, 0);
    (void)woort_IRv2_ret(yes, _int(c, 1));
    (void)woort_IRv2_ret(no, _int(c, 0));

    const woort_IRv2Value* const five[1] = { _int(c, 5) };
    const woort_IRv2Value* const zero[1] = { _int(c, 0) };
    const woort_IRv2Value* const results[2] = {
        _call(e, nonzero, five, 1),
        _call(e, nonzero, zero, 1),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

/*
 * func down(n: int) { i = n; acc = 0; while (cast(i, BOOL)) { acc += i; --i } return acc; }
 * main() { return [down(5), down(0), down(2)]; }
 * 循环头里的 cast 与 0 比较，不会陷入，循环照常旋转：它随头里的指令搬到循环尾再算一遍，
 * 两处都融进条件跳转。
 */
static void _build_cast_loop(woort_IRv2Compiler* c)
{
    woort_IRv2Block* d_entry = NULL;
    woort_IRv2Function* const down = _function(c, "down", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &d_entry);
    if (down == NULL)
        return;

    woort_IRv2Variable* const i = _variable(down, "i");
    woort_IRv2Variable* const acc = _variable(down, "acc");
    const woort_IRv2Value* const one = _int(c, 1);

    _store(d_entry, i, woort_IRv2_param(down, 0));
    _store(d_entry, acc, _int(c, 0));

    woort_IRv2Block* const loop = _block(down);
    woort_IRv2Block* const body = _block(down);
    woort_IRv2Block* const exit_block = _block(down);

    (void)woort_IRv2_br(d_entry, loop, NULL, 0);
    (void)woort_IRv2_cond_br(loop, woort_IRv2_cast(loop, _load(loop, i), WOORT_IRv2_TYPE_BOOL),
        body, NULL, 0, exit_block, NULL, 0);

    _store(body, acc, _add2(body, _load(body, acc), _load(body, i)));
    _store(body, i, _sub2(body, _load(body, i), one));
    (void)woort_IRv2_br(body, loop, NULL, 0);

    (void)woort_IRv2_ret(exit_block, _load(exit_block, acc));

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _function(c, "main", NULL, 0, WOORT_IRv2_TYPE_VEC, &e);
    if (main == NULL)
        return;

    (void)woort_IRv2_set_entry(c, main);

    const woort_IRv2Value* const five[1] = { _int(c, 5) };
    const woort_IRv2Value* const zero[1] = { _int(c, 0) };
    const woort_IRv2Value* const two[1] = { _int(c, 2) };
    const woort_IRv2Value* const results[3] = {
        _call(e, down, five, 1),
        _call(e, down, zero, 1),
        _call(e, down, two, 1),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 3));
}

static const long long WOORT_EXPECTED_FUSION[2] = { 9, 20 };
static const long long WOORT_EXPECTED_LOOP[1] = { 10 };
static const long long WOORT_EXPECTED_CAST_COND[2] = { 1, 0 };
static const long long WOORT_EXPECTED_CAST_LOOP[3] = { 15, 0, 3 };

/* fn 里某种主指令恰好 expected 条 */
static void _expect_op(const Fn* fn, const char* what, uint32_t opcode, size_t expected)
{
    const size_t found = _count_op(fn, opcode);
    if (found != expected)
        _fail("fusion(%s): %u %s, expected %u", _name(fn), (unsigned)found, what, (unsigned)expected);
}

/* fn 里助记符为 mnemonic 的指令恰好 expected 条 */
static void _expect_mnemonic(const Fn* fn, const char* mnemonic, size_t expected)
{
    const size_t found = _count_mnemonic(fn, mnemonic);
    if (found != expected)
        _fail("fusion(%s): %u %s, expected %u", _name(fn), (unsigned)found, mnemonic, (unsigned)expected);
}

/* 没有落单的比较，也没有不带比较的条件跳转：比较都融进了 JFDCMP / JBCKCMP */
static void _expect_fused_compare(const Fn* fn)
{
    _expect_mnemonic(fn, "LTI", 0);
    _expect_op(fn, "JFWDCND", WOORT_OPCODE_JFWDCND, 0);
    _expect_op(fn, "JBCKCND", WOORT_OPCODE_JBCKCND, 0);
}

static void _check_fusion(void)
{
    WOORT_RUN_TAG = "fusion";
    const int failures_before = s_failures;

    Module module;
    _compile(&_build_fusion, &module);

    const Fn* const max = _decoded(&module, "max");
    if (max == NULL)
        _fail("max not decoded");
    else
    {
        /*
         * max：then 是 entry 的下一个块，真边直接落下；merge 是 then 的下一个块，then 去 merge 也不用跳；
         * 只有假边（entry 去 merge）是一条向前的比较跳转。两条边各搬一次 merge 的参数。
         */
        _expect_op(max, "JFDCMP", WOORT_OPCODE_JFDCMP, 1);
        _expect_op(max, "JBCKCMP", WOORT_OPCODE_JBCKCMP, 0);
        _expect_op(max, "JFWD", WOORT_OPCODE_JFWD, 0);
        _expect_op(max, "JBCK", WOORT_OPCODE_JBCK, 0);
        _expect_op(max, "MOV", WOORT_OPCODE_MOV, 2);
        _expect_fused_compare(max);
        _simulate_all(&module);
    }

    _report("fusion(max)", failures_before, 0);
    _dispose(&module);

    const int loop_failures = s_failures;

    Module loop;
    _compile(&_build_loop_vec, &loop);

    const Fn* const main = _decoded(&loop, "main");
    if (main == NULL)
    {
        _fail("main not decoded");
    }
    else
    {
        /*
         * 循环旋转：loop 只剩入口那一次检查（一条向前的比较跳转），体是 loop 的下一个块，真边直接落下；
         * 条件在体的末尾再算一遍，融进回边的比较跳转，没有无条件的回边。i + 1 就地算进体的参数的寄存器
         * （一条 CADDI），所以唯一的 MOV 是调用实参进窗口。
         */
        _expect_op(main, "CALLNWO", WOORT_OPCODE_CALLNWO, 1);
        _expect_mnemonic(main, "CADDI", 1);
        _expect_op(main, "JFWD", WOORT_OPCODE_JFWD, 0);
        _expect_op(main, "JBCK", WOORT_OPCODE_JBCK, 0);
        _expect_op(main, "JFDCMP", WOORT_OPCODE_JFDCMP, 1);
        _expect_op(main, "JBCKCMP", WOORT_OPCODE_JBCKCMP, 1);
        _expect_op(main, "MOV", WOORT_OPCODE_MOV, 1);
        _expect_fused_compare(main);
        _simulate_all(&loop);
    }

    _report("fusion(loop)", loop_failures, 0);
    _dispose(&loop);

    const int cast_failures = s_failures;
    WOORT_RUN_TAG = "fusion(cast)";

    Module cast_module;
    _compile(&_build_cast_cond, &cast_module);

    const Fn* const nonzero = _decoded(&cast_module, "nonzero");
    if (nonzero == NULL)
        _fail("nonzero not decoded");
    else
    {
        /*
         * nonzero：cast 融进条件跳转，跳转直接看参数的寄存器（非零为真），没有 NEI，也没有别的指令。
         * yes 是 entry 的下一个块，真边直接落下；假边跳走，条件取反成「等于 0」。
         */
        _expect_mnemonic(nonzero, "NEI", 0);
        _expect_op(nonzero, "JFWDCND", WOORT_OPCODE_JFWDCND, 1);
        _expect_op(nonzero, "JFDCMP", WOORT_OPCODE_JFDCMP, 0);
        _expect_op(nonzero, "JBCKCMP", WOORT_OPCODE_JBCKCMP, 0);
        _expect_op(nonzero, "MOV", WOORT_OPCODE_MOV, 0);
        _expect_op(nonzero, "LOAD", WOORT_OPCODE_LOAD, 0);

        if (nonzero->m_count != 3)
            _fail("fusion(%s): %u instructions, expected 3", _name(nonzero), (unsigned)nonzero->m_count);

        _simulate_all(&cast_module);
    }

    _report("fusion(cast)", cast_failures, 0);
    _dispose(&cast_module);

    const int cast_loop_failures = s_failures;
    WOORT_RUN_TAG = "fusion(cast loop)";

    Module cast_loop;
    _compile(&_build_cast_loop, &cast_loop);

    const Fn* const down = _decoded(&cast_loop, "down");
    if (down == NULL)
        _fail("down not decoded");
    else
    {
        /*
         * down：循环照常旋转，循环头里的 cast 搬到循环尾再算一遍，两处都融进条件跳转：
         * 一条向前的「等于 0」跳出循环，一条向后的「非零」回到体，没有 NEI，也没有无条件的回边。
         */
        _expect_mnemonic(down, "NEI", 0);
        _expect_op(down, "JFWDCND", WOORT_OPCODE_JFWDCND, 1);
        _expect_op(down, "JBCKCND", WOORT_OPCODE_JBCKCND, 1);
        _expect_op(down, "JFWD", WOORT_OPCODE_JFWD, 0);
        _expect_op(down, "JBCK", WOORT_OPCODE_JBCK, 0);
        _expect_op(down, "JFDCMP", WOORT_OPCODE_JFDCMP, 0);
        _expect_op(down, "JBCKCMP", WOORT_OPCODE_JBCKCMP, 0);
        _simulate_all(&cast_loop);
    }

    _report("fusion(cast loop)", cast_loop_failures, 0);
    _dispose(&cast_loop);

    _run_both("fusion", &_build_fusion, NULL, NULL, WOORT_EXPECTED_FUSION, 2);
    _run_both("fusion(loop)", &_build_loop_vec, NULL, NULL, WOORT_EXPECTED_LOOP, 1);
    _run_both("fusion(cast)", &_build_cast_cond, NULL, NULL, WOORT_EXPECTED_CAST_COND, 2);
    _run_both("fusion(cast loop)", &_build_cast_loop, NULL, NULL, WOORT_EXPECTED_CAST_LOOP, 3);
}

/* ========== 6. 调试模式 ========== */

/* main() { acc = 0; i = 0; while (i < 10) { acc += i; ++i; } return [acc, i]; } */
static void _build_debug_loop(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _function(c, "main", NULL, 0, WOORT_IRv2_TYPE_VEC, &e);
    if (main == NULL)
        return;

    (void)woort_IRv2_set_entry(c, main);

    woort_IRv2Variable* const i = _variable(main, "i");
    woort_IRv2Variable* const acc = _variable(main, "acc");

    _store(e, i, _int(c, 0));
    _store(e, acc, _int(c, 0));

    woort_IRv2Block* const loop = _block(main);
    woort_IRv2Block* const body = _block(main);
    woort_IRv2Block* const exit_block = _block(main);

    (void)woort_IRv2_br(e, loop, NULL, 0);
    (void)woort_IRv2_cond_br(loop, _less(loop, _load(loop, i), _int(c, 10)),
        body, NULL, 0, exit_block, NULL, 0);

    _store(body, acc, _add2(body, _load(body, acc), _load(body, i)));
    _store(body, i, _add2(body, _load(body, i), _int(c, 1)));
    (void)woort_IRv2_br(body, loop, NULL, 0);

    const woort_IRv2Value* const results[2] = { _load(exit_block, acc), _load(exit_block, i) };
    (void)woort_IRv2_ret(exit_block, woort_IRv2_mk_vec(exit_block, results, 2));
}

static void _build_debug(woort_IRv2Compiler* c)
{
    woort_IRv2_set_debug_variables(c, true);
    _build_debug_loop(c);
}

static const long long WOORT_EXPECTED_DEBUG[2] = { 45, 10 };

/*
 * fn 里「一条算术指令读了槽 home，并把结果写回 home」的次数，调试模式下写变量的两种形态：
 * 值算在临时槽里再搬回 home（一条读了 home 的加法紧跟一条 MOV home = 结果），
 * 或者值直接算进 home（复合形式 [home] += …，见 LIR 的单用途结果的 MOV 并进生产者）。
 */
WOORT_NODISCARD static size_t _count_write_backs(const Fn* fn, int32_t home)
{
    size_t count = 0;

    for (size_t i = 0; i < fn->m_count; ++i)
    {
        int32_t a = 0;
        int32_t b = 0;

        /* 复合形式：[home] += …，目的地就是读的左操作数 */
        if (_op(&fn->m_ins[i]) == WOORT_OPCODE_OPCIASMD)
        {
            count += _sb_offset(&fn->m_ins[i], 0, &a) && a == home;
            continue;
        }

        if (_op(&fn->m_ins[i]) != WOORT_OPCODE_OPIASMD ||
            !_sb_offset(&fn->m_ins[i], 0, &a) || !_sb_offset(&fn->m_ins[i], 1, &b) ||
            (a != home && b != home))
        {
            continue;
        }

        int32_t result = 0;
        int32_t move_dst = 0;
        int32_t move_src = 0;

        if (i + 1 >= fn->m_count || !_sb_offset(&fn->m_ins[i], 2, &result))
            continue;

        const Ins* const next = &fn->m_ins[i + 1];
        count += _op(next) == WOORT_OPCODE_MOV && _sb_offset(next, 0, &move_dst) &&
            _sb_offset(next, 1, &move_src) && move_dst == home && move_src == result;
    }

    return count;
}

/* fn 里复合形式的算术指令直接以 home 为目的地的条数 */
WOORT_NODISCARD static size_t _count_compound_into(const Fn* fn, int32_t home)
{
    size_t count = 0;

    for (size_t i = 0; i < fn->m_count; ++i)
    {
        int32_t dst = 0;
        count += _op(&fn->m_ins[i]) == WOORT_OPCODE_OPCIASMD &&
            _sb_offset(&fn->m_ins[i], 0, &dst) && dst == home;
    }

    return count;
}

/*
 * 调试模式：变量登记进调试信息，各占一个槽；循环体里读它从这个槽读，写回也写回这个槽
 * （这个程序里每个变量在循环体里写一次）。SSA 模式下不登记，变量提升成块参数。
 */
static void _check_debug(void)
{
    WOORT_RUN_TAG = "debug";
    const int failures_before = s_failures;

    Module debug;
    _compile(&_build_debug, &debug);

    const Fn* const main = _decoded(&debug, "main");
    if (main == NULL)
    {
        _fail("main not decoded");
    }
    else
    {
        _check_reserves(main, 1, 0, 0);
        _simulate_all(&debug);

        static const char* const names[2] = { "i", "acc" };
        const woort_Vector_t* const records = &main->m_function->m_lir->m_local_var_records;

        if (_woort_vector_size(records) != 2)
            _fail("debug(main): %u variables recorded for the debugger, expected 2",
                (unsigned)_woort_vector_size(records));

        for (size_t k = 0; k < 2; ++k)
        {
            size_t matches = 0;
            for (size_t j = 0; j < _woort_vector_size(records); ++j)
            {
                const woort_LocalVarRecord_t* const record =
                    (const woort_LocalVarRecord_t*)_woort_vector_at(records, j);
                if (strcmp(record->m_name, names[k]) != 0)
                    continue;

                ++matches;
                const int32_t home = record->m_ir_value->m_assigned_stack_offset;
                const size_t write_backs = _count_write_backs(main, home);
                if (write_backs != 1)
                    _fail("debug(main): \"%s\" lives in [SB %d], where it is read and written back "
                        "%u times in the loop body, expected 1", names[k], home, (unsigned)write_backs);

                /* 循环体里的那次写回是直接算进变量独占的槽（复合形式），不经过临时槽的 MOV */
                const size_t compound = _count_compound_into(main, home);
                if (compound != 1)
                    _fail("debug(main): \"%s\" lives in [SB %d], where %u compound arithmetic "
                        "instructions write it, expected 1 (acc += i and i += 1 are computed straight "
                        "into the variable's slot)", names[k], home, (unsigned)compound);
            }

            if (matches != 1)
                _fail("debug(main): variable \"%s\" is recorded %u times, expected once",
                    names[k], (unsigned)matches);
        }
    }

    _dispose(&debug);

    Module ssa;
    _compile(&_build_debug_loop, &ssa);

    const Fn* const plain = _decoded(&ssa, "main");
    if (plain == NULL)
    {
        _fail("main not decoded");
    }
    else
    {
        _check_reserves(plain, 1, 0, 0);
        _simulate_all(&ssa);

        if (_woort_vector_size(&plain->m_function->m_lir->m_local_var_records) != 0)
            _fail("debug(main, ssa): %u variables recorded for the debugger, expected 0",
                (unsigned)_woort_vector_size(&plain->m_function->m_lir->m_local_var_records));
    }

    _dispose(&ssa);

    _report("debug", failures_before, 0);
    _run_both("debug", &_build_debug, NULL, NULL, WOORT_EXPECTED_DEBUG, 2);
}

/*
 * v = g; old = v; v = 2; return [old, v]：读取点之后又写 v，old 用的是读取点先读出来的副本。
 * 第一次写进去的是全局槽里的值（运行之前由宿主放上 1）：写进去的若是常量，化简会把读取直接换成
 * 那个常量，就没有副本了。
 */
static woort_IRv2Global* s_home_global;

static void _build_debug_home(woort_IRv2Compiler* c)
{
    woort_IRv2_set_debug_variables(c, true);

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    if (main == NULL)
        return;

    s_home_global = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "g");
    _NOT_NULL(s_home_global);
    if (s_home_global == NULL)
        return;

    woort_IRv2Variable* const v = _variable(main, "v");
    _store(e, v, woort_IRv2_load(e, s_home_global));
    const woort_IRv2Value* const old = _load(e, v);
    _store(e, v, _int(c, 2));

    const woort_IRv2Value* const results[2] = { old, _load(e, v) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 2));
}

static const long long WOORT_EXPECTED_DEBUG_HOME[2] = { 1, 2 };

/* 运行之前：全局槽里放上 1 */
static void _fill_debug_home(woort_CodeEnv* cenv)
{
    bool locked = woort_GC_sync_marking_lock();

    woort_Value value;
    value.m_integer = 1;
    woort_CodeEnv_set_static_value(cenv, woort_IRv2_global_index(s_home_global), &value);

    if (locked) woort_GC_sync_marking_unlock();
}

/*
 * 调试模式：读取点先读出来的副本是一条读变量槽的 MOV，它不能把紧挨在前面那次写并走
 * （LIR 把 MOV 并进生产者）——两次写都落进变量的槽，槽里始终是变量当前的值。
 */
static void _check_debug_home(void)
{
    WOORT_RUN_TAG = "debug home";
    const int failures_before = s_failures;

    Module module;
    _compile(&_build_debug_home, &module);

    const Fn* const main = _decoded(&module, "main");
    if (main == NULL)
    {
        _fail("main not decoded");
    }
    else
    {
        _check_reserves(main, 1, 0, 0);
        _simulate_all(&module);

        const woort_Vector_t* const records = &main->m_function->m_lir->m_local_var_records;

        if (_woort_vector_size(records) != 1)
        {
            _fail("debug home(main): %u variables recorded for the debugger, expected 1",
                (unsigned)_woort_vector_size(records));
        }
        else
        {
            const woort_LocalVarRecord_t* const record =
                (const woort_LocalVarRecord_t*)_woort_vector_at(records, 0);
            const int32_t home = record->m_ir_value->m_assigned_stack_offset;

            size_t stores = 0;   /* 写进变量的槽的装载（v = g 读出来的全局槽，与 v = 2 的常量） */
            size_t copies = 0;   /* 从变量的槽读出来的 MOV（读取点的副本） */

            for (size_t i = 0; i < main->m_count; ++i)
            {
                const Ins* const ins = &main->m_ins[i];
                int32_t slot = 0;

                stores += _op(ins) == WOORT_OPCODE_LOAD && _sb_offset(ins, 0, &slot) && slot == home;
                copies += _op(ins) == WOORT_OPCODE_MOV && _sb_offset(ins, 1, &slot) && slot == home;
            }

            if (stores != 2)
                _fail("debug home(main): \"v\" lives in [SB %d], where %u constant loads write, expected 2 "
                    "(v = g must land in the slot, not only in the copy taken at the read point)",
                    home, (unsigned)stores);

            if (copies != 1)
                _fail("debug home(main): \"v\" lives in [SB %d], from which %u MOVs copy, expected 1 "
                    "(the value taken at the read point)", home, (unsigned)copies);
        }
    }

    _dispose(&module);

    _report("debug home", failures_before, 0);
    _run_both("debug home", &_build_debug_home, &_fill_debug_home, NULL, WOORT_EXPECTED_DEBUG_HOME, 2);
}

/* ========== 5b. 调试信息里的参数与捕获值 ========== */

typedef enum DebugNames
{
    WOORT_DEBUG_NAMES_NONE,       /* 不取名 */
    WOORT_DEBUG_NAMES_SET,        /* 取名 */
    WOORT_DEBUG_NAMES_SET_DEBUG,  /* 取名，调试变量模式 */

} DebugNames;

static DebugNames s_debug_names;

/*
 * combine(a: int, b: int, x: int [捕获], k: int [捕获]) -> int：return (a + b) * k - x
 * a、b、k 取调试名，x 不取。main 用捕获 (11, 3) 的闭包调它：combine(5, 7)，结果放进向量。
 */
static void _build_debug_names(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[2] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT };
    static const woort_IRv2Type captures[2] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_INT };

    if (s_debug_names == WOORT_DEBUG_NAMES_SET_DEBUG)
        woort_IRv2_set_debug_variables(c, true);

    woort_IRv2Block* body = NULL;
    woort_IRv2Function* const combine = woort_IRv2_function(c, "combine", params, 2, false,
        captures, 2, &WOORT_TYPE_INT, &body);
    _NOT_NULL(combine);

    if (combine != NULL)
    {
        if (s_debug_names != WOORT_DEBUG_NAMES_NONE)
        {
            char name_buf[16];
            (void)snprintf(name_buf, sizeof(name_buf), "%s", "stale");
            if (!woort_IRv2_set_debug_name(combine, woort_IRv2_param(combine, 0), name_buf))
                _fail("set_debug_name: out of memory");

            (void)snprintf(name_buf, sizeof(name_buf), "%s", "a");
            if (!woort_IRv2_set_debug_name(combine, woort_IRv2_param(combine, 0), name_buf) ||
                !woort_IRv2_set_debug_name(combine, woort_IRv2_param(combine, 1), "b") ||
                !woort_IRv2_set_debug_name(combine, woort_IRv2_capture(combine, 1), "k"))
            {
                _fail("set_debug_name: out of memory");
            }
            (void)snprintf(name_buf, sizeof(name_buf), "%s", "mutated");
        }

        (void)woort_IRv2_ret(body, _sub2(body,
            _mul2(body,
                _add2(body, woort_IRv2_param(combine, 0), woort_IRv2_param(combine, 1)),
                woort_IRv2_capture(combine, 1)),
            woort_IRv2_capture(combine, 0)));
    }

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);

    const woort_IRv2Value* const captured[2] = { _int(c, 11), _int(c, 3) };
    const woort_IRv2Value* const closure = woort_IRv2_mk_closure(e, combine, captured, 2);
    _NOT_NULL(closure);

    const woort_IRv2Value* const args[2] = { _int(c, 5), _int(c, 7) };
    const woort_IRv2Value* const results[1] = {
        _call_value(e, closure, WOORT_IRv2_TYPE_INT, args, 2)
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 1));
}

static const long long WOORT_EXPECTED_DEBUG_NAMES[1] = { 25 };

/* 函数登记在调试信息里的名字 name 所在的槽；没登记时返回 false */
WOORT_NODISCARD static bool _recorded_slot(const Fn* fn, const char* name, int32_t* out_slot)
{
    const woort_Vector_t* const records = &fn->m_function->m_lir->m_local_var_records;

    for (size_t j = 0; j < _woort_vector_size(records); ++j)
    {
        const woort_LocalVarRecord_t* const record =
            (const woort_LocalVarRecord_t*)_woort_vector_at(records, j);

        if (strcmp(record->m_name, name) == 0)
        {
            *out_slot = record->m_ir_value->m_assigned_stack_offset;
            return true;
        }
    }

    return false;
}

/* 两个函数的指令逐条相同：条数与反汇编文本 */
WOORT_NODISCARD static bool _same_code(const Fn* a, const Fn* b)
{
    if (a->m_count != b->m_count)
        return false;

    for (size_t i = 0; i < a->m_count; ++i)
    {
        if (strcmp(a->m_ins[i].m_text, b->m_ins[i].m_text) != 0)
            return false;
    }

    return true;
}

/* combine 的调试信息：a、b、k 各登记在调用方填好的槽上，x 没有；CodeEnv 收到的条数与之相同 */
static void _check_named_records(const Module* m)
{
    const Fn* const combine = _decoded(m, "combine");
    if (combine == NULL)
    {
        _fail("combine not decoded");
        return;
    }

    static const char* const names[3] = { "a", "b", "k" };

    /* 参数 i 在 [SB 3 + i]，捕获 i 在 [SB -i] */
    static const int32_t slots[3] = { 3, 4, -1 };

    const woort_Vector_t* const records = &combine->m_function->m_lir->m_local_var_records;

    if (_woort_vector_size(records) != 3)
        _fail("debug names(combine): %u names recorded, expected 3 (a, b, k)",
            (unsigned)_woort_vector_size(records));

    for (size_t i = 0; i < 3; ++i)
    {
        int32_t slot = 0;

        if (!_recorded_slot(combine, names[i], &slot))
            _fail("debug names(combine): \"%s\" is not recorded", names[i]);
        else if (slot != slots[i])
            _fail("debug names(combine): \"%s\" is recorded in [SB %d], expected [SB %d]: the slot "
                "the caller fills", names[i], slot, slots[i]);
    }

    int32_t slot = 0;
    if (_recorded_slot(combine, "x", &slot))
        _fail("debug names(combine): \"x\" has no name, but is recorded in [SB %d]", slot);

    /* CodeEnv 里那份是调试器读的 */
    const woort_FunctionBoundary_t* const boundary =
        _woort_CodeEnv_find_function_boundary_by_offset(
            m->m_cenv, (uint32_t)combine->m_function->m_lir->m_code_offset);

    /* OPTIONAL */ const woort_Vector_t* in_cenv = NULL;

    if (boundary == NULL ||
        !_woort_CodeEnv_find_local_vars_by_boundary(m->m_cenv, boundary, &in_cenv))
    {
        _fail("debug names(combine): the CodeEnv has no debug information for the function");
    }
    else if (_woort_vector_size(in_cenv) != _woort_vector_size(records))
        _fail("debug names(combine): the CodeEnv holds %u names, the function recorded %u",
            (unsigned)_woort_vector_size(in_cenv), (unsigned)_woort_vector_size(records));
}

/*
 * 取了调试名的参数与捕获值：登记的是调用方填好的槽，参数 i 在 [SB 3 + i]、捕获 i 在 [SB -i]；
 * 没取名的不登记。SSA 模式与调试变量模式下相同，取名不多出一条指令。
 */
static void _check_debug_names(void)
{
    static const DebugNames modes[2] = { WOORT_DEBUG_NAMES_SET, WOORT_DEBUG_NAMES_SET_DEBUG };

    WOORT_RUN_TAG = "debug names";
    const int failures_before = s_failures;

    s_debug_names = WOORT_DEBUG_NAMES_NONE;

    Module plain;
    _compile(&_build_debug_names, &plain);

    const Fn* const plain_combine = _decoded(&plain, "combine");
    const Fn* const plain_main = _decoded(&plain, "main");

    for (size_t i = 0; i < 2; ++i)
    {
        s_debug_names = modes[i];

        Module named;
        _compile(&_build_debug_names, &named);

        _simulate_all(&named);
        _check_named_records(&named);

        /* 取名不多出指令：两个函数的指令逐条相同 */
        const Fn* const combine = _decoded(&named, "combine");
        const Fn* const main = _decoded(&named, "main");

        if (combine == NULL || plain_combine == NULL || !_same_code(combine, plain_combine))
            _fail("debug names: naming the parameters changes the code of combine");
        if (main == NULL || plain_main == NULL || !_same_code(main, plain_main))
            _fail("debug names: naming the parameters changes the code of main");

        _dispose(&named);
    }

    /* 不取名的函数什么都不登记 */
    if (plain_combine != NULL &&
        _woort_vector_size(&plain_combine->m_function->m_lir->m_local_var_records) != 0)
        _fail("debug names(combine, unnamed): %u names recorded, expected 0",
            (unsigned)_woort_vector_size(&plain_combine->m_function->m_lir->m_local_var_records));

    _dispose(&plain);

    _report("debug names", failures_before, 0);

    s_debug_names = WOORT_DEBUG_NAMES_SET;
    _run_both("debug names", &_build_debug_names, NULL, NULL, WOORT_EXPECTED_DEBUG_NAMES, 1);

    s_debug_names = WOORT_DEBUG_NAMES_SET_DEBUG;
    _run_both("debug names(debug variables)", &_build_debug_names, NULL, NULL,
        WOORT_EXPECTED_DEBUG_NAMES, 1);
}

/*
 * down(n: int) -> int：return n == 0 ? 0 : down(n - 1)，n 取调试名。
 * 尾递归消除把参数变成循环头的块参数，槽里只剩第一次调用的实参，不再登记；开关关着时照常登记。
 */
static void _build_debug_tail(woort_IRv2Compiler* c)
{
    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const down = _function(c, "down", WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &entry);
    _NOT_NULL(down);

    if (down == NULL)
        return;

    if (!woort_IRv2_set_debug_name(down, woort_IRv2_param(down, 0), "n"))
        _fail("debug tail: set_debug_name: out of memory");

    woort_IRv2Block* const zero = _block(down);
    woort_IRv2Block* const deeper = _block(down);

    (void)woort_IRv2_cond_br(entry, woort_IRv2_cmp(entry, WOORT_IRv2_PRED_EQ,
        woort_IRv2_param(down, 0), _int(c, 0)),
        zero, NULL, 0, deeper, NULL, 0);
    (void)woort_IRv2_ret(zero, _int(c, 0));
    (void)woort_IRv2_ret(deeper, _call1(deeper, down, _sub2(deeper, woort_IRv2_param(down, 0), _int(c, 1))));

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);

    const woort_IRv2Value* const results[1] = { _call1(e, down, _int(c, 4)) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 1));
}

static void _check_debug_tail(void)
{
    WOORT_RUN_TAG = "debug tail";
    const int failures_before = s_failures;

    const uint32_t passes = _woort_setting_get_optimize_passes();
    const uint32_t bit = WOORT_IRV2_PASS_BIT(WOORT_IRV2_PASS_TAIL_RECURSION);

    /* 开关关着：参数留在自己的槽里，照常登记 */
    _woort_setting_set_optimize_passes(passes & ~bit);

    Module kept;
    _compile(&_build_debug_tail, &kept);

    const Fn* const kept_down = _decoded(&kept, "down");
    int32_t slot = 0;

    if (kept_down == NULL)
        _fail("down not decoded");
    else if (!_recorded_slot(kept_down, "n", &slot))
        _fail("debug tail: \"n\" is not recorded");
    else if (slot != 3)
        _fail("debug tail: \"n\" is recorded in [SB %d], expected [SB 3]", slot);

    _dispose(&kept);

    /* 开关打开：函数成了循环，槽里是第一次调用的实参 */
    _woort_setting_set_optimize_passes(passes | bit);

    Module looped;
    _compile(&_build_debug_tail, &looped);

    const Fn* const looped_down = _decoded(&looped, "down");

    if (looped_down == NULL)
        _fail("down not decoded");
    else if (_count_op(looped_down, WOORT_OPCODE_JBCK) == 0)
        _fail("debug tail: down has no backedge, the tail call was not eliminated");
    else if (_recorded_slot(looped_down, "n", &slot))
    {
        _fail("debug tail: the parameter of the tail call became a block parameter, but \"n\" is "
            "still recorded in [SB %d]", slot);
    }
    else
    {
        /* 尾递归消除后参数改在位置表里：函数入口（0 起）仍在参数槽 [SB 3] */
        const woort_Vector_t* const locs = &looped_down->m_function->m_lir->m_var_locations;
        bool has_entry = false;
        for (size_t j = 0; j < _woort_vector_size(locs); ++j)
        {
            const woort_VarLocation_t* const loc =
                (const woort_VarLocation_t*)_woort_vector_at(locs, j);
            if (strcmp(loc->m_name, "n") == 0 && loc->m_begin == 0)
            {
                has_entry = true;
                if (loc->m_is_constant || loc->m_stack_offset != 3 || loc->m_end == 0)
                    _fail("debug tail: \"n\" entry range is [%u, %u) const=%d slot=%d, expected [0, >0) stack 3",
                        (unsigned)loc->m_begin, (unsigned)loc->m_end,
                        loc->m_is_constant ? 1 : 0, (int)loc->m_stack_offset);
            }
        }
        if (!has_entry)
            _fail("debug tail: \"n\" has no entry range in m_var_locations");
    }

    _dispose(&looped);

    _woort_setting_set_optimize_passes(passes);

    _report("debug tail", failures_before, 0);

    static const long long expected[1] = { 0 };

    _run_both("debug tail", &_build_debug_tail, NULL, NULL, expected, 1);
}

static char s_wide_names[N130][12];

/*
 * wide() -> int：130 个捕获，全部取调试名，返回最后一个。main 用 0..129 建闭包并调用。
 * 放不下帧窗口、由序言搬走的三个（下标 126 起）不登记：序言执行之前那个槽里还没有值。
 */
static void _build_debug_wide(woort_IRv2Compiler* c)
{
    woort_IRv2Type types[N130];
    const woort_IRv2Value* captures[N130];

    for (uint32_t k = 0; k < N130; ++k)
    {
        types[k] = WOORT_IRv2_TYPE_INT;
        captures[k] = _int(c, k);
        (void)snprintf(s_wide_names[k], sizeof(s_wide_names[k]), "c%u", k);
    }

    woort_IRv2Block* entry = NULL;
    woort_IRv2Function* const wide = woort_IRv2_function(c, "wide", NULL, 0, false,
        types, N130, &WOORT_TYPE_INT, &entry);
    _NOT_NULL(wide);

    if (wide == NULL)
        return;

    for (uint32_t k = 0; k < N130; ++k)
    {
        if (!woort_IRv2_set_debug_name(wide, woort_IRv2_capture(wide, k), s_wide_names[k]))
            _fail("debug wide: set_debug_name: out of memory");
    }

    (void)woort_IRv2_ret(entry, woort_IRv2_capture(wide, N130 - 1));

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);

    const woort_IRv2Value* const closure = woort_IRv2_mk_closure(e, wide, captures, N130);
    _NOT_NULL(closure);

    const woort_IRv2Value* const results[1] = {
        _call_value(e, closure, WOORT_IRv2_TYPE_INT, NULL, 0)
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 1));
}

static void _check_debug_wide(void)
{
    WOORT_RUN_TAG = "debug wide";
    const int failures_before = s_failures;

    Module module;
    _compile(&_build_debug_wide, &module);

    const Fn* const wide = _decoded(&module, "wide");
    int32_t slot = 0;

    if (wide == NULL)
        _fail("wide not decoded");
    else
    {
        /* 130 个减去被搬走的 3 个 */
        if (_woort_vector_size(&wide->m_function->m_lir->m_local_var_records) != N130 - 3)
            _fail("debug wide: %u names recorded, expected %u (the three the prologue moves are left out)",
                (unsigned)_woort_vector_size(&wide->m_function->m_lir->m_local_var_records),
                (unsigned)(N130 - 3));

        if (!_recorded_slot(wide, "c125", &slot) || !_recorded_slot(wide, "c129", &slot))
            _fail("debug wide: c125 and c129 keep their slots and must be recorded");

        static const char* const moved[3] = { "c126", "c127", "c128" };

        for (size_t i = 0; i < 3; ++i)
        {
            if (_recorded_slot(wide, moved[i], &slot))
                _fail("debug wide: \"%s\" is moved by the prologue, but is recorded in [SB %d]",
                    moved[i], slot);
        }
    }

    _dispose(&module);

    _report("debug wide", failures_before, 0);

    static const long long expected[1] = { 129 };

    _run_both("debug wide", &_build_debug_wide, NULL, NULL, expected, 1);
}

/* ========== 5c. 调试信息里的变量位置 ========== */

static bool s_loc_named;   /* 变量取不取名 */

/*
 * main() { acc = 0; i = 0; dead = G; k = 7;
 *          while (i < 10) { acc += i; ++i; }
 *          return [acc, i, k]; }
 * G 是一个全局槽，读出来的不是常量。dead 写了之后再没有人读：它的值不产生代码，没有它的区间，
 * 表里只留一条只有名字的空区间；acc、i 的初值与 k 的值是常量，在常量池里。
 */
static void _build_locations(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const main = _entry(c, &e);
    woort_IRv2Global* const slot = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, NULL);
    if (main == NULL || slot == NULL)
        return;

    woort_IRv2Variable* const acc = _variable(main, s_loc_named ? "acc" : NULL);
    woort_IRv2Variable* const i = _variable(main, s_loc_named ? "i" : NULL);
    woort_IRv2Variable* const dead = _variable(main, s_loc_named ? "dead" : NULL);
    woort_IRv2Variable* const k = _variable(main, s_loc_named ? "k" : NULL);

    _store(e, acc, _int(c, 0));
    _store(e, i, _int(c, 0));
    _store(e, dead, woort_IRv2_load(e, slot));
    _store(e, k, _int(c, 7));

    woort_IRv2Block* const loop = _block(main);
    woort_IRv2Block* const body = _block(main);
    woort_IRv2Block* const exit_block = _block(main);

    (void)woort_IRv2_br(e, loop, NULL, 0);
    (void)woort_IRv2_cond_br(loop, _less(loop, _load(loop, i), _int(c, 10)),
        body, NULL, 0, exit_block, NULL, 0);

    _store(body, acc, _add2(body, _load(body, acc), _load(body, i)));
    _store(body, i, _add2(body, _load(body, i), _int(c, 1)));
    (void)woort_IRv2_br(body, loop, NULL, 0);

    const woort_IRv2Value* const results[3] = {
        _load(exit_block, acc), _load(exit_block, i), _load(exit_block, k)
    };
    (void)woort_IRv2_ret(exit_block, woort_IRv2_mk_vec(exit_block, results, 3));
}

/* 表里 name 在函数内偏移 at 上可读的区间数 */
WOORT_NODISCARD static size_t _holds_count(const woort_Vector_t* table, const char* name, uint32_t at)
{
    size_t count = 0;

    for (size_t j = 0; j < _woort_vector_size(table); ++j)
    {
        const woort_VarLocation_t* const location =
            (const woort_VarLocation_t*)_woort_vector_at(table, j);

        if (strcmp(location->m_name, name) == 0 && _woort_var_location_holds(location, at))
            ++count;
    }

    return count;
}

/*
 * main 的变量位置表。不取名时没有表；取名时：
 *   - 区间都在函数里，按名字、起点排好；同名同位置的相邻区间已经并成一条；
 *   - 栈上的位置是函数里有指令写的槽；
 *   - 返回值读 acc、i、k 的指令上它们可读；
 *   - dead 的值没有人读：只留一条只有名字的空区间，哪个偏移上都读不到；
 *   - CodeEnv 里那份与函数的表条数相同。
 */
static void _check_location_table(const Module* m, bool named)
{
    const Fn* const main = _decoded(m, "main");
    if (main == NULL)
    {
        _fail("main not decoded");
        return;
    }

    const woort_IRFunction* const lir = main->m_function->m_lir;
    const woort_Vector_t* const table = &lir->m_var_locations;

    const woort_FunctionBoundary_t* const boundary =
        _woort_CodeEnv_find_function_boundary_by_offset(m->m_cenv, (uint32_t)lir->m_code_offset);

    /* OPTIONAL */ const woort_Vector_t* in_cenv = NULL;

    const bool found = boundary != NULL &&
        _woort_CodeEnv_find_local_vars_by_boundary(m->m_cenv, boundary, &in_cenv);

    if (!named)
    {
        if (_woort_vector_size(table) != 0)
            _fail("locations(unnamed): %u ranges, expected 0", (unsigned)_woort_vector_size(table));

        if (found)
            _fail("locations(unnamed): the CodeEnv holds %u ranges, expected none",
                (unsigned)_woort_vector_size(in_cenv));

        return;
    }

    if (!found)
        _fail("locations(main): the CodeEnv has no variable locations for the function");
    else if (_woort_vector_size(in_cenv) != _woort_vector_size(table))
        _fail("locations(main): the CodeEnv holds %u ranges, the function has %u",
            (unsigned)_woort_vector_size(in_cenv), (unsigned)_woort_vector_size(table));

    static const char* const names[4] = { "acc", "i", "k", "dead" };
    size_t dead_entries = 0;

    for (size_t j = 0; j < _woort_vector_size(table); ++j)
    {
        const woort_VarLocation_t* const location =
            (const woort_VarLocation_t*)_woort_vector_at(table, j);

        char what[64];
        (void)snprintf(what, sizeof(what), "locations(main) [%u] \"%s\" [%u, %u)",
            (unsigned)j, location->m_name, location->m_begin, location->m_end);

        _trace("%s: %s %d", what, location->m_is_constant ? "const" : "[SB",
            location->m_is_constant ? (int)location->m_const_index : (int)location->m_stack_offset);

        bool known = false;
        for (size_t n = 0; n < 4; ++n)
            known = known || strcmp(location->m_name, names[n]) == 0;

        if (!known)
        {
            _fail("%s: not a variable of main", what);
            continue;
        }

        if (location->m_end > lir->m_code_length)
            _fail("%s: the range leaves the function (%u)", what, (unsigned)lir->m_code_length);

        if (j != 0)
        {
            const woort_VarLocation_t* const previous =
                (const woort_VarLocation_t*)_woort_vector_at(table, j - 1);

            const int order = strcmp(previous->m_name, location->m_name);
            if (order > 0 || (order == 0 && previous->m_begin > location->m_begin))
                _fail("%s: out of order (the previous is \"%s\" [%u, %u))", what,
                    previous->m_name, previous->m_begin, previous->m_end);

            /* 同名同位置、首尾相接的两条已经并成一条 */
            if (order == 0 && previous->m_is_constant == location->m_is_constant &&
                previous->m_stack_offset == location->m_stack_offset &&
                previous->m_const_index == location->m_const_index &&
                previous->m_end >= location->m_begin)
            {
                _fail("%s: touches the previous one in the same place, expected one range", what);
            }
        }

        if (strcmp(location->m_name, "dead") == 0)
        {
            /* 只有名字：两头都是 0 */
            ++dead_entries;

            if (location->m_begin != 0 || location->m_end != 0)
                _fail("%s: \"dead\" is never read, expected a name-only range [0, 0)", what);

            continue;
        }

        if (location->m_begin >= location->m_end)
            _fail("%s: empty range", what);

        if (location->m_is_constant)
            continue;

        /* 栈上的位置是函数里有指令写的槽 */
        bool written = false;
        for (size_t n = 0; n < main->m_count && !written; ++n)
        {
            int32_t dst = 0;
            written = _dst_offset(&main->m_ins[n], &dst) && dst == location->m_stack_offset;
        }

        if (!written)
            _fail("%s: no instruction writes [SB %d]", what, location->m_stack_offset);
    }

    /* 返回值读 acc、i（装箱）与 k（构造向量）的指令上它们可读 */
    size_t boxed = 0;
    for (size_t n = 0; n < main->m_count; ++n)
    {
        const Ins* const ins = &main->m_ins[n];
        const char* name = NULL;

        if (_is_mnemonic(ins, "BOXDYN"))
            name = boxed++ == 0 ? "acc" : "i";
        else if (n + 2 == main->m_count)
            name = "k";

        if (name == NULL)
            continue;

        const uint32_t at = ins->m_offset - (uint32_t)lir->m_code_offset;

        if (_holds_count(table, name, at) != 1)
            _fail("locations(main): \"%s\" is readable %u times at %u, expected once",
                name, (unsigned)_holds_count(table, name, at), at);
    }

    if (_holds_count(table, "dead", 0) != 0 || _holds_count(table, "dead", (uint32_t)lir->m_code_length) != 0)
        _fail("locations(main): \"dead\" is never read, but has a range");

    if (dead_entries != 1)
        _fail("locations(main): \"dead\" has %u entries, expected one name-only range",
            (unsigned)dead_entries);
}

/*
 * 变量位置表：SSA 模式下变量提升成值，栈槽随用随弃，位置表记下每个具名变量在哪些停点上值放在哪里。
 * 取名不多出一条指令；取了名的程序照常算出同一个结果。
 */
static void _check_locations(void)
{
    WOORT_RUN_TAG = "locations";
    const int failures_before = s_failures;

    s_loc_named = false;

    Module plain;
    _compile(&_build_locations, &plain);

    const Fn* const plain_main = _decoded(&plain, "main");
    _check_location_table(&plain, false);

    s_loc_named = true;

    Module named;
    _compile(&_build_locations, &named);

    _simulate_all(&named);
    _check_location_table(&named, true);

    /* 取名不多出指令：两个函数的指令逐条相同 */
    const Fn* const named_main = _decoded(&named, "main");

    if (plain_main == NULL || named_main == NULL || !_same_code(named_main, plain_main))
        _fail("locations: naming the variables changes the code of main");

    _dispose(&named);
    _dispose(&plain);

    _report("locations", failures_before, 0);

    static const long long expected[3] = { 45, 10, 7 };

    _run_both("locations", &_build_locations, NULL, NULL, expected, 3);
}

/*
 * helper(k: int) -> int：h = k + 1；return h
 * main() { m = helper(5); return [m]; }
 * helper 标成总是内联。取了名时 helper 的变量进 main 的位置表，叫 helper::h；取名不多出一条指令。
 */
static void _build_inlined_locations(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[1] = { WOORT_IRv2_TYPE_INT };

    woort_IRv2Block* body = NULL;
    woort_IRv2Function* const helper = _function(c, "helper", params, 1, WOORT_IRv2_TYPE_INT, &body);
    _NOT_NULL(helper);

    if (helper == NULL || body == NULL)
        return;

    (void)woort_IRv2_function_set_inline(helper, WOORT_IRv2_INLINE_ALWAYS);

    if (s_loc_named && !woort_IRv2_set_debug_name(helper, woort_IRv2_param(helper, 0), "k"))
        _fail("locations(inlined): set_debug_name: out of memory");

    woort_IRv2Variable* const h = _variable(helper, s_loc_named ? "h" : NULL);
    _store(body, h, _add2(body, woort_IRv2_param(helper, 0), _int(c, 1)));
    (void)woort_IRv2_ret(body, _load(body, h));

    woort_IRv2Block* e = NULL;
    (void)_entry(c, &e);

    woort_IRv2Variable* const m = _variable(e->m_function, s_loc_named ? "m" : NULL);
    _store(e, m, _call1(e, helper, _int(c, 5)));

    const woort_IRv2Value* const results[1] = { _load(e, m) };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 1));
}

/* 内联进来的函数的变量：main 的位置表里有 m 与 helper::h，没有 h；取名不多出一条指令 */
static void _check_inlined_locations(void)
{
    WOORT_RUN_TAG = "locations(inlined)";
    const int failures_before = s_failures;

    s_loc_named = false;

    Module plain;
    _compile(&_build_inlined_locations, &plain);

    const Fn* const plain_main = _decoded(&plain, "main");

    if (plain_main != NULL && _woort_vector_size(&plain_main->m_function->m_lir->m_var_locations) != 0)
        _fail("locations(inlined, unnamed): %u ranges, expected 0",
            (unsigned)_woort_vector_size(&plain_main->m_function->m_lir->m_var_locations));

    s_loc_named = true;

    Module named;
    _compile(&_build_inlined_locations, &named);

    _simulate_all(&named);

    const Fn* const named_main = _decoded(&named, "main");

    if (plain_main == NULL || named_main == NULL)
    {
        _fail("locations(inlined): main not decoded");
    }
    else
    {
        /* 取名不多出指令：两个函数的指令逐条相同 */
        if (!_same_code(named_main, plain_main))
            _fail("locations(inlined): naming the variables changes the code of main");

        const woort_Vector_t* const table = &named_main->m_function->m_lir->m_var_locations;
        bool has_m = false;
        bool has_helper_h = false;

        for (size_t j = 0; j < _woort_vector_size(table); ++j)
        {
            const char* const name =
                ((const woort_VarLocation_t*)_woort_vector_at(table, j))->m_name;

            if (strcmp(name, "helper::h") == 0)
                has_helper_h = true;
            else if (strcmp(name, "m") == 0)
                has_m = true;
            else
                _fail("locations(inlined): main has a range for \"%s\", expected only m and helper::h", name);
        }

        if (!has_m)
            _fail("locations(inlined): \"m\" has no range in main");

        if (!has_helper_h)
            _fail("locations(inlined): the variable of the inlined helper is not named helper::h in main");
    }

    _dispose(&named);
    _dispose(&plain);

    _report("locations(inlined)", failures_before, 0);

    static const long long expected[1] = { 6 };

    _run_both("locations(inlined)", &_build_inlined_locations, NULL, NULL, expected, 1);
}

/* ========== 7. 出 SSA ========== */

/*
 * leib(n: real) -> real：x = 1; pi = 1; i = 2;
 *   while (i < n) { x = -x; pi += x / (2 * i - 1); i += 1 }   return pi * 4
 * 循环体与尾块是两个块（for 的 i++ 在尾块里）：循环旋转把回边接到循环体上，条件在尾块末尾再算一遍。
 * x 的新值在循环体里还要用，也要交给回边；pi 在循环体里更新，i 在尾块里更新。三个新值都直接写进
 * 循环体参数的寄存器，出口直接读同一个寄存器。
 */
static void _build_leib(woort_IRv2Compiler* c)
{
    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "leib", WOORT_ONE_REAL, 1, WOORT_IRv2_TYPE_REAL, &e);
    if (f == NULL)
        return;

    woort_IRv2Variable* const x = woort_IRv2_variable(f, WOORT_IRv2_TYPE_REAL, "x");
    woort_IRv2Variable* const pi = woort_IRv2_variable(f, WOORT_IRv2_TYPE_REAL, "pi");
    woort_IRv2Variable* const i = woort_IRv2_variable(f, WOORT_IRv2_TYPE_REAL, "i");
    woort_IRv2Block* const head = _block(f);
    woort_IRv2Block* const body = _block(f);
    woort_IRv2Block* const step = _block(f);
    woort_IRv2Block* const exit_block = _block(f);
    _NOT_NULL(x);
    if (x == NULL || pi == NULL || i == NULL || head == NULL || body == NULL || step == NULL ||
        exit_block == NULL)
    {
        return;
    }

    _store(e, x, _real(c, 1.0));
    _store(e, pi, _real(c, 1.0));
    _store(e, i, _real(c, 2.0));
    (void)woort_IRv2_br(e, head, NULL, 0);

    (void)woort_IRv2_cond_br(head, _less(head, _load(head, i), woort_IRv2_param(f, 0)),
        body, NULL, 0, exit_block, NULL, 0);

    _store(body, x, woort_IRv2_neg(body, _load(body, x)));
    const woort_IRv2Value* const twice =
        woort_IRv2_mul(body, _real(c, 2.0), _load(body, i));
    const woort_IRv2Value* const odd = woort_IRv2_sub(body, twice, _real(c, 1.0));
    const woort_IRv2Value* const term = woort_IRv2_div(body, _load(body, x), odd);
    _store(body, pi, woort_IRv2_add(body, _load(body, pi), term));
    (void)woort_IRv2_br(body, step, NULL, 0);

    _store(step, i, woort_IRv2_add(step, _load(step, i), _real(c, 1.0)));
    (void)woort_IRv2_br(step, head, NULL, 0);

    (void)woort_IRv2_ret(exit_block, woort_IRv2_mul(exit_block, _load(exit_block, pi), _real(c, 4.0)));

    woort_IRv2Block* ent = NULL;
    if (_entry(c, &ent) != NULL)
        (void)woort_IRv2_ret(ent, woort_IRv2_mk_vec(ent, NULL, 0));
}

/*
 * fk(n: int, v: vec) -> int：fannkuch 的形状。
 *   sign = 1; maxf = 0; sum = 0; k = 0;
 *   for (;;) {                                     外层循环头 h0
 *     q1 = int(v[1]); if (q1 != 1) {
 *       for (i = 2; i <= n; ++i) sum += int(v[i]);  复制循环 h1
 *       flips = 1;
 *       for (;;) {                                  翻转循环 h2
 *         qq = int(v[q1]);
 *         if (qq == 1) { sum += sign * flips; if (flips > maxf) maxf = flips; break; }   菱形
 *         for (i = 1, j = 9; i < j; ++i, --j) swap(v[i], v[j]);   内层循环 h3
 *         ++flips;
 *       }
 *     }
 *     sign = -sign; ++k;
 *   } while (k < 4)
 *   return sum + maxf
 * v、n、sign、maxf 在三层循环里都不改写：穿过合流点的参数都是平凡的。
 */
static void _build_fk(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[2] = { WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_VEC };

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "fk", params, 2, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return;

    const woort_IRv2Value* const v = woort_IRv2_param(f, 1);
    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const one = _int(c, 1);
    const woort_IRv2Value* const zero = _int(c, 0);

    woort_IRv2Variable* const sign = _variable(f, "sign");
    woort_IRv2Variable* const maxf = _variable(f, "maxf");
    woort_IRv2Variable* const sum = _variable(f, "sum");
    woort_IRv2Variable* const i = _variable(f, "i");
    woort_IRv2Variable* const j = _variable(f, "j");
    woort_IRv2Variable* const flips = _variable(f, "flips");
    woort_IRv2Variable* const q1 = _variable(f, "q1");
    woort_IRv2Variable* const k = _variable(f, "k");

    woort_IRv2Block* const h0 = _block(f), * const pre = _block(f), * const h1 = _block(f);
    woort_IRv2Block* const b1 = _block(f), * const post1 = _block(f), * const h2 = _block(f);
    woort_IRv2Block* const done = _block(f), * const setmax = _block(f), * const flip = _block(f);
    woort_IRv2Block* const h3 = _block(f), * const b3 = _block(f), * const post3 = _block(f);
    woort_IRv2Block* const join = _block(f), * const exit_block = _block(f);
    _NOT_NULL(sign);
    if (sign == NULL || maxf == NULL || sum == NULL || i == NULL || j == NULL || flips == NULL ||
        q1 == NULL || k == NULL || h0 == NULL || pre == NULL || h1 == NULL || b1 == NULL ||
        post1 == NULL || h2 == NULL || done == NULL || setmax == NULL || flip == NULL ||
        h3 == NULL || b3 == NULL || post3 == NULL || join == NULL || exit_block == NULL)
    {
        return;
    }

    _store(e, sign, one);
    _store(e, maxf, zero);
    _store(e, sum, zero);
    _store(e, k, zero);
    (void)woort_IRv2_br(e, h0, NULL, 0);

    /* h0：q1 = int(v[1])；q1 != 1 时进 pre，否则出循环 */
    _store(h0, q1, woort_IRv2_unbox(h0, woort_IRv2_index_vec(h0, v, one, WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT));
    (void)woort_IRv2_cond_br(h0, woort_IRv2_cmp(h0, WOORT_IRv2_PRED_NE, _load(h0, q1), one),
        pre, NULL, 0, join, NULL, 0);

    /* pre → h1：for (i = 2; i <= n; ++i) sum += int(v[i]) */
    _store(pre, i, _int(c, 2));
    (void)woort_IRv2_br(pre, h1, NULL, 0);
    (void)woort_IRv2_cond_br(h1, woort_IRv2_cmp(h1, WOORT_IRv2_PRED_LE, _load(h1, i), n),
        b1, NULL, 0, post1, NULL, 0);
    _store(b1, sum, _add2(b1, _load(b1, sum),
        woort_IRv2_unbox(b1, woort_IRv2_index_vec(b1, v, _load(b1, i), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT)));
    _store(b1, i, _add2(b1, _load(b1, i), one));
    (void)woort_IRv2_br(b1, h1, NULL, 0);

    /* post1 → h2：for (;;) { qq = int(v[q1]); qq == 1 ? done : flip } */
    _store(post1, flips, one);
    (void)woort_IRv2_br(post1, h2, NULL, 0);
    const woort_IRv2Value* const qq =
        woort_IRv2_unbox(h2, woort_IRv2_index_vec(h2, v, _load(h2, q1), WOORT_IRv2_TYPE_DYN), WOORT_IRv2_TYPE_INT);
    (void)woort_IRv2_cond_br(h2, woort_IRv2_cmp(h2, WOORT_IRv2_PRED_EQ, qq, one),
        done, NULL, 0, flip, NULL, 0);

    /* done：sum += sign * flips；flips > maxf ? setmax : join */
    _store(done, sum, _add2(done, _load(done, sum),
        _mul2(done, _load(done, sign), _load(done, flips))));
    (void)woort_IRv2_cond_br(done, woort_IRv2_cmp(done, WOORT_IRv2_PRED_GT, _load(done, flips), _load(done, maxf)),
        setmax, NULL, 0, join, NULL, 0);
    _store(setmax, maxf, _load(setmax, flips));
    (void)woort_IRv2_br(setmax, join, NULL, 0);

    /* flip → h3：for (i = 1, j = 9; i < j; ++i, --j) swap(v[i], v[j]) */
    _store(flip, i, one);
    _store(flip, j, _int(c, 9));
    (void)woort_IRv2_br(flip, h3, NULL, 0);
    (void)woort_IRv2_cond_br(h3, woort_IRv2_cmp(h3, WOORT_IRv2_PRED_LT, _load(h3, i), _load(h3, j)),
        b3, NULL, 0, post3, NULL, 0);
    const woort_IRv2Value* const first = woort_IRv2_index_vec(b3, v, _load(b3, i), WOORT_IRv2_TYPE_DYN);
    const woort_IRv2Value* const second = woort_IRv2_index_vec(b3, v, _load(b3, j), WOORT_IRv2_TYPE_DYN);
    (void)woort_IRv2_set_vec(b3, v, _load(b3, i), second);
    (void)woort_IRv2_set_vec(b3, v, _load(b3, j), first);
    _store(b3, i, _add2(b3, _load(b3, i), one));
    _store(b3, j, _sub2(b3, _load(b3, j), one));
    (void)woort_IRv2_br(b3, h3, NULL, 0);

    /* post3：++flips，回到 h2 */
    _store(post3, flips, _add2(post3, _load(post3, flips), one));
    (void)woort_IRv2_br(post3, h2, NULL, 0);

    /* join：sign = -sign; ++k; k < 4 ? h0 : exit */
    _store(join, sign, woort_IRv2_neg(join, _load(join, sign)));
    _store(join, k, _add2(join, _load(join, k), one));
    (void)woort_IRv2_cond_br(join, woort_IRv2_cmp(join, WOORT_IRv2_PRED_LT, _load(join, k), _int(c, 4)),
        h0, NULL, 0, exit_block, NULL, 0);

    (void)woort_IRv2_ret(exit_block, _add2(exit_block, _load(exit_block, sum), _load(exit_block, maxf)));

    woort_IRv2Block* ent = NULL;
    if (_entry(c, &ent) != NULL)
        (void)woort_IRv2_ret(ent, woort_IRv2_mk_vec(ent, NULL, 0));
}

/*
 * fk2(n, p, q, s, klimit) -> int：test_benchmark.wo 的 fannkuch 由 woolang 生成的 IR，逐块照抄
 * （三个向量由调用方传入；外层循环转满 klimit 次返回 -1，否则返回 sum * 1000 + maxflips）。
 * 变量都是函数级的，i、j 被几个循环共用；翻转循环是 for (;;) { …; if (qq == 1) { …; break; } … }，
 * 内层反转循环是 for (;;) { …; i = i + 1; j = j - 1; if (i >= j) break; }：回边隔着 continue 的合流块
 * 与尾块两个空块才发出，带着条件的循环体是多条出边的链首。
 *   fk2(4, ·, 1000) = 4004    fk2(5, ·, 1000) = 11007    fk2(6, ·, 10000) = 49010    fk2(5, ·, 3) = -1    fk2(4, ·, 2) = -1
 */
WOORT_NODISCARD static woort_IRv2Function* _make_fk2(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[5] = {
        WOORT_IRv2_TYPE_INT, WOORT_IRv2_TYPE_VEC, WOORT_IRv2_TYPE_VEC, WOORT_IRv2_TYPE_VEC, WOORT_IRv2_TYPE_INT
    };

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, "fk2", params, 5, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return NULL;

    const woort_IRv2Type integer = WOORT_IRv2_TYPE_INT;
    const woort_IRv2Value* const n = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const p = woort_IRv2_param(f, 1);
    const woort_IRv2Value* const q = woort_IRv2_param(f, 2);
    const woort_IRv2Value* const s = woort_IRv2_param(f, 3);
    const woort_IRv2Value* const klimit = woort_IRv2_param(f, 4);
    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* const one = _int(c, 1);
    const woort_IRv2Value* const two = _int(c, 2);
    const woort_IRv2Value* const three = _int(c, 3);
    const woort_IRv2Value* const four = _int(c, 4);

    /* 块按 woolang 生成的顺序编号；0 是入口 */
    woort_IRv2Block* b[47];
    b[0] = e;
    for (uint32_t k = 1; k < 47; ++k)
        b[k] = _block(f);

    woort_IRv2Variable* const sign = woort_IRv2_variable(f, WOORT_IRv2_TYPE_INT, "sign");
    woort_IRv2Variable* const maxflips = woort_IRv2_variable(f, WOORT_IRv2_TYPE_INT, "maxflips");
    woort_IRv2Variable* const sum = woort_IRv2_variable(f, WOORT_IRv2_TYPE_INT, "sum");
    woort_IRv2Variable* const i = woort_IRv2_variable(f, WOORT_IRv2_TYPE_INT, "i");
    woort_IRv2Variable* const j = woort_IRv2_variable(f, WOORT_IRv2_TYPE_INT, "j");
    woort_IRv2Variable* const q1 = woort_IRv2_variable(f, WOORT_IRv2_TYPE_INT, "q1");
    woort_IRv2Variable* const flips = woort_IRv2_variable(f, WOORT_IRv2_TYPE_INT, "flips");
    woort_IRv2Variable* const qq = woort_IRv2_variable(f, WOORT_IRv2_TYPE_INT, "qq");
    woort_IRv2Variable* const swap = woort_IRv2_variable(f, WOORT_IRv2_TYPE_INT, "swap");
    woort_IRv2Variable* const sx = woort_IRv2_variable(f, WOORT_IRv2_TYPE_INT, "sx");
    woort_IRv2Variable* const t = woort_IRv2_variable(f, WOORT_IRv2_TYPE_INT, "t");
    woort_IRv2Variable* const k = woort_IRv2_variable(f, WOORT_IRv2_TYPE_INT, "k");

    _NOT_NULL(b[46]);
    if (b[46] == NULL || sign == NULL || maxflips == NULL || sum == NULL || i == NULL || j == NULL ||
        q1 == NULL || flips == NULL || qq == NULL || swap == NULL || sx == NULL || t == NULL || k == NULL)
    {
        return f;
    }

#define FK2_LD(w) _load(blk, w)
#define FK2_ST(w, value) _store(blk, w, value)
#define FK2_GET(vec, index) woort_IRv2_index_vec(blk, vec, index, integer)
#define FK2_SET(vec, index, value) (void)woort_IRv2_set_vec(blk, vec, index, value)
#define FK2_BR(target) (void)woort_IRv2_br(blk, b[target], NULL, 0)
#define FK2_CB(cond, yes, no) (void)woort_IRv2_cond_br(blk, cond, b[yes], NULL, 0, b[no], NULL, 0)
#define FK2_BLOCK(index) woort_IRv2Block* const blk = b[index]; (void)blk

    /* sign = 1; maxflips = 0; sum = 0; i = 0; j = 0; k = 0; i = 1（三个 create 由调用方传入） */
    {
        FK2_BLOCK(0);
        FK2_ST(sign, one);
        FK2_ST(maxflips, zero);
        FK2_ST(sum, zero);
        FK2_ST(i, zero);
        FK2_ST(j, zero);
        FK2_ST(k, zero);
        FK2_ST(i, one);
        FK2_BR(3);
    }

    /* for (i = 1; i <= n; ++i) { p[i] = i; q[i] = i; s[i] = i; } */
    {
        FK2_BLOCK(1);
        FK2_SET(p, FK2_LD(i), FK2_LD(i));
        FK2_SET(q, FK2_LD(i), FK2_LD(i));
        FK2_SET(s, FK2_LD(i), FK2_LD(i));
        FK2_BR(2);
    }
    {
        FK2_BLOCK(2);
        FK2_ST(i, _add2(blk, FK2_LD(i), one));
        FK2_BR(3);
    }
    {
        FK2_BLOCK(3);
        FK2_CB(woort_IRv2_cmp(blk, WOORT_IRv2_PRED_LE, FK2_LD(i), n), 1, 4);
    }
    {
        FK2_BLOCK(4);
        FK2_BR(5);
    }
    {
        FK2_BLOCK(5);
        FK2_BR(6);
    }

    /* for (;;) { q1 = p[1]; if (q1 == 1) goto 27; for (i = 2; i <= n; ++i) q[i] = p[i]; … */
    {
        FK2_BLOCK(6);
        FK2_ST(q1, FK2_GET(p, one));
        FK2_CB(woort_IRv2_cmp(blk, WOORT_IRv2_PRED_EQ, FK2_LD(q1), one), 27, 7);
    }
    {
        FK2_BLOCK(7);
        FK2_ST(i, two);
        FK2_BR(10);
    }
    {
        FK2_BLOCK(8);
        FK2_SET(q, FK2_LD(i), FK2_GET(p, FK2_LD(i)));
        FK2_BR(9);
    }
    {
        FK2_BLOCK(9);
        FK2_ST(i, _add2(blk, FK2_LD(i), one));
        FK2_BR(10);
    }
    {
        FK2_BLOCK(10);
        FK2_CB(woort_IRv2_cmp(blk, WOORT_IRv2_PRED_LE, FK2_LD(i), n), 8, 11);
    }
    {
        FK2_BLOCK(11);
        FK2_BR(12);
    }

    /* flips = 1; for (;;) { qq = q[q1]; if (qq != 1) goto 17; sum += sign * flips; …; break; … } */
    {
        FK2_BLOCK(12);
        FK2_ST(flips, one);
        FK2_BR(13);
    }
    {
        FK2_BLOCK(13);
        FK2_ST(qq, FK2_GET(q, FK2_LD(q1)));
        FK2_CB(woort_IRv2_cmp(blk, WOORT_IRv2_PRED_NE, FK2_LD(qq), one), 17, 14);
    }
    {
        FK2_BLOCK(14);
        FK2_ST(sum, _add2(blk, FK2_LD(sum), _mul2(blk, FK2_LD(sign), FK2_LD(flips))));
        FK2_CB(woort_IRv2_cmp(blk, WOORT_IRv2_PRED_LE, FK2_LD(flips), FK2_LD(maxflips)), 16, 15);
    }
    {
        FK2_BLOCK(15);
        FK2_ST(maxflips, FK2_LD(flips));
        FK2_BR(16);
    }
    {
        FK2_BLOCK(16);
        FK2_BR(26);
    }

    /* q[q1] = q1; if (q1 < 4) goto 24; i = 2; j = q1 - 1; for (;;) { swap q[i], q[j]; ++i; --j; if (i < j) continue; break; } */
    {
        FK2_BLOCK(17);
        FK2_SET(q, FK2_LD(q1), FK2_LD(q1));
        FK2_CB(woort_IRv2_cmp(blk, WOORT_IRv2_PRED_LT, FK2_LD(q1), four), 24, 18);
    }
    {
        FK2_BLOCK(18);
        FK2_ST(i, two);
        FK2_ST(j, _sub2(blk, FK2_LD(q1), one));
        FK2_BR(19);
    }
    {
        FK2_BLOCK(19);
        FK2_ST(swap, FK2_GET(q, FK2_LD(i)));
        FK2_SET(q, FK2_LD(i), FK2_GET(q, FK2_LD(j)));
        FK2_SET(q, FK2_LD(j), FK2_LD(swap));
        FK2_ST(i, _add2(blk, FK2_LD(i), one));
        FK2_ST(j, _sub2(blk, FK2_LD(j), one));
        FK2_CB(woort_IRv2_cmp(blk, WOORT_IRv2_PRED_LT, FK2_LD(i), FK2_LD(j)), 21, 20);
    }
    {
        FK2_BLOCK(20);
        FK2_BR(23);
    }
    {
        FK2_BLOCK(21);
        FK2_BR(22);
    }
    {
        FK2_BLOCK(22);
        FK2_BR(19);
    }
    {
        FK2_BLOCK(23);
        FK2_BR(24);
    }

    /* q1 = qq; ++flips; 回到翻转循环 */
    {
        FK2_BLOCK(24);
        FK2_ST(q1, FK2_LD(qq));
        FK2_ST(flips, _add2(blk, FK2_LD(flips), one));
        FK2_BR(25);
    }
    {
        FK2_BLOCK(25);
        FK2_BR(13);
    }
    {
        FK2_BLOCK(26);
        FK2_BR(27);
    }

    /* if (sign != 1) goto 29; swap p[2], p[1]; sign = -1; goto 44 */
    {
        FK2_BLOCK(27);
        FK2_CB(woort_IRv2_cmp(blk, WOORT_IRv2_PRED_NE, FK2_LD(sign), one), 29, 28);
    }
    {
        FK2_BLOCK(28);
        FK2_ST(swap, FK2_GET(p, two));
        FK2_SET(p, two, FK2_GET(p, one));
        FK2_SET(p, one, FK2_LD(swap));
        FK2_ST(sign, _int(c, -1));
        FK2_BR(44);
    }

    /* swap p[2], p[3]; sign = 1; i = 3; for (;;) { sx = s[i]; if (sx == 1) goto 32; s[i] = sx - 1; break; … } */
    {
        FK2_BLOCK(29);
        FK2_ST(swap, FK2_GET(p, two));
        FK2_SET(p, two, FK2_GET(p, three));
        FK2_SET(p, three, FK2_LD(swap));
        FK2_ST(sign, one);
        FK2_ST(i, three);
        FK2_BR(41);
    }
    {
        FK2_BLOCK(30);
        FK2_ST(sx, FK2_GET(s, FK2_LD(i)));
        FK2_CB(woort_IRv2_cmp(blk, WOORT_IRv2_PRED_EQ, FK2_LD(sx), one), 32, 31);
    }
    {
        FK2_BLOCK(31);
        FK2_SET(s, FK2_LD(i), _sub2(blk, FK2_LD(sx), one));
        FK2_BR(43);
    }

    /* if (i != n) goto 34; return sum * 1000 + maxflips */
    {
        FK2_BLOCK(32);
        FK2_CB(woort_IRv2_cmp(blk, WOORT_IRv2_PRED_NE, FK2_LD(i), n), 34, 33);
    }
    {
        FK2_BLOCK(33);
        (void)woort_IRv2_ret(blk, _add2(blk, _mul2(blk, FK2_LD(sum), _int(c, 1000)), FK2_LD(maxflips)));
    }

    /* s[i] = i; t = p[1]; for (j = 1; j <= i; ++j) p[j] = p[j + 1]; p[i + 1] = t; ++i; if (i <= n) goto 30 */
    {
        FK2_BLOCK(34);
        FK2_SET(s, FK2_LD(i), FK2_LD(i));
        FK2_ST(t, FK2_GET(p, one));
        FK2_ST(j, one);
        FK2_BR(37);
    }
    {
        FK2_BLOCK(35);
        FK2_SET(p, FK2_LD(j), FK2_GET(p, _add2(blk, FK2_LD(j), one)));
        FK2_BR(36);
    }
    {
        FK2_BLOCK(36);
        FK2_ST(j, _add2(blk, FK2_LD(j), one));
        FK2_BR(37);
    }
    {
        FK2_BLOCK(37);
        FK2_CB(woort_IRv2_cmp(blk, WOORT_IRv2_PRED_LE, FK2_LD(j), FK2_LD(i)), 35, 38);
    }
    {
        FK2_BLOCK(38);
        FK2_BR(39);
    }
    {
        FK2_BLOCK(39);
        FK2_SET(p, _add2(blk, FK2_LD(i), one), FK2_LD(t));
        FK2_BR(40);
    }
    {
        FK2_BLOCK(40);
        FK2_ST(i, _add2(blk, FK2_LD(i), one));
        FK2_BR(41);
    }
    {
        FK2_BLOCK(41);
        FK2_CB(woort_IRv2_cmp(blk, WOORT_IRv2_PRED_LE, FK2_LD(i), n), 30, 42);
    }
    {
        FK2_BLOCK(42);
        FK2_BR(43);
    }
    {
        FK2_BLOCK(43);
        FK2_BR(44);
    }

    /* ++k; k < klimit ? 6 : 46（woolang 的循环是无限的，用例要有出口）；46：return -1 */
    {
        FK2_BLOCK(44);
        FK2_BR(45);
    }
    {
        FK2_BLOCK(45);
        FK2_ST(k, _add2(blk, FK2_LD(k), one));
        FK2_CB(woort_IRv2_cmp(blk, WOORT_IRv2_PRED_LT, FK2_LD(k), klimit), 6, 46);
    }
    {
        FK2_BLOCK(46);
        (void)woort_IRv2_ret(blk, _int(c, -1));
    }

#undef FK2_LD
#undef FK2_ST
#undef FK2_GET
#undef FK2_SET
#undef FK2_BR
#undef FK2_CB
#undef FK2_BLOCK

    return f;
}

/* 入口：fk2(4, ·, 1000)、fk2(5, ·, 1000)、fk2(6, ·, 10000)、fk2(5, ·, 3)、fk2(4, ·, 2) */
static void _build_fk2(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const fk2 = _make_fk2(c);
    if (fk2 == NULL)
        return;

    woort_IRv2Block* e = NULL;
    if (_entry(c, &e) == NULL)
        return;

    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* const zeros[7] = { zero, zero, zero, zero, zero, zero, zero };

    /* 三个向量都是 n + 1 个 0（下标 0 不用），函数自己把 1..n 填成 1..n */
    const woort_IRv2Value* const args4[5] = {
        _int(c, 4), woort_IRv2_mk_vec(e, zeros, 5), woort_IRv2_mk_vec(e, zeros, 5), woort_IRv2_mk_vec(e, zeros, 5),
        _int(c, 1000)
    };
    const woort_IRv2Value* const args5[5] = {
        _int(c, 5), woort_IRv2_mk_vec(e, zeros, 6), woort_IRv2_mk_vec(e, zeros, 6), woort_IRv2_mk_vec(e, zeros, 6),
        _int(c, 1000)
    };
    const woort_IRv2Value* const args6[5] = {
        _int(c, 6), woort_IRv2_mk_vec(e, zeros, 7), woort_IRv2_mk_vec(e, zeros, 7), woort_IRv2_mk_vec(e, zeros, 7),
        _int(c, 10000)
    };
    const woort_IRv2Value* const args5b[5] = {
        _int(c, 5), woort_IRv2_mk_vec(e, zeros, 6), woort_IRv2_mk_vec(e, zeros, 6), woort_IRv2_mk_vec(e, zeros, 6),
        _int(c, 3)
    };
    const woort_IRv2Value* const args4b[5] = {
        _int(c, 4), woort_IRv2_mk_vec(e, zeros, 5), woort_IRv2_mk_vec(e, zeros, 5), woort_IRv2_mk_vec(e, zeros, 5),
        _int(c, 2)
    };

    const woort_IRv2Value* const results[5] = {
        _call(e, fk2, args4, 5),      /* 4004 */
        _call(e, fk2, args5, 5),      /* 11007 */
        _call(e, fk2, args6, 5),      /* 49010 */
        _call(e, fk2, args5b, 5),     /* -1 */
        _call(e, fk2, args4b, 5),     /* -1 */
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 5));
}

static const long long WOORT_EXPECTED_FK2[5] = { 4004, 11007, 49010, -1, -1 };

/*
 * cas_new(n) / cas_old(n) -> int：x = 7; slot := 5; for (i = 0; i < n; ++i) x = …;   return x
 *   cas_new：x = cas(slot, 5, x)       cas_new(0..3) = 7  5  7  7
 *   cas_old：x = cas(slot, x, 9)       cas_old(0..4) = 7  5  5  9  9
 * cas_new：第 1 轮 slot == 5，换成 7，x = 5；之后各轮 slot == 7 != 5，x = 7。
 * cas_old：第 1 轮 slot != x，x = 5；第 2 轮 slot == x，换成 9，x = 5；第 3 轮起 x = 9。
 * x 的新值是 CAS 的结果，沿着回边成为循环头参数 x 的值。CAS 展开成 MOV(dst, expected)、CAS(slot, dst, desired)：
 *   - cas_new 里 desired 就是这个参数的寄存器里的旧值，写目的地在前，结果不能直接写进它。
 *     直接写时发成 CAS(slot, R, R)，存回去的是 expected：slot 永远是 5，x 从第 1 轮起一直是 5；
 *   - cas_old 里 expected 在这个寄存器里，MOV(dst, expected) 是自己搬自己，结果照旧直接写进它，
 *     整个函数没有搬运。
 */
WOORT_NODISCARD static woort_IRv2Function* _make_cas(woort_IRv2Compiler* c, const char* name, bool expected_is_x)
{
    woort_IRv2Global* const slot = woort_IRv2_global(c, WOORT_IRv2_TYPE_INT, "slot");

    woort_IRv2Block* e = NULL;
    woort_IRv2Function* const f = _function(c, name, WOORT_ONE_INT, 1, WOORT_IRv2_TYPE_INT, &e);
    if (f == NULL)
        return f;

    woort_IRv2Variable* const x = _variable(f, "x");
    woort_IRv2Variable* const i = _variable(f, "i");
    woort_IRv2Block* const head = _block(f);
    woort_IRv2Block* const body = _block(f);
    woort_IRv2Block* const exit_block = _block(f);
    _NOT_NULL(slot);
    if (slot == NULL || x == NULL || i == NULL || head == NULL || body == NULL || exit_block == NULL)
        return f;

    _store(e, x, _int(c, 7));
    _store(e, i, _int(c, 0));
    (void)woort_IRv2_a_store(e, slot, _int(c, 5));
    (void)woort_IRv2_br(e, head, NULL, 0);

    (void)woort_IRv2_cond_br(head, _less(head, _load(head, i), woort_IRv2_param(f, 0)),
        body, NULL, 0, exit_block, NULL, 0);

    _store(body, x, expected_is_x
        ? woort_IRv2_cas(body, slot, _load(body, x), _int(c, 9))
        : woort_IRv2_cas(body, slot, _int(c, 5), _load(body, x)));
    _store(body, i, _add2(body, _load(body, i), _int(c, 1)));
    (void)woort_IRv2_br(body, head, NULL, 0);

    (void)woort_IRv2_ret(exit_block, _load(exit_block, x));
    return f;
}

static void _build_cas(woort_IRv2Compiler* c)
{
    woort_IRv2Function* const new_value = _make_cas(c, "cas_new", false);
    woort_IRv2Function* const old_value = _make_cas(c, "cas_old", true);

    woort_IRv2Block* e = NULL;
    if (_entry(c, &e) == NULL || new_value == NULL || old_value == NULL)
        return;

    const woort_IRv2Value* const zero = _int(c, 0);
    const woort_IRv2Value* const one = _int(c, 1);
    const woort_IRv2Value* const two = _int(c, 2);
    const woort_IRv2Value* const three = _int(c, 3);
    const woort_IRv2Value* const four = _int(c, 4);
    const woort_IRv2Value* const results[9] = {
        _call1(e, new_value, zero), _call1(e, new_value, one),
        _call1(e, new_value, two), _call1(e, new_value, three),
        _call1(e, old_value, zero), _call1(e, old_value, one), _call1(e, old_value, two),
        _call1(e, old_value, three), _call1(e, old_value, four),
    };
    (void)woort_IRv2_ret(e, woort_IRv2_mk_vec(e, results, 9));
}

static const long long WOORT_EXPECTED_CAS[9] = { 7, 5, 7, 7, 7, 5, 5, 9, 9 };

/* fn 里那条 CAS 的 DESIRED 与 EXPECTED 是同一个槽：1 是，0 不是，-1 没有这条指令 */
WOORT_NODISCARD static int _cas_same_slot(const Fn* fn)
{
    for (size_t k = 0; k < fn->m_count; ++k)
    {
        const char* const text = fn->m_ins[k].m_text;
        if (!_is_mnemonic(&fn->m_ins[k], "CAS"))
            continue;

        const char* const desired = strstr(text, "DESIRED=[SB ");
        const char* const expected = strstr(text, "EXPECTED=[SB ");
        if (desired == NULL || expected == NULL)
            break;

        return strtol(desired + sizeof("DESIRED=[SB ") - 1, NULL, 10) ==
            strtol(expected + sizeof("EXPECTED=[SB ") - 1, NULL, 10);
    }

    return -1;
}

/* fn 里助记符为 mnemonic 的一元指令（操作数与目的地是它仅有的两个 [SB n]）就地写的恰好 expected 条 */
static void _expect_in_place(const Fn* fn, const char* mnemonic, size_t expected)
{
    size_t found = 0;

    for (size_t k = 0; k < fn->m_count; ++k)
    {
        int32_t first = 0;
        int32_t last = 0;
        found += _is_mnemonic(&fn->m_ins[k], mnemonic) &&
            _sb_offset(&fn->m_ins[k], 0, &first) && _last_sb_offset(&fn->m_ins[k], &last) &&
            first == last;
    }

    if (found != expected)
        _fail("ssa exit(%s): %u %s in place, expected %u", _name(fn), (unsigned)found, mnemonic,
            (unsigned)expected);
}

static void _check_ssa_exit(void)
{
    WOORT_RUN_TAG = "ssa exit";
    const int failures_before = s_failures;

    Module leib;
    _compile(&_build_leib, &leib);

    const Fn* const f = _decoded(&leib, "leib");
    if (f == NULL)
        _fail("leib not decoded");
    else
    {
        /*
         * 循环旋转：循环头只剩入口那一次检查（一条比较、一条向前的跳转），尾块（i += 1）的末尾
         * 再算一遍条件。每轮迭代：取负（就地）、乘、减、除、两个复合加（pi += …、i += … 就地），
         * 三个新值都直接写进循环体参数的寄存器；回边是一条带比较的向后跳转，没有无条件的回边。
         * 整个函数没有搬运。
         */
        _expect_mnemonic(f, "MOV", 0);
        _expect_in_place(f, "NEGR", 1);
        _expect_mnemonic(f, "CADDR", 2);
        _expect_op(f, "JBCK", WOORT_OPCODE_JBCK, 0);
        _expect_mnemonic(f, "LTR", 2);
        _expect_mnemonic(f, "JBCKNZ", 1);
        _simulate_all(&leib);
    }

    _report("ssa exit(leib)", failures_before, 0);
    _dispose(&leib);

    const int fk_failures = s_failures;

    Module fk;
    _compile(&_build_fk, &fk);

    const Fn* const g = _decoded(&fk, "fk");
    if (g == NULL)
        _fail("fk not decoded");
    else
    {
        /*
         * 三层循环的循环体里没有搬运：穿过合流点的平凡参数都去掉了，i、j、flips、sum 的新值
         * 直接写进循环体参数的寄存器；复制循环、内层循环与外层循环是旋转过的（条件在循环体末尾，
         * 回边带着比较），翻转循环的循环头里有一段读内存的指令，不旋转；合流点 join 的 sum、maxf
         * 与外层循环头 h0 的共用寄存器，进出 h0、进出 join 都不用搬；菱形 done 的 sum += sign * flips
         * 直接写进 join 的 sum 的寄存器，两条边都不用搬。
         * 剩下 1 条 MOV 在 setmax 那条边上（maxf := flips），每个新的最大值走一次。
         */
        _expect_mnemonic(g, "MOV", 1);
        _expect_mnemonic(g, "CSUBI", 1);
        _expect_mnemonic(g, "LDIDVECX", 5);
        _expect_op(g, "JBCK", WOORT_OPCODE_JBCK, 1);
        _expect_op(g, "JBCKCMP", WOORT_OPCODE_JBCKCMP, 3);
        _simulate_all(&fk);
    }

    _report("ssa exit(fk)", fk_failures, 0);
    _dispose(&fk);

    const int fk2_failures = s_failures;

    Module fk2;
    _compile(&_build_fk2, &fk2);

    const Fn* const h = _decoded(&fk2, "fk2");
    if (h == NULL)
        _fail("fk2 not decoded");
    else
    {
        /*
         * 各层循环的循环体里没有搬运，自增自减都是复合指令：内层反转循环每轮两条 LDIDVEC，
         * 再加上 STIDVECI ×2、CADDI、CSUBI 和带比较的回边；翻转循环体末尾的条件块隔着两个空块发回边，
         * ++i、--j 的新值照样直接写进循环体参数的寄存器。sum := sum' 经 LIR 跨基本块 MOV 折叠并进
         * CADDI，整个函数只剩 2 条 MOV：新的最大值（maxflips := flips）与翻转循环每轮的 q1 := qq
         * （LIR 也有）；两条 ADDI 是下标 j + 1、i + 1。
         */
        _expect_mnemonic(h, "MOV", 2);
        _expect_mnemonic(h, "ADDI", 2);
        _expect_mnemonic(h, "SUBI", 1);
        _expect_op(h, "JBCK", WOORT_OPCODE_JBCK, 1);
        _simulate_all(&fk2);
    }

    _report("ssa exit(fk2)", fk2_failures, 0);
    _dispose(&fk2);

    _run_both("ssa exit(fk2)", &_build_fk2, NULL, NULL, WOORT_EXPECTED_FK2, 5);

    const int cas_failures = s_failures;

    Module cas;
    _compile(&_build_cas, &cas);

    const Fn* const k = _decoded(&cas, "cas_new");
    const Fn* const o = _decoded(&cas, "cas_old");
    if (k == NULL || o == NULL)
        _fail("cas_new / cas_old not decoded");
    else
    {
        /*
         * cas_new：结果不直接写进 x 的寄存器，CAS 的 desired 与 expected 不在同一个槽，回边上搬一次；
         * cas_old：expected 就在 x 的寄存器里，结果照旧直接写进它，整个函数没有搬运。
         */
        const int same = _cas_same_slot(k);
        if (same != 0)
            _fail("ssa exit(cas_new): %s", same < 0 ? "no CAS" : "the CAS has desired and expected in one slot");

        _expect_mnemonic(k, "CAS", 1);
        _expect_mnemonic(o, "CAS", 1);
        _expect_mnemonic(o, "MOV", 0);
        _simulate_all(&cas);
    }

    _report("ssa exit(cas)", cas_failures, 0);
    _dispose(&cas);

    _run_both("ssa exit(cas)", &_build_cas, NULL, NULL, WOORT_EXPECTED_CAS, 9);
}

/* 只编译，不执行：用 STRUCT 形参验证上限，无须分配 2^23 个字段。 */
static void _build_field_encoding(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[] = { WOORT_IRv2_TYPE_STRUCT };
    const woort_IRv2Type integer = WOORT_IRv2_TYPE_INT;
    woort_IRv2Block* b = NULL;
    woort_IRv2Function* const f = _function(c, "field_encoding", params, 1, integer, &b);
    if (f == NULL)
        return;

    (void)woort_IRv2_set_entry(c, f);
    const woort_IRv2Value* const s = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const a = woort_IRv2_index_struct(b, s, 255, integer);
    const woort_IRv2Value* const d = woort_IRv2_index_struct(b, s, 256, integer);
    const woort_IRv2Value* const m = woort_IRv2_index_struct(b, s, 0x7fffff, integer);
    (void)woort_IRv2_set_struct(b, s, 1023, a);
    (void)woort_IRv2_set_struct(b, s, 1024, d);
    (void)woort_IRv2_set_struct(b, s, 0x7fffff, m);
    (void)woort_IRv2_ret(b, m);
}

static void _check_field_encoding(void)
{
    static const struct
    {
        uint32_t m_op, m_mode, m_field;
    } expected[] = {
        { WOORT_OPCODE_LDID, 2, 255 },
        { WOORT_OPCODE_LDIDEX, 2, 256 },
        { WOORT_OPCODE_LDIDEX, 2, 0x7fffff },
        { WOORT_OPCODE_STIDSTRUCT, 0, 1023 },
        { WOORT_OPCODE_STIDEX, 3, 1024 },
        { WOORT_OPCODE_STIDEX, 3, 0x7fffff },
    };

    WOORT_RUN_TAG = "field encoding";
    const int failures_before = s_failures;
    Module module;
    _compile(&_build_field_encoding, &module);
    const Fn* const fn = _decoded(&module, "field_encoding");
    if (fn == NULL)
        _fail("field_encoding not decoded");
    else
    {
        const size_t count = sizeof(expected) / sizeof(expected[0]);
        size_t fields = 0;
        for (size_t i = 0; i < fn->m_count; ++i)
        {
            const Ins* const ins = &fn->m_ins[i];
            const uint32_t op = _op(ins);
            const uint32_t mode = _mode(ins);
            const woort_Bytecode bc = ins->m_code[0];
            uint32_t field;
            if (op == WOORT_OPCODE_LDID && mode == 2)
                field = WOORT_BYTECODE(A8, bc);
            else if (op == WOORT_OPCODE_STIDSTRUCT)
                field = WOORT_BYTECODE(MA10, bc);
            else if ((op == WOORT_OPCODE_LDIDEX && mode == 2) ||
                     (op == WOORT_OPCODE_STIDEX && mode == 3))
                field = WOORT_BYTECODE(ABC24, bc);
            else
                continue;

            if (fields >= count || expected[fields].m_op != op ||
                (op != WOORT_OPCODE_STIDSTRUCT && expected[fields].m_mode != mode) ||
                expected[fields].m_field != field)
                _fail("unexpected struct index instruction #%u: %s", (unsigned)fields, ins->m_text);
            ++fields;
        }
        if (fields != count)
            _fail("got %u struct index instructions, expected %u", (unsigned)fields, (unsigned)count);
    }
    _report("field encoding", failures_before, 0);
    _dispose(&module);
}

/* 编译期指定结果类型：map 的键类型与结果的拆箱方式无关。 */
static void _build_index_encoding(woort_IRv2Compiler* c)
{
    static const woort_IRv2Type params[] = {
        WOORT_IRv2_TYPE_VEC, WOORT_IRv2_TYPE_MAP, WOORT_IRv2_TYPE_INT,
        WOORT_IRv2_TYPE_REAL, WOORT_IRv2_TYPE_BOOL, WOORT_IRv2_TYPE_DYN,
    };
    woort_IRv2Block* b = NULL;
    woort_IRv2Function* const f = _function(c, "index_encoding", params, 6, WOORT_IRv2_TYPE_STRUCT, &b);
    if (f == NULL)
        return;

    (void)woort_IRv2_set_entry(c, f);
    const woort_IRv2Value* const v = woort_IRv2_param(f, 0);
    const woort_IRv2Value* const m = woort_IRv2_param(f, 1);
    const woort_IRv2Value* const i = woort_IRv2_param(f, 2);
    const woort_IRv2Value* const r = woort_IRv2_param(f, 3);
    const woort_IRv2Value* const flag = woort_IRv2_param(f, 4);
    const woort_IRv2Value* const dyn = woort_IRv2_param(f, 5);

    const woort_IRv2Value* fields[13];
    fields[0] = woort_IRv2_index_vec(b, v, i, WOORT_IRv2_TYPE_INT);
    fields[1] = woort_IRv2_index_vec(b, v, i, WOORT_IRv2_TYPE_REAL);
    fields[2] = woort_IRv2_index_vec(b, v, i, WOORT_IRv2_TYPE_BOOL);
    fields[3] = woort_IRv2_index_vec(b, v, i, WOORT_IRv2_TYPE_DYN);
    fields[4] = woort_IRv2_index_vec(b, v, i, WOORT_IRv2_TYPE_VEC);
    fields[5] = woort_IRv2_index_map(b, m, i, WOORT_IRv2_TYPE_REAL);
    fields[6] = woort_IRv2_index_map(b, m, r, WOORT_IRv2_TYPE_BOOL);
    fields[7] = woort_IRv2_index_map(b, m, flag, WOORT_IRv2_TYPE_INT);
    fields[8] = woort_IRv2_index_map(b, m, dyn, WOORT_IRv2_TYPE_INT);
    fields[9] = woort_IRv2_index_map(b, m, i, WOORT_IRv2_TYPE_STRING);
    fields[10] = woort_IRv2_index_map(b, m, r, WOORT_IRv2_TYPE_NIL);
    fields[11] = woort_IRv2_index_map(b, m, flag, WOORT_IRv2_TYPE_MAP);
    fields[12] = woort_IRv2_index_map(b, m, dyn, WOORT_IRv2_TYPE_DYN);
    (void)woort_IRv2_ret(b, woort_IRv2_mk_struct(b, fields, 13));
}

static void _check_index_encoding(void)
{
    WOORT_RUN_TAG = "index encoding";
    const int failures_before = s_failures;
    Module module;
    _compile(&_build_index_encoding, &module);
    const Fn* const fn = _decoded(&module, "index_encoding");
    if (fn == NULL)
        _fail("index_encoding not decoded");
    else
    {
        static const char* const expected[] = {
            "LDIDVEC", "LDIDVEC", "LDIDVEC", "LDIDVECX", "LDIDVECX",
            "LDIDDICTI", "LDIDDICTR", "LDIDDICTB", "LDIDDICTX",
            "LDIDDICTIX", "LDIDDICTRX", "LDIDDICTBX", "LDIDDICTXX",
        };
        const size_t count = sizeof(expected) / sizeof(expected[0]);
        size_t loads = 0;
        for (size_t i = 0; i < fn->m_count; ++i)
        {
            const Ins* const ins = &fn->m_ins[i];
            if (strncmp(ins->m_text, "LDID", 4) != 0)
                continue;
            if (loads >= count || !_is_mnemonic(ins, expected[loads]))
                _fail("unexpected index instruction #%u: %s", (unsigned)loads, ins->m_text);
            ++loads;
        }
        if (loads != count)
            _fail("got %u index instructions, expected %u", (unsigned)loads, (unsigned)count);
        _expect_mnemonic(fn, "UNBOXDYN", 0);
        _expect_mnemonic(fn, "CHECKDYN", 0);
        _expect_mnemonic(fn, "ASSERTDYN", 0);
        _expect_mnemonic(fn, "CASTDYN", 0);
    }
    _report("index encoding", failures_before, 0);
    _dispose(&module);
}

/* ========== Main ========== */

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    /*
     * 这里的断言钉住未内联时的指令序列（调用的操作数窗口、RESULTNP 的位置）：
     * 显式关掉内联，Release 构建下的默认挡位 2 才不会把被调方拼进调用方。
     */
    char* settings[] = { "--woort-optimize-inline-call", "0" };
    woort_init(2, settings);
    setvbuf(stdout, NULL, _IONBF, 0);

    /* 这里的指令序列断言按优化全开的形状核对：两种构建的基线一致 */
    _woort_setting_set_optimize_passes(WOORT_IRV2_PASS_ALL);

    (void)printf("\n=== IRv2 lowering: sp, instruction counts, nested constructors, window layout, limits, fusion, debug, ssa exit ===\n\n");

    _check_counts();
    _check_nested_constructs();
    _check_fold();
    _check_atomics();
    _check_limits();
    _check_field_encoding();
    _check_index_encoding();
    _check_fusion();
    _check_debug();
    _check_debug_home();
    _check_debug_names();
    _check_debug_tail();
    _check_debug_wide();
    _check_locations();
    _check_inlined_locations();
    _check_ssa_exit();

    (void)printf("\n  %d failure(s).\n\n", s_failures);

    woort_shutdown();

    if (s_failures == 0)
    {
        (void)printf("test_irv2_lower: ALL PASS\n");
        return 0;
    }

    (void)printf("test_irv2_lower: %d FAILURES\n", s_failures);
    return 1;
}
