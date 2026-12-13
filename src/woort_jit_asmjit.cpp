#ifdef WOORT_BUILD_WITH_ASMJIT

#include "woort_jit_bridge.h"
#include "asmjit/x86.h"

#include <cassert>
#include <new>

using namespace asmjit;
using namespace asmjit::x86;

static JitRuntime* s_asmjit_runtime = nullptr;

WOORT_NODISCARD bool _woort_JIT_Asmjit_bootup(void)
{
    assert(s_asmjit_runtime == nullptr);
    s_asmjit_runtime = new (std::nothrow) JitRuntime();

    if (s_asmjit_runtime == nullptr)
        return false;

    return true;
}
void _woort_JIT_Asmjit_shutdown(void)
{
    delete s_asmjit_runtime;
    s_asmjit_runtime = nullptr;
}

WOORT_NODISCARD void* _woort_JIT_Asmjit_get_runtime(void)
{
    assert(s_asmjit_runtime != nullptr);
    return s_asmjit_runtime;
}

#endif
