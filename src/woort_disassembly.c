#include "woort.h"

#include "woort_disassembly.h"
#include "woort_opcode.h"
#include "woort_opcode_dispatcher.h"

#include <stdint.h>

struct woort_DisassemblyCtx
{
    woort_Disassembly_DumpCallback callback;
    int printed;
};

#define CTX ((struct woort_DisassemblyCtx*)userdata)

static void _dis_NOP(void* userdata)
{ CTX->callback("NOP\n"); CTX->printed = 1; }

static void _dis_LOAD(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Global src)
{ CTX->callback("LOAD        [SB %+d] = G[%u]\n", dst, src); CTX->printed = 1; }

static void _dis_STORE(void* userdata, woort_Opcode_Global dst, woort_Opcode_Stack src)
{ CTX->callback("STORE       G[%u] = [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_LOADPVALUE(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("LOADPVALUE  [SB %+d] = *[SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_STOREPVALUE(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("STOREPVALUE *[SB %+d] = [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_MOV(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("MOV         [SB %+d] = [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_PUSHRCHK(void* userdata, woort_Opcode_Count n)
{ CTX->callback("PUSHRCHK    %u\n", n); CTX->printed = 1; }

static void _dis_PUSHSCHK(void* userdata, woort_Opcode_Stack src)
{ CTX->callback("PUSHSCHK    [SB %+d]\n", src); CTX->printed = 1; }

static void _dis_PUSHCCHK(void* userdata, woort_Opcode_Global src)
{ CTX->callback("PUSHCCHK    G[%u]\n", src); CTX->printed = 1; }

static void _dis_POPR(void* userdata, woort_Opcode_Count n)
{ CTX->callback("POPR        %u\n", n); CTX->printed = 1; }

static void _dis_POPS(void* userdata, woort_Opcode_Stack dst)
{ CTX->callback("POPS        [SB %+d]\n", dst); CTX->printed = 1; }

static void _dis_POPC(void* userdata, woort_Opcode_Global dst)
{ CTX->callback("POPC        G[%u]\n", dst); CTX->printed = 1; }

static void _dis_ITOR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("ITOR        [SB %+d] -> [SB %+d]\n", src, dst); CTX->printed = 1; }

static void _dis_ITOS(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("ITOS        [SB %+d] -> [SB %+d]\n", src, dst); CTX->printed = 1; }

static void _dis_RTOI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("RTOI        [SB %+d] -> [SB %+d]\n", src, dst); CTX->printed = 1; }

static void _dis_RTOS(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("RTOS        [SB %+d] -> [SB %+d]\n", src, dst); CTX->printed = 1; }

static void _dis_CASTSTO(void* userdata, woort_Opcode_Stack dst, woort_BoxValueType target, woort_Opcode_Stack src)
{ CTX->callback("CASTSTO     T%u, [SB %+d] -> [SB %+d]\n", target, src, dst); CTX->printed = 1; }

static void _dis_CASTSFROM(void* userdata, woort_Opcode_Stack dst, woort_BoxValueType srctype, woort_Opcode_Stack src)
{ CTX->callback("CASTSFROM   T%u, [SB %+d] -> [SB %+d]\n", srctype, src, dst); CTX->printed = 1; }

static void _dis_CASTDYN(void* userdata, woort_Opcode_Stack dst, woort_BoxValueType target, woort_Opcode_Stack src)
{ CTX->callback("CASTDYN     T%u, [SB %+d] -> [SB %+d]\n", target, src, dst); CTX->printed = 1; }

static void _dis_ASSERTDYN(void* userdata, woort_BoxValueType target, woort_Opcode_Stack src)
{ CTX->callback("ASSERTDYN   T%u, [SB %+d]\n", target, src); CTX->printed = 1; }

static void _dis_CALLNWO(void* userdata, woort_Opcode_Global func)
{ CTX->callback("CALLNWO     G[%u]\n", func); CTX->printed = 1; }

static void _dis_CALLNFP(void* userdata, woort_Opcode_Global func)
{ CTX->callback("CALLNFP     G[%u]\n", func); CTX->printed = 1; }

static void _dis_CALLNJIT(void* userdata, woort_Opcode_Global func)
{ CTX->callback("CALLNJIT    JIT[%u]\n", func); CTX->printed = 1; }

static void _dis_CALLS(void* userdata, woort_Opcode_Stack func)
{ CTX->callback("CALLS       [SB %+d]\n", func); CTX->printed = 1; }

static void _dis_CALLC(void* userdata, woort_Opcode_Global func)
{ CTX->callback("CALLC       G[%u]\n", func); CTX->printed = 1; }

static void _dis_RET(void* userdata)
{ CTX->callback("RET\n"); CTX->printed = 1; }

static void _dis_RETVS(void* userdata, woort_Opcode_Stack src)
{ CTX->callback("RETVS       [SB %+d]\n", src); CTX->printed = 1; }

static void _dis_RETVC(void* userdata, woort_Opcode_Global src)
{ CTX->callback("RETVC       G[%u]\n", src); CTX->printed = 1; }

static void _dis_POPRS(void* userdata, woort_Opcode_Stack src)
{ CTX->callback("POPRS       [SB %+d]\n", src); CTX->printed = 1; }

static void _dis_RESULT(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Count n)
{ CTX->callback("RESULT      [SB %+d], POP %u\n", dst, n); CTX->printed = 1; }

static void _dis_JFWD(void* userdata, woort_Opcode_CodeAbs target)
{ CTX->callback("JFWD        %u\n", target); CTX->printed = 1; }

static void _dis_JBCK(void* userdata, woort_Opcode_CodeAbs target)
{ CTX->callback("JBCK        %u\n", target); CTX->printed = 1; }

static void _dis_JFWDNZ(void* userdata, woort_Opcode_Stack cond, woort_Opcode_CodeDiff off)
{ CTX->callback("JFWDNZ      +%u IF [SB %+d] != 0\n", off, cond); CTX->printed = 1; }

static void _dis_JFWDZ(void* userdata, woort_Opcode_Stack cond, woort_Opcode_CodeDiff off)
{ CTX->callback("JFWDZ       +%u IF [SB %+d] == 0\n", off, cond); CTX->printed = 1; }

static void _dis_JFWDEQ(void* userdata, woort_Opcode_Stack a, woort_Opcode_Stack b, woort_Opcode_CodeDiff off)
{ CTX->callback("JFWDEQ      +%u IF [SB %+d] == [SB %+d]\n", off, a, b); CTX->printed = 1; }

static void _dis_JFWDNEQ(void* userdata, woort_Opcode_Stack a, woort_Opcode_Stack b, woort_Opcode_CodeDiff off)
{ CTX->callback("JFWDNEQ     +%u IF [SB %+d] != [SB %+d]\n", off, a, b); CTX->printed = 1; }

static void _dis_JBCKNZ(void* userdata, woort_Opcode_Stack cond, woort_Opcode_CodeDiff off)
{ CTX->callback("JBCKNZ      -%u IF [SB %+d] != 0\n", off, cond); CTX->printed = 1; }

static void _dis_JBCKZ(void* userdata, woort_Opcode_Stack cond, woort_Opcode_CodeDiff off)
{ CTX->callback("JBCKZ       -%u IF [SB %+d] == 0\n", off, cond); CTX->printed = 1; }

static void _dis_JBCKEQ(void* userdata, woort_Opcode_Stack a, woort_Opcode_Stack b, woort_Opcode_CodeDiff off)
{ CTX->callback("JBCKEQ      -%u IF [SB %+d] == [SB %+d]\n", off, a, b); CTX->printed = 1; }

static void _dis_JBCKNEQ(void* userdata, woort_Opcode_Stack a, woort_Opcode_Stack b, woort_Opcode_CodeDiff off)
{ CTX->callback("JBCKNEQ     -%u IF [SB %+d] != [SB %+d]\n", off, a, b); CTX->printed = 1; }

static void _dis_JFWDLT(void* userdata, woort_Opcode_Stack a, woort_Opcode_Stack b, woort_Opcode_CodeDiff off)
{ CTX->callback("JFWDLT      +%u IF [SB %+d] < [SB %+d]\n", off, a, b); CTX->printed = 1; }

static void _dis_JFWDGT(void* userdata, woort_Opcode_Stack a, woort_Opcode_Stack b, woort_Opcode_CodeDiff off)
{ CTX->callback("JFWDGT      +%u IF [SB %+d] > [SB %+d]\n", off, a, b); CTX->printed = 1; }

static void _dis_JFWDEL(void* userdata, woort_Opcode_Stack a, woort_Opcode_Stack b, woort_Opcode_CodeDiff off)
{ CTX->callback("JFWDEL      +%u IF [SB %+d] <= [SB %+d]\n", off, a, b); CTX->printed = 1; }

static void _dis_JFWDEG(void* userdata, woort_Opcode_Stack a, woort_Opcode_Stack b, woort_Opcode_CodeDiff off)
{ CTX->callback("JFWDEG      +%u IF [SB %+d] >= [SB %+d]\n", off, a, b); CTX->printed = 1; }

static void _dis_JBCKLT(void* userdata, woort_Opcode_Stack a, woort_Opcode_Stack b, woort_Opcode_CodeDiff off)
{ CTX->callback("JBCKLT      -%u IF [SB %+d] < [SB %+d]\n", off, a, b); CTX->printed = 1; }

static void _dis_JBCKGT(void* userdata, woort_Opcode_Stack a, woort_Opcode_Stack b, woort_Opcode_CodeDiff off)
{ CTX->callback("JBCKGT      -%u IF [SB %+d] > [SB %+d]\n", off, a, b); CTX->printed = 1; }

static void _dis_JBCKEL(void* userdata, woort_Opcode_Stack a, woort_Opcode_Stack b, woort_Opcode_CodeDiff off)
{ CTX->callback("JBCKEL      -%u IF [SB %+d] <= [SB %+d]\n", off, a, b); CTX->printed = 1; }

static void _dis_JBCKEG(void* userdata, woort_Opcode_Stack a, woort_Opcode_Stack b, woort_Opcode_CodeDiff off)
{ CTX->callback("JBCKEG      -%u IF [SB %+d] >= [SB %+d]\n", off, a, b); CTX->printed = 1; }

static void _dis_MKVEC(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Count n)
{ CTX->callback("MKVEC       %u -> [SB %+d]\n", n, dst); CTX->printed = 1; }

static void _dis_MKMAP(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Count n)
{ CTX->callback("MKMAP       %u -> [SB %+d]\n", n, dst); CTX->printed = 1; }

static void _dis_MKSTRUCT(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Count n)
{ CTX->callback("MKSTRUCT    %u -> [SB %+d]\n", n, dst); CTX->printed = 1; }

static void _dis_MKUNION(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Count idx, woort_Opcode_Stack src)
{ CTX->callback("MKUNION     %u, [SB %+d] -> [SB %+d]\n", idx, src, dst); CTX->printed = 1; }

static void _dis_MKCLOSURE(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Count n, woort_Opcode_Global tmpl)
{ CTX->callback("MKCLOSURE   %u -> [SB %+d], G[%u]\n", n, dst, tmpl); CTX->printed = 1; }

static void _dis_MKVECNP(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Count n)
{ CTX->callback("MKVECNP     %u -> [SB %+d]\n", n, dst); CTX->printed = 1; }

static void _dis_MKMAPNP(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Count n)
{ CTX->callback("MKMAPNP     %u -> [SB %+d]\n", n, dst); CTX->printed = 1; }

static void _dis_MKSTRUCTNP(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Count n)
{ CTX->callback("MKSTRUCTNP  %u -> [SB %+d]\n", n, dst); CTX->printed = 1; }

static void _dis_MKCLOSURENP(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Count n, woort_Opcode_Global tmpl)
{ CTX->callback("MKCLOSURENP %u -> [SB %+d], G[%u]\n", n, dst, tmpl); CTX->printed = 1; }

static void _dis_BOXDYN(void* userdata, woort_Opcode_Stack dst, woort_BoxValueType type, woort_Opcode_Stack src)
{ CTX->callback("BOXDYN      T%u, [SB %+d] -> [SB %+d]\n", type, src, dst); CTX->printed = 1; }

static void _dis_UNBOXDYN(void* userdata, woort_Opcode_Stack dst, woort_BoxValueType type, woort_Opcode_Stack src)
{ CTX->callback("UNBOXDYN    T%u, [SB %+d] -> [SB %+d]\n", type, src, dst); CTX->printed = 1; }

static void _dis_CHECKDYN(void* userdata, woort_Opcode_Stack dst, woort_BoxValueType type, woort_Opcode_Stack src)
{ CTX->callback("CHECKDYN    T%u, [SB %+d] -> [SB %+d]\n", type, src, dst); CTX->printed = 1; }

static void _dis_PUSHBOXDYN(void* userdata, woort_BoxValueType type, woort_Opcode_Stack src)
{ CTX->callback("PUSHBOXDYN  T%u, [SB %+d]\n", type, src); CTX->printed = 1; }

static void _dis_ADDI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("ADDI        [SB %+d] + [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_SUBI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("SUBI        [SB %+d] - [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_MULI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("MULI        [SB %+d] * [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_DIVI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("DIVI        [SB %+d] / [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_MODI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("MODI        [SB %+d] %% [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_NEGI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("NEGI        -[SB %+d] -> [SB %+d]\n", src, dst); CTX->printed = 1; }

static void _dis_LTI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("LTI         [SB %+d] < [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_GTI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("GTI         [SB %+d] > [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_LEI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("LEI         [SB %+d] <= [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_GEI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("GEI         [SB %+d] >= [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_EQI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("EQI         [SB %+d] == [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_NEI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("NEI         [SB %+d] != [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_ADDR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("ADDR        [SB %+d] + [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_SUBR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("SUBR        [SB %+d] - [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_MULR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("MULR        [SB %+d] * [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_DIVR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("DIVR        [SB %+d] / [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_MODR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("MODR        [SB %+d] %% [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_NEGR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("NEGR        -[SB %+d] -> [SB %+d]\n", src, dst); CTX->printed = 1; }

static void _dis_LTR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("LTR         [SB %+d] < [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_GTR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("GTR         [SB %+d] > [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_LER(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("LER         [SB %+d] <= [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_GER(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("GER         [SB %+d] >= [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_EQR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("EQR         [SB %+d] == [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_NER(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("NER         [SB %+d] != [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_ADDS(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("ADDS        [SB %+d] + [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_LTS(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("LTS         [SB %+d] < [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_GTS(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("GTS         [SB %+d] > [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_LES(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("LES         [SB %+d] <= [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_GES(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("GES         [SB %+d] >= [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_EQS(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("EQS         [SB %+d] == [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_NES(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("NES         [SB %+d] != [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_LAND(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("LAND        [SB %+d] && [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_LOR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack a, woort_Opcode_Stack b)
{ CTX->callback("LOR         [SB %+d] || [SB %+d] -> [SB %+d]\n", a, b, dst); CTX->printed = 1; }

static void _dis_LNOT(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("LNOT        ![SB %+d] -> [SB %+d]\n", src, dst); CTX->printed = 1; }

static void _dis_CADDI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("CADDI       [SB %+d] += [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_CSUBI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("CSUBI       [SB %+d] -= [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_CMULI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("CMULI       [SB %+d] *= [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_CDIVI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("CDIVI       [SB %+d] /= [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_CADDR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("CADDR       [SB %+d] += [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_CSUBR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("CSUBR       [SB %+d] -= [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_CMULR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("CMULR       [SB %+d] *= [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_CDIVR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("CDIVR       [SB %+d] /= [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_CADDS(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("CADDS       [SB %+d] += [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_CVADDS(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("CVADDS      [SB %+d] = [SB %+d] + [SB %+d]\n", dst, src, dst); CTX->printed = 1; }

static void _dis_CMODI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("CMODI       [SB %+d] %%= [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_CMODR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("CMODR       [SB %+d] %%= [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_CLAND(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("CLAND       [SB %+d] &&= [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_CLOR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("CLOR        [SB %+d] ||= [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_CLNOT(void* userdata, woort_Opcode_Stack dst)
{ CTX->callback("CLNOT       ![SB %+d]\n", dst); CTX->printed = 1; }

static void _dis_MKPVALUE(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack src)
{ CTX->callback("MKPVALUE    *[SB %+d] = [SB %+d]\n", dst, src); CTX->printed = 1; }

static void _dis_LDIDVEC(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack vec, woort_Opcode_Stack idx)
{ CTX->callback("LDIDVEC    [SB %+d].[SB %+d] -> [SB %+d]\n", vec, idx, dst); CTX->printed = 1; }

static void _dis_LDIDVECX(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack vec, woort_Opcode_Stack idx)
{ CTX->callback("LDIDVECX   [SB %+d].[SB %+d] -> [SB %+d]\n", vec, idx, dst); CTX->printed = 1; }

static void _dis_LDIDSTRUCT(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Count idx, woort_Opcode_Stack obj)
{ CTX->callback("LDIDSTRUCT  [SB %+d].%u -> [SB %+d]\n", obj, idx, dst); CTX->printed = 1; }

static void _dis_LDIDSTRING(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack str, woort_Opcode_Stack idx)
{ CTX->callback("LDIDSTRING  [[SB %+d].[SB %+d]] -> [SB %+d]\n", str, idx, dst); CTX->printed = 1; }

static void _dis_LDIDSTBOXI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Count idx, woort_Opcode_Stack obj)
{ CTX->callback("LDIDSTBOXI [SB %+d].%u -> [SB %+d]\n", obj, idx, dst); CTX->printed = 1; }

static void _dis_LDIDSTBOXR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Count idx, woort_Opcode_Stack obj)
{ CTX->callback("LDIDSTBOXR [SB %+d].%u -> [SB %+d]\n", obj, idx, dst); CTX->printed = 1; }

static void _dis_LDIDSTBOXB(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Count idx, woort_Opcode_Stack obj)
{ CTX->callback("LDIDSTBOXB [SB %+d].%u -> [SB %+d]\n", obj, idx, dst); CTX->printed = 1; }

static void _dis_LDIDDICTI(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack map, woort_Opcode_Stack idx)
{ CTX->callback("LDIDDICTI  [SB %+d].[SB %+d] -> [SB %+d]\n", map, idx, dst); CTX->printed = 1; }

static void _dis_LDIDDICTR(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack map, woort_Opcode_Stack idx)
{ CTX->callback("LDIDDICTR  [SB %+d].[SB %+d] -> [SB %+d]\n", map, idx, dst); CTX->printed = 1; }

static void _dis_LDIDDICTB(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack map, woort_Opcode_Stack idx)
{ CTX->callback("LDIDDICTB  [SB %+d].[SB %+d] -> [SB %+d]\n", map, idx, dst); CTX->printed = 1; }

static void _dis_LDIDDICTX(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack map, woort_Opcode_Stack idx)
{ CTX->callback("LDIDDICTX  [SB %+d].[SB %+d] -> [SB %+d]\n", map, idx, dst); CTX->printed = 1; }

static void _dis_LDIDDICTIX(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack map, woort_Opcode_Stack idx)
{ CTX->callback("LDIDDICTIX [SB %+d].[SB %+d] -> [SB %+d]\n", map, idx, dst); CTX->printed = 1; }

static void _dis_LDIDDICTRX(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack map, woort_Opcode_Stack idx)
{ CTX->callback("LDIDDICTRX [SB %+d].[SB %+d] -> [SB %+d]\n", map, idx, dst); CTX->printed = 1; }

static void _dis_LDIDDICTBX(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack map, woort_Opcode_Stack idx)
{ CTX->callback("LDIDDICTBX [SB %+d].[SB %+d] -> [SB %+d]\n", map, idx, dst); CTX->printed = 1; }

static void _dis_LDIDDICTXX(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Stack map, woort_Opcode_Stack idx)
{ CTX->callback("LDIDDICTXX [SB %+d].[SB %+d] -> [SB %+d]\n", map, idx, dst); CTX->printed = 1; }

static void _dis_STIDVECI(void* userdata, woort_Opcode_Stack vec, woort_Opcode_Stack idx, woort_Opcode_Stack src)
{ CTX->callback("STIDVECI   [SB %+d].[SB %+d] = [SB %+d]\n", vec, idx, src); CTX->printed = 1; }

static void _dis_STIDVECR(void* userdata, woort_Opcode_Stack vec, woort_Opcode_Stack idx, woort_Opcode_Stack src)
{ CTX->callback("STIDVECR   [SB %+d].[SB %+d] = [SB %+d]\n", vec, idx, src); CTX->printed = 1; }

static void _dis_STIDVECB(void* userdata, woort_Opcode_Stack vec, woort_Opcode_Stack idx, woort_Opcode_Stack src)
{ CTX->callback("STIDVECB   [SB %+d].[SB %+d] = [SB %+d]\n", vec, idx, src); CTX->printed = 1; }

static void _dis_STIDVECX(void* userdata, woort_Opcode_Stack vec, woort_Opcode_Stack idx, woort_Opcode_Stack src)
{ CTX->callback("STIDVECX   [SB %+d].[SB %+d] = [SB %+d]\n", vec, idx, src); CTX->printed = 1; }

static void _dis_STIDDICTII(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDDICTII [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDDICTIR(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDDICTIR [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDDICTIB(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDDICTIB [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDDICTIX(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDDICTIX [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDDICTRI(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDDICTRI [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDDICTRR(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDDICTRR [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDDICTRB(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDDICTRB [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDDICTRX(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDDICTRX [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDDICTBI(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDDICTBI [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDDICTBR(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDDICTBR [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDDICTBB(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDDICTBB [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDDICTBX(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDDICTBX [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDDICTXI(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDDICTXI [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDDICTXR(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDDICTXR [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDDICTXB(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDDICTXB [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDDICTXX(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDDICTXX [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDMAPII(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDMAPII  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDMAPIR(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDMAPIR  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDMAPIB(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDMAPIB  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDMAPIX(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDMAPIX  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDMAPRI(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDMAPRI  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDMAPRR(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDMAPRR  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDMAPRB(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDMAPRB  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDMAPRX(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDMAPRX  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDMAPBI(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDMAPBI  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDMAPBR(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDMAPBR  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDMAPBB(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDMAPBB  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDMAPBX(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDMAPBX  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDMAPXI(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDMAPXI  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDMAPXR(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDMAPXR  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDMAPXB(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDMAPXB  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDMAPXX(void* userdata, woort_Opcode_Stack map, woort_Opcode_Stack key, woort_Opcode_Stack src)
{ CTX->callback("STIDMAPXX  [SB %+d].[SB %+d] = [SB %+d]\n", map, key, src); CTX->printed = 1; }

static void _dis_STIDSTRUCT(void* userdata, woort_Opcode_Stack obj, woort_Opcode_Count idx, woort_Opcode_Stack src)
{ CTX->callback("STIDSTRUCT  [SB %+d].%u = [SB %+d]\n", obj, idx, src); CTX->printed = 1; }

static void _dis_UNPACKVEC(void* userdata, woort_Opcode_Count n, woort_Opcode_Stack vec)
{ CTX->callback("UNPACKVEC   %u in [SB %+d]\n", n, vec); CTX->printed = 1; }

static void _dis_UNPACKVECX(void* userdata, woort_Opcode_Count n, woort_Opcode_Stack vec)
{ CTX->callback("UNPACKVECX  %u in [SB %+d]\n", n, vec); CTX->printed = 1; }

static void _dis_UNPACKVECALL(void* userdata, woort_Opcode_Stack count_dst, woort_Opcode_Count n, woort_Opcode_Stack vec)
{ CTX->callback("UNPACKVECALL %u in [SB %+d] -> [SB %+d]\n", n, vec, count_dst); CTX->printed = 1; }

static void _dis_UNPACKVECXALL(void* userdata, woort_Opcode_Stack count_dst, woort_Opcode_Count n, woort_Opcode_Stack vec)
{ CTX->callback("UNPACKVECXALL %u in [SB %+d] -> [SB %+d]\n", n, vec, count_dst); CTX->printed = 1; }

static void _dis_PUSHIDSTRUCT(void* userdata, woort_Opcode_Count idx, woort_Opcode_Stack obj)
{ CTX->callback("PUSHIDSTRUCT [SB %+d].%u\n", obj, idx); CTX->printed = 1; }

static void _dis_PUSHIDSTBOXI(void* userdata, woort_Opcode_Count idx, woort_Opcode_Stack obj)
{ CTX->callback("PUSHIDSTBOXI [SB %+d].%u\n", obj, idx); CTX->printed = 1; }

static void _dis_PUSHIDSTBOXR(void* userdata, woort_Opcode_Count idx, woort_Opcode_Stack obj)
{ CTX->callback("PUSHIDSTBOXR [SB %+d].%u\n", obj, idx); CTX->printed = 1; }

static void _dis_PUSHIDSTBOXB(void* userdata, woort_Opcode_Count idx, woort_Opcode_Stack obj)
{ CTX->callback("PUSHIDSTBOXB [SB %+d].%u\n", obj, idx); CTX->printed = 1; }

static void _dis_PACKARG(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Count skip)
{ CTX->callback("PACKARG     %u -> [SB %+d]\n", skip, dst); CTX->printed = 1; }

static void _dis_ASTORE(void* userdata, woort_Opcode_Global storage, woort_Opcode_Stack src)
{ CTX->callback("ASTORE      G[%u] = [SB %+d]\n", storage, src); CTX->printed = 1; }

static void _dis_ALOAD(void* userdata, woort_Opcode_Stack dst, woort_Opcode_Global storage)
{ CTX->callback("ALOAD       [SB %+d] = G[%u]\n", dst, storage); CTX->printed = 1; }

static void _dis_CAS(void* userdata, woort_Opcode_Global storage, woort_Opcode_Stack desired, woort_Opcode_Stack expected)
{ CTX->callback("CAS         DESIRED=[SB %+d] EXPECTED=[SB %+d], G[%u]\n", desired, expected, storage); CTX->printed = 1; }

static void _dis_JIFINITED(void* userdata, woort_Opcode_Global flag, woort_Opcode_CodeAbs target)
{ CTX->callback("JIFINITED   %u, IF ALOAD G[%u] != 0\n", target, flag); CTX->printed = 1; }

static void _dis_PANICS(void* userdata, woort_Opcode_Stack src)
{ CTX->callback("PANICS      [SB %+d]\n", src); CTX->printed = 1; }

static void _dis_PANICC(void* userdata, woort_Opcode_Global src)
{ CTX->callback("PANICC      G[%u]\n", src); CTX->printed = 1; }

static void _dis_CHKDIVIL(void* userdata, woort_Opcode_Stack src)
{ CTX->callback("CHKDIVIL    [SB %+d]\n", src); CTX->printed = 1; }

static void _dis_CHKDIVIR(void* userdata, woort_Opcode_Stack src)
{ CTX->callback("CHKDIVIR    [SB %+d]\n", src); CTX->printed = 1; }

static void _dis_CHKDIVIRZ(void* userdata, woort_Opcode_Stack src)
{ CTX->callback("CHKDIVIRZ   [SB %+d]\n", src); CTX->printed = 1; }

static void _dis_CHKDIVILR(void* userdata, woort_Opcode_Stack divisor, woort_Opcode_Stack dividend)
{ CTX->callback("CHKDIVILR   [SB %+d], [SB %+d]\n", divisor, dividend); CTX->printed = 1; }

static void _dis_DEBUGTRAP(void* userdata)
{ CTX->callback("DEBUGTRAP\n"); CTX->printed = 1; }

#undef CTX

static const woort_OpcodeDispatchers g_disasm_dispatchers = {
    .m_NOP = _dis_NOP,
    .m_LOAD = _dis_LOAD,
    .m_STORE = _dis_STORE,
    .m_LOADPVALUE = _dis_LOADPVALUE,
    .m_STOREPVALUE = _dis_STOREPVALUE,
    .m_MOV = _dis_MOV,
    .m_PUSHRCHK = _dis_PUSHRCHK,
    .m_PUSHSCHK = _dis_PUSHSCHK,
    .m_PUSHCCHK = _dis_PUSHCCHK,
    .m_POPR = _dis_POPR,
    .m_POPS = _dis_POPS,
    .m_POPC = _dis_POPC,
    .m_ITOR = _dis_ITOR,
    .m_ITOS = _dis_ITOS,
    .m_RTOI = _dis_RTOI,
    .m_RTOS = _dis_RTOS,
    .m_CASTSTO = _dis_CASTSTO,
    .m_CASTSFROM = _dis_CASTSFROM,
    .m_CASTDYN = _dis_CASTDYN,
    .m_ASSERTDYN = _dis_ASSERTDYN,
    .m_CALLNWO = _dis_CALLNWO,
    .m_CALLNFP = _dis_CALLNFP,
    .m_CALLNJIT = _dis_CALLNJIT,
    .m_CALLS = _dis_CALLS,
    .m_CALLC = _dis_CALLC,
    .m_RET = _dis_RET,
    .m_RETVS = _dis_RETVS,
    .m_RETVC = _dis_RETVC,
    .m_POPRS = _dis_POPRS,
    .m_RESULT = _dis_RESULT,
    .m_JFWD = _dis_JFWD,
    .m_JBCK = _dis_JBCK,
    .m_JFWDNZ = _dis_JFWDNZ,
    .m_JFWDZ = _dis_JFWDZ,
    .m_JFWDEQ = _dis_JFWDEQ,
    .m_JFWDNEQ = _dis_JFWDNEQ,
    .m_JBCKNZ = _dis_JBCKNZ,
    .m_JBCKZ = _dis_JBCKZ,
    .m_JBCKEQ = _dis_JBCKEQ,
    .m_JBCKNEQ = _dis_JBCKNEQ,
    .m_JFWDLT = _dis_JFWDLT,
    .m_JFWDGT = _dis_JFWDGT,
    .m_JFWDEL = _dis_JFWDEL,
    .m_JFWDEG = _dis_JFWDEG,
    .m_JBCKLT = _dis_JBCKLT,
    .m_JBCKGT = _dis_JBCKGT,
    .m_JBCKEL = _dis_JBCKEL,
    .m_JBCKEG = _dis_JBCKEG,
    .m_MKVEC = _dis_MKVEC,
    .m_MKMAP = _dis_MKMAP,
    .m_MKSTRUCT = _dis_MKSTRUCT,
    .m_MKUNION = _dis_MKUNION,
    .m_MKCLOSURE = _dis_MKCLOSURE,
    .m_MKVECNP = _dis_MKVECNP,
    .m_MKMAPNP = _dis_MKMAPNP,
    .m_MKSTRUCTNP = _dis_MKSTRUCTNP,
    .m_MKCLOSURENP = _dis_MKCLOSURENP,
    .m_BOXDYN = _dis_BOXDYN,
    .m_UNBOXDYN = _dis_UNBOXDYN,
    .m_CHECKDYN = _dis_CHECKDYN,
    .m_PUSHBOXDYN = _dis_PUSHBOXDYN,
    .m_ADDI = _dis_ADDI,
    .m_SUBI = _dis_SUBI,
    .m_MULI = _dis_MULI,
    .m_DIVI = _dis_DIVI,
    .m_MODI = _dis_MODI,
    .m_NEGI = _dis_NEGI,
    .m_LTI = _dis_LTI,
    .m_GTI = _dis_GTI,
    .m_LEI = _dis_LEI,
    .m_GEI = _dis_GEI,
    .m_EQI = _dis_EQI,
    .m_NEI = _dis_NEI,
    .m_ADDR = _dis_ADDR,
    .m_SUBR = _dis_SUBR,
    .m_MULR = _dis_MULR,
    .m_DIVR = _dis_DIVR,
    .m_MODR = _dis_MODR,
    .m_NEGR = _dis_NEGR,
    .m_LTR = _dis_LTR,
    .m_GTR = _dis_GTR,
    .m_LER = _dis_LER,
    .m_GER = _dis_GER,
    .m_EQR = _dis_EQR,
    .m_NER = _dis_NER,
    .m_ADDS = _dis_ADDS,
    .m_LTS = _dis_LTS,
    .m_GTS = _dis_GTS,
    .m_LES = _dis_LES,
    .m_GES = _dis_GES,
    .m_EQS = _dis_EQS,
    .m_NES = _dis_NES,
    .m_LAND = _dis_LAND,
    .m_LOR = _dis_LOR,
    .m_LNOT = _dis_LNOT,
    .m_CADDI = _dis_CADDI,
    .m_CSUBI = _dis_CSUBI,
    .m_CMULI = _dis_CMULI,
    .m_CDIVI = _dis_CDIVI,
    .m_CADDR = _dis_CADDR,
    .m_CSUBR = _dis_CSUBR,
    .m_CMULR = _dis_CMULR,
    .m_CDIVR = _dis_CDIVR,
    .m_CADDS = _dis_CADDS,
    .m_CVADDS = _dis_CVADDS,
    .m_CMODI = _dis_CMODI,
    .m_CMODR = _dis_CMODR,
    .m_CLAND = _dis_CLAND,
    .m_CLOR = _dis_CLOR,
    .m_CLNOT = _dis_CLNOT,
    .m_MKPVALUE = _dis_MKPVALUE,
    .m_LDIDVEC = _dis_LDIDVEC,
    .m_LDIDVECX = _dis_LDIDVECX,
    .m_LDIDSTRUCT = _dis_LDIDSTRUCT,
    .m_LDIDSTRING = _dis_LDIDSTRING,
    .m_LDIDSTBOXI = _dis_LDIDSTBOXI,
    .m_LDIDSTBOXR = _dis_LDIDSTBOXR,
    .m_LDIDSTBOXB = _dis_LDIDSTBOXB,
    .m_LDIDDICTI = _dis_LDIDDICTI,
    .m_LDIDDICTR = _dis_LDIDDICTR,
    .m_LDIDDICTB = _dis_LDIDDICTB,
    .m_LDIDDICTX = _dis_LDIDDICTX,
    .m_LDIDDICTIX = _dis_LDIDDICTIX,
    .m_LDIDDICTRX = _dis_LDIDDICTRX,
    .m_LDIDDICTBX = _dis_LDIDDICTBX,
    .m_LDIDDICTXX = _dis_LDIDDICTXX,
    .m_STIDVECI = _dis_STIDVECI,
    .m_STIDVECR = _dis_STIDVECR,
    .m_STIDVECB = _dis_STIDVECB,
    .m_STIDVECX = _dis_STIDVECX,
    .m_STIDDICTII = _dis_STIDDICTII,
    .m_STIDDICTIR = _dis_STIDDICTIR,
    .m_STIDDICTIB = _dis_STIDDICTIB,
    .m_STIDDICTIX = _dis_STIDDICTIX,
    .m_STIDDICTRI = _dis_STIDDICTRI,
    .m_STIDDICTRR = _dis_STIDDICTRR,
    .m_STIDDICTRB = _dis_STIDDICTRB,
    .m_STIDDICTRX = _dis_STIDDICTRX,
    .m_STIDDICTBI = _dis_STIDDICTBI,
    .m_STIDDICTBR = _dis_STIDDICTBR,
    .m_STIDDICTBB = _dis_STIDDICTBB,
    .m_STIDDICTBX = _dis_STIDDICTBX,
    .m_STIDDICTXI = _dis_STIDDICTXI,
    .m_STIDDICTXR = _dis_STIDDICTXR,
    .m_STIDDICTXB = _dis_STIDDICTXB,
    .m_STIDDICTXX = _dis_STIDDICTXX,
    .m_STIDMAPII = _dis_STIDMAPII,
    .m_STIDMAPIR = _dis_STIDMAPIR,
    .m_STIDMAPIB = _dis_STIDMAPIB,
    .m_STIDMAPIX = _dis_STIDMAPIX,
    .m_STIDMAPRI = _dis_STIDMAPRI,
    .m_STIDMAPRR = _dis_STIDMAPRR,
    .m_STIDMAPRB = _dis_STIDMAPRB,
    .m_STIDMAPRX = _dis_STIDMAPRX,
    .m_STIDMAPBI = _dis_STIDMAPBI,
    .m_STIDMAPBR = _dis_STIDMAPBR,
    .m_STIDMAPBB = _dis_STIDMAPBB,
    .m_STIDMAPBX = _dis_STIDMAPBX,
    .m_STIDMAPXI = _dis_STIDMAPXI,
    .m_STIDMAPXR = _dis_STIDMAPXR,
    .m_STIDMAPXB = _dis_STIDMAPXB,
    .m_STIDMAPXX = _dis_STIDMAPXX,
    .m_STIDSTRUCT = _dis_STIDSTRUCT,
    .m_UNPACKVEC = _dis_UNPACKVEC,
    .m_UNPACKVECX = _dis_UNPACKVECX,
    .m_UNPACKVECALL = _dis_UNPACKVECALL,
    .m_UNPACKVECXALL = _dis_UNPACKVECXALL,
    .m_PUSHIDSTRUCT = _dis_PUSHIDSTRUCT,
    .m_PUSHIDSTBOXI = _dis_PUSHIDSTBOXI,
    .m_PUSHIDSTBOXR = _dis_PUSHIDSTBOXR,
    .m_PUSHIDSTBOXB = _dis_PUSHIDSTBOXB,
    .m_PACKARG = _dis_PACKARG,
    .m_ASTORE = _dis_ASTORE,
    .m_ALOAD = _dis_ALOAD,
    .m_CAS = _dis_CAS,
    .m_JIFINITED = _dis_JIFINITED,
    .m_DEBUGTRAP = _dis_DEBUGTRAP,
    .m_PANICS = _dis_PANICS,
    .m_PANICC = _dis_PANICC,
    .m_CHKDIVIL = _dis_CHKDIVIL,
    .m_CHKDIVIR = _dis_CHKDIVIR,
    .m_CHKDIVIRZ = _dis_CHKDIVIRZ,
    .m_CHKDIVILR = _dis_CHKDIVILR,
};

WOORT_NODISCARD const woort_Bytecode* _woort_disassembly(
    const woort_Bytecode* c, woort_Disassembly_DumpCallback callback)
{
    struct woort_DisassemblyCtx ctx = { callback, 0 };

    const woort_Bytecode* next =
        _woort_OpcodeDispatcher_decode(c, &g_disasm_dispatchers, &ctx);

    if (!ctx.printed)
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
