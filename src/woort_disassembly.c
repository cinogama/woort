#include "woort.h"

#include "woort_disassembly.h"
#include "woort_opcode.h"
#include "woort_opcode_dispatcher.h"

#include <stdint.h>

struct _woort_DisassemblyCtx_t
{
    woort_Disassembly_DumpCallback m_callback;
    int m_printed;
};

#define CTX ((struct _woort_DisassemblyCtx_t*)userdata)

static void _dis_load(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeGlobal_t src)
{
    CTX->m_callback("LOAD        [SB %+d] = G[%u]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_store(void* userdata, woort_OpcodeGlobal_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("STORE       G[%u] = [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_loadpvalue(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("LOADPVALUE  [SB %+d] = *[SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_storepvalue(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("STOREPVALUE *[SB %+d] = [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_mov(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("MOV         [SB %+d] = [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_pushrchk(void* userdata, woort_OpcodeCount_t n)
{
    CTX->m_callback("PUSHRCHK    %u\n", n);
    CTX->m_printed = 1;
}

static void _dis_pushschk(void* userdata, woort_OpcodeStack_t src)
{
    CTX->m_callback("PUSHSCHK    [SB %+d]\n", src);
    CTX->m_printed = 1;
}

static void _dis_pushcchk(void* userdata, woort_OpcodeGlobal_t src)
{
    CTX->m_callback("PUSHCCHK    G[%u]\n", src);
    CTX->m_printed = 1;
}

static void _dis_popr(void* userdata, woort_OpcodeCount_t n)
{
    CTX->m_callback("POPR        %u\n", n);
    CTX->m_printed = 1;
}

static void _dis_pops(void* userdata, woort_OpcodeStack_t dst)
{
    CTX->m_callback("POPS        [SB %+d]\n", dst);
    CTX->m_printed = 1;
}

static void _dis_popc(void* userdata, woort_OpcodeGlobal_t dst)
{
    CTX->m_callback("POPC        G[%u]\n", dst);
    CTX->m_printed = 1;
}

static void _dis_itor(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("ITOR        [SB %+d] -> [SB %+d]\n", src, dst);
    CTX->m_printed = 1;
}

static void _dis_itos(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("ITOS        [SB %+d] -> [SB %+d]\n", src, dst);
    CTX->m_printed = 1;
}

static void _dis_rtoi(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("RTOI        [SB %+d] -> [SB %+d]\n", src, dst);
    CTX->m_printed = 1;
}

static void _dis_rtos(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("RTOS        [SB %+d] -> [SB %+d]\n", src, dst);
    CTX->m_printed = 1;
}

static void _dis_caststo(
    void* userdata, woort_OpcodeStack_t dst, woort_BoxValueType target, woort_OpcodeStack_t src)
{
    CTX->m_callback("CASTSTO     T%u, [SB %+d] -> [SB %+d]\n", target, src, dst);
    CTX->m_printed = 1;
}

static void _dis_castsfrom(
    void* userdata, woort_OpcodeStack_t dst, woort_BoxValueType srctype, woort_OpcodeStack_t src)
{
    CTX->m_callback("CASTSFROM   T%u, [SB %+d] -> [SB %+d]\n", srctype, src, dst);
    CTX->m_printed = 1;
}

static void _dis_castdyn(
    void* userdata, woort_OpcodeStack_t dst, woort_BoxValueType target, woort_OpcodeStack_t src)
{
    CTX->m_callback("CASTDYN     T%u, [SB %+d] -> [SB %+d]\n", target, src, dst);
    CTX->m_printed = 1;
}

static void _dis_assertdyn(void* userdata, woort_BoxValueType target, woort_OpcodeStack_t src)
{
    CTX->m_callback("ASSERTDYN   T%u, [SB %+d]\n", target, src);
    CTX->m_printed = 1;
}

static void _dis_callnwo(void* userdata, woort_OpcodeGlobal_t func)
{
    CTX->m_callback("CALLNWO     G[%u]\n", func);
    CTX->m_printed = 1;
}

static void _dis_callnfp(void* userdata, woort_OpcodeGlobal_t func)
{
    CTX->m_callback("CALLNFP     G[%u]\n", func);
    CTX->m_printed = 1;
}

static void _dis_callnjit(void* userdata, woort_OpcodeGlobal_t func)
{
    CTX->m_callback("CALLNJIT    JIT[%u]\n", func);
    CTX->m_printed = 1;
}

static void _dis_calls(void* userdata, woort_OpcodeStack_t func)
{
    CTX->m_callback("CALLS       [SB %+d]\n", func);
    CTX->m_printed = 1;
}

static void _dis_callc(void* userdata, woort_OpcodeGlobal_t func)
{
    CTX->m_callback("CALLC       G[%u]\n", func);
    CTX->m_printed = 1;
}

static void _dis_ret(void* userdata)
{
    CTX->m_callback("RET\n");
    CTX->m_printed = 1;
}

static void _dis_retvs(void* userdata, woort_OpcodeStack_t src)
{
    CTX->m_callback("RETVS       [SB %+d]\n", src);
    CTX->m_printed = 1;
}

static void _dis_retvc(void* userdata, woort_OpcodeGlobal_t src)
{
    CTX->m_callback("RETVC       G[%u]\n", src);
    CTX->m_printed = 1;
}

static void _dis_poprs(void* userdata, woort_OpcodeStack_t src)
{
    CTX->m_callback("POPRS       [SB %+d]\n", src);
    CTX->m_printed = 1;
}

static void _dis_result(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t n)
{
    CTX->m_callback("RESULT      [SB %+d], POP %u\n", dst, n);
    CTX->m_printed = 1;
}

static void _dis_jfwd(void* userdata, woort_OpcodeCodeAbs_t target)
{
    CTX->m_callback("JFWD        %u\n", target);
    CTX->m_printed = 1;
}

static void _dis_jbck(void* userdata, woort_OpcodeCodeAbs_t target)
{
    CTX->m_callback("JBCK        %u\n", target);
    CTX->m_printed = 1;
}

static void _dis_jfwdnz(void* userdata, woort_OpcodeStack_t cond, woort_OpcodeCodeDiff_t off)
{
    CTX->m_callback("JFWDNZ      +%u IF [SB %+d] != 0\n", off, cond);
    CTX->m_printed = 1;
}

static void _dis_jfwdz(void* userdata, woort_OpcodeStack_t cond, woort_OpcodeCodeDiff_t off)
{
    CTX->m_callback("JFWDZ       +%u IF [SB %+d] == 0\n", off, cond);
    CTX->m_printed = 1;
}

static void _dis_jfwdeq(void* userdata, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    CTX->m_callback("JFWDEQ      +%u IF [SB %+d] == [SB %+d]\n", off, a, b);
    CTX->m_printed = 1;
}

static void _dis_jfwdneq(
    void* userdata, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    CTX->m_callback("JFWDNEQ     +%u IF [SB %+d] != [SB %+d]\n", off, a, b);
    CTX->m_printed = 1;
}

static void _dis_jbcknz(void* userdata, woort_OpcodeStack_t cond, woort_OpcodeCodeDiff_t off)
{
    CTX->m_callback("JBCKNZ      -%u IF [SB %+d] != 0\n", off, cond);
    CTX->m_printed = 1;
}

static void _dis_jbckz(void* userdata, woort_OpcodeStack_t cond, woort_OpcodeCodeDiff_t off)
{
    CTX->m_callback("JBCKZ       -%u IF [SB %+d] == 0\n", off, cond);
    CTX->m_printed = 1;
}

static void _dis_jbckeq(void* userdata, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    CTX->m_callback("JBCKEQ      -%u IF [SB %+d] == [SB %+d]\n", off, a, b);
    CTX->m_printed = 1;
}

static void _dis_jbckneq(
    void* userdata, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    CTX->m_callback("JBCKNEQ     -%u IF [SB %+d] != [SB %+d]\n", off, a, b);
    CTX->m_printed = 1;
}

static void _dis_jfwdlt(void* userdata, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    CTX->m_callback("JFWDLT      +%u IF [SB %+d] < [SB %+d]\n", off, a, b);
    CTX->m_printed = 1;
}

static void _dis_jfwdgt(void* userdata, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    CTX->m_callback("JFWDGT      +%u IF [SB %+d] > [SB %+d]\n", off, a, b);
    CTX->m_printed = 1;
}

static void _dis_jfwdel(void* userdata, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    CTX->m_callback("JFWDEL      +%u IF [SB %+d] <= [SB %+d]\n", off, a, b);
    CTX->m_printed = 1;
}

static void _dis_jfwdeg(void* userdata, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    CTX->m_callback("JFWDEG      +%u IF [SB %+d] >= [SB %+d]\n", off, a, b);
    CTX->m_printed = 1;
}

static void _dis_jbcklt(void* userdata, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    CTX->m_callback("JBCKLT      -%u IF [SB %+d] < [SB %+d]\n", off, a, b);
    CTX->m_printed = 1;
}

static void _dis_jbckgt(void* userdata, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    CTX->m_callback("JBCKGT      -%u IF [SB %+d] > [SB %+d]\n", off, a, b);
    CTX->m_printed = 1;
}

static void _dis_jbckel(void* userdata, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    CTX->m_callback("JBCKEL      -%u IF [SB %+d] <= [SB %+d]\n", off, a, b);
    CTX->m_printed = 1;
}

static void _dis_jbckeg(void* userdata, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    CTX->m_callback("JBCKEG      -%u IF [SB %+d] >= [SB %+d]\n", off, a, b);
    CTX->m_printed = 1;
}

static void _dis_mkvec(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t n)
{
    CTX->m_callback("MKVEC       %u -> [SB %+d]\n", n, dst);
    CTX->m_printed = 1;
}

static void _dis_mkmap(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t n)
{
    CTX->m_callback("MKMAP       %u -> [SB %+d]\n", n, dst);
    CTX->m_printed = 1;
}

static void _dis_mkstruct(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t n)
{
    CTX->m_callback("MKSTRUCT    %u -> [SB %+d]\n", n, dst);
    CTX->m_printed = 1;
}

static void _dis_mkunion(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t src)
{
    CTX->m_callback("MKUNION     %u, [SB %+d] -> [SB %+d]\n", idx, src, dst);
    CTX->m_printed = 1;
}

static void _dis_mkclosure(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t n, woort_OpcodeGlobal_t tmpl)
{
    CTX->m_callback("MKCLOSURE   %u -> [SB %+d], G[%u]\n", n, dst, tmpl);
    CTX->m_printed = 1;
}

static void _dis_mkvecnp(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t n)
{
    CTX->m_callback("MKVECNP     %u -> [SB %+d]\n", n, dst);
    CTX->m_printed = 1;
}

static void _dis_mkmapnp(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t n)
{
    CTX->m_callback("MKMAPNP     %u -> [SB %+d]\n", n, dst);
    CTX->m_printed = 1;
}

static void _dis_mkstructnp(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t n)
{
    CTX->m_callback("MKSTRUCTNP  %u -> [SB %+d]\n", n, dst);
    CTX->m_printed = 1;
}

static void _dis_mkclosurenp(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t n, woort_OpcodeGlobal_t tmpl)
{
    CTX->m_callback("MKCLOSURENP %u -> [SB %+d], G[%u]\n", n, dst, tmpl);
    CTX->m_printed = 1;
}

static void _dis_boxdyn(
    void* userdata, woort_OpcodeStack_t dst, woort_BoxValueType type, woort_OpcodeStack_t src)
{
    CTX->m_callback("BOXDYN      T%u, [SB %+d] -> [SB %+d]\n", type, src, dst);
    CTX->m_printed = 1;
}

static void _dis_unboxdyn(
    void* userdata, woort_OpcodeStack_t dst, woort_BoxValueType type, woort_OpcodeStack_t src)
{
    CTX->m_callback("UNBOXDYN    T%u, [SB %+d] -> [SB %+d]\n", type, src, dst);
    CTX->m_printed = 1;
}

static void _dis_checkdyn(
    void* userdata, woort_OpcodeStack_t dst, woort_BoxValueType type, woort_OpcodeStack_t src)
{
    CTX->m_callback("CHECKDYN    T%u, [SB %+d] -> [SB %+d]\n", type, src, dst);
    CTX->m_printed = 1;
}

static void _dis_pushboxdyn(void* userdata, woort_BoxValueType type, woort_OpcodeStack_t src)
{
    CTX->m_callback("PUSHBOXDYN  T%u, [SB %+d]\n", type, src);
    CTX->m_printed = 1;
}

static void _dis_addi(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("ADDI        [SB %+d] + [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_subi(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("SUBI        [SB %+d] - [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_muli(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("MULI        [SB %+d] * [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_divi(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("DIVI        [SB %+d] / [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_modi(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("MODI        [SB %+d] %% [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_negi(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("NEGI        -[SB %+d] -> [SB %+d]\n", src, dst);
    CTX->m_printed = 1;
}

static void _dis_lti(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("LTI         [SB %+d] < [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_gti(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("GTI         [SB %+d] > [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_lei(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("LEI         [SB %+d] <= [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_gei(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("GEI         [SB %+d] >= [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_eqi(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("EQI         [SB %+d] == [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_nei(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("NEI         [SB %+d] != [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_addr(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("ADDR        [SB %+d] + [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_subr(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("SUBR        [SB %+d] - [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_mulr(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("MULR        [SB %+d] * [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_divr(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("DIVR        [SB %+d] / [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_modr(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("MODR        [SB %+d] %% [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_negr(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("NEGR        -[SB %+d] -> [SB %+d]\n", src, dst);
    CTX->m_printed = 1;
}

static void _dis_ltr(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("LTR         [SB %+d] < [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_gtr(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("GTR         [SB %+d] > [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_ler(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("LER         [SB %+d] <= [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_ger(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("GER         [SB %+d] >= [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_eqr(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("EQR         [SB %+d] == [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_ner(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("NER         [SB %+d] != [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_adds(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("ADDS        [SB %+d] + [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_lts(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("LTS         [SB %+d] < [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_gts(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("GTS         [SB %+d] > [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_les(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("LES         [SB %+d] <= [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_ges(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("GES         [SB %+d] >= [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_eqs(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("EQS         [SB %+d] == [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_nes(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("NES         [SB %+d] != [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_land(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("LAND        [SB %+d] && [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_lor(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("LOR         [SB %+d] || [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_lnot(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("LNOT        ![SB %+d] -> [SB %+d]\n", src, dst);
    CTX->m_printed = 1;
}

static void _dis_caddi(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("CADDI       [SB %+d] += [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_csubi(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("CSUBI       [SB %+d] -= [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_cmuli(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("CMULI       [SB %+d] *= [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_cdivi(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("CDIVI       [SB %+d] /= [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_caddr(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("CADDR       [SB %+d] += [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_csubr(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("CSUBR       [SB %+d] -= [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_cmulr(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("CMULR       [SB %+d] *= [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_cdivr(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("CDIVR       [SB %+d] /= [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_cadds(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("CADDS       [SB %+d] += [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_cvadds(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("CVADDS      [SB %+d] = [SB %+d] + [SB %+d]\n", dst, src, dst);
    CTX->m_printed = 1;
}

static void _dis_cmodi(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("CMODI       [SB %+d] %%= [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_cmodr(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("CMODR       [SB %+d] %%= [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_cland(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("CLAND       [SB %+d] &&= [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_clor(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("CLOR        [SB %+d] ||= [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_clnot(void* userdata, woort_OpcodeStack_t dst)
{
    CTX->m_callback("CLNOT       ![SB %+d]\n", dst);
    CTX->m_printed = 1;
}

static void _dis_mkpvalue(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("MKPVALUE    *[SB %+d] = [SB %+d]\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_ldidvec(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t vec, woort_OpcodeStack_t idx)
{
    CTX->m_callback("LDIDVEC    [SB %+d].[SB %+d] -> [SB %+d]\n", vec, idx, dst);
    CTX->m_printed = 1;
}

static void _dis_ldidvecx(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t vec, woort_OpcodeStack_t idx)
{
    CTX->m_callback("LDIDVECX   [SB %+d].[SB %+d] -> [SB %+d]\n", vec, idx, dst);
    CTX->m_printed = 1;
}

static void _dis_ldidstruct(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj)
{
    CTX->m_callback("LDIDSTRUCT  [SB %+d].%u -> [SB %+d]\n", obj, idx, dst);
    CTX->m_printed = 1;
}

static void _dis_ldidstring(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t str, woort_OpcodeStack_t idx)
{
    CTX->m_callback("LDIDSTRING  [[SB %+d].[SB %+d]] -> [SB %+d]\n", str, idx, dst);
    CTX->m_printed = 1;
}

static void _dis_ldidstboxi(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj)
{
    CTX->m_callback("LDIDSTBOXI [SB %+d].%u -> [SB %+d]\n", obj, idx, dst);
    CTX->m_printed = 1;
}

static void _dis_ldidstboxr(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj)
{
    CTX->m_callback("LDIDSTBOXR [SB %+d].%u -> [SB %+d]\n", obj, idx, dst);
    CTX->m_printed = 1;
}

static void _dis_ldidstboxb(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj)
{
    CTX->m_callback("LDIDSTBOXB [SB %+d].%u -> [SB %+d]\n", obj, idx, dst);
    CTX->m_printed = 1;
}

static void _dis_ldiddicti(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t map, woort_OpcodeStack_t idx)
{
    CTX->m_callback("LDIDDICTI  [SB %+d].[SB %+d] -> [SB %+d]\n", map, idx, dst);
    CTX->m_printed = 1;
}

static void _dis_ldiddictr(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t map, woort_OpcodeStack_t idx)
{
    CTX->m_callback("LDIDDICTR  [SB %+d].[SB %+d] -> [SB %+d]\n", map, idx, dst);
    CTX->m_printed = 1;
}

static void _dis_ldiddictb(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t map, woort_OpcodeStack_t idx)
{
    CTX->m_callback("LDIDDICTB  [SB %+d].[SB %+d] -> [SB %+d]\n", map, idx, dst);
    CTX->m_printed = 1;
}

static void _dis_ldiddictx(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t map, woort_OpcodeStack_t idx)
{
    CTX->m_callback("LDIDDICTX  [SB %+d].[SB %+d] -> [SB %+d]\n", map, idx, dst);
    CTX->m_printed = 1;
}

static void _dis_ldiddictix(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t map, woort_OpcodeStack_t idx)
{
    CTX->m_callback("LDIDDICTIX [SB %+d].[SB %+d] -> [SB %+d]\n", map, idx, dst);
    CTX->m_printed = 1;
}

static void _dis_ldiddictrx(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t map, woort_OpcodeStack_t idx)
{
    CTX->m_callback("LDIDDICTRX [SB %+d].[SB %+d] -> [SB %+d]\n", map, idx, dst);
    CTX->m_printed = 1;
}

static void _dis_ldiddictbx(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t map, woort_OpcodeStack_t idx)
{
    CTX->m_callback("LDIDDICTBX [SB %+d].[SB %+d] -> [SB %+d]\n", map, idx, dst);
    CTX->m_printed = 1;
}

static void _dis_ldiddictxx(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t map, woort_OpcodeStack_t idx)
{
    CTX->m_callback("LDIDDICTXX [SB %+d].[SB %+d] -> [SB %+d]\n", map, idx, dst);
    CTX->m_printed = 1;
}

static void _dis_stidveci(
    void* userdata, woort_OpcodeStack_t vec, woort_OpcodeStack_t idx, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDVECI   [SB %+d].[SB %+d] = [SB %+d]\n", vec, idx, src);
    CTX->m_printed = 1;
}

static void _dis_stidvecr(
    void* userdata, woort_OpcodeStack_t vec, woort_OpcodeStack_t idx, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDVECR   [SB %+d].[SB %+d] = [SB %+d]\n", vec, idx, src);
    CTX->m_printed = 1;
}

static void _dis_stidvecb(
    void* userdata, woort_OpcodeStack_t vec, woort_OpcodeStack_t idx, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDVECB   [SB %+d].[SB %+d] = [SB %+d]\n", vec, idx, src);
    CTX->m_printed = 1;
}

static void _dis_stidvecx(
    void* userdata, woort_OpcodeStack_t vec, woort_OpcodeStack_t idx, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDVECX   [SB %+d].[SB %+d] = [SB %+d]\n", vec, idx, src);
    CTX->m_printed = 1;
}

static void _dis_stiddictii(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDDICTII [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stiddictir(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDDICTIR [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stiddictib(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDDICTIB [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stiddictix(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDDICTIX [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stiddictri(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDDICTRI [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stiddictrr(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDDICTRR [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stiddictrb(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDDICTRB [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stiddictrx(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDDICTRX [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stiddictbi(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDDICTBI [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stiddictbr(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDDICTBR [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stiddictbb(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDDICTBB [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stiddictbx(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDDICTBX [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stiddictxi(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDDICTXI [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stiddictxr(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDDICTXR [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stiddictxb(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDDICTXB [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stiddictxx(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDDICTXX [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidmapii(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDMAPII  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidmapir(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDMAPIR  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidmapib(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDMAPIB  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidmapix(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDMAPIX  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidmapri(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDMAPRI  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidmaprr(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDMAPRR  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidmaprb(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDMAPRB  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidmaprx(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDMAPRX  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidmapbi(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDMAPBI  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidmapbr(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDMAPBR  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidmapbb(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDMAPBB  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidmapbx(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDMAPBX  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidmapxi(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDMAPXI  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidmapxr(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDMAPXR  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidmapxb(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDMAPXB  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidmapxx(
    void* userdata, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDMAPXX  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src);
    CTX->m_printed = 1;
}

static void _dis_stidstruct(
    void* userdata, woort_OpcodeStack_t obj, woort_OpcodeCount_t idx, woort_OpcodeStack_t src)
{
    CTX->m_callback("STIDSTRUCT  [SB %+d].%u = [SB %+d]\n", obj, idx, src);
    CTX->m_printed = 1;
}

static void _dis_unpackvec(void* userdata, woort_OpcodeCount_t n, woort_OpcodeStack_t vec)
{
    CTX->m_callback("UNPACKVEC   %u in [SB %+d]\n", n, vec);
    CTX->m_printed = 1;
}

static void _dis_unpackvecx(void* userdata, woort_OpcodeCount_t n, woort_OpcodeStack_t vec)
{
    CTX->m_callback("UNPACKVECX  %u in [SB %+d]\n", n, vec);
    CTX->m_printed = 1;
}

static void _dis_unpackvecall(
    void* userdata, woort_OpcodeStack_t count_dst, woort_OpcodeCount_t n, woort_OpcodeStack_t vec)
{
    CTX->m_callback("UNPACKVECALL %u in [SB %+d] -> [SB %+d]\n", n, vec, count_dst);
    CTX->m_printed = 1;
}

static void _dis_unpackvecxall(
    void* userdata, woort_OpcodeStack_t count_dst, woort_OpcodeCount_t n, woort_OpcodeStack_t vec)
{
    CTX->m_callback("UNPACKVECXALL %u in [SB %+d] -> [SB %+d]\n", n, vec, count_dst);
    CTX->m_printed = 1;
}

static void _dis_pushidstruct(void* userdata, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj)
{
    CTX->m_callback("PUSHIDSTRUCT [SB %+d].%u\n", obj, idx);
    CTX->m_printed = 1;
}

static void _dis_pushidstboxi(void* userdata, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj)
{
    CTX->m_callback("PUSHIDSTBOXI [SB %+d].%u\n", obj, idx);
    CTX->m_printed = 1;
}

static void _dis_pushidstboxr(void* userdata, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj)
{
    CTX->m_callback("PUSHIDSTBOXR [SB %+d].%u\n", obj, idx);
    CTX->m_printed = 1;
}

static void _dis_pushidstboxb(void* userdata, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj)
{
    CTX->m_callback("PUSHIDSTBOXB [SB %+d].%u\n", obj, idx);
    CTX->m_printed = 1;
}

static void _dis_packarg(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t skip)
{
    CTX->m_callback("PACKARG     %u -> [SB %+d]\n", skip, dst);
    CTX->m_printed = 1;
}

static void _dis_astore(void* userdata, woort_OpcodeGlobal_t storage, woort_OpcodeStack_t src)
{
    CTX->m_callback("ASTORE      G[%u] = [SB %+d]\n", storage, src);
    CTX->m_printed = 1;
}

static void _dis_aload(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeGlobal_t storage)
{
    CTX->m_callback("ALOAD       [SB %+d] = G[%u]\n", dst, storage);
    CTX->m_printed = 1;
}

static void _dis_cas(
    void* userdata, woort_OpcodeGlobal_t storage, woort_OpcodeStack_t desired, woort_OpcodeStack_t expected)
{
    CTX->m_callback("CAS         DESIRED=[SB %+d] EXPECTED=[SB %+d], G[%u]\n", desired, expected, storage);
    CTX->m_printed = 1;
}

static void _dis_jifinited(void* userdata, woort_OpcodeGlobal_t flag, woort_OpcodeCodeAbs_t target)
{
    CTX->m_callback("JIFINITED   %u, IF ALOAD G[%u] != 0\n", target, flag);
    CTX->m_printed = 1;
}

static void _dis_panics(void* userdata, woort_OpcodeStack_t src)
{
    CTX->m_callback("PANICS      [SB %+d]\n", src);
    CTX->m_printed = 1;
}

static void _dis_panicc(void* userdata, woort_OpcodeGlobal_t src)
{
    CTX->m_callback("PANICC      G[%u]\n", src);
    CTX->m_printed = 1;
}

static void _dis_chkdivil(void* userdata, woort_OpcodeStack_t src)
{
    CTX->m_callback("CHKDIVIL    [SB %+d]\n", src);
    CTX->m_printed = 1;
}

static void _dis_chkdivir(void* userdata, woort_OpcodeStack_t src)
{
    CTX->m_callback("CHKDIVIR    [SB %+d]\n", src);
    CTX->m_printed = 1;
}

static void _dis_chkdivirz(void* userdata, woort_OpcodeStack_t src)
{
    CTX->m_callback("CHKDIVIRZ   [SB %+d]\n", src);
    CTX->m_printed = 1;
}

static void _dis_chkdivilr(void* userdata, woort_OpcodeStack_t divisor, woort_OpcodeStack_t dividend)
{
    CTX->m_callback("CHKDIVILR   [SB %+d], [SB %+d]\n", divisor, dividend);
    CTX->m_printed = 1;
}

static void _dis_veclen(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("VECLEN      [SB %+d] = len([SB %+d])\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_maplen(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("MAPLEN      [SB %+d] = len([SB %+d])\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_strlen(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("STRLEN      [SB %+d] = len([SB %+d])\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_ldexveclen(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeGlobal_t src)
{
    CTX->m_callback("LDEXVECLEN  [SB %+d] = len(G[%u])\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_ldexmaplen(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeGlobal_t src)
{
    CTX->m_callback("LDEXMAPLEN  [SB %+d] = len(G[%u])\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_ldexstrlen(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeGlobal_t src)
{
    CTX->m_callback("LDEXSTRLEN  [SB %+d] = len(G[%u])\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_vecempty(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("VECEMPTY    [SB %+d] = empty([SB %+d])\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_mapempty(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("MAPEMPTY    [SB %+d] = empty([SB %+d])\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_ldexvecempty(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeGlobal_t src)
{
    CTX->m_callback("LDEXVECEMPTY [SB %+d] = empty(G[%u])\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_ldexmapempty(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeGlobal_t src)
{
    CTX->m_callback("LDEXMAPEMPTY [SB %+d] = empty(G[%u])\n", dst, src);
    CTX->m_printed = 1;
}

static void _dis_ldidstexaddi(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj, woort_OpcodeStack_t src)
{
    CTX->m_callback("LDIDSTEXADDI [SB %+d].%u + [SB %+d] -> [SB %+d]\n", obj, idx, src, dst);
    CTX->m_printed = 1;
}

static void _dis_ldidstexsubi(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj, woort_OpcodeStack_t src)
{
    CTX->m_callback("LDIDSTEXSUBI [SB %+d].%u - [SB %+d] -> [SB %+d]\n", obj, idx, src, dst);
    CTX->m_printed = 1;
}

static void _dis_ldidstexmuli(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj, woort_OpcodeStack_t src)
{
    CTX->m_callback("LDIDSTEXMULI [SB %+d].%u * [SB %+d] -> [SB %+d]\n", obj, idx, src, dst);
    CTX->m_printed = 1;
}

static void _dis_ldidstexaddr(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj, woort_OpcodeStack_t src)
{
    CTX->m_callback("LDIDSTEXADDR [SB %+d].%u + [SB %+d] -> [SB %+d]\n", obj, idx, src, dst);
    CTX->m_printed = 1;
}

static void _dis_ldidstexsubr(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj, woort_OpcodeStack_t src)
{
    CTX->m_callback("LDIDSTEXSUBR [SB %+d].%u - [SB %+d] -> [SB %+d]\n", obj, idx, src, dst);
    CTX->m_printed = 1;
}

static void _dis_ldidstexmulr(
    void* userdata, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj, woort_OpcodeStack_t src)
{
    CTX->m_callback("LDIDSTEXMULR [SB %+d].%u * [SB %+d] -> [SB %+d]\n", obj, idx, src, dst);
    CTX->m_printed = 1;
}

static void _dis_bitor(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("BITOR       [SB %+d] | [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_bitand(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("BITAND      [SB %+d] & [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_bitxor(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("BITXOR      [SB %+d] ^ [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_bitnot(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    CTX->m_callback("BITNOT      ~[SB %+d] -> [SB %+d]\n", src, dst);
    CTX->m_printed = 1;
}

static void _dis_bitshl(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("BITSHL      [SB %+d] << [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_bitshr(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("BITSHR      [SB %+d] >> [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_bitashr(void* userdata, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    CTX->m_callback("BITASHR     [SB %+d] >>> [SB %+d] -> [SB %+d]\n", a, b, dst);
    CTX->m_printed = 1;
}

static void _dis_debugtrap(void* userdata)
{
    CTX->m_callback("DEBUGTRAP\n");
    CTX->m_printed = 1;
}

#undef CTX

static const woort_OpcodeDispatchers_t WOORT_DISASM_DISPATCHERS = {
    .m_LOAD = _dis_load,
    .m_STORE = _dis_store,
    .m_LOADPVALUE = _dis_loadpvalue,
    .m_STOREPVALUE = _dis_storepvalue,
    .m_MOV = _dis_mov,
    .m_PUSHRCHK = _dis_pushrchk,
    .m_PUSHSCHK = _dis_pushschk,
    .m_PUSHCCHK = _dis_pushcchk,
    .m_POPR = _dis_popr,
    .m_POPS = _dis_pops,
    .m_POPC = _dis_popc,
    .m_ITOR = _dis_itor,
    .m_ITOS = _dis_itos,
    .m_RTOI = _dis_rtoi,
    .m_RTOS = _dis_rtos,
    .m_CASTSTO = _dis_caststo,
    .m_CASTSFROM = _dis_castsfrom,
    .m_CASTDYN = _dis_castdyn,
    .m_ASSERTDYN = _dis_assertdyn,
    .m_CALLNWO = _dis_callnwo,
    .m_CALLNFP = _dis_callnfp,
    .m_CALLNJIT = _dis_callnjit,
    .m_CALLS = _dis_calls,
    .m_CALLC = _dis_callc,
    .m_RET = _dis_ret,
    .m_RETVS = _dis_retvs,
    .m_RETVC = _dis_retvc,
    .m_POPRS = _dis_poprs,
    .m_RESULT = _dis_result,
    .m_JFWD = _dis_jfwd,
    .m_JBCK = _dis_jbck,
    .m_JFWDNZ = _dis_jfwdnz,
    .m_JFWDZ = _dis_jfwdz,
    .m_JFWDEQ = _dis_jfwdeq,
    .m_JFWDNEQ = _dis_jfwdneq,
    .m_JBCKNZ = _dis_jbcknz,
    .m_JBCKZ = _dis_jbckz,
    .m_JBCKEQ = _dis_jbckeq,
    .m_JBCKNEQ = _dis_jbckneq,
    .m_JFWDLT = _dis_jfwdlt,
    .m_JFWDGT = _dis_jfwdgt,
    .m_JFWDEL = _dis_jfwdel,
    .m_JFWDEG = _dis_jfwdeg,
    .m_JBCKLT = _dis_jbcklt,
    .m_JBCKGT = _dis_jbckgt,
    .m_JBCKEL = _dis_jbckel,
    .m_JBCKEG = _dis_jbckeg,
    .m_MKVEC = _dis_mkvec,
    .m_MKMAP = _dis_mkmap,
    .m_MKSTRUCT = _dis_mkstruct,
    .m_MKUNION = _dis_mkunion,
    .m_MKCLOSURE = _dis_mkclosure,
    .m_MKVECNP = _dis_mkvecnp,
    .m_MKMAPNP = _dis_mkmapnp,
    .m_MKSTRUCTNP = _dis_mkstructnp,
    .m_MKCLOSURENP = _dis_mkclosurenp,
    .m_BOXDYN = _dis_boxdyn,
    .m_UNBOXDYN = _dis_unboxdyn,
    .m_CHECKDYN = _dis_checkdyn,
    .m_PUSHBOXDYN = _dis_pushboxdyn,
    .m_ADDI = _dis_addi,
    .m_SUBI = _dis_subi,
    .m_MULI = _dis_muli,
    .m_DIVI = _dis_divi,
    .m_MODI = _dis_modi,
    .m_NEGI = _dis_negi,
    .m_LTI = _dis_lti,
    .m_GTI = _dis_gti,
    .m_LEI = _dis_lei,
    .m_GEI = _dis_gei,
    .m_EQI = _dis_eqi,
    .m_NEI = _dis_nei,
    .m_ADDR = _dis_addr,
    .m_SUBR = _dis_subr,
    .m_MULR = _dis_mulr,
    .m_DIVR = _dis_divr,
    .m_MODR = _dis_modr,
    .m_NEGR = _dis_negr,
    .m_LTR = _dis_ltr,
    .m_GTR = _dis_gtr,
    .m_LER = _dis_ler,
    .m_GER = _dis_ger,
    .m_EQR = _dis_eqr,
    .m_NER = _dis_ner,
    .m_ADDS = _dis_adds,
    .m_LTS = _dis_lts,
    .m_GTS = _dis_gts,
    .m_LES = _dis_les,
    .m_GES = _dis_ges,
    .m_EQS = _dis_eqs,
    .m_NES = _dis_nes,
    .m_LAND = _dis_land,
    .m_LOR = _dis_lor,
    .m_LNOT = _dis_lnot,
    .m_CADDI = _dis_caddi,
    .m_CSUBI = _dis_csubi,
    .m_CMULI = _dis_cmuli,
    .m_CDIVI = _dis_cdivi,
    .m_CADDR = _dis_caddr,
    .m_CSUBR = _dis_csubr,
    .m_CMULR = _dis_cmulr,
    .m_CDIVR = _dis_cdivr,
    .m_CADDS = _dis_cadds,
    .m_CVADDS = _dis_cvadds,
    .m_CMODI = _dis_cmodi,
    .m_CMODR = _dis_cmodr,
    .m_CLAND = _dis_cland,
    .m_CLOR = _dis_clor,
    .m_CLNOT = _dis_clnot,
    .m_MKPVALUE = _dis_mkpvalue,
    .m_LDIDVEC = _dis_ldidvec,
    .m_LDIDVECX = _dis_ldidvecx,
    .m_LDIDSTRUCT = _dis_ldidstruct,
    .m_LDIDSTRING = _dis_ldidstring,
    .m_LDIDSTBOXI = _dis_ldidstboxi,
    .m_LDIDSTBOXR = _dis_ldidstboxr,
    .m_LDIDSTBOXB = _dis_ldidstboxb,
    .m_LDIDDICTI = _dis_ldiddicti,
    .m_LDIDDICTR = _dis_ldiddictr,
    .m_LDIDDICTB = _dis_ldiddictb,
    .m_LDIDDICTX = _dis_ldiddictx,
    .m_LDIDDICTIX = _dis_ldiddictix,
    .m_LDIDDICTRX = _dis_ldiddictrx,
    .m_LDIDDICTBX = _dis_ldiddictbx,
    .m_LDIDDICTXX = _dis_ldiddictxx,
    .m_STIDVECI = _dis_stidveci,
    .m_STIDVECR = _dis_stidvecr,
    .m_STIDVECB = _dis_stidvecb,
    .m_STIDVECX = _dis_stidvecx,
    .m_STIDDICTII = _dis_stiddictii,
    .m_STIDDICTIR = _dis_stiddictir,
    .m_STIDDICTIB = _dis_stiddictib,
    .m_STIDDICTIX = _dis_stiddictix,
    .m_STIDDICTRI = _dis_stiddictri,
    .m_STIDDICTRR = _dis_stiddictrr,
    .m_STIDDICTRB = _dis_stiddictrb,
    .m_STIDDICTRX = _dis_stiddictrx,
    .m_STIDDICTBI = _dis_stiddictbi,
    .m_STIDDICTBR = _dis_stiddictbr,
    .m_STIDDICTBB = _dis_stiddictbb,
    .m_STIDDICTBX = _dis_stiddictbx,
    .m_STIDDICTXI = _dis_stiddictxi,
    .m_STIDDICTXR = _dis_stiddictxr,
    .m_STIDDICTXB = _dis_stiddictxb,
    .m_STIDDICTXX = _dis_stiddictxx,
    .m_STIDMAPII = _dis_stidmapii,
    .m_STIDMAPIR = _dis_stidmapir,
    .m_STIDMAPIB = _dis_stidmapib,
    .m_STIDMAPIX = _dis_stidmapix,
    .m_STIDMAPRI = _dis_stidmapri,
    .m_STIDMAPRR = _dis_stidmaprr,
    .m_STIDMAPRB = _dis_stidmaprb,
    .m_STIDMAPRX = _dis_stidmaprx,
    .m_STIDMAPBI = _dis_stidmapbi,
    .m_STIDMAPBR = _dis_stidmapbr,
    .m_STIDMAPBB = _dis_stidmapbb,
    .m_STIDMAPBX = _dis_stidmapbx,
    .m_STIDMAPXI = _dis_stidmapxi,
    .m_STIDMAPXR = _dis_stidmapxr,
    .m_STIDMAPXB = _dis_stidmapxb,
    .m_STIDMAPXX = _dis_stidmapxx,
    .m_STIDSTRUCT = _dis_stidstruct,
    .m_UNPACKVEC = _dis_unpackvec,
    .m_UNPACKVECX = _dis_unpackvecx,
    .m_UNPACKVECALL = _dis_unpackvecall,
    .m_UNPACKVECXALL = _dis_unpackvecxall,
    .m_PUSHIDSTRUCT = _dis_pushidstruct,
    .m_PUSHIDSTBOXI = _dis_pushidstboxi,
    .m_PUSHIDSTBOXR = _dis_pushidstboxr,
    .m_PUSHIDSTBOXB = _dis_pushidstboxb,
    .m_PACKARG = _dis_packarg,
    .m_ASTORE = _dis_astore,
    .m_ALOAD = _dis_aload,
    .m_CAS = _dis_cas,
    .m_JIFINITED = _dis_jifinited,
    .m_DEBUGTRAP = _dis_debugtrap,
    .m_PANICS = _dis_panics,
    .m_PANICC = _dis_panicc,
    .m_CHKDIVIL = _dis_chkdivil,
    .m_CHKDIVIR = _dis_chkdivir,
    .m_CHKDIVIRZ = _dis_chkdivirz,
    .m_CHKDIVILR = _dis_chkdivilr,
    .m_VECLEN = _dis_veclen,
    .m_MAPLEN = _dis_maplen,
    .m_STRLEN = _dis_strlen,
    .m_LDEXVECLEN = _dis_ldexveclen,
    .m_LDEXMAPLEN = _dis_ldexmaplen,
    .m_LDEXSTRLEN = _dis_ldexstrlen,
    .m_VECEMPTY = _dis_vecempty,
    .m_MAPEMPTY = _dis_mapempty,
    .m_LDEXVECEMPTY = _dis_ldexvecempty,
    .m_LDEXMAPEMPTY = _dis_ldexmapempty,
    .m_LDIDSTEXADDI = _dis_ldidstexaddi,
    .m_LDIDSTEXSUBI = _dis_ldidstexsubi,
    .m_LDIDSTEXMULI = _dis_ldidstexmuli,
    .m_LDIDSTEXADDR = _dis_ldidstexaddr,
    .m_LDIDSTEXSUBR = _dis_ldidstexsubr,
    .m_LDIDSTEXMULR = _dis_ldidstexmulr,
    .m_BITOR = _dis_bitor,
    .m_BITAND = _dis_bitand,
    .m_BITXOR = _dis_bitxor,
    .m_BITNOT = _dis_bitnot,
    .m_BITSHL = _dis_bitshl,
    .m_BITSHR = _dis_bitshr,
    .m_BITASHR = _dis_bitashr,
};

WOORT_NODISCARD const woort_Bytecode* _woort_disassembly(
    const woort_Bytecode* c, woort_Disassembly_DumpCallback callback)
{
    struct _woort_DisassemblyCtx_t ctx = { .m_callback = callback, .m_printed = 0 };

    const woort_Bytecode* next =
        _woort_OpcodeDispatcher_decode(c, &WOORT_DISASM_DISPATCHERS, &ctx);

    if (!ctx.m_printed)
        callback("UNKNOWN_OPCODE(%u)\n", (uint8_t)WOORT_BYTECODE(OP6, c[0]));

    return next;
}

void _woort_dump_codes(
    const woort_CodeEnv* code_env, woort_Disassembly_DumpCallback callback)
{
    const woort_Bytecode* pc = code_env->m_code_begin;
    const woort_Bytecode* next_bc = pc;

    while (pc < code_env->m_code_end)
    {
        callback("%04zu:\t", (size_t)(pc - code_env->m_code_begin));

        if (pc == next_bc)
            next_bc = _woort_disassembly(pc, callback);
        else
            callback("\n");

        ++pc;
    }

    callback("\n");
}
