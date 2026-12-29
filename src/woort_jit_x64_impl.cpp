#ifdef WOORT_BUILD_WITH_ASMJIT

#include "woort_jit_x64_bridge.h"
#include "woort_jit_bridge.h"
#include "woort_value_types.h"
#include "woort_gc_vec_types.h"
#include "woort_gc_map_types.h"
#include "woort_gc_string_types.h"
#include "woort_gc_struct_types.h"
#include "woort_opcode.h"
#include "woort_opcode_formal.h"

extern "C" WOORT_NODISCARD woort_GCVec_t* _woort_GCVec_new_sized_for_vm(size_t size);

#include "woort_mem.h"

#include "asmjit/x86.h"

#include <new>
#include <memory>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <cstddef>
#include <cmath>
#include <optional>

using namespace std;
using namespace asmjit;
using namespace asmjit::x86;

#define WOORT_JIT_CODE(CMD) em->update_last_error(em->c->CMD)

/*
 * fmod 在 C++ <cmath> 中是重载族（float/double/long double），取其地址时需要消歧。
 * 此处固定为 double 版本，供 MODR/CMODR 的 invoke 调用使用。
 */
static double (*const WOORT_JIT_FMOD)(double, double) = fmod;

static void* (*const WOORT_JIT_MEMCPY)(void*, const void*, size_t) = memcpy;

struct woort_JIT_Asmjit_LoggingErrorHandler : public ErrorHandler
{
    void handle_error(Error err, const char* message, BaseEmitter* origin) override
    {
        fprintf(stderr,
            "[woort_jit_x64] asmjit error 0x%08X (%s): %s\n",
            static_cast<unsigned>(err),
            DebugUtils::error_as_string(err),
            message ? message : "(no message)");
    }
};

struct _woort_JITAsmjitX64Emitter_t
{
    Compiler* c;
    const woort_CodeEnv* cenv;

    const woort_Bytecode* m_cenv_codes;
    const woort_Bytecode* const m_function_begin;
    const woort_Bytecode* const m_function_end;
    /* OPTIONAL: NULL when allocation failed. */
    uint32_t* m_label_ids;
    const size_t m_cenv_constant_count;
    const woort_Value* const m_cenv_static_storage;

    CodeHolder  m_code_holder;
    woort_JIT_Asmjit_LoggingErrorHandler m_error_handler;
    Error       m_last_error;

    FuncNode* m_func_node;
    const woort_Bytecode** m_ip;

    /* runtime states */
    Gp          m_vm;
    Gp          m_sb;

    Gp          m_sp;
    Gp          m_stack;
    Gp          m_stack_end;

    optional<JumpAnnotation*> m_checkpoint_resume_annotation;
    Label           m_checkpoint_slow;
    Gp              m_checkpoint_resume;
    size_t          m_checkpoint_site_count;

    optional<JumpAnnotation*> m_stack_overflow_resume_annotation;
    Label           m_stack_overflow_slow;
    Gp              m_stack_overflow_resume;
    size_t          m_stack_overflow_site_count;

    optional<JumpAnnotation*> m_jit_call_resync_resume_annotation;
    Label           m_jit_call_resync_slow;
    Gp              m_jit_call_resync_resume;
    size_t          m_jit_call_resync_site_count;

    optional<JumpAnnotation*> m_sync_runtime_status_resume_annotation;
    Label           m_sync_runtime_status_slow;
    Gp              m_sync_runtime_status_resume;
    size_t          m_sync_runtime_status_site_count;

    _woort_JITAsmjitX64Emitter_t(const _woort_JITAsmjitX64Emitter_t&) = delete;
    _woort_JITAsmjitX64Emitter_t(_woort_JITAsmjitX64Emitter_t&&) = delete;
    _woort_JITAsmjitX64Emitter_t& operator =(const _woort_JITAsmjitX64Emitter_t&) = delete;
    _woort_JITAsmjitX64Emitter_t& operator =(_woort_JITAsmjitX64Emitter_t&&) = delete;

    _woort_JITAsmjitX64Emitter_t(
        const woort_CodeEnv* cenv_,
        const woort_Bytecode** ip,
        const woort_Bytecode* function_end) noexcept
        : c(nullptr)
        , cenv(cenv_)
        , m_cenv_codes(_woort_JIT_CodeEnv_codes(cenv_))
        , m_function_begin(*ip)
        , m_function_end(function_end)
        , m_label_ids(nullptr)
        , m_cenv_constant_count(_woort_JIT_CodeEnv_constant_count(cenv_))
        , m_cenv_static_storage(_woort_JIT_CodeEnv_static_data(cenv_))
        , m_code_holder{}
        , m_error_handler{}
        , m_last_error(Error::kOk)
        , m_func_node(nullptr)
        , m_ip(ip)
        , m_checkpoint_resume_annotation(nullopt)
        , m_checkpoint_site_count(0)
        , m_stack_overflow_resume_annotation(nullopt)
        , m_stack_overflow_site_count(0)
        , m_jit_call_resync_resume_annotation(nullopt)
        , m_jit_call_resync_site_count(0)
        , m_sync_runtime_status_site_count(0)
    {
        JitRuntime* const asmjit_runtime =
            static_cast<JitRuntime*>(_woort_JIT_Asmjit_get_runtime());

        m_last_error = m_code_holder.init(asmjit_runtime->environment());
        if (m_last_error != Error::kOk)
            return;

        m_code_holder.set_error_handler(&m_error_handler);

        c = new (nothrow) Compiler(&m_code_holder);
        if (c == nullptr)
            m_last_error = Error::kOutOfMemory;

        m_vm = c->new_gp_ptr();
        m_sp = c->new_gp_ptr();
        m_sb = c->new_gp_ptr();
        m_stack = c->new_gp_ptr();
        m_stack_end = c->new_gp_ptr();

        m_last_error = c->add_func_node(Out(m_func_node),
            FuncSignature::build<woort_VmCallStatus, woort_VMRuntime*, const woort_Value*, const woort_Value*>());

        m_func_node->set_arg(0, m_vm);
        m_func_node->set_arg(1, m_sb);
        m_func_node->set_arg(2, m_sp);

        const size_t label_count =
            static_cast<size_t>(m_function_end - m_function_begin);
        if (label_count > 0)
        {
            m_label_ids = new (nothrow) uint32_t[label_count];
            if (m_label_ids == nullptr)
                m_last_error = Error::kOutOfMemory;
            else
            {
                for (size_t i = 0; i < label_count; ++i)
                    m_label_ids[i] = Globals::kInvalidId;
            }
        }
    }
    ~_woort_JITAsmjitX64Emitter_t() noexcept
    {
        if (c != nullptr)
            delete c;
        delete[] m_label_ids;
    }

    WOORT_NODISCARD bool is_okay() const
    {
        return m_last_error == Error::kOk;
    }
    void update_last_error(Error err)
    {
        if (err != Error::kOk)
            m_last_error = err;
    }

    /* ===================================================== // */
    void resync_vm_stack_state_fully()
    {
        auto* const em = this;

        WOORT_JIT_CODE(mov(em->m_sp, qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_SP)));
        WOORT_JIT_CODE(mov(em->m_sb, qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_SB)));
        WOORT_JIT_CODE(mov(em->m_stack, qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_STACK)));
        WOORT_JIT_CODE(mov(em->m_stack_end, qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_STACK_END)));
    }
    void return_with_status(woort_VmCallStatus status)
    {
        auto* const em = this;

        const Mem depth_addr =
            dword_ptr(em->m_vm, WOORT_VM_OFFSETOF_JIT_CALL_DEPTH);

        WOORT_JIT_CODE(dec(depth_addr));

        const Gp ret_val = c->new_gp32();
        WOORT_JIT_CODE(mov(ret_val, (int32_t)status));
        WOORT_JIT_CODE(ret(ret_val));
    }
    void return_with_status(const Gp& status)
    {
        auto* const em = this;

        const Mem depth_addr =
            dword_ptr(em->m_vm, WOORT_VM_OFFSETOF_JIT_CALL_DEPTH);

        WOORT_JIT_CODE(dec(depth_addr));
        WOORT_JIT_CODE(ret(status));
    }

    void emit_ret()
    {
        auto* const em = this;

        /* Get callway. */
        static_assert(sizeof(woort_CallWay) == 4, "");

        /* ret_way = sb[1].m_ret_bp.m_way */
        const Mem ret_way = dword_ptr(
            em->m_sb,
            static_cast<int32_t>(
                1 * sizeof(woort_Value) + offsetof(woort_RetBP_t, m_way)));

        const Gp way = c->new_gp32();
        const Label L_normal_ret = c->new_label();

        WOORT_JIT_CODE(mov(way, ret_way));
        WOORT_JIT_CODE(cmp(way, Imm(static_cast<int32_t>(WOORT_CALL_WAY_FROM_NATIVE))));
        WOORT_JIT_CODE(jne(L_normal_ret));

        /* 此调用发起自 Native，需要正同步以确保状态回退到调用前 */
        {
            /*
            vm->sp = rt_sb + 2;
            vm->sb = vm->sp + vm->sp[-1].m_ret_bp.m_bp_offset
            vm->ip = vm->sp[0].m_ret_addr;
            */

            static_assert(0 == offsetof(woort_Value, m_ret_addr), "");
            static_assert(sizeof(woort_Value) == 8, "");

            WOORT_JIT_CODE(lea(em->m_sp, ptr(em->m_sb, static_cast<int32_t>(sizeof(woort_Value)) * 2)));

            const Gp bp_offset = c->new_gp64();
            WOORT_JIT_CODE(movzx(bp_offset, dword_ptr(
                em->m_sp,
                static_cast<int32_t>(sizeof(woort_Value)) * -1
                + static_cast<int32_t>(offsetof(woort_RetBP_t, m_bp_offset)))));
            WOORT_JIT_CODE(lea(em->m_sb, ptr(em->m_sp, bp_offset, 3)));   /* shift=3 => scale=8 */

            const Gp ret_ip = c->new_gp64();
            WOORT_JIT_CODE(mov(ret_ip, qword_ptr(em->m_sp)));

            em->emit_sync_rt_ip_status(ret_ip);

            em->emit_sync_runtime_status(L_normal_ret);
        }
        WOORT_JIT_CODE(bind(L_normal_ret));
        em->return_with_status(WOORT_VM_CALL_STATUS_NORMAL);
    }
    void emit_checkpoint(const woort_Bytecode* ip)
    {
        auto* const em = this;

        if (!em->m_checkpoint_resume_annotation.has_value())
        {
            em->m_checkpoint_slow = c->new_label();
            em->m_checkpoint_resume = c->new_gp_ptr();
            em->m_checkpoint_resume_annotation = c->new_jump_annotation();
        }

        const Gp    check_mask = c->new_gp32();
        const Label L_continue = c->new_label();

        WOORT_JIT_CODE(mov(check_mask, dword_ptr(em->m_vm, WOORT_VM_OFFSETOF_CHECK_REQUEST_MASK)));
        WOORT_JIT_CODE(test(check_mask, check_mask));
        WOORT_JIT_CODE(jz(L_continue));

        {
            em->emit_sync_rt_ip_status(ip);

            WOORT_JIT_CODE(lea(em->m_checkpoint_resume, ptr(L_continue)));
            em->update_last_error(
                em->m_checkpoint_resume_annotation.value()->add_label(L_continue));

            ++em->m_checkpoint_site_count;

            WOORT_JIT_CODE(jmp(em->m_checkpoint_slow));
        }

        WOORT_JIT_CODE(bind(L_continue));
    }
    void emit_extern_stack(const woort_Bytecode* ip, Label L_resume)
    {
        auto* const em = this;

        if (!em->m_stack_overflow_resume_annotation.has_value())
        {
            em->m_stack_overflow_slow = c->new_label();
            em->m_stack_overflow_resume = c->new_gp_ptr();
            em->m_stack_overflow_resume_annotation = c->new_jump_annotation();
        }

        {
            em->emit_sync_rt_ip_status(ip);

            WOORT_JIT_CODE(lea(em->m_stack_overflow_resume, ptr(L_resume)));
            em->update_last_error(
                em->m_stack_overflow_resume_annotation.value()->add_label(L_resume));

            ++em->m_stack_overflow_site_count;

            WOORT_JIT_CODE(jmp(em->m_stack_overflow_slow));
        }
    }
    void emit_jit_call_resync(Label L_resume)
    {
        auto* const em = this;

        if (!em->m_jit_call_resync_resume_annotation.has_value())
        {
            em->m_jit_call_resync_slow = c->new_label();
            em->m_jit_call_resync_resume = c->new_gp_ptr();
            em->m_jit_call_resync_resume_annotation = c->new_jump_annotation();
        }

        {
            WOORT_JIT_CODE(lea(em->m_jit_call_resync_resume, ptr(L_resume)));
            em->update_last_error(
                em->m_jit_call_resync_resume_annotation.value()->add_label(L_resume));

            ++em->m_jit_call_resync_site_count;

            WOORT_JIT_CODE(jmp(em->m_jit_call_resync_slow));
        }
    }
    void emit_sync_rt_ip_status(Gp ip)
    {
        auto* const em = this;

        WOORT_JIT_CODE(mov(qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_IP), ip));
    }
    void emit_sync_rt_ip_status(const woort_Bytecode* ip)
    {
        auto* const em = this;

        const Gp ip_reg = em->c->new_gp_ptr();
        WOORT_JIT_CODE(mov(ip_reg, Imm((intptr_t)ip)));

        emit_sync_rt_ip_status(ip_reg);
    }
    void emit_sync_runtime_status(Label L_resume)
    {
        /*
        将对 SP/SB/ENV 的写入推迟到单一的 slow path（在 epilogue 中发射），
        调用方需在调用前自行写入 vm->ip。风格仿照 emit_extern_stack。
        */
        auto* const em = this;

        if (!em->m_sync_runtime_status_resume_annotation.has_value())
        {
            em->m_sync_runtime_status_slow = c->new_label();
            em->m_sync_runtime_status_resume = c->new_gp_ptr();
            em->m_sync_runtime_status_resume_annotation = c->new_jump_annotation();
        }

        {
            WOORT_JIT_CODE(lea(em->m_sync_runtime_status_resume, ptr(L_resume)));
            em->update_last_error(
                em->m_sync_runtime_status_resume_annotation.value()->add_label(L_resume));

            ++em->m_sync_runtime_status_site_count;

            WOORT_JIT_CODE(jmp(em->m_sync_runtime_status_slow));
        }
    }
    void emit_failed_fallback(const woort_Bytecode* ip)
    {
        auto* const em = this;

        emit_sync_rt_ip_status(ip);

        const Label L_after_sync_st = em->c->new_label();
        emit_sync_runtime_status(L_after_sync_st);
        WOORT_JIT_CODE(bind(L_after_sync_st));

        return_with_status(WOORT_VM_CALL_STATUS_RESYNC);
    }

    /* ===================================================== // */
    WOORT_NODISCARD Mem sb_slot(woort_OpcodeStack_t slot) const
    {
        return qword_ptr(m_sb, slot * static_cast<int32_t>(sizeof(woort_Value)));
    }
    WOORT_NODISCARD Gp load_stack_gp(woort_OpcodeStack_t src)
    {
        auto* const em = this;

        const Gp reg = c->new_gp64();
        WOORT_JIT_CODE(mov(reg, sb_slot(src)));
        return reg;
    }
    void store_stack(woort_OpcodeStack_t dst, const Gp& v)
    {
        auto* const em = this;

        WOORT_JIT_CODE(mov(sb_slot(dst), v));
    }
    void store_stack(woort_OpcodeStack_t dst, const Imm& v)
    {
        auto* const em = this;

        const int64_t iv = static_cast<int64_t>(v.value());
        if (iv >= INT32_MIN && iv <= INT32_MAX)
            WOORT_JIT_CODE(mov(sb_slot(dst), Imm(static_cast<int32_t>(iv))));
        else
        {
            const Gp reg = c->new_gp64();
            WOORT_JIT_CODE(mov(reg, v));
            WOORT_JIT_CODE(mov(sb_slot(dst), reg));
        }
    }
    void store_stack(woort_OpcodeStack_t dst, const Mem& v)
    {
        auto* const em = this;

        const Gp reg = c->new_gp64();
        WOORT_JIT_CODE(mov(reg, v));
        WOORT_JIT_CODE(mov(sb_slot(dst), reg));
    }
    WOORT_NODISCARD Gp load_global_object_gp(woort_OpcodeGlobal_t src)
    {
        auto* const em = this;

        const woort_Value* const src_addr = &m_cenv_static_storage[src];
        const Gp result = c->new_gp_ptr();
        if (src < m_cenv_constant_count)
        {
            WOORT_JIT_CODE(mov(result, Imm(static_cast<int64_t>(
                reinterpret_cast<uintptr_t>(src_addr->m_gcinstance)))));
        }
        else
        {
            WOORT_JIT_CODE(mov(result, reinterpret_cast<uintptr_t>(src_addr)));
            WOORT_JIT_CODE(mov(result, qword_ptr(result)));
        }
        return result;
    }

    WOORT_NODISCARD Label get_label(const woort_Bytecode* c)
    {
        auto* const em = this;

        assert(em->m_label_ids != nullptr);
        assert(c >= em->m_function_begin && c < em->m_function_end);
        uint32_t& label_id =
            em->m_label_ids[static_cast<size_t>(c - em->m_function_begin)];
        if (label_id == Globals::kInvalidId)
        {
            const Label lbl = em->c->new_label();
            label_id = lbl.id();
        }
        return Label(label_id);
    }

    void bind_label(const woort_Bytecode* c)
    {
        auto* const em = this;

        WOORT_JIT_CODE(bind(get_label(c)));
    }

    void scan_jump_targets()
    {
        const woort_Bytecode* cur = m_function_begin;
        while (cur < m_function_end)
        {
            const uint32_t bc = cur[0];
            const uint8_t  op6 = (uint8_t)WOORT_BYTECODE(OP6, bc);
            const uint8_t  m2  = (uint8_t)WOORT_BYTECODE(M2,  bc);

            switch (op6)
            {
            case WOORT_OPCODE_JFWD:
            case WOORT_OPCODE_JBCK:
            case WOORT_OPCODE_JIFINITED:
                (void)get_label(m_cenv_codes + WOORT_BYTECODE(MABC26, bc));
                break;
            case WOORT_OPCODE_JFWDCND:
                if (m2 <= 1u)
                    (void)get_label(cur + (uint16_t)WOORT_BYTECODE(BC16, bc));
                else
                    (void)get_label(cur + (uint8_t)WOORT_BYTECODE(C8, bc));
                break;
            case WOORT_OPCODE_JBCKCND:
                if (m2 <= 1u)
                    (void)get_label(cur - (uint16_t)WOORT_BYTECODE(BC16, bc));
                else
                    (void)get_label(cur - (uint8_t)WOORT_BYTECODE(C8, bc));
                break;
            case WOORT_OPCODE_JFDCMP:
                (void)get_label(cur + (uint8_t)WOORT_BYTECODE(C8, bc));
                break;
            case WOORT_OPCODE_JBCKCMP:
                (void)get_label(cur - (uint8_t)WOORT_BYTECODE(C8, bc));
                break;
            default:
                break;
            }

            cur = _woort_JIT_next_bytecode(cur);
        }
    }
};

WOORT_NODISCARD bool _woort_JIT_Backend_x64_prologue(
    const woort_CodeEnv* cenv,
    const woort_Bytecode** ip,
    const woort_Bytecode* function_end,
    void** out_emitter)
{
    _woort_JITAsmjitX64Emitter_t* const em =
        new (nothrow) _woort_JITAsmjitX64Emitter_t(cenv, ip, function_end);

    if (em == nullptr)
        return false;

    if (em->is_okay())
    {
        /* Ok, generate codes for JIT function overload. */

        /* 0. Apply state. */
        {
            WOORT_JIT_CODE(mov(em->m_stack, qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_STACK)));
            WOORT_JIT_CODE(mov(em->m_stack_end, qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_STACK_END)));
        }
        /* 1. Check JIT function depth. */
        {
            const Label L_ok = em->c->new_label();

            const Mem depth_addr =
                dword_ptr(em->m_vm, WOORT_VM_OFFSETOF_JIT_CALL_DEPTH);

            WOORT_JIT_CODE(inc(depth_addr));

            WOORT_JIT_CODE(cmp(depth_addr, WOORT_VM_MAX_JIT_CALL_DEPTH));
            WOORT_JIT_CODE(jbe(L_ok));
            {
                em->emit_sync_rt_ip_status(*ip);

                const Label L_resync_ret = em->c->new_label();
                em->emit_sync_runtime_status(L_resync_ret);
                WOORT_JIT_CODE(bind(L_resync_ret));
            }
            em->return_with_status(WOORT_VM_CALL_STATUS_RESYNC);
            WOORT_JIT_CODE(bind(L_ok));
        }

        em->scan_jump_targets();
    }

    /* Emit checkpoint at function begin. */
    em->emit_checkpoint(*ip);

    if (!em->is_okay())
    {
        delete em;
        return false;
    }

    *out_emitter = em;
    return true;
}

WOORT_NODISCARD bool _woort_JIT_Backend_x64_epilogue(
    void* emitter,
    woort_JitFunction* out_code)
{
    _woort_JITAsmjitX64Emitter_t* const em =
        static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    assert(em != nullptr);

    /* Check for checkpoint */
    if (em->m_checkpoint_site_count > 0)
    {
        WOORT_JIT_CODE(bind(em->m_checkpoint_slow));

        const Mem checkpoint_resume_slot =
            em->c->new_stack(sizeof(uintptr_t), alignof(uintptr_t));
        WOORT_JIT_CODE(mov(checkpoint_resume_slot, em->m_checkpoint_resume));

        {
            const Label L_after_sync_st = em->c->new_label();
            em->emit_sync_runtime_status(L_after_sync_st);
            WOORT_JIT_CODE(bind(L_after_sync_st));
        }

        static_assert(sizeof(woort_VmCallStatus) == 4, "");

        const Label checkpoint_exit = em->c->new_label();
        const Gp    checkpoint_status = em->c->new_gp32();

        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_VMRuntime_JIT_request_handler)),
            FuncSignature::build<woort_VmCallStatus, woort_VMRuntime*>()));

        invoke_node->set_arg(0, em->m_vm);
        invoke_node->set_ret(0, checkpoint_status);

        WOORT_JIT_CODE(cmp(checkpoint_status, static_cast<int32_t>(WOORT_VM_CALL_STATUS_NORMAL)));
        WOORT_JIT_CODE(jne(checkpoint_exit));

        em->resync_vm_stack_state_fully();
        WOORT_JIT_CODE(jmp(checkpoint_resume_slot, em->m_checkpoint_resume_annotation.value()));

        WOORT_JIT_CODE(bind(checkpoint_exit));
        em->return_with_status(checkpoint_status);
    }

    /* Check for stack overflow. */
    if (em->m_stack_overflow_site_count > 0)
    {
        WOORT_JIT_CODE(bind(em->m_stack_overflow_slow));

        const Mem so_resume_slot =
            em->c->new_stack(sizeof(uintptr_t), alignof(uintptr_t));
        WOORT_JIT_CODE(mov(so_resume_slot, em->m_stack_overflow_resume));

        {
            const Label L_after_sync = em->c->new_label();
            em->emit_sync_runtime_status(L_after_sync);
            WOORT_JIT_CODE(bind(L_after_sync));
        }

        static_assert(sizeof(woort_VmCallStatus) == 4, "");

        const Label so_exit = em->c->new_label();
        const Gp    so_status = em->c->new_gp32();

        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_VMRuntime_JIT_stack_overflow_handler)),
            FuncSignature::build<woort_VmCallStatus, woort_VMRuntime*>()));

        invoke_node->set_arg(0, em->m_vm);
        invoke_node->set_ret(0, so_status);

        WOORT_JIT_CODE(cmp(so_status, static_cast<int32_t>(WOORT_VM_CALL_STATUS_NORMAL)));
        WOORT_JIT_CODE(jne(so_exit));

        em->resync_vm_stack_state_fully();
        WOORT_JIT_CODE(jmp(so_resume_slot, em->m_stack_overflow_resume_annotation.value()));

        WOORT_JIT_CODE(bind(so_exit));
        em->return_with_status(so_status);
    }

    /* Resync cached stack registers after a JIT-to-JIT call that reallocated the stack. */
    if (em->m_jit_call_resync_site_count > 0)
    {
        WOORT_JIT_CODE(bind(em->m_jit_call_resync_slow));

        const Mem jit_call_resync_resume_slot =
            em->c->new_stack(sizeof(uintptr_t), alignof(uintptr_t));
        WOORT_JIT_CODE(mov(jit_call_resync_resume_slot, em->m_jit_call_resync_resume));

        const Gp vm_stack_end = em->c->new_gp_ptr();
        WOORT_JIT_CODE(mov(vm_stack_end, qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_STACK_END)));

        const Gp off = em->c->new_gp64();

        WOORT_JIT_CODE(mov(off, em->m_stack_end));
        WOORT_JIT_CODE(sub(off, em->m_sp));
        WOORT_JIT_CODE(mov(em->m_sp, vm_stack_end));
        WOORT_JIT_CODE(sub(em->m_sp, off));

        WOORT_JIT_CODE(mov(off, em->m_stack_end));
        WOORT_JIT_CODE(sub(off, em->m_sb));
        WOORT_JIT_CODE(mov(em->m_sb, vm_stack_end));
        WOORT_JIT_CODE(sub(em->m_sb, off));

        WOORT_JIT_CODE(mov(em->m_stack, qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_STACK)));
        WOORT_JIT_CODE(mov(em->m_stack_end, vm_stack_end));

        WOORT_JIT_CODE(jmp(jit_call_resync_resume_slot,
            em->m_jit_call_resync_resume_annotation.value()));
    }

    /* Shared slow path for SP/SB/ENV sync (caller writes vm->ip inline). */
    assert(em->m_sync_runtime_status_site_count > 0);
    {
        WOORT_JIT_CODE(bind(em->m_sync_runtime_status_slow));

        const Mem sync_runtime_status_resume_slot =
            em->c->new_stack(sizeof(uintptr_t), alignof(uintptr_t));
        WOORT_JIT_CODE(mov(sync_runtime_status_resume_slot, em->m_sync_runtime_status_resume));

        WOORT_JIT_CODE(mov(qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_SP), em->m_sp));
        WOORT_JIT_CODE(mov(qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_SB), em->m_sb));
        const Gp env_tmp = em->c->new_gp_ptr();
        WOORT_JIT_CODE(mov(env_tmp, (uintptr_t)em->cenv));
        WOORT_JIT_CODE(mov(qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_ENV), env_tmp));

        WOORT_JIT_CODE(jmp(sync_runtime_status_resume_slot,
            em->m_sync_runtime_status_resume_annotation.value()));
    }

    Error err = em->c->end_func();

    if (err == Error::kOk)
        err = em->c->finalize();

    if (err == Error::kOk)
    {
        JitRuntime* const asmjit_runtime =
            static_cast<JitRuntime*>(_woort_JIT_Asmjit_get_runtime());

        woort_JitFunction fn;
        err = asmjit_runtime->add(&fn, &em->m_code_holder);

        *out_code = fn;
    }

    delete em;
    return err == Error::kOk;
}

WOORT_NODISCARD bool _woort_JIT_Backend_x64_pre_dispatch(
    void* emitter)
{
    _woort_JITAsmjitX64Emitter_t* const em =
        static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const woort_Bytecode* const ip = *em->m_ip;
    assert(ip >= em->m_function_begin && ip < em->m_function_end);
    const uint32_t label_id =
        em->m_label_ids[static_cast<size_t>(ip - em->m_function_begin)];
    if (label_id != Globals::kInvalidId)
        WOORT_JIT_CODE(bind(Label(label_id)));

    return true;
}

WOORT_NODISCARD bool _woort_JIT_Backend_x64_post_dispatch(
    void* emitter)
{
    _woort_JITAsmjitX64Emitter_t* const em =
        static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    if (!em->is_okay())
    {
        delete em;
        return false;
    }

    return true;
}

void _woort_JIT_Backend_x64_droper(
    woort_JitFunction* code)
{
    if (code != NULL && *code != NULL) {
        JitRuntime* const asmjit_runtime =
            static_cast<JitRuntime*>(_woort_JIT_Asmjit_get_runtime());

        asmjit_runtime->release(*code);
        *code = NULL;
    }
}

/* -------------------------------------------------------------------------- */
/* 指令派发接口                                                               */
/* -------------------------------------------------------------------------- */

void _woort_JIT_Backend_x64_LOAD(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeGlobal_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const woort_Value* const src_addr = &em->m_cenv_static_storage[src];

    if (src < em->m_cenv_constant_count)
        em->store_stack(dst, Imm(src_addr->m_integer));
    else
        em->store_stack(dst, qword_ptr(reinterpret_cast<uintptr_t>(src_addr)));
}

void _woort_JIT_Backend_x64_STORE(void* emitter, woort_OpcodeGlobal_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    woort_Value* const dst_addr =
        const_cast<woort_Value*>(&em->m_cenv_static_storage[dst]);

    const Gp val = em->load_stack_gp(src);

    const Gp dst_ptr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(dst_ptr, reinterpret_cast<uintptr_t>(dst_addr)));

    const Label L_fast = em->c->new_label();
    const Label L_end = em->c->new_label();

    const Gp flag_ptr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(flag_ptr, reinterpret_cast<uintptr_t>(&g_woort_mem_gc_marking_state_flag)));
    WOORT_JIT_CODE(cmp(byte_ptr(flag_ptr), 0));
    WOORT_JIT_CODE(je(L_fast));
    {
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_JIT_GC_mixed_write_barrier_value)),
            FuncSignature::build<void, woort_Value*, uint64_t>()));

        invoke_node->set_arg(0, dst_ptr);
        invoke_node->set_arg(1, val);
    }
    WOORT_JIT_CODE(jmp(L_end));

    WOORT_JIT_CODE(bind(L_fast));
    WOORT_JIT_CODE(mov(qword_ptr(dst_ptr), val));

    WOORT_JIT_CODE(bind(L_end));
}

void _woort_JIT_Backend_x64_LOADPVALUE(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp ptr = em->load_stack_gp(src);
    em->store_stack(dst, qword_ptr(ptr));
}

void _woort_JIT_Backend_x64_STOREPVALUE(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp dst_ptr = em->load_stack_gp(dst);
    const Gp val = em->load_stack_gp(src);

    const Label L_fast = em->c->new_label();
    const Label L_end = em->c->new_label();

    const Gp flag_ptr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(flag_ptr, reinterpret_cast<uintptr_t>(&g_woort_mem_gc_marking_state_flag)));
    WOORT_JIT_CODE(cmp(byte_ptr(flag_ptr), 0));
    WOORT_JIT_CODE(je(L_fast));
    {
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_JIT_GC_mixed_write_barrier_value)),
            FuncSignature::build<void, woort_Value*, uint64_t>()));

        invoke_node->set_arg(0, dst_ptr);
        invoke_node->set_arg(1, val);
    }
    WOORT_JIT_CODE(jmp(L_end));

    WOORT_JIT_CODE(bind(L_fast));
    WOORT_JIT_CODE(mov(qword_ptr(dst_ptr), val));

    WOORT_JIT_CODE(bind(L_end));
}

void _woort_JIT_Backend_x64_MOV(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_src = em->load_stack_gp(src);
    em->store_stack(dst, reg_src);
}

/* -------------------------------------------------------------------------- */

void _woort_JIT_Backend_x64_PUSHRCHK(void* emitter, woort_OpcodeCount_t n)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Label L_retry = em->c->new_label();
    WOORT_JIT_CODE(bind(L_retry));

    const Gp new_sp = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(new_sp, em->m_sp));
    WOORT_JIT_CODE(sub(new_sp, Imm(static_cast<int32_t>(static_cast<size_t>(n) * sizeof(woort_Value)))));

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(new_sp, em->m_stack));
    WOORT_JIT_CODE(jae(L_ok));

    em->emit_extern_stack(*em->m_ip, L_retry);

    WOORT_JIT_CODE(bind(L_ok));
    WOORT_JIT_CODE(mov(em->m_sp, new_sp));
}

void _woort_JIT_Backend_x64_PUSHSCHK(void* emitter, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp val = em->load_stack_gp(src);

    const Label L_retry = em->c->new_label();
    WOORT_JIT_CODE(bind(L_retry));

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(em->m_sp, em->m_stack));
    WOORT_JIT_CODE(ja(L_ok));

    em->emit_extern_stack(*em->m_ip, L_retry);

    WOORT_JIT_CODE(bind(L_ok));

    WOORT_JIT_CODE(mov(qword_ptr(em->m_sp), val));
    WOORT_JIT_CODE(sub(em->m_sp, Imm(static_cast<int32_t>(sizeof(woort_Value)))));
}

void _woort_JIT_Backend_x64_PUSHCCHK(void* emitter, woort_OpcodeGlobal_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const woort_Value* const src_addr = &em->m_cenv_static_storage[src];
    const bool is_constant = (src < em->m_cenv_constant_count);

    const Label L_retry = em->c->new_label();
    WOORT_JIT_CODE(bind(L_retry));

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(em->m_sp, em->m_stack));
    WOORT_JIT_CODE(ja(L_ok));

    em->emit_extern_stack(*em->m_ip, L_retry);

    WOORT_JIT_CODE(bind(L_ok));

    if (is_constant &&
        src_addr->m_integer >= INT32_MIN &&
        src_addr->m_integer <= INT32_MAX)
    {
        WOORT_JIT_CODE(mov(qword_ptr(em->m_sp), Imm(static_cast<int32_t>(src_addr->m_integer))));
    }
    else
    {
        const Gp val = em->c->new_gp64();
        if (is_constant)
            WOORT_JIT_CODE(mov(val, Imm(src_addr->m_integer)));
        else
            WOORT_JIT_CODE(mov(val, qword_ptr(reinterpret_cast<uintptr_t>(src_addr))));
        WOORT_JIT_CODE(mov(qword_ptr(em->m_sp), val));
    }

    WOORT_JIT_CODE(sub(em->m_sp, Imm(static_cast<int32_t>(sizeof(woort_Value)))));
}

void _woort_JIT_Backend_x64_POPR(void* emitter, woort_OpcodeCount_t n)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    if (n != 0)
    {
        WOORT_JIT_CODE(add(
            em->m_sp,
            Imm(static_cast<int32_t>(static_cast<size_t>(n) * sizeof(woort_Value)))));
    }
}

void _woort_JIT_Backend_x64_POPS(void* emitter, woort_OpcodeStack_t dst)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    WOORT_JIT_CODE(add(em->m_sp, Imm(static_cast<int32_t>(sizeof(woort_Value)))));

    em->store_stack(dst, qword_ptr(em->m_sp));
}

void _woort_JIT_Backend_x64_POPC(void* emitter, woort_OpcodeGlobal_t dst)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    WOORT_JIT_CODE(add(em->m_sp, Imm(static_cast<int32_t>(sizeof(woort_Value)))));

    woort_Value* const dst_addr =
        const_cast<woort_Value*>(&em->m_cenv_static_storage[dst]);

    const Gp val = em->c->new_gp64();
    WOORT_JIT_CODE(mov(val, qword_ptr(em->m_sp)));

    const Gp dst_ptr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(dst_ptr, reinterpret_cast<uintptr_t>(dst_addr)));

    const Label L_fast = em->c->new_label();
    const Label L_end = em->c->new_label();

    const Gp flag_ptr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(flag_ptr, reinterpret_cast<uintptr_t>(&g_woort_mem_gc_marking_state_flag)));
    WOORT_JIT_CODE(cmp(byte_ptr(flag_ptr), 0));
    WOORT_JIT_CODE(je(L_fast));
    {
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_JIT_GC_mixed_write_barrier_value)),
            FuncSignature::build<void, woort_Value*, uint64_t>()));

        invoke_node->set_arg(0, dst_ptr);
        invoke_node->set_arg(1, val);
    }
    WOORT_JIT_CODE(jmp(L_end));

    WOORT_JIT_CODE(bind(L_fast));
    WOORT_JIT_CODE(mov(qword_ptr(dst_ptr), val));

    WOORT_JIT_CODE(bind(L_end));
}

/* -------------------------------------------------------------------------- */

void _woort_JIT_Backend_x64_ITOR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_src = em->load_stack_gp(src);
    const Gp result = em->c->new_gp64();
    const Vec xmm = em->c->new_xmm_sd();

    WOORT_JIT_CODE(cvtsi2sd(xmm, reg_src));
    WOORT_JIT_CODE(movq(result, xmm));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_ITOS(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp int_val = em->load_stack_gp(src);

    const Gp result = em->c->new_gp64();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_GCString_from_integer)),
        FuncSignature::build<const woort_GCString_t*, woort_Int>()));

    invoke_node->set_arg(0, int_val);
    invoke_node->set_ret(0, result);

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_RTOI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_src = em->load_stack_gp(src);
    const Gp result = em->c->new_gp64();
    const Vec xmm = em->c->new_xmm_sd();

    WOORT_JIT_CODE(movq(xmm, reg_src));
    WOORT_JIT_CODE(cvttsd2si(result, xmm));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_RTOS(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_src = em->load_stack_gp(src);
    const Vec xmm = em->c->new_xmm_sd();
    WOORT_JIT_CODE(movq(xmm, reg_src));

    const Gp result = em->c->new_gp64();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_GCString_from_real)),
        FuncSignature::build<const woort_GCString_t*, woort_Real>()));

    invoke_node->set_arg(0, xmm);
    invoke_node->set_ret(0, result);

    em->store_stack(dst, result);
}

/* -------------------------------------------------------------------------- */

void _woort_JIT_Backend_x64_CASTSTO(void* emitter, woort_OpcodeStack_t dst, woort_BoxValueType target, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    switch (target)
    {
    case WOORT_BOX_VALUE_TYPE_STRING:
    {
        const Gp reg_src = em->load_stack_gp(src);
        em->store_stack(dst, reg_src);
    }
    break;

    case WOORT_BOX_VALUE_TYPE_INT:
    {
        const Gp str_ptr = em->load_stack_gp(src);

        const Gp result = em->c->new_gp64();
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_GCString_to_integer)),
            FuncSignature::build<woort_Int, const woort_GCString_t*>()));

        invoke_node->set_arg(0, str_ptr);
        invoke_node->set_ret(0, result);

        em->store_stack(dst, result);
    }
    break;

    case WOORT_BOX_VALUE_TYPE_REAL:
    {
        const Gp str_ptr = em->load_stack_gp(src);

        const Vec xmm = em->c->new_xmm_sd();
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_GCString_to_real)),
            FuncSignature::build<woort_Real, const woort_GCString_t*>()));

        invoke_node->set_arg(0, str_ptr);
        invoke_node->set_ret(0, xmm);

        const Gp result = em->c->new_gp64();
        WOORT_JIT_CODE(movq(result, xmm));

        em->store_stack(dst, result);
    }
    break;

    case WOORT_BOX_VALUE_TYPE_BOOL:
    {
        const Gp str_ptr = em->load_stack_gp(src);
        const Gp result = em->c->new_gp64();

        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_JIT_GCString_to_bool)),
            FuncSignature::build<woort_Int, const woort_GCString_t*>()));

        invoke_node->set_arg(0, str_ptr);
        invoke_node->set_ret(0, result);

        em->store_stack(dst, result);
    }
    break;

    default:
        abort();
        break;
    }
}

void _woort_JIT_Backend_x64_CASTSFROM(void* emitter, woort_OpcodeStack_t dst, woort_BoxValueType srctype, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    switch (srctype)
    {
    case WOORT_BOX_VALUE_TYPE_STRING:
    {
        const Gp reg_src = em->load_stack_gp(src);
        em->store_stack(dst, reg_src);
    }
    break;

    case WOORT_BOX_VALUE_TYPE_INT:
    {
        const Gp int_val = em->load_stack_gp(src);
        const Gp dst_val = em->c->new_gp64();

        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_GCString_from_integer)),
            FuncSignature::build<const woort_GCString_t*, woort_Int>()));

        invoke_node->set_arg(0, int_val);
        invoke_node->set_ret(0, dst_val);

        em->store_stack(dst, dst_val);
    }
    break;

    case WOORT_BOX_VALUE_TYPE_REAL:
    {
        const Gp reg_src = em->load_stack_gp(src);
        const Gp dst_val = em->c->new_gp64();

        const Vec xmm = em->c->new_xmm_sd();
        WOORT_JIT_CODE(movq(xmm, reg_src));

        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_GCString_from_real)),
            FuncSignature::build<const woort_GCString_t*, woort_Real>()));

        invoke_node->set_arg(0, xmm);
        invoke_node->set_ret(0, dst_val);

        em->store_stack(dst, dst_val);
    }
    break;

    case WOORT_BOX_VALUE_TYPE_BOOL:
    {
        const Gp bool_val = em->load_stack_gp(src);
        const Gp dst_val = em->c->new_gp64();

        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_JIT_GCString_from_bool)),
            FuncSignature::build<const woort_GCString_t*, woort_Int>()));

        invoke_node->set_arg(0, bool_val);
        invoke_node->set_ret(0, dst_val);

        em->store_stack(dst, dst_val);
    }
    break;

    case WOORT_BOX_VALUE_TYPE_NIL:
    case WOORT_BOX_VALUE_TYPE_STRUCT:
    case WOORT_BOX_VALUE_TYPE_GCHANDLE:
    case WOORT_BOX_VALUE_TYPE_CLOSURE:
    {
        const char* lit;
        size_t len;
        switch (srctype)
        {
        case WOORT_BOX_VALUE_TYPE_NIL:       lit = "nil";        len = 3;  break;
        case WOORT_BOX_VALUE_TYPE_STRUCT:    lit = "<struct>";   len = 8;  break;
        case WOORT_BOX_VALUE_TYPE_GCHANDLE:  lit = "<gchandle>"; len = 10; break;
        default:                             lit = "<function>"; len = 10; break;
        }

        const Gp dst_val = em->c->new_gp64();

        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_GCString_make_string)),
            FuncSignature::build<const woort_GCString_t*, const char*, size_t>()));

        invoke_node->set_arg(0, Imm(reinterpret_cast<intptr_t>(lit)));
        invoke_node->set_arg(1, Imm(static_cast<intptr_t>(len)));
        invoke_node->set_ret(0, dst_val);

        em->store_stack(dst, dst_val);
    }
    break;

    case WOORT_BOX_VALUE_TYPE_VEC:
    {
        const Gp obj_ptr = em->load_stack_gp(src);
        const Gp dst_val = em->c->new_gp64();

        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_JIT_serialize_vec)),
            FuncSignature::build<const woort_GCString_t*, woort_GCVec_t*>()));

        invoke_node->set_arg(0, obj_ptr);
        invoke_node->set_ret(0, dst_val);

        const Label L_ok = em->c->new_label();
        WOORT_JIT_CODE(test(dst_val, dst_val));
        WOORT_JIT_CODE(jnz(L_ok));

        em->emit_failed_fallback(*em->m_ip);

        WOORT_JIT_CODE(bind(L_ok));

        em->store_stack(dst, dst_val);
    }
    break;

    case WOORT_BOX_VALUE_TYPE_MAP:
    {
        const Gp obj_ptr = em->load_stack_gp(src);
        const Gp dst_val = em->c->new_gp64();

        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_JIT_serialize_map)),
            FuncSignature::build<const woort_GCString_t*, woort_GCMap_t*>()));

        invoke_node->set_arg(0, obj_ptr);
        invoke_node->set_ret(0, dst_val);

        const Label L_ok = em->c->new_label();
        WOORT_JIT_CODE(test(dst_val, dst_val));
        WOORT_JIT_CODE(jnz(L_ok));

        em->emit_failed_fallback(*em->m_ip);

        WOORT_JIT_CODE(bind(L_ok));

        em->store_stack(dst, dst_val);
    }
    break;

    default:
        abort();
        break;
    }
}

void _woort_JIT_Backend_x64_CASTDYN(void* emitter, woort_OpcodeStack_t dst, woort_BoxValueType target, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* target 是编译期常量（来自字节码），据此特化；src 类型在运行时由 tag 位分派 */
    const Gp val = em->load_stack_gp(src);

    const Label L_done = em->c->new_label();

    /* 将内联 BoxedFloat63 还原为 double，结果在 xmm 中（与 UNBOXDYN REAL 一致） */
    auto unbox_real = [&](const Gp& v) -> Vec {
        const Gp sign = em->c->new_gp64();
        const Gp sign_mask = em->c->new_gp64();
        WOORT_JIT_CODE(mov(sign_mask, Imm(static_cast<int64_t>(0x8000000000000000ULL))));
        WOORT_JIT_CODE(mov(sign, v));
        WOORT_JIT_CODE(and_(sign, sign_mask));

        const Gp exp_bit = em->c->new_gp64();
        WOORT_JIT_CODE(mov(exp_bit, v));
        WOORT_JIT_CODE(shr(exp_bit, 62));
        WOORT_JIT_CODE(and_(exp_bit, Imm(1)));
        WOORT_JIT_CODE(xor_(exp_bit, Imm(1)));
        WOORT_JIT_CODE(shl(exp_bit, 62));

        const Gp bits = em->c->new_gp64();
        const Gp low62_mask = em->c->new_gp64();
        WOORT_JIT_CODE(mov(low62_mask, Imm(static_cast<int64_t>(0x3FFFFFFFFFFFFFFFULL))));
        WOORT_JIT_CODE(mov(bits, v));
        WOORT_JIT_CODE(shr(bits, 1));
        WOORT_JIT_CODE(and_(bits, low62_mask));
        WOORT_JIT_CODE(or_(bits, exp_bit));
        WOORT_JIT_CODE(or_(bits, sign));

        const Vec xmm = em->c->new_xmm_sd();
        WOORT_JIT_CODE(movq(xmm, bits));
        return xmm;
    };

    /* 将 xmm 中的 double 按 Real 布局写入 dst */
    auto finish_real = [&](const Vec& xmm) {
        const Gp r = em->c->new_gp64();
        WOORT_JIT_CODE(movq(r, xmm));
        em->store_stack(dst, r);
    };

    /* 读出 src 的整数（内联 INT：sar 2） */
    auto unbox_int = [&](const Gp& v) -> Gp {
        const Gp r = em->c->new_gp64();
        WOORT_JIT_CODE(mov(r, v));
        WOORT_JIT_CODE(sar(r, 2));
        return r;
    };

    /* 读出 src 的布尔（内联 BOOL：shr 3，结果 0/1） */
    auto unbox_bool = [&](const Gp& v) -> Gp {
        const Gp r = em->c->new_gp64();
        WOORT_JIT_CODE(mov(r, v));
        WOORT_JIT_CODE(shr(r, 3));
        return r;
    };

    /* 取出 val 指向对象的 proxy 指针（GCUnit 首成员） */
    auto load_proxy = [&]() -> Gp {
        const Gp proxy = em->c->new_gp64();
        WOORT_JIT_CODE(mov(proxy, qword_ptr(val)));
        return proxy;
    };

    /* 比较 proxy 与全局 proxy 对象地址，相等则跳转 */
    auto proxy_is = [&](const Gp& proxy, const woort_GCUnitProxy_t& sym, const Label& L) {
        const Gp tmp = em->c->new_gp64();
        WOORT_JIT_CODE(mov(tmp, reinterpret_cast<uintptr_t>(&sym)));
        WOORT_JIT_CODE(cmp(proxy, tmp));
        WOORT_JIT_CODE(je(L));
    };

    /* 扩展盒子（BoxedExValue）：按 m_is_int 读取其中的 int/real 值 */
    auto read_ex_int = [&]() -> Gp {
        const Gp iv = em->c->new_gp64();
        WOORT_JIT_CODE(mov(iv, qword_ptr(val, static_cast<int32_t>(offsetof(woort_BoxedExValue_t, m_int)))));
        return iv;
    };
    auto read_ex_real = [&]() -> Vec {
        const Vec rv = em->c->new_xmm_sd();
        WOORT_JIT_CODE(movq(rv, qword_ptr(val, static_cast<int32_t>(offsetof(woort_BoxedExValue_t, m_real)))));
        return rv;
    };
    auto ex_is_int = [&]() -> Gp {
        const Gp r = em->c->new_gp32();
        WOORT_JIT_CODE(movzx(r, byte_ptr(val, static_cast<int32_t>(offsetof(woort_BoxedExValue_t, m_is_int)))));
        return r;
    };

    switch (target)
    {
    case WOORT_BOX_VALUE_TYPE_INT:
    {
        /* src 为整数 -> 恒等；src 为浮点 -> cvttsd2si */
        auto from_int = [&](const Gp& iv) { em->store_stack(dst, iv); };
        auto from_real = [&](const Vec& rv) {
            const Gp r = em->c->new_gp64();
            WOORT_JIT_CODE(cvttsd2si(r, rv));
            em->store_stack(dst, r);
        };

        const Label L_scalar = em->c->new_label();
        const Label L_heap = em->c->new_label();
        const Label L_real_i = em->c->new_label();
        const Label L_int_i = em->c->new_label();
        const Label L_ex = em->c->new_label();
        const Label L_ex_real = em->c->new_label();
        const Label L_str = em->c->new_label();
        const Label L_bad = em->c->new_label();

        WOORT_JIT_CODE(test(val, Imm(0b111)));
        WOORT_JIT_CODE(jnz(L_scalar));
        WOORT_JIT_CODE(jmp(L_heap));

        WOORT_JIT_CODE(bind(L_scalar));
        WOORT_JIT_CODE(test(val, Imm(0b001)));
        WOORT_JIT_CODE(jnz(L_real_i));
        WOORT_JIT_CODE(test(val, Imm(0b010)));
        WOORT_JIT_CODE(jnz(L_int_i));
        { from_int(unbox_bool(val)); WOORT_JIT_CODE(jmp(L_done)); }

        WOORT_JIT_CODE(bind(L_real_i));
        { from_real(unbox_real(val)); WOORT_JIT_CODE(jmp(L_done)); }

        WOORT_JIT_CODE(bind(L_int_i));
        { from_int(unbox_int(val)); WOORT_JIT_CODE(jmp(L_done)); }

        /* 零字是装箱的 nil，不是指针：转不成 INT，bad cast */
        WOORT_JIT_CODE(bind(L_heap));
        {
            WOORT_JIT_CODE(test(val, val));
            WOORT_JIT_CODE(jz(L_bad));
            const Gp proxy = load_proxy();
            proxy_is(proxy, WOORT_EX_BOX_PROXY, L_ex);
            proxy_is(proxy, WOORT_GCSTRING_UNIT_PROXY, L_str);
            WOORT_JIT_CODE(jmp(L_bad));
        }

        WOORT_JIT_CODE(bind(L_ex));
        {
            const Gp is_int = ex_is_int();
            WOORT_JIT_CODE(test(is_int, is_int));
            WOORT_JIT_CODE(jz(L_ex_real));
            { from_int(read_ex_int()); WOORT_JIT_CODE(jmp(L_done)); }
            WOORT_JIT_CODE(bind(L_ex_real));
            { from_real(read_ex_real()); WOORT_JIT_CODE(jmp(L_done)); }
        }

        WOORT_JIT_CODE(bind(L_str));
        {
            const Gp r = em->c->new_gp64();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_GCString_to_integer)),
                FuncSignature::build<woort_Int, const woort_GCString_t*>()));
            invoke_node->set_arg(0, val);
            invoke_node->set_ret(0, r);
            em->store_stack(dst, r);
            WOORT_JIT_CODE(jmp(L_done));
        }

        WOORT_JIT_CODE(bind(L_bad));
        em->emit_failed_fallback(*em->m_ip);
        break;
    }

    case WOORT_BOX_VALUE_TYPE_REAL:
    {
        /* src 为整数 -> cvtsi2sd；src 为浮点 -> 恒等 */
        auto from_int = [&](const Gp& iv) {
            const Vec xmm = em->c->new_xmm_sd();
            WOORT_JIT_CODE(cvtsi2sd(xmm, iv));
            finish_real(xmm);
        };
        auto from_real = [&](const Vec& rv) { finish_real(rv); };

        const Label L_scalar = em->c->new_label();
        const Label L_heap = em->c->new_label();
        const Label L_real_i = em->c->new_label();
        const Label L_int_i = em->c->new_label();
        const Label L_ex = em->c->new_label();
        const Label L_ex_int = em->c->new_label();
        const Label L_str = em->c->new_label();
        const Label L_bad = em->c->new_label();

        WOORT_JIT_CODE(test(val, Imm(0b111)));
        WOORT_JIT_CODE(jnz(L_scalar));
        WOORT_JIT_CODE(jmp(L_heap));

        WOORT_JIT_CODE(bind(L_scalar));
        WOORT_JIT_CODE(test(val, Imm(0b001)));
        WOORT_JIT_CODE(jnz(L_real_i));
        WOORT_JIT_CODE(test(val, Imm(0b010)));
        WOORT_JIT_CODE(jnz(L_int_i));
        { from_int(unbox_bool(val)); WOORT_JIT_CODE(jmp(L_done)); }

        WOORT_JIT_CODE(bind(L_real_i));
        { from_real(unbox_real(val)); WOORT_JIT_CODE(jmp(L_done)); }

        WOORT_JIT_CODE(bind(L_int_i));
        { from_int(unbox_int(val)); WOORT_JIT_CODE(jmp(L_done)); }

        /* 零字是装箱的 nil，不是指针：转不成 REAL，bad cast */
        WOORT_JIT_CODE(bind(L_heap));
        {
            WOORT_JIT_CODE(test(val, val));
            WOORT_JIT_CODE(jz(L_bad));
            const Gp proxy = load_proxy();
            proxy_is(proxy, WOORT_EX_BOX_PROXY, L_ex);
            proxy_is(proxy, WOORT_GCSTRING_UNIT_PROXY, L_str);
            WOORT_JIT_CODE(jmp(L_bad));
        }

        WOORT_JIT_CODE(bind(L_ex));
        {
            const Gp is_int = ex_is_int();
            WOORT_JIT_CODE(test(is_int, is_int));
            WOORT_JIT_CODE(jnz(L_ex_int));
            { from_real(read_ex_real()); WOORT_JIT_CODE(jmp(L_done)); }
            WOORT_JIT_CODE(bind(L_ex_int));
            { from_int(read_ex_int()); WOORT_JIT_CODE(jmp(L_done)); }
        }

        WOORT_JIT_CODE(bind(L_str));
        {
            const Vec xmm = em->c->new_xmm_sd();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_GCString_to_real)),
                FuncSignature::build<woort_Real, const woort_GCString_t*>()));
            invoke_node->set_arg(0, val);
            invoke_node->set_ret(0, xmm);
            finish_real(xmm);
            WOORT_JIT_CODE(jmp(L_done));
        }

        WOORT_JIT_CODE(bind(L_bad));
        em->emit_failed_fallback(*em->m_ip);
        break;
    }

    case WOORT_BOX_VALUE_TYPE_BOOL:
    {
        /* src != 0 / != 0.0 -> 0/1 */
        auto from_int = [&](const Gp& iv) {
            const Gp r = em->c->new_gp64();
            WOORT_JIT_CODE(xor_(r, r));
            WOORT_JIT_CODE(test(iv, iv));
            WOORT_JIT_CODE(setne(r.r8()));
            em->store_stack(dst, r);
        };
        auto from_real = [&](const Vec& rv) {
            const Vec zero = em->c->new_xmm_sd();
            WOORT_JIT_CODE(xorps(zero, zero));
            const Gp r = em->c->new_gp64();
            WOORT_JIT_CODE(xor_(r, r));
            WOORT_JIT_CODE(ucomisd(rv, zero));
            WOORT_JIT_CODE(setne(r.r8()));
            em->store_stack(dst, r);
        };

        const Label L_scalar = em->c->new_label();
        const Label L_heap = em->c->new_label();
        const Label L_real_i = em->c->new_label();
        const Label L_int_i = em->c->new_label();
        const Label L_ex = em->c->new_label();
        const Label L_ex_real = em->c->new_label();
        const Label L_str = em->c->new_label();
        const Label L_bad = em->c->new_label();

        WOORT_JIT_CODE(test(val, Imm(0b111)));
        WOORT_JIT_CODE(jnz(L_scalar));
        WOORT_JIT_CODE(jmp(L_heap));

        WOORT_JIT_CODE(bind(L_scalar));
        WOORT_JIT_CODE(test(val, Imm(0b001)));
        WOORT_JIT_CODE(jnz(L_real_i));
        WOORT_JIT_CODE(test(val, Imm(0b010)));
        WOORT_JIT_CODE(jnz(L_int_i));
        { from_int(unbox_bool(val)); WOORT_JIT_CODE(jmp(L_done)); }

        WOORT_JIT_CODE(bind(L_real_i));
        { from_real(unbox_real(val)); WOORT_JIT_CODE(jmp(L_done)); }

        WOORT_JIT_CODE(bind(L_int_i));
        { from_int(unbox_int(val)); WOORT_JIT_CODE(jmp(L_done)); }

        /* 零字是装箱的 nil，不是指针：转不成 BOOL，bad cast */
        WOORT_JIT_CODE(bind(L_heap));
        {
            WOORT_JIT_CODE(test(val, val));
            WOORT_JIT_CODE(jz(L_bad));
            const Gp proxy = load_proxy();
            proxy_is(proxy, WOORT_EX_BOX_PROXY, L_ex);
            proxy_is(proxy, WOORT_GCSTRING_UNIT_PROXY, L_str);
            WOORT_JIT_CODE(jmp(L_bad));
        }

        WOORT_JIT_CODE(bind(L_ex));
        {
            const Gp is_int = ex_is_int();
            WOORT_JIT_CODE(test(is_int, is_int));
            WOORT_JIT_CODE(jz(L_ex_real));
            { from_int(read_ex_int()); WOORT_JIT_CODE(jmp(L_done)); }
            WOORT_JIT_CODE(bind(L_ex_real));
            { from_real(read_ex_real()); WOORT_JIT_CODE(jmp(L_done)); }
        }

        WOORT_JIT_CODE(bind(L_str));
        {
            const Gp r = em->c->new_gp64();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_JIT_GCString_to_bool)),
                FuncSignature::build<woort_Int, const woort_GCString_t*>()));
            invoke_node->set_arg(0, val);
            invoke_node->set_ret(0, r);
            em->store_stack(dst, r);
            WOORT_JIT_CODE(jmp(L_done));
        }

        WOORT_JIT_CODE(bind(L_bad));
        em->emit_failed_fallback(*em->m_ip);
        break;
    }

    case WOORT_BOX_VALUE_TYPE_STRING:
    {
        auto from_int = [&](const Gp& iv) {
            const Gp r = em->c->new_gp64();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_GCString_from_integer)),
                FuncSignature::build<const woort_GCString_t*, woort_Int>()));
            invoke_node->set_arg(0, iv);
            invoke_node->set_ret(0, r);
            em->store_stack(dst, r);
        };
        auto from_real = [&](const Vec& rv) {
            const Gp r = em->c->new_gp64();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_GCString_from_real)),
                FuncSignature::build<const woort_GCString_t*, woort_Real>()));
            invoke_node->set_arg(0, rv);
            invoke_node->set_ret(0, r);
            em->store_stack(dst, r);
        };
        auto from_bool = [&](const Gp& bv) {
            const Gp r = em->c->new_gp64();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_JIT_GCString_from_bool)),
                FuncSignature::build<const woort_GCString_t*, woort_Int>()));
            invoke_node->set_arg(0, bv);
            invoke_node->set_ret(0, r);
            em->store_stack(dst, r);
        };
        auto make_literal = [&](const char* lit, size_t len) {
            const Gp r = em->c->new_gp64();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_GCString_make_string)),
                FuncSignature::build<const woort_GCString_t*, const char*, size_t>()));
            invoke_node->set_arg(0, Imm(reinterpret_cast<intptr_t>(lit)));
            invoke_node->set_arg(1, Imm(static_cast<intptr_t>(len)));
            invoke_node->set_ret(0, r);
            em->store_stack(dst, r);
        };

        const Label L_scalar = em->c->new_label();
        const Label L_heap = em->c->new_label();
        const Label L_real_i = em->c->new_label();
        const Label L_int_i = em->c->new_label();
        const Label L_nil = em->c->new_label();
        const Label L_ex = em->c->new_label();
        const Label L_ex_int = em->c->new_label();
        const Label L_str = em->c->new_label();
        const Label L_vec = em->c->new_label();
        const Label L_map = em->c->new_label();
        const Label L_struct = em->c->new_label();
        const Label L_handle = em->c->new_label();
        const Label L_closure = em->c->new_label();
        const Label L_bad = em->c->new_label();

        WOORT_JIT_CODE(test(val, Imm(0b111)));
        WOORT_JIT_CODE(jnz(L_scalar));
        WOORT_JIT_CODE(jmp(L_heap));

        WOORT_JIT_CODE(bind(L_scalar));
        WOORT_JIT_CODE(test(val, Imm(0b001)));
        WOORT_JIT_CODE(jnz(L_real_i));
        WOORT_JIT_CODE(test(val, Imm(0b010)));
        WOORT_JIT_CODE(jnz(L_int_i));
        { from_bool(unbox_bool(val)); WOORT_JIT_CODE(jmp(L_done)); }

        WOORT_JIT_CODE(bind(L_real_i));
        { from_real(unbox_real(val)); WOORT_JIT_CODE(jmp(L_done)); }

        WOORT_JIT_CODE(bind(L_int_i));
        { from_int(unbox_int(val)); WOORT_JIT_CODE(jmp(L_done)); }

        WOORT_JIT_CODE(bind(L_heap));
        {
            WOORT_JIT_CODE(test(val, val));
            WOORT_JIT_CODE(jz(L_nil));
            const Gp proxy = load_proxy();
            proxy_is(proxy, WOORT_EX_BOX_PROXY, L_ex);
            proxy_is(proxy, WOORT_GCSTRING_UNIT_PROXY, L_str);
            proxy_is(proxy, WOORT_GCVEC_UNIT_PROXY, L_vec);
            proxy_is(proxy, WOORT_GCMAP_UNIT_PROXY, L_map);
            proxy_is(proxy, WOORT_GCSTRUCT_UNIT_PROXY, L_struct);
            proxy_is(proxy, WOORT_GCHANDLE_UNIT_PROXY, L_handle);
            proxy_is(proxy, WOORT_GCCLOSURE_UNIT_PROXY, L_closure);
            WOORT_JIT_CODE(jmp(L_bad));
        }

        WOORT_JIT_CODE(bind(L_nil));
        { make_literal("nil", 3); WOORT_JIT_CODE(jmp(L_done)); }

        WOORT_JIT_CODE(bind(L_ex));
        {
            const Gp is_int = ex_is_int();
            WOORT_JIT_CODE(test(is_int, is_int));
            WOORT_JIT_CODE(jnz(L_ex_int));
            { from_real(read_ex_real()); WOORT_JIT_CODE(jmp(L_done)); }
            WOORT_JIT_CODE(bind(L_ex_int));
            { from_int(read_ex_int()); WOORT_JIT_CODE(jmp(L_done)); }
        }

        /* STRING -> STRING：恒等（val 即 GCString*） */
        WOORT_JIT_CODE(bind(L_str));
        { em->store_stack(dst, val); WOORT_JIT_CODE(jmp(L_done)); }

        WOORT_JIT_CODE(bind(L_vec));
        {
            const Gp result = em->c->new_gp64();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_JIT_serialize_vec)),
                FuncSignature::build<const woort_GCString_t*, woort_GCVec_t*>()));
            invoke_node->set_arg(0, val);
            invoke_node->set_ret(0, result);
            const Label L_ok = em->c->new_label();
            WOORT_JIT_CODE(test(result, result));
            WOORT_JIT_CODE(jnz(L_ok));
            em->emit_failed_fallback(*em->m_ip);
            WOORT_JIT_CODE(bind(L_ok));
            em->store_stack(dst, result);
            WOORT_JIT_CODE(jmp(L_done));
        }

        WOORT_JIT_CODE(bind(L_map));
        {
            const Gp result = em->c->new_gp64();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_JIT_serialize_map)),
                FuncSignature::build<const woort_GCString_t*, woort_GCMap_t*>()));
            invoke_node->set_arg(0, val);
            invoke_node->set_ret(0, result);
            const Label L_ok = em->c->new_label();
            WOORT_JIT_CODE(test(result, result));
            WOORT_JIT_CODE(jnz(L_ok));
            em->emit_failed_fallback(*em->m_ip);
            WOORT_JIT_CODE(bind(L_ok));
            em->store_stack(dst, result);
            WOORT_JIT_CODE(jmp(L_done));
        }

        WOORT_JIT_CODE(bind(L_struct));
        { make_literal("<struct>", 8); WOORT_JIT_CODE(jmp(L_done)); }

        WOORT_JIT_CODE(bind(L_handle));
        { make_literal("<gchandle>", 10); WOORT_JIT_CODE(jmp(L_done)); }

        WOORT_JIT_CODE(bind(L_closure));
        { make_literal("<function>", 10); WOORT_JIT_CODE(jmp(L_done)); }

        WOORT_JIT_CODE(bind(L_bad));
        em->emit_failed_fallback(*em->m_ip);
        break;
    }

    default:
        em->emit_failed_fallback(*em->m_ip);
        break;
    }

    WOORT_JIT_CODE(bind(L_done));
}

void _woort_JIT_Backend_x64_ASSERTDYN(void* emitter, woort_BoxValueType target, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp val = em->load_stack_gp(src);

    const Gp result = em->c->new_gp64();

    switch (target)
    {
    case WOORT_BOX_VALUE_TYPE_INT:
    {
        const Label L_inline = em->c->new_label();
        const Label L_done = em->c->new_label();
        WOORT_JIT_CODE(test(val, Imm(0b111)));
        WOORT_JIT_CODE(jnz(L_inline));

        {
            const Gp ok = em->c->new_gp32();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_JIT_check_int_ex)),
                FuncSignature::build<bool, woort_BoxedValue_t>()));

            invoke_node->set_arg(0, val);
            invoke_node->set_ret(0, ok);

            WOORT_JIT_CODE(movzx(result, ok.r8_lo()));
            WOORT_JIT_CODE(jmp(L_done));
        }

        WOORT_JIT_CODE(bind(L_inline));
        WOORT_JIT_CODE(mov(result, val));
        WOORT_JIT_CODE(xor_(result, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_INT))));
        WOORT_JIT_CODE(test(result, Imm(0b011)));
        WOORT_JIT_CODE(sete(result.r8_lo()));
        WOORT_JIT_CODE(movzx(result, result.r8_lo()));

        WOORT_JIT_CODE(bind(L_done));
        break;
    }
    case WOORT_BOX_VALUE_TYPE_REAL:
    {
        const Label L_inline = em->c->new_label();
        const Label L_done = em->c->new_label();
        WOORT_JIT_CODE(test(val, Imm(0b111)));
        WOORT_JIT_CODE(jnz(L_inline));

        {
            const Gp ok = em->c->new_gp32();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_JIT_check_real_ex)),
                FuncSignature::build<bool, woort_BoxedValue_t>()));

            invoke_node->set_arg(0, val);
            invoke_node->set_ret(0, ok);

            WOORT_JIT_CODE(movzx(result, ok.r8_lo()));
            WOORT_JIT_CODE(jmp(L_done));
        }

        WOORT_JIT_CODE(bind(L_inline));
        WOORT_JIT_CODE(test(val, Imm(0b001)));
        WOORT_JIT_CODE(setne(result.r8_lo()));
        WOORT_JIT_CODE(movzx(result, result.r8_lo()));

        WOORT_JIT_CODE(bind(L_done));
        break;
    }
    case WOORT_BOX_VALUE_TYPE_BOOL:
    {
        WOORT_JIT_CODE(mov(result, val));
        WOORT_JIT_CODE(xor_(result, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_BOOL))));
        WOORT_JIT_CODE(test(result, Imm(0b111)));
        WOORT_JIT_CODE(sete(result.r8_lo()));
        WOORT_JIT_CODE(movzx(result, result.r8_lo()));
        break;
    }
    case WOORT_BOX_VALUE_TYPE_NIL:
    {
        WOORT_JIT_CODE(test(val, val));
        WOORT_JIT_CODE(sete(result.r8_lo()));
        WOORT_JIT_CODE(movzx(result, result.r8_lo()));
        break;
    }
    default:
    {
        const Gp ok = em->c->new_gp32();
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_JIT_check_gc)),
            FuncSignature::build<bool, woort_BoxedValue_t, woort_BoxValueType>()));

        invoke_node->set_arg(0, val);
        invoke_node->set_arg(1, Imm(static_cast<int32_t>(target)));
        invoke_node->set_ret(0, ok);

        WOORT_JIT_CODE(movzx(result, ok.r8_lo()));
        break;
    }
    }

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(test(result, result));
    WOORT_JIT_CODE(jnz(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));
}

/* -------------------------------------------------------------------------- */

void _woort_JIT_Backend_x64_CALLNWO(void* emitter, woort_OpcodeGlobal_t func)
{
    (void)func;

    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    em->emit_failed_fallback(*em->m_ip);
}

void _woort_JIT_Backend_x64_CALLNFP(void* emitter, woort_OpcodeGlobal_t func)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const woort_Value* const func_addr = &em->m_cenv_static_storage[func];

    const Label L_retry = em->c->new_label();
    WOORT_JIT_CODE(bind(L_retry));

    const Gp new_sp = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(new_sp, em->m_sp));
    WOORT_JIT_CODE(sub(new_sp, Imm(static_cast<int32_t>(2 * sizeof(woort_Value)))));

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(new_sp, em->m_stack));
    WOORT_JIT_CODE(jae(L_ok));

    em->emit_extern_stack(*em->m_ip, L_retry);

    WOORT_JIT_CODE(bind(L_ok));

    {
        const int32_t way_off = 1 * (int32_t)sizeof(woort_Value) + (int32_t)offsetof(woort_RetBP_t, m_way);
        const int32_t bp_off = 1 * (int32_t)sizeof(woort_Value) + (int32_t)offsetof(woort_RetBP_t, m_bp_offset);
        const int32_t addr_off = 2 * (int32_t)sizeof(woort_Value);

        WOORT_JIT_CODE(mov(dword_ptr(new_sp, way_off),
            Imm(static_cast<int32_t>(WOORT_CALL_WAY_NEAR))));

        const Gp bp_offset = em->c->new_gp64();
        WOORT_JIT_CODE(mov(bp_offset, em->m_sb));
        WOORT_JIT_CODE(sub(bp_offset, em->m_sp));
        WOORT_JIT_CODE(shr(bp_offset, 3));
        WOORT_JIT_CODE(mov(dword_ptr(new_sp, bp_off), bp_offset.r32()));

        const Gp ret_addr = em->c->new_gp64();
        WOORT_JIT_CODE(mov(ret_addr, Imm(reinterpret_cast<intptr_t>(*em->m_ip + 1))));
        WOORT_JIT_CODE(mov(qword_ptr(new_sp, addr_off), ret_addr));
    }

    const Gp native_fn = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(native_fn, qword_ptr(reinterpret_cast<intptr_t>(func_addr))));
    em->emit_sync_rt_ip_status(native_fn);
    WOORT_JIT_CODE(mov(qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_SP), new_sp));
    WOORT_JIT_CODE(mov(qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_SB), new_sp));

    const Gp status = em->c->new_gp32();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        qword_ptr(reinterpret_cast<intptr_t>(func_addr)),
        FuncSignature::build<woort_VmCallStatus>()));

    invoke_node->set_ret(0, status);

    {
        const Label L_after_realloc = em->c->new_label();
        const Gp vm_stack_end = em->c->new_gp_ptr();
        WOORT_JIT_CODE(mov(vm_stack_end, qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_STACK_END)));
        WOORT_JIT_CODE(cmp(vm_stack_end, em->m_stack_end));
        WOORT_JIT_CODE(je(L_after_realloc));
        em->emit_jit_call_resync(L_after_realloc);
        WOORT_JIT_CODE(bind(L_after_realloc));
    }

    {
        const Label L_done = em->c->new_label();
        WOORT_JIT_CODE(cmp(status, static_cast<int32_t>(WOORT_VM_CALL_STATUS_RESYNC)));
        WOORT_JIT_CODE(jne(L_done));
        em->emit_checkpoint(_woort_JIT_next_bytecode(*em->m_ip));
        WOORT_JIT_CODE(bind(L_done));
    }
}

void _woort_JIT_Backend_x64_CALLNJIT(void* emitter, woort_OpcodeGlobal_t func)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    /* Operand `func` is now an index into m_jit_functions (not a cidx).
       func_addr is the absolute address of the slot holding the woort_JitFunction. */
    const void* const func_addr =
        _woort_JIT_CodeEnv_jit_function_slot(em->cenv, func);

    const Label L_retry = em->c->new_label();
    WOORT_JIT_CODE(bind(L_retry));

    const Gp new_sp = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(new_sp, em->m_sp));
    WOORT_JIT_CODE(sub(new_sp, Imm(static_cast<int32_t>(2 * sizeof(woort_Value)))));

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(new_sp, em->m_stack));
    WOORT_JIT_CODE(jae(L_ok));

    em->emit_extern_stack(*em->m_ip, L_retry);

    WOORT_JIT_CODE(bind(L_ok));

    /* Apply callstack. */
    {
        const int32_t way_off = 1 * (int32_t)sizeof(woort_Value) + (int32_t)offsetof(woort_RetBP_t, m_way);
        const int32_t bp_off = 1 * (int32_t)sizeof(woort_Value) + (int32_t)offsetof(woort_RetBP_t, m_bp_offset);
        const int32_t addr_off = 2 * (int32_t)sizeof(woort_Value);

        WOORT_JIT_CODE(mov(dword_ptr(new_sp, way_off),
            Imm(static_cast<int32_t>(WOORT_CALL_WAY_FAR))));

        const Gp bp_offset = em->c->new_gp64();
        WOORT_JIT_CODE(mov(bp_offset, em->m_sb));
        WOORT_JIT_CODE(sub(bp_offset, em->m_sp));
        WOORT_JIT_CODE(shr(bp_offset, 3));
        WOORT_JIT_CODE(mov(dword_ptr(new_sp, bp_off), bp_offset.r32()));

        const Gp ret_addr = em->c->new_gp64();
        WOORT_JIT_CODE(mov(ret_addr, Imm(reinterpret_cast<intptr_t>(*em->m_ip + 1))));
        WOORT_JIT_CODE(mov(qword_ptr(new_sp, addr_off), ret_addr));
    }

    const Gp status = em->c->new_gp32();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        qword_ptr(reinterpret_cast<intptr_t>(func_addr)),
        FuncSignature::build<woort_VmCallStatus, woort_VMRuntime*, const woort_Value*, const woort_Value*>()));

    invoke_node->set_arg(0, em->m_vm);
    invoke_node->set_arg(1, new_sp);
    invoke_node->set_arg(2, new_sp);
    invoke_node->set_ret(0, status);

    const Label L_normal = em->c->new_label();
    WOORT_JIT_CODE(cmp(status, static_cast<int32_t>(WOORT_VM_CALL_STATUS_NORMAL)));
    WOORT_JIT_CODE(je(L_normal));

    em->return_with_status(status);

    WOORT_JIT_CODE(bind(L_normal));

    const Label L_continue = em->c->new_label();
    {
        const Gp vm_stack_end = em->c->new_gp_ptr();
        WOORT_JIT_CODE(mov(vm_stack_end, qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_STACK_END)));
        WOORT_JIT_CODE(cmp(vm_stack_end, em->m_stack_end));
        WOORT_JIT_CODE(je(L_continue));
        em->emit_jit_call_resync(L_continue);
    }
    WOORT_JIT_CODE(bind(L_continue));
}

static void _jit_x64_emit_closure_call(
    _woort_JITAsmjitX64Emitter_t* em, const Gp& target_closure)
{
    static_assert(sizeof(woort_Value) == 8, "");

    const int32_t off_script_fn =
        WOORT_GCCLOSURE_OFFSETOF_SCRIPT_FUNCTION;
    const int32_t off_fn =
        WOORT_GCCLOSURE_OFFSETOF_JIT_FUNCTION;
    const int32_t off_size =
        WOORT_GCCLOSURE_OFFSETOF_SIZE;
    const int32_t off_datas =
        WOORT_GCCLOSURE_OFFSETOF_DATAS;

    const int32_t way_off =
        1 * static_cast<int32_t>(sizeof(woort_Value)) +
        static_cast<int32_t>(offsetof(woort_RetBP_t, m_way));
    const int32_t bp_off =
        1 * static_cast<int32_t>(sizeof(woort_Value)) +
        static_cast<int32_t>(offsetof(woort_RetBP_t, m_bp_offset));
    const int32_t addr_off =
        2 * static_cast<int32_t>(sizeof(woort_Value));

    const Gp fn_ptr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(fn_ptr, qword_ptr(target_closure, off_fn)));

    const Gp script_fn = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(script_fn, qword_ptr(target_closure, off_script_fn)));

    {
        const Label L_inline = em->c->new_label();

        WOORT_JIT_CODE(test(script_fn, script_fn));
        WOORT_JIT_CODE(jz(L_inline));

        WOORT_JIT_CODE(test(fn_ptr, fn_ptr));
        WOORT_JIT_CODE(jnz(L_inline));

        em->emit_failed_fallback(*em->m_ip);

        WOORT_JIT_CODE(bind(L_inline));
    }

    const Gp size_bytes = em->c->new_gp64();
    {
        const Gp size_count = em->c->new_gp64();
        WOORT_JIT_CODE(mov(size_count, qword_ptr(target_closure, off_size)));
        WOORT_JIT_CODE(mov(size_bytes, size_count));
        WOORT_JIT_CODE(shl(size_bytes, 3));
    }

    const Label L_retry = em->c->new_label();
    WOORT_JIT_CODE(bind(L_retry));

    const Gp new_sb = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(new_sb, em->m_sp));
    WOORT_JIT_CODE(sub(new_sb, Imm(static_cast<int32_t>(2 * sizeof(woort_Value)))));

    const Gp new_sp = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(new_sp, new_sb));
    WOORT_JIT_CODE(sub(new_sp, size_bytes));

    {
        const Label L_ok = em->c->new_label();
        WOORT_JIT_CODE(cmp(new_sp, em->m_stack));
        WOORT_JIT_CODE(jae(L_ok));

        em->emit_extern_stack(*em->m_ip, L_retry);

        WOORT_JIT_CODE(bind(L_ok));
    }

    {
        const Label L_no_datas = em->c->new_label();
        WOORT_JIT_CODE(test(size_bytes, size_bytes));
        WOORT_JIT_CODE(jz(L_no_datas));

        const Gp dst = em->c->new_gp_ptr();
        WOORT_JIT_CODE(lea(dst, ptr(new_sp, static_cast<int32_t>(sizeof(woort_Value)))));

        const Gp src = em->c->new_gp_ptr();
        WOORT_JIT_CODE(lea(src, ptr(target_closure, off_datas)));

        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(WOORT_JIT_MEMCPY)),
            FuncSignature::build<void, void*, const void*, size_t>()));

        invoke_node->set_arg(0, dst);
        invoke_node->set_arg(1, src);
        invoke_node->set_arg(2, size_bytes);

        WOORT_JIT_CODE(bind(L_no_datas));
    }

    {
        const Gp bp_offset = em->c->new_gp64();
        WOORT_JIT_CODE(mov(bp_offset, em->m_sb));
        WOORT_JIT_CODE(sub(bp_offset, em->m_sp));
        WOORT_JIT_CODE(shr(bp_offset, 3));
        WOORT_JIT_CODE(mov(dword_ptr(new_sb, bp_off), bp_offset.r32()));

        const Gp ret_addr = em->c->new_gp64();
        WOORT_JIT_CODE(mov(ret_addr, Imm(reinterpret_cast<intptr_t>(*em->m_ip + 1))));
        WOORT_JIT_CODE(mov(qword_ptr(new_sb, addr_off), ret_addr));
    }

    {
        const Label L_native = em->c->new_label();
        const Label L_call_done = em->c->new_label();

        WOORT_JIT_CODE(test(script_fn, script_fn));
        WOORT_JIT_CODE(jz(L_native));

        WOORT_JIT_CODE(mov(dword_ptr(new_sb, way_off),
            Imm(static_cast<int32_t>(WOORT_CALL_WAY_FAR))));

        {
            const Gp status = em->c->new_gp32();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                fn_ptr,
                FuncSignature::build<woort_VmCallStatus, woort_VMRuntime*, const woort_Value*, const woort_Value*>()));

            invoke_node->set_arg(0, em->m_vm);
            invoke_node->set_arg(1, new_sb);
            invoke_node->set_arg(2, new_sp);
            invoke_node->set_ret(0, status);

            const Label L_normal = em->c->new_label();
            WOORT_JIT_CODE(cmp(status, static_cast<int32_t>(WOORT_VM_CALL_STATUS_RESYNC)));
            WOORT_JIT_CODE(jne(L_normal));
            em->return_with_status(status);
            WOORT_JIT_CODE(bind(L_normal));
        }

        {
            const Label L_continue = em->c->new_label();
            const Gp vm_stack_end = em->c->new_gp_ptr();
            WOORT_JIT_CODE(mov(vm_stack_end, qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_STACK_END)));
            WOORT_JIT_CODE(cmp(vm_stack_end, em->m_stack_end));
            WOORT_JIT_CODE(je(L_continue));
            em->emit_jit_call_resync(L_continue);
            WOORT_JIT_CODE(bind(L_continue));
        }
        WOORT_JIT_CODE(jmp(L_call_done));

        WOORT_JIT_CODE(bind(L_native));

        WOORT_JIT_CODE(mov(dword_ptr(new_sb, way_off),
            Imm(static_cast<int32_t>(WOORT_CALL_WAY_NEAR))));

        em->emit_sync_rt_ip_status(fn_ptr);

        WOORT_JIT_CODE(mov(qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_SP), new_sp));
        WOORT_JIT_CODE(mov(qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_SB), new_sp));

        {
            const Gp status = em->c->new_gp32();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                fn_ptr,
                FuncSignature::build<woort_VmCallStatus>()));

            invoke_node->set_ret(0, status);

            const Label L_after_realloc = em->c->new_label();
            const Gp vm_stack_end = em->c->new_gp_ptr();
            WOORT_JIT_CODE(mov(vm_stack_end, qword_ptr(em->m_vm, WOORT_VM_OFFSETOF_STACK_END)));
            WOORT_JIT_CODE(cmp(vm_stack_end, em->m_stack_end));
            WOORT_JIT_CODE(je(L_after_realloc));
            em->emit_jit_call_resync(L_after_realloc);
            WOORT_JIT_CODE(bind(L_after_realloc));

            const Label L_done = em->c->new_label();
            WOORT_JIT_CODE(cmp(status, static_cast<int32_t>(WOORT_VM_CALL_STATUS_RESYNC)));
            WOORT_JIT_CODE(jne(L_done));
            em->emit_checkpoint(_woort_JIT_next_bytecode(*em->m_ip));
            WOORT_JIT_CODE(bind(L_done));
        }

        WOORT_JIT_CODE(bind(L_call_done));
    }
}

void _woort_JIT_Backend_x64_CALLS(void* emitter, woort_OpcodeStack_t func)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp target_closure = em->load_stack_gp(func);

    _jit_x64_emit_closure_call(em, target_closure);
}

void _woort_JIT_Backend_x64_CALLC(void* emitter, woort_OpcodeGlobal_t func)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const woort_Value* const func_addr = &em->m_cenv_static_storage[func];

    const Gp target_closure = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(target_closure, qword_ptr(reinterpret_cast<intptr_t>(func_addr))));

    _jit_x64_emit_closure_call(em, target_closure);
}

void _woort_JIT_Backend_x64_RET(void* emitter)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    em->emit_ret();
}

void _woort_JIT_Backend_x64_RETVS(void* emitter, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp ret_val = em->load_stack_gp(src);

    const Mem return_place =
        qword_ptr(em->m_sb, 2 * static_cast<int32_t>(sizeof(woort_Value)));

    WOORT_JIT_CODE(mov(return_place, ret_val));

    em->emit_ret();
}

void _woort_JIT_Backend_x64_RETVC(void* emitter, woort_OpcodeGlobal_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const woort_Value* const src_addr = &em->m_cenv_static_storage[src];
    const bool is_constant = (src < em->m_cenv_constant_count);

    const Mem return_place =
        qword_ptr(em->m_sb, 2 * static_cast<int32_t>(sizeof(woort_Value)));

    if (is_constant &&
        src_addr->m_integer >= INT32_MIN &&
        src_addr->m_integer <= INT32_MAX)
    {
        WOORT_JIT_CODE(mov(
            return_place,
            Imm(static_cast<int32_t>(src_addr->m_integer))));
    }
    else
    {
        const Gp ret_val = em->c->new_gp64();
        if (is_constant)
            WOORT_JIT_CODE(mov(ret_val, Imm(src_addr->m_integer)));
        else
            WOORT_JIT_CODE(mov(ret_val, qword_ptr(reinterpret_cast<uintptr_t>(src_addr))));
        WOORT_JIT_CODE(mov(return_place, ret_val));
    }

    em->emit_ret();
}

void _woort_JIT_Backend_x64_POPRS(void* emitter, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp count = em->load_stack_gp(src);

    WOORT_JIT_CODE(lea(em->m_sp, ptr(em->m_sp, count, 3)));
}

void _woort_JIT_Backend_x64_RESULT(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t n)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    em->store_stack(dst, qword_ptr(em->m_sp));
    if (n != 0)
    {
        WOORT_JIT_CODE(add(
            em->m_sp,
            Imm(static_cast<int32_t>(static_cast<size_t>(n) * sizeof(woort_Value)))));
    }
}

/* -------------------------------------------------------------------------- */

void _woort_JIT_Backend_x64_JFWD(void* emitter, woort_OpcodeCodeAbs_t target)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Label lbl = em->get_label(em->m_cenv_codes + target);

    WOORT_JIT_CODE(jmp(lbl));
}

void _woort_JIT_Backend_x64_JBCK(void* emitter, woort_OpcodeCodeAbs_t target)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Label lbl = em->get_label(em->m_cenv_codes + target);

    em->emit_checkpoint(em->m_cenv_codes + target);

    WOORT_JIT_CODE(jmp(lbl));
}

void _woort_JIT_Backend_x64_JFWDNZ(void* emitter, woort_OpcodeStack_t cond, woort_OpcodeCodeDiff_t off)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Label lbl = em->get_label(*em->m_ip + off);

    WOORT_JIT_CODE(cmp(em->sb_slot(cond), Imm(0)));
    WOORT_JIT_CODE(jnz(lbl));
}

void _woort_JIT_Backend_x64_JFWDZ(void* emitter, woort_OpcodeStack_t cond, woort_OpcodeCodeDiff_t off)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Label lbl = em->get_label(*em->m_ip + off);

    WOORT_JIT_CODE(cmp(em->sb_slot(cond), Imm(0)));
    WOORT_JIT_CODE(jz(lbl));
}

void _woort_JIT_Backend_x64_JFWDEQ(void* emitter, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);

    const Label lbl = em->get_label(*em->m_ip + off);

    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(je(lbl));
}

void _woort_JIT_Backend_x64_JFWDNEQ(void* emitter, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);

    const Label lbl = em->get_label(*em->m_ip + off);

    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(jne(lbl));
}

void _woort_JIT_Backend_x64_JBCKNZ(void* emitter, woort_OpcodeStack_t cond, woort_OpcodeCodeDiff_t off)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Label lbl = em->get_label(*em->m_ip - off);
    const Label L_skip = em->c->new_label();

    WOORT_JIT_CODE(cmp(em->sb_slot(cond), Imm(0)));
    WOORT_JIT_CODE(jz(L_skip));

    em->emit_checkpoint(*em->m_ip - off);

    WOORT_JIT_CODE(jmp(lbl));

    WOORT_JIT_CODE(bind(L_skip));
}

void _woort_JIT_Backend_x64_JBCKZ(void* emitter, woort_OpcodeStack_t cond, woort_OpcodeCodeDiff_t off)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Label lbl = em->get_label(*em->m_ip - off);
    const Label L_skip = em->c->new_label();

    WOORT_JIT_CODE(cmp(em->sb_slot(cond), Imm(0)));
    WOORT_JIT_CODE(jnz(L_skip));

    em->emit_checkpoint(*em->m_ip - off);

    WOORT_JIT_CODE(jmp(lbl));

    WOORT_JIT_CODE(bind(L_skip));
}

void _woort_JIT_Backend_x64_JBCKEQ(void* emitter, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);

    const Label lbl = em->get_label(*em->m_ip - off);
    const Label L_skip = em->c->new_label();

    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(jne(L_skip));

    em->emit_checkpoint(*em->m_ip - off);

    WOORT_JIT_CODE(jmp(lbl));

    WOORT_JIT_CODE(bind(L_skip));
}

void _woort_JIT_Backend_x64_JBCKNEQ(void* emitter, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);

    const Label lbl = em->get_label(*em->m_ip - off);
    const Label L_skip = em->c->new_label();

    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(je(L_skip));

    em->emit_checkpoint(*em->m_ip - off);

    WOORT_JIT_CODE(jmp(lbl));

    WOORT_JIT_CODE(bind(L_skip));
}

void _woort_JIT_Backend_x64_JFWDLT(void* emitter, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);

    const Label lbl = em->get_label(*em->m_ip + off);

    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(jl(lbl));
}

void _woort_JIT_Backend_x64_JFWDGT(void* emitter, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);

    const Label lbl = em->get_label(*em->m_ip + off);

    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(jg(lbl));
}

void _woort_JIT_Backend_x64_JFWDEL(void* emitter, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);

    const Label target = em->get_label(*em->m_ip + off);

    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(jle(target));
}

void _woort_JIT_Backend_x64_JFWDEG(void* emitter, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);

    const Label lbl = em->get_label(*em->m_ip + off);

    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(jge(lbl));
}

void _woort_JIT_Backend_x64_JBCKLT(void* emitter, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);

    const Label lbl = em->get_label(*em->m_ip - off);
    const Label L_skip = em->c->new_label();

    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(jge(L_skip));

    em->emit_checkpoint(*em->m_ip - off);

    WOORT_JIT_CODE(jmp(lbl));

    WOORT_JIT_CODE(bind(L_skip));
}

void _woort_JIT_Backend_x64_JBCKGT(void* emitter, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);

    const Label lbl = em->get_label(*em->m_ip - off);
    const Label L_skip = em->c->new_label();

    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(jle(L_skip));

    em->emit_checkpoint(*em->m_ip - off);

    WOORT_JIT_CODE(jmp(lbl));

    WOORT_JIT_CODE(bind(L_skip));
}

void _woort_JIT_Backend_x64_JBCKEL(void* emitter, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);

    const Label lbl = em->get_label(*em->m_ip - off);
    const Label L_skip = em->c->new_label();

    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(jg(L_skip));

    em->emit_checkpoint(*em->m_ip - off);

    WOORT_JIT_CODE(jmp(lbl));

    WOORT_JIT_CODE(bind(L_skip));
}

void _woort_JIT_Backend_x64_JBCKEG(void* emitter, woort_OpcodeStack_t a, woort_OpcodeStack_t b, woort_OpcodeCodeDiff_t off)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);

    const Label lbl = em->get_label(*em->m_ip - off);
    const Label L_skip = em->c->new_label();

    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(jl(L_skip));

    em->emit_checkpoint(*em->m_ip - off);

    WOORT_JIT_CODE(jmp(lbl));

    WOORT_JIT_CODE(bind(L_skip));
}

/* -------------------------------------------------------------------------- */

void _woort_JIT_Backend_x64_MKVEC(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t n)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp result = em->c->new_gp64();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_make_vec)),
        FuncSignature::build<woort_GCVec_t*, woort_Value*, size_t>()));

    invoke_node->set_arg(0, em->m_sp);
    invoke_node->set_arg(1, Imm(static_cast<size_t>(n)));
    invoke_node->set_ret(0, result);

    em->store_stack(dst, result);

    if (n != 0)
    {
        WOORT_JIT_CODE(add(
            em->m_sp,
            Imm(static_cast<int32_t>(static_cast<size_t>(n) * sizeof(woort_Value)))));
    }
}

void _woort_JIT_Backend_x64_MKMAP(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t n)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp result = em->c->new_gp64();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_make_map)),
        FuncSignature::build<woort_GCMap_t*, woort_Value*, size_t>()));

    invoke_node->set_arg(0, em->m_sp);
    invoke_node->set_arg(1, Imm(static_cast<size_t>(n)));
    invoke_node->set_ret(0, result);

    em->store_stack(dst, result);

    if (n != 0)
    {
        WOORT_JIT_CODE(add(
            em->m_sp,
            Imm(static_cast<int32_t>(static_cast<size_t>(n) * 2 * sizeof(woort_Value)))));
    }
}

void _woort_JIT_Backend_x64_MKSTRUCT(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t n)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp result = em->c->new_gp64();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_make_struct)),
        FuncSignature::build<void*, woort_Value*, size_t>()));

    invoke_node->set_arg(0, em->m_sp);
    invoke_node->set_arg(1, Imm(static_cast<size_t>(n)));
    invoke_node->set_ret(0, result);

    em->store_stack(dst, result);

    if (n != 0)
    {
        WOORT_JIT_CODE(add(
            em->m_sp,
            Imm(static_cast<int32_t>(static_cast<size_t>(n) * sizeof(woort_Value)))));
    }
}

void _woort_JIT_Backend_x64_MKUNION(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp src_val = em->load_stack_gp(src);

    const Gp result = em->c->new_gp64();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_make_union)),
        FuncSignature::build<void*, woort_Int, uint64_t>()));

    invoke_node->set_arg(0, Imm(static_cast<woort_Int>(idx)));
    invoke_node->set_arg(1, src_val);
    invoke_node->set_ret(0, result);

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_MKCLOSURE(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t n, woort_OpcodeGlobal_t tmpl)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const woort_GCClosure_t* const tmpl_closure =
        em->m_cenv_static_storage[tmpl].m_closure;

    const Gp result = em->c->new_gp64();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_make_closure)),
        FuncSignature::build<void*, const void*, woort_Value*, size_t>()));

    invoke_node->set_arg(0, Imm(reinterpret_cast<intptr_t>(tmpl_closure)));
    invoke_node->set_arg(1, em->m_sp);
    invoke_node->set_arg(2, Imm(static_cast<size_t>(n)));
    invoke_node->set_ret(0, result);

    em->store_stack(dst, result);

    if (n != 0)
    {
        WOORT_JIT_CODE(add(
            em->m_sp,
            Imm(static_cast<int32_t>(static_cast<size_t>(n) * sizeof(woort_Value)))));
    }
}

/* -------------------------------------------------------------------------- */
/* CONSNP：不弹栈的构造。与 MKVEC/MKMAP/MKSTRUCT/MKCLOSURE 的发射相同，
   只是构造完成后不推进 sp，栈顶的元素保持原位。 */

void _woort_JIT_Backend_x64_MKVECNP(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t n)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp result = em->c->new_gp64();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_make_vec)),
        FuncSignature::build<woort_GCVec_t*, woort_Value*, size_t>()));

    invoke_node->set_arg(0, em->m_sp);
    invoke_node->set_arg(1, Imm(static_cast<size_t>(n)));
    invoke_node->set_ret(0, result);

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_MKMAPNP(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t n)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp result = em->c->new_gp64();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_make_map)),
        FuncSignature::build<woort_GCMap_t*, woort_Value*, size_t>()));

    invoke_node->set_arg(0, em->m_sp);
    invoke_node->set_arg(1, Imm(static_cast<size_t>(n)));
    invoke_node->set_ret(0, result);

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_MKSTRUCTNP(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t n)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp result = em->c->new_gp64();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_make_struct)),
        FuncSignature::build<void*, woort_Value*, size_t>()));

    invoke_node->set_arg(0, em->m_sp);
    invoke_node->set_arg(1, Imm(static_cast<size_t>(n)));
    invoke_node->set_ret(0, result);

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_MKCLOSURENP(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t n, woort_OpcodeGlobal_t tmpl)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const woort_GCClosure_t* const tmpl_closure =
        em->m_cenv_static_storage[tmpl].m_closure;

    const Gp result = em->c->new_gp64();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_make_closure)),
        FuncSignature::build<void*, const void*, woort_Value*, size_t>()));

    invoke_node->set_arg(0, Imm(reinterpret_cast<intptr_t>(tmpl_closure)));
    invoke_node->set_arg(1, em->m_sp);
    invoke_node->set_arg(2, Imm(static_cast<size_t>(n)));
    invoke_node->set_ret(0, result);

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_BOXDYN(void* emitter, woort_OpcodeStack_t dst, woort_BoxValueType type, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp val = em->load_stack_gp(src);

    switch (type)
    {
    case WOORT_BOX_VALUE_TYPE_GCUNIT:
    {
        em->store_stack(dst, val);
        break;
    }
    case WOORT_BOX_VALUE_TYPE_BOOL:
    {
        WOORT_JIT_CODE(shl(val, 3));
        WOORT_JIT_CODE(or_(val, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_BOOL))));
        em->store_stack(dst, val);
        break;
    }
    case WOORT_BOX_VALUE_TYPE_INT:
    {
        const Gp boxed = em->c->new_gp64();
        WOORT_JIT_CODE(mov(boxed, val));
        WOORT_JIT_CODE(shl(boxed, 2));
        WOORT_JIT_CODE(or_(boxed, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_INT))));

        const Gp check = em->c->new_gp64();
        WOORT_JIT_CODE(mov(check, boxed));
        WOORT_JIT_CODE(sar(check, 2));

        const Label L_ok = em->c->new_label();
        WOORT_JIT_CODE(cmp(check, val));
        WOORT_JIT_CODE(je(L_ok));

        {
            const Gp result = em->c->new_gp_ptr();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_JIT_box_int_ex)),
                FuncSignature::build<woort_BoxedValue_t, woort_Int>()));

            invoke_node->set_arg(0, val);
            invoke_node->set_ret(0, result);

            WOORT_JIT_CODE(mov(boxed, result));
        }

        WOORT_JIT_CODE(bind(L_ok));
        em->store_stack(dst, boxed);
        break;
    }
    case WOORT_BOX_VALUE_TYPE_REAL:
    {
        const Vec xmm_val = em->c->new_xmm_sd();
        WOORT_JIT_CODE(movq(xmm_val, val));

        const Gp bits = em->c->new_gp64();
        WOORT_JIT_CODE(movq(bits, xmm_val));

        const Gp exp_b = em->c->new_gp64();
        WOORT_JIT_CODE(mov(exp_b, bits));
        WOORT_JIT_CODE(shr(exp_b, 61));

        const Gp exp_t = em->c->new_gp64();
        WOORT_JIT_CODE(mov(exp_t, exp_b));
        WOORT_JIT_CODE(shr(exp_t, 1));
        WOORT_JIT_CODE(xor_(exp_b, exp_t));

        const Label L_ex = em->c->new_label();
        WOORT_JIT_CODE(test(exp_b, Imm(1)));
        WOORT_JIT_CODE(jz(L_ex));

        const Gp boxed = em->c->new_gp64();
        {
            const Gp sign = em->c->new_gp64();
            const Gp sign_mask = em->c->new_gp64();
            WOORT_JIT_CODE(mov(sign_mask, Imm(static_cast<int64_t>(0x8000000000000000ULL))));
            WOORT_JIT_CODE(mov(sign, bits));
            WOORT_JIT_CODE(and_(sign, sign_mask));

            const Gp low62 = em->c->new_gp64();
            const Gp low62_mask = em->c->new_gp64();
            WOORT_JIT_CODE(mov(low62_mask, Imm(static_cast<int64_t>(0x3FFFFFFFFFFFFFFFULL))));
            WOORT_JIT_CODE(mov(low62, bits));
            WOORT_JIT_CODE(and_(low62, low62_mask));
            WOORT_JIT_CODE(shl(low62, 1));

            WOORT_JIT_CODE(mov(boxed, sign));
            WOORT_JIT_CODE(or_(boxed, low62));
            WOORT_JIT_CODE(or_(boxed, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_REAL))));
        }

        const Label L_done = em->c->new_label();
        WOORT_JIT_CODE(jmp(L_done));

        WOORT_JIT_CODE(bind(L_ex));
        {
            const Gp result = em->c->new_gp_ptr();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_JIT_box_real_ex)),
                FuncSignature::build<woort_BoxedValue_t, woort_Real>()));

            invoke_node->set_arg(0, xmm_val);
            invoke_node->set_ret(0, result);

            WOORT_JIT_CODE(mov(boxed, result));
        }

        WOORT_JIT_CODE(bind(L_done));
        em->store_stack(dst, boxed);
        break;
    }
    default:
    {
        assert(false);
        break;
    }
    }
}

void _woort_JIT_Backend_x64_UNBOXDYN(void* emitter, woort_OpcodeStack_t dst, woort_BoxValueType type, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp val = em->load_stack_gp(src);

    switch (type)
    {
    case WOORT_BOX_VALUE_TYPE_INT:
    {
        const Label L_ex = em->c->new_label();
        const Label L_done = em->c->new_label();
        const Label L_bad = em->c->new_label();
        WOORT_JIT_CODE(test(val, Imm(0b111)));
        WOORT_JIT_CODE(jz(L_ex));

        /* 内联标量必须是 INT（bit0=0, bit1=1），否则按 bad_type 回退，
         * 与 VM 的 _woort_DynBox_unbox 及下方 BOOL/NIL 分支保持一致。 */
        WOORT_JIT_CODE(test(val, Imm(0b001)));
        WOORT_JIT_CODE(jnz(L_bad));
        WOORT_JIT_CODE(test(val, Imm(0b010)));
        WOORT_JIT_CODE(jz(L_bad));

        WOORT_JIT_CODE(sar(val, 2));
        em->store_stack(dst, val);
        WOORT_JIT_CODE(jmp(L_done));

        WOORT_JIT_CODE(bind(L_bad));
        em->emit_failed_fallback(*em->m_ip);

        WOORT_JIT_CODE(bind(L_ex));
        {
            const Gp out_addr = em->c->new_gp_ptr();
            WOORT_JIT_CODE(lea(out_addr, ptr(em->m_sb, static_cast<int32_t>(dst) * static_cast<int32_t>(sizeof(woort_Value)))));

            const Gp ok = em->c->new_gp32();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_JIT_unbox_int_ex)),
                FuncSignature::build<bool, woort_BoxedValue_t, woort_Int*>()));

            invoke_node->set_arg(0, val);
            invoke_node->set_arg(1, out_addr);
            invoke_node->set_ret(0, ok);

            const Label L_ok = em->c->new_label();
            WOORT_JIT_CODE(test(ok.r8_lo(), ok.r8_lo()));
            WOORT_JIT_CODE(jnz(L_ok));

            em->emit_failed_fallback(*em->m_ip);

            WOORT_JIT_CODE(bind(L_ok));
        }

        WOORT_JIT_CODE(bind(L_done));
        break;
    }
    case WOORT_BOX_VALUE_TYPE_REAL:
    {
        const Gp unboxed = em->c->new_gp64();
        const Label L_ex = em->c->new_label();
        const Label L_done = em->c->new_label();
        const Label L_bad = em->c->new_label();
        WOORT_JIT_CODE(test(val, Imm(0b111)));
        WOORT_JIT_CODE(jz(L_ex));

        /* 内联标量必须是 REAL（bit0=1），否则按 bad_type 回退，
         * 与 VM 的 _woort_DynBox_unbox 及 CHECKDYN REAL 分支保持一致。 */
        WOORT_JIT_CODE(test(val, Imm(0b001)));
        WOORT_JIT_CODE(jz(L_bad));

        const Gp sign = em->c->new_gp64();
        const Gp sign_mask = em->c->new_gp64();
        WOORT_JIT_CODE(mov(sign_mask, Imm(static_cast<int64_t>(0x8000000000000000ULL))));
        WOORT_JIT_CODE(mov(sign, val));
        WOORT_JIT_CODE(and_(sign, sign_mask));

        const Gp exp_bit = em->c->new_gp64();
        WOORT_JIT_CODE(mov(exp_bit, val));
        WOORT_JIT_CODE(shr(exp_bit, 62));
        WOORT_JIT_CODE(and_(exp_bit, Imm(1)));
        WOORT_JIT_CODE(xor_(exp_bit, Imm(1)));
        WOORT_JIT_CODE(shl(exp_bit, 62));

        const Gp low62_mask = em->c->new_gp64();
        WOORT_JIT_CODE(mov(low62_mask, Imm(static_cast<int64_t>(0x3FFFFFFFFFFFFFFFULL))));
        WOORT_JIT_CODE(mov(unboxed, val));
        WOORT_JIT_CODE(shr(unboxed, 1));
        WOORT_JIT_CODE(and_(unboxed, low62_mask));
        WOORT_JIT_CODE(or_(unboxed, exp_bit));
        WOORT_JIT_CODE(or_(unboxed, sign));

        em->store_stack(dst, unboxed);
        WOORT_JIT_CODE(jmp(L_done));

        WOORT_JIT_CODE(bind(L_bad));
        em->emit_failed_fallback(*em->m_ip);

        WOORT_JIT_CODE(bind(L_ex));
        {
            const Gp out_addr = em->c->new_gp_ptr();
            WOORT_JIT_CODE(lea(out_addr, ptr(em->m_sb, static_cast<int32_t>(dst) * static_cast<int32_t>(sizeof(woort_Value)))));

            const Gp ok = em->c->new_gp32();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_JIT_unbox_real_ex)),
                FuncSignature::build<bool, woort_BoxedValue_t, woort_Real*>()));

            invoke_node->set_arg(0, val);
            invoke_node->set_arg(1, out_addr);
            invoke_node->set_ret(0, ok);

            const Label L_ok = em->c->new_label();
            WOORT_JIT_CODE(test(ok.r8_lo(), ok.r8_lo()));
            WOORT_JIT_CODE(jnz(L_ok));

            em->emit_failed_fallback(*em->m_ip);

            WOORT_JIT_CODE(bind(L_ok));
        }

        WOORT_JIT_CODE(bind(L_done));
        break;
    }
    case WOORT_BOX_VALUE_TYPE_BOOL:
    {
        const Gp tag = em->c->new_gp64();
        WOORT_JIT_CODE(mov(tag, val));
        WOORT_JIT_CODE(xor_(tag, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_BOOL))));
        WOORT_JIT_CODE(test(tag, Imm(0b111)));

        const Label L_ok = em->c->new_label();
        WOORT_JIT_CODE(jz(L_ok));

        em->emit_failed_fallback(*em->m_ip);

        WOORT_JIT_CODE(bind(L_ok));
        {
            const Gp unboxed = em->c->new_gp64();
            WOORT_JIT_CODE(mov(unboxed, val));
            WOORT_JIT_CODE(shr(unboxed, 3));
            em->store_stack(dst, unboxed);
        }
        break;
    }
    case WOORT_BOX_VALUE_TYPE_NIL:
    {
        const Label L_ok = em->c->new_label();
        WOORT_JIT_CODE(test(val, val));
        WOORT_JIT_CODE(jz(L_ok));

        em->emit_failed_fallback(*em->m_ip);

        WOORT_JIT_CODE(bind(L_ok));
        em->store_stack(dst, Imm(0));
        break;
    }
    default:
    {
        const Gp out_addr = em->c->new_gp_ptr();
        WOORT_JIT_CODE(lea(out_addr, ptr(em->m_sb, static_cast<int32_t>(dst) * static_cast<int32_t>(sizeof(woort_Value)))));

        const Gp ok = em->c->new_gp32();
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_JIT_unbox_gc)),
            FuncSignature::build<bool, woort_BoxedValue_t, woort_BoxValueType, woort_Value*>()));

        invoke_node->set_arg(0, val);
        invoke_node->set_arg(1, Imm(static_cast<int32_t>(type)));
        invoke_node->set_arg(2, out_addr);
        invoke_node->set_ret(0, ok);

        const Label L_ok = em->c->new_label();
        WOORT_JIT_CODE(test(ok.r8_lo(), ok.r8_lo()));
        WOORT_JIT_CODE(jnz(L_ok));

        em->emit_failed_fallback(*em->m_ip);

        WOORT_JIT_CODE(bind(L_ok));
        break;
    }
    }
}

void _woort_JIT_Backend_x64_CHECKDYN(void* emitter, woort_OpcodeStack_t dst, woort_BoxValueType type, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp val = em->load_stack_gp(src);

    const Gp result = em->c->new_gp64();

    switch (type)
    {
    case WOORT_BOX_VALUE_TYPE_INT:
    {
        const Label L_inline = em->c->new_label();
        const Label L_done = em->c->new_label();
        WOORT_JIT_CODE(test(val, Imm(0b111)));
        WOORT_JIT_CODE(jnz(L_inline));

        {
            const Gp ok = em->c->new_gp32();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_JIT_check_int_ex)),
                FuncSignature::build<bool, woort_BoxedValue_t>()));

            invoke_node->set_arg(0, val);
            invoke_node->set_ret(0, ok);

            WOORT_JIT_CODE(movzx(result, ok.r8_lo()));
            WOORT_JIT_CODE(jmp(L_done));
        }

        WOORT_JIT_CODE(bind(L_inline));
        WOORT_JIT_CODE(mov(result, val));
        WOORT_JIT_CODE(xor_(result, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_INT))));
        WOORT_JIT_CODE(test(result, Imm(0b011)));
        WOORT_JIT_CODE(sete(result.r8_lo()));
        WOORT_JIT_CODE(movzx(result, result.r8_lo()));

        WOORT_JIT_CODE(bind(L_done));
        break;
    }
    case WOORT_BOX_VALUE_TYPE_REAL:
    {
        const Label L_inline = em->c->new_label();
        const Label L_done = em->c->new_label();
        WOORT_JIT_CODE(test(val, Imm(0b111)));
        WOORT_JIT_CODE(jnz(L_inline));

        {
            const Gp ok = em->c->new_gp32();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_JIT_check_real_ex)),
                FuncSignature::build<bool, woort_BoxedValue_t>()));

            invoke_node->set_arg(0, val);
            invoke_node->set_ret(0, ok);

            WOORT_JIT_CODE(movzx(result, ok.r8_lo()));
            WOORT_JIT_CODE(jmp(L_done));
        }

        WOORT_JIT_CODE(bind(L_inline));
        WOORT_JIT_CODE(test(val, Imm(0b001)));
        WOORT_JIT_CODE(setne(result.r8_lo()));
        WOORT_JIT_CODE(movzx(result, result.r8_lo()));

        WOORT_JIT_CODE(bind(L_done));
        break;
    }
    case WOORT_BOX_VALUE_TYPE_BOOL:
    {
        WOORT_JIT_CODE(mov(result, val));
        WOORT_JIT_CODE(xor_(result, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_BOOL))));
        WOORT_JIT_CODE(test(result, Imm(0b111)));
        WOORT_JIT_CODE(sete(result.r8_lo()));
        WOORT_JIT_CODE(movzx(result, result.r8_lo()));
        break;
    }
    case WOORT_BOX_VALUE_TYPE_NIL:
    {
        WOORT_JIT_CODE(test(val, val));
        WOORT_JIT_CODE(sete(result.r8_lo()));
        WOORT_JIT_CODE(movzx(result, result.r8_lo()));
        break;
    }
    default:
    {
        const Gp ok = em->c->new_gp32();
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_JIT_check_gc)),
            FuncSignature::build<bool, woort_BoxedValue_t, woort_BoxValueType>()));

        invoke_node->set_arg(0, val);
        invoke_node->set_arg(1, Imm(static_cast<int32_t>(type)));
        invoke_node->set_ret(0, ok);

        WOORT_JIT_CODE(movzx(result, ok.r8_lo()));
        break;
    }
    }

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_PUSHBOXDYN(void* emitter, woort_BoxValueType type, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Label L_retry = em->c->new_label();
    WOORT_JIT_CODE(bind(L_retry));

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(em->m_sp, em->m_stack));
    WOORT_JIT_CODE(ja(L_ok));

    em->emit_extern_stack(*em->m_ip, L_retry);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp val = em->load_stack_gp(src);

    const Gp boxed = em->c->new_gp64();

    switch (type)
    {
    case WOORT_BOX_VALUE_TYPE_GCUNIT:
    {
        WOORT_JIT_CODE(mov(boxed, val));
        break;
    }
    case WOORT_BOX_VALUE_TYPE_BOOL:
    {
        WOORT_JIT_CODE(mov(boxed, val));
        WOORT_JIT_CODE(shl(boxed, 3));
        WOORT_JIT_CODE(or_(boxed, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_BOOL))));
        break;
    }
    case WOORT_BOX_VALUE_TYPE_INT:
    {
        WOORT_JIT_CODE(mov(boxed, val));
        WOORT_JIT_CODE(shl(boxed, 2));
        WOORT_JIT_CODE(or_(boxed, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_INT))));

        const Gp check = em->c->new_gp64();
        WOORT_JIT_CODE(mov(check, boxed));
        WOORT_JIT_CODE(sar(check, 2));

        const Label L_ok = em->c->new_label();
        WOORT_JIT_CODE(cmp(check, val));
        WOORT_JIT_CODE(je(L_ok));

        {
            const Gp result = em->c->new_gp_ptr();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_JIT_box_int_ex)),
                FuncSignature::build<woort_BoxedValue_t, woort_Int>()));

            invoke_node->set_arg(0, val);
            invoke_node->set_ret(0, result);

            WOORT_JIT_CODE(mov(boxed, result));
        }

        WOORT_JIT_CODE(bind(L_ok));
        break;
    }
    case WOORT_BOX_VALUE_TYPE_REAL:
    {
        const Vec xmm_val = em->c->new_xmm_sd();
        WOORT_JIT_CODE(movq(xmm_val, val));

        const Gp bits = em->c->new_gp64();
        WOORT_JIT_CODE(movq(bits, xmm_val));

        const Gp exp_b = em->c->new_gp64();
        WOORT_JIT_CODE(mov(exp_b, bits));
        WOORT_JIT_CODE(shr(exp_b, 61));

        const Gp exp_t = em->c->new_gp64();
        WOORT_JIT_CODE(mov(exp_t, exp_b));
        WOORT_JIT_CODE(shr(exp_t, 1));
        WOORT_JIT_CODE(xor_(exp_b, exp_t));

        const Label L_ex = em->c->new_label();
        WOORT_JIT_CODE(test(exp_b, Imm(1)));
        WOORT_JIT_CODE(jz(L_ex));

        {
            const Gp sign = em->c->new_gp64();
            const Gp sign_mask = em->c->new_gp64();
            WOORT_JIT_CODE(mov(sign_mask, Imm(static_cast<int64_t>(0x8000000000000000ULL))));
            WOORT_JIT_CODE(mov(sign, bits));
            WOORT_JIT_CODE(and_(sign, sign_mask));

            const Gp low62 = em->c->new_gp64();
            const Gp low62_mask = em->c->new_gp64();
            WOORT_JIT_CODE(mov(low62_mask, Imm(static_cast<int64_t>(0x3FFFFFFFFFFFFFFFULL))));
            WOORT_JIT_CODE(mov(low62, bits));
            WOORT_JIT_CODE(and_(low62, low62_mask));
            WOORT_JIT_CODE(shl(low62, 1));

            WOORT_JIT_CODE(mov(boxed, sign));
            WOORT_JIT_CODE(or_(boxed, low62));
            WOORT_JIT_CODE(or_(boxed, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_REAL))));
        }

        const Label L_done = em->c->new_label();
        WOORT_JIT_CODE(jmp(L_done));

        WOORT_JIT_CODE(bind(L_ex));
        {
            const Gp result = em->c->new_gp_ptr();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_JIT_box_real_ex)),
                FuncSignature::build<woort_BoxedValue_t, woort_Real>()));

            invoke_node->set_arg(0, xmm_val);
            invoke_node->set_ret(0, result);

            WOORT_JIT_CODE(mov(boxed, result));
        }

        WOORT_JIT_CODE(bind(L_done));
        break;
    }
    default:
    {
        assert(false);
        break;
    }
    }

    WOORT_JIT_CODE(mov(qword_ptr(em->m_sp), boxed));
    WOORT_JIT_CODE(sub(em->m_sp, Imm(static_cast<int32_t>(sizeof(woort_Value)))));
}

/* -------------------------------------------------------------------------- */

void _woort_JIT_Backend_x64_ADDI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp result = em->load_stack_gp(a);

    WOORT_JIT_CODE(add(result, em->sb_slot(b)));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_SUBI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp result = em->load_stack_gp(a);

    WOORT_JIT_CODE(sub(result, em->sb_slot(b)));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_MULI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp result = em->load_stack_gp(a);

    WOORT_JIT_CODE(imul(result, em->sb_slot(b)));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_DIVI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp dividend = em->c->new_gp64();
    const Gp high = em->c->new_gp64();

    WOORT_JIT_CODE(mov(dividend, em->sb_slot(a)));
    WOORT_JIT_CODE(cqo(high, dividend));
    WOORT_JIT_CODE(idiv(high, dividend, em->sb_slot(b)));

    em->store_stack(dst, dividend);
}

void _woort_JIT_Backend_x64_MODI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp dividend = em->c->new_gp64();
    const Gp high = em->c->new_gp64();

    WOORT_JIT_CODE(mov(dividend, em->sb_slot(a)));
    WOORT_JIT_CODE(cqo(high, dividend));
    WOORT_JIT_CODE(idiv(high, dividend, em->sb_slot(b)));

    em->store_stack(dst, high);
}

void _woort_JIT_Backend_x64_NEGI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp result = em->c->new_gp64();

    WOORT_JIT_CODE(mov(result, em->sb_slot(src)));
    WOORT_JIT_CODE(neg(result));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LTI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);
    const Gp result = em->c->new_gp64();

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(setl(result.r8_lo()));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_GTI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);
    const Gp result = em->c->new_gp64();

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(setg(result.r8_lo()));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LEI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);
    const Gp result = em->c->new_gp64();

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(setle(result.r8_lo()));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_GEI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);
    const Gp result = em->c->new_gp64();

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(setge(result.r8_lo()));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_EQI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);
    const Gp result = em->c->new_gp64();

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(sete(result.r8_lo()));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_NEI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_a = em->load_stack_gp(a);
    const Gp result = em->c->new_gp64();

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(cmp(reg_a, em->sb_slot(b)));
    WOORT_JIT_CODE(setne(result.r8_lo()));

    em->store_stack(dst, result);
}

/* -------------------------------------------------------------------------- */

void _woort_JIT_Backend_x64_ADDR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Vec xmm = em->c->new_xmm_sd();

    WOORT_JIT_CODE(movq(xmm, em->sb_slot(a)));
    WOORT_JIT_CODE(addsd(xmm, em->sb_slot(b)));
    WOORT_JIT_CODE(movq(em->sb_slot(dst), xmm));
}

void _woort_JIT_Backend_x64_SUBR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Vec xmm = em->c->new_xmm_sd();

    WOORT_JIT_CODE(movq(xmm, em->sb_slot(a)));
    WOORT_JIT_CODE(subsd(xmm, em->sb_slot(b)));
    WOORT_JIT_CODE(movq(em->sb_slot(dst), xmm));
}

void _woort_JIT_Backend_x64_MULR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Vec xmm = em->c->new_xmm_sd();

    WOORT_JIT_CODE(movq(xmm, em->sb_slot(a)));
    WOORT_JIT_CODE(mulsd(xmm, em->sb_slot(b)));
    WOORT_JIT_CODE(movq(em->sb_slot(dst), xmm));
}

void _woort_JIT_Backend_x64_DIVR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Vec xmm = em->c->new_xmm_sd();

    WOORT_JIT_CODE(movq(xmm, em->sb_slot(a)));
    WOORT_JIT_CODE(divsd(xmm, em->sb_slot(b)));
    WOORT_JIT_CODE(movq(em->sb_slot(dst), xmm));
}

void _woort_JIT_Backend_x64_MODR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Vec xmm_a = em->c->new_xmm_sd();
    const Vec xmm_b = em->c->new_xmm_sd();
    WOORT_JIT_CODE(movq(xmm_a, em->sb_slot(a)));
    WOORT_JIT_CODE(movq(xmm_b, em->sb_slot(b)));

    const Vec xmm_ret = em->c->new_xmm_sd();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(WOORT_JIT_FMOD)),
        FuncSignature::build<double, double, double>()));

    invoke_node->set_arg(0, xmm_a);
    invoke_node->set_arg(1, xmm_b);
    invoke_node->set_ret(0, xmm_ret);

    WOORT_JIT_CODE(movq(em->sb_slot(dst), xmm_ret));
}

void _woort_JIT_Backend_x64_NEGR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* NEGR: dst.m_real = -src.m_real。栈槽以 64 位原始位模式存放，
     * 取负等价于翻转最高符号位（与 0x8000000000000000 异或），无需经 XMM。
     * 这也正确处理 -0.0（翻转后得 +0.0，与 C 的 - 运算一致）。 */
    const Gp result = em->c->new_gp64();
    const Gp sign_mask = em->c->new_gp64();

    WOORT_JIT_CODE(mov(sign_mask, Imm(static_cast<int64_t>(INT64_MIN))));
    WOORT_JIT_CODE(mov(result, em->sb_slot(src)));
    WOORT_JIT_CODE(xor_(result, sign_mask));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LTR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Vec xmm_b = em->c->new_xmm_sd();
    const Gp result = em->c->new_gp64();

    WOORT_JIT_CODE(movq(xmm_b, em->sb_slot(b)));
    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(ucomisd(xmm_b, em->sb_slot(a)));
    WOORT_JIT_CODE(seta(result.r8_lo()));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_GTR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Vec xmm_a = em->c->new_xmm_sd();
    const Gp result = em->c->new_gp64();

    WOORT_JIT_CODE(movq(xmm_a, em->sb_slot(a)));
    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(ucomisd(xmm_a, em->sb_slot(b)));
    WOORT_JIT_CODE(seta(result.r8_lo()));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LER(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Vec xmm_b = em->c->new_xmm_sd();
    const Gp result = em->c->new_gp64();

    WOORT_JIT_CODE(movq(xmm_b, em->sb_slot(b)));
    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(ucomisd(xmm_b, em->sb_slot(a)));
    WOORT_JIT_CODE(setae(result.r8_lo()));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_GER(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Vec xmm_a = em->c->new_xmm_sd();
    const Gp result = em->c->new_gp64();

    WOORT_JIT_CODE(movq(xmm_a, em->sb_slot(a)));
    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(ucomisd(xmm_a, em->sb_slot(b)));
    WOORT_JIT_CODE(setae(result.r8_lo()));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_EQR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Vec xmm_a = em->c->new_xmm_sd();
    const Gp result = em->c->new_gp64();
    const Gp ordered = em->c->new_gp64();

    WOORT_JIT_CODE(movq(xmm_a, em->sb_slot(a)));
    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(xor_(ordered, ordered));
    WOORT_JIT_CODE(ucomisd(xmm_a, em->sb_slot(b)));
    WOORT_JIT_CODE(sete(result.r8_lo()));
    WOORT_JIT_CODE(setnp(ordered.r8_lo()));
    WOORT_JIT_CODE(and_(result, ordered));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_NER(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Vec xmm_a = em->c->new_xmm_sd();
    const Gp result = em->c->new_gp64();
    const Gp neq = em->c->new_gp64();

    WOORT_JIT_CODE(movq(xmm_a, em->sb_slot(a)));
    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(xor_(neq, neq));
    WOORT_JIT_CODE(ucomisd(xmm_a, em->sb_slot(b)));
    WOORT_JIT_CODE(setp(result.r8_lo()));
    WOORT_JIT_CODE(setne(neq.r8_lo()));
    WOORT_JIT_CODE(or_(result, neq));

    em->store_stack(dst, result);
}

/* -------------------------------------------------------------------------- */

void _woort_JIT_Backend_x64_ADDS(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* ADDS: dst.m_string = _woort_GCString_add_string(a.m_string, b.m_string) */
    const Gp reg_a = em->load_stack_gp(a);
    const Gp reg_b = em->load_stack_gp(b);
    const Gp result = em->c->new_gp64();

    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_GCString_add_string)),
        FuncSignature::build<const woort_GCString_t*, const woort_GCString_t*, const woort_GCString_t*>()));

    invoke_node->set_arg(0, reg_a);
    invoke_node->set_arg(1, reg_b);
    invoke_node->set_ret(0, result);

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LTS(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* LTS: dst.m_integer = _woort_GCString_compare(a, b) < 0 */
    const Gp reg_a = em->load_stack_gp(a);
    const Gp reg_b = em->load_stack_gp(b);
    const Gp cmp_result = em->c->new_gp32();
    const Gp result = em->c->new_gp64();

    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_GCString_compare)),
        FuncSignature::build<int, const woort_GCString_t*, const woort_GCString_t*>()));

    invoke_node->set_arg(0, reg_a);
    invoke_node->set_arg(1, reg_b);
    invoke_node->set_ret(0, cmp_result);

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(cmp(cmp_result, Imm(0)));
    WOORT_JIT_CODE(setl(result.r8_lo()));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_GTS(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* GTS: dst.m_integer = _woort_GCString_compare(a, b) > 0 */
    const Gp reg_a = em->load_stack_gp(a);
    const Gp reg_b = em->load_stack_gp(b);
    const Gp cmp_result = em->c->new_gp32();
    const Gp result = em->c->new_gp64();

    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_GCString_compare)),
        FuncSignature::build<int, const woort_GCString_t*, const woort_GCString_t*>()));

    invoke_node->set_arg(0, reg_a);
    invoke_node->set_arg(1, reg_b);
    invoke_node->set_ret(0, cmp_result);

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(cmp(cmp_result, Imm(0)));
    WOORT_JIT_CODE(setg(result.r8_lo()));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LES(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* LES: dst.m_integer = _woort_GCString_compare(a, b) <= 0 */
    const Gp reg_a = em->load_stack_gp(a);
    const Gp reg_b = em->load_stack_gp(b);
    const Gp cmp_result = em->c->new_gp32();
    const Gp result = em->c->new_gp64();

    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_GCString_compare)),
        FuncSignature::build<int, const woort_GCString_t*, const woort_GCString_t*>()));

    invoke_node->set_arg(0, reg_a);
    invoke_node->set_arg(1, reg_b);
    invoke_node->set_ret(0, cmp_result);

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(cmp(cmp_result, Imm(0)));
    WOORT_JIT_CODE(setle(result.r8_lo()));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_GES(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* GES: dst.m_integer = _woort_GCString_compare(a, b) >= 0 */
    const Gp reg_a = em->load_stack_gp(a);
    const Gp reg_b = em->load_stack_gp(b);
    const Gp cmp_result = em->c->new_gp32();
    const Gp result = em->c->new_gp64();

    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_GCString_compare)),
        FuncSignature::build<int, const woort_GCString_t*, const woort_GCString_t*>()));

    invoke_node->set_arg(0, reg_a);
    invoke_node->set_arg(1, reg_b);
    invoke_node->set_ret(0, cmp_result);

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(cmp(cmp_result, Imm(0)));
    WOORT_JIT_CODE(setge(result.r8_lo()));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_EQS(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* EQS: dst.m_integer = (a == b) || _woort_GCString_compare(a, b) == 0
     * 不使用短路跳转，直接线性计算：ptr_eq | (compare == 0)，与 LTS/GTS 结构一致更稳健。 */
    const Gp reg_a = em->load_stack_gp(a);
    const Gp reg_b = em->load_stack_gp(b);
    const Gp cmp_result = em->c->new_gp32();
    const Gp result = em->c->new_gp64();

    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_GCString_compare)),
        FuncSignature::build<int, const woort_GCString_t*, const woort_GCString_t*>()));

    invoke_node->set_arg(0, reg_a);
    invoke_node->set_arg(1, reg_b);
    invoke_node->set_ret(0, cmp_result);

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(cmp(reg_a, reg_b));
    WOORT_JIT_CODE(sete(result.r8_lo()));

    const Gp eq_zero = em->c->new_gp64();
    WOORT_JIT_CODE(xor_(eq_zero, eq_zero));
    WOORT_JIT_CODE(cmp(cmp_result, Imm(0)));
    WOORT_JIT_CODE(sete(eq_zero.r8_lo()));
    WOORT_JIT_CODE(or_(result, eq_zero));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_NES(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* NES: dst.m_integer = (a != b) && _woort_GCString_compare(a, b) != 0
     * NES 是 EQS 的逻辑取反（EQS = (a==b)||(compare==0)），用 && 而非 ||。
     * 线性计算：ptr_ne & (compare != 0)，避免短路跳转。 */
    const Gp reg_a = em->load_stack_gp(a);
    const Gp reg_b = em->load_stack_gp(b);
    const Gp cmp_result = em->c->new_gp32();
    const Gp result = em->c->new_gp64();

    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_GCString_compare)),
        FuncSignature::build<int, const woort_GCString_t*, const woort_GCString_t*>()));

    invoke_node->set_arg(0, reg_a);
    invoke_node->set_arg(1, reg_b);
    invoke_node->set_ret(0, cmp_result);

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(cmp(reg_a, reg_b));
    WOORT_JIT_CODE(setne(result.r8_lo()));

    const Gp ne_zero = em->c->new_gp64();
    WOORT_JIT_CODE(xor_(ne_zero, ne_zero));
    WOORT_JIT_CODE(cmp(cmp_result, Imm(0)));
    WOORT_JIT_CODE(setne(ne_zero.r8_lo()));
    WOORT_JIT_CODE(and_(result, ne_zero));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LAND(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* LAND: dst.m_integer = (a.m_integer != 0) && (b.m_integer != 0)
     * 线性计算两个条件的非零布尔值后按位与，避免短路跳转（与 NES 一致）。 */
    const Gp reg_a = em->load_stack_gp(a);
    const Gp reg_b = em->load_stack_gp(b);
    const Gp result = em->c->new_gp64();

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(test(reg_a, reg_a));
    WOORT_JIT_CODE(setne(result.r8_lo()));

    const Gp b_nz = em->c->new_gp64();
    WOORT_JIT_CODE(xor_(b_nz, b_nz));
    WOORT_JIT_CODE(test(reg_b, reg_b));
    WOORT_JIT_CODE(setne(b_nz.r8_lo()));
    WOORT_JIT_CODE(and_(result, b_nz));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LOR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* LOR: dst.m_integer = (a.m_integer != 0) || (b.m_integer != 0)
     * 线性计算两个条件的非零布尔值后按位或，避免短路跳转（与 LAND 一致）。 */
    const Gp reg_a = em->load_stack_gp(a);
    const Gp reg_b = em->load_stack_gp(b);
    const Gp result = em->c->new_gp64();

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(test(reg_a, reg_a));
    WOORT_JIT_CODE(setne(result.r8_lo()));

    const Gp b_nz = em->c->new_gp64();
    WOORT_JIT_CODE(xor_(b_nz, b_nz));
    WOORT_JIT_CODE(test(reg_b, reg_b));
    WOORT_JIT_CODE(setne(b_nz.r8_lo()));
    WOORT_JIT_CODE(or_(result, b_nz));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LNOT(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* LNOT: dst.m_integer = (src.m_integer == 0) ? 1 : 0
     * dst 为只写槽，test + sete 取逻辑非。 */
    const Gp reg_src = em->load_stack_gp(src);
    const Gp result = em->c->new_gp64();

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(test(reg_src, reg_src));
    WOORT_JIT_CODE(sete(result.r8_lo()));

    em->store_stack(dst, result);
}

/* -------------------------------------------------------------------------- */

void _woort_JIT_Backend_x64_CADDI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_dst = em->load_stack_gp(dst);

    WOORT_JIT_CODE(add(reg_dst, em->sb_slot(src)));
    em->store_stack(dst, reg_dst);
}

void _woort_JIT_Backend_x64_CSUBI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_dst = em->load_stack_gp(dst);

    WOORT_JIT_CODE(sub(reg_dst, em->sb_slot(src)));
    em->store_stack(dst, reg_dst);
}

void _woort_JIT_Backend_x64_CMULI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp reg_dst = em->load_stack_gp(dst);

    WOORT_JIT_CODE(imul(reg_dst, em->sb_slot(src)));
    em->store_stack(dst, reg_dst);
}

void _woort_JIT_Backend_x64_CDIVI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp dividend = em->c->new_gp64();
    const Gp high = em->c->new_gp64();

    WOORT_JIT_CODE(mov(dividend, em->sb_slot(dst)));
    WOORT_JIT_CODE(cqo(high, dividend));
    WOORT_JIT_CODE(idiv(high, dividend, em->sb_slot(src)));

    em->store_stack(dst, dividend);
}

void _woort_JIT_Backend_x64_CADDR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* CADDR: [SB + dst] += [SB + src]，dst 为读写槽 */
    const Vec xmm = em->c->new_xmm_sd();

    WOORT_JIT_CODE(movq(xmm, em->sb_slot(dst)));
    WOORT_JIT_CODE(addsd(xmm, em->sb_slot(src)));
    WOORT_JIT_CODE(movq(em->sb_slot(dst), xmm));
}

void _woort_JIT_Backend_x64_CSUBR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* CSUBR: [SB + dst] -= [SB + src]，dst 为读写槽 */
    const Vec xmm = em->c->new_xmm_sd();

    WOORT_JIT_CODE(movq(xmm, em->sb_slot(dst)));
    WOORT_JIT_CODE(subsd(xmm, em->sb_slot(src)));
    WOORT_JIT_CODE(movq(em->sb_slot(dst), xmm));
}

void _woort_JIT_Backend_x64_CMULR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* CMULR: [SB + dst] *= [SB + src]，dst 为读写槽 */
    const Vec xmm = em->c->new_xmm_sd();

    WOORT_JIT_CODE(movq(xmm, em->sb_slot(dst)));
    WOORT_JIT_CODE(mulsd(xmm, em->sb_slot(src)));
    WOORT_JIT_CODE(movq(em->sb_slot(dst), xmm));
}

void _woort_JIT_Backend_x64_CDIVR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* CDIVR: [SB + dst] /= [SB + src]，dst 为读写槽 */
    const Vec xmm = em->c->new_xmm_sd();

    WOORT_JIT_CODE(movq(xmm, em->sb_slot(dst)));
    WOORT_JIT_CODE(divsd(xmm, em->sb_slot(src)));
    WOORT_JIT_CODE(movq(em->sb_slot(dst), xmm));
}

void _woort_JIT_Backend_x64_CADDS(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* CADDS: [dst].m_string = _woort_GCString_add_string([dst].m_string, [src].m_string) */
    const Gp reg_dst = em->load_stack_gp(dst);
    const Gp reg_src = em->load_stack_gp(src);

    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_GCString_add_string)),
        FuncSignature::build<const woort_GCString_t*, const woort_GCString_t*, const woort_GCString_t*>()));

    invoke_node->set_arg(0, reg_dst);
    invoke_node->set_arg(1, reg_src);
    invoke_node->set_ret(0, reg_dst);

    em->store_stack(dst, reg_dst);
}

void _woort_JIT_Backend_x64_CVADDS(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* CVADDS: [dst].m_string = _woort_GCString_add_string([src].m_string, [dst].m_string)
     * 注意与 CADDS 的操作数顺序相反（src 在前） */
    const Gp reg_dst = em->load_stack_gp(dst);
    const Gp reg_src = em->load_stack_gp(src);

    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_GCString_add_string)),
        FuncSignature::build<const woort_GCString_t*, const woort_GCString_t*, const woort_GCString_t*>()));

    invoke_node->set_arg(0, reg_src);
    invoke_node->set_arg(1, reg_dst);
    invoke_node->set_ret(0, reg_dst);

    em->store_stack(dst, reg_dst);
}

void _woort_JIT_Backend_x64_CMODI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp dividend = em->c->new_gp64();
    const Gp high = em->c->new_gp64();

    WOORT_JIT_CODE(mov(dividend, em->sb_slot(dst)));
    WOORT_JIT_CODE(cqo(high, dividend));
    WOORT_JIT_CODE(idiv(high, dividend, em->sb_slot(src)));

    em->store_stack(dst, high);
}

void _woort_JIT_Backend_x64_CMODR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* CMODR: [SB + dst] = fmod([SB + dst], [SB + src])，dst 为读写槽 */
    const Vec xmm_dst = em->c->new_xmm_sd();
    const Vec xmm_src = em->c->new_xmm_sd();
    WOORT_JIT_CODE(movq(xmm_dst, em->sb_slot(dst)));
    WOORT_JIT_CODE(movq(xmm_src, em->sb_slot(src)));

    const Vec xmm_ret = em->c->new_xmm_sd();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(WOORT_JIT_FMOD)),
        FuncSignature::build<double, double, double>()));

    invoke_node->set_arg(0, xmm_dst);
    invoke_node->set_arg(1, xmm_src);
    invoke_node->set_ret(0, xmm_ret);

    WOORT_JIT_CODE(movq(em->sb_slot(dst), xmm_ret));
}

void _woort_JIT_Backend_x64_CLAND(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* CLAND: dst.m_integer = (dst.m_integer != 0) && (src.m_integer != 0)
     * dst 为读写槽，线性计算两个条件的非零布尔值后按位与，避免短路跳转。 */
    const Gp reg_dst = em->load_stack_gp(dst);
    const Gp reg_src = em->load_stack_gp(src);

    const Gp result = em->c->new_gp64();
    const Gp src_nz = em->c->new_gp64();

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(test(reg_dst, reg_dst));
    WOORT_JIT_CODE(setne(result.r8_lo()));

    WOORT_JIT_CODE(xor_(src_nz, src_nz));
    WOORT_JIT_CODE(test(reg_src, reg_src));
    WOORT_JIT_CODE(setne(src_nz.r8_lo()));
    WOORT_JIT_CODE(and_(result, src_nz));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_CLOR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* CLOR: dst.m_integer = (dst.m_integer != 0) || (src.m_integer != 0)
     * dst 为读写槽，线性计算两个条件的非零布尔值后按位或，避免短路跳转。 */
    const Gp reg_dst = em->load_stack_gp(dst);
    const Gp reg_src = em->load_stack_gp(src);

    const Gp result = em->c->new_gp64();
    const Gp src_nz = em->c->new_gp64();

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(test(reg_dst, reg_dst));
    WOORT_JIT_CODE(setne(result.r8_lo()));

    WOORT_JIT_CODE(xor_(src_nz, src_nz));
    WOORT_JIT_CODE(test(reg_src, reg_src));
    WOORT_JIT_CODE(setne(src_nz.r8_lo()));
    WOORT_JIT_CODE(or_(result, src_nz));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_CLNOT(void* emitter, woort_OpcodeStack_t dst)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    /* CLNOT: dst.m_integer = (dst.m_integer == 0) ? 1 : 0
     * dst 为读写槽，test + sete 取逻辑非。 */
    const Gp reg_dst = em->load_stack_gp(dst);

    const Gp result = em->c->new_gp64();

    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(test(reg_dst, reg_dst));
    WOORT_JIT_CODE(sete(result.r8_lo()));

    em->store_stack(dst, result);
}

/* -------------------------------------------------------------------------- */

void _woort_JIT_Backend_x64_MKPVALUE(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp src_val = em->load_stack_gp(src);

    const Gp result = em->c->new_gp64();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_make_pvalue)),
        FuncSignature::build<woort_Value*, uint64_t>()));

    invoke_node->set_arg(0, src_val);
    invoke_node->set_ret(0, result);

    em->store_stack(dst, result);
}

/* -------------------------------------------------------------------------- */

void _woort_JIT_Backend_x64_LDIDVEC(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t vec, woort_OpcodeStack_t idx)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp vec_ptr = em->load_stack_gp(vec);
    const Gp idx_val = em->load_stack_gp(idx);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(idx_val, qword_ptr(vec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_length)))));
    WOORT_JIT_CODE(jb(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp datas = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(datas, qword_ptr(vec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_datas)))));

    const Gp elem = em->c->new_gp64();
    WOORT_JIT_CODE(mov(elem, qword_ptr(datas, idx_val, 3)));

    const Gp result = em->c->new_gp64();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_unbox_dyn_no_check)),
        FuncSignature::build<uint64_t, woort_BoxedValue_t>()));

    invoke_node->set_arg(0, elem);
    invoke_node->set_ret(0, result);

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LDIDVECX(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t vec, woort_OpcodeStack_t idx)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp vec_ptr = em->load_stack_gp(vec);
    const Gp idx_val = em->load_stack_gp(idx);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(idx_val, qword_ptr(vec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_length)))));
    WOORT_JIT_CODE(jb(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp datas = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(datas, qword_ptr(vec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_datas)))));

    const Gp elem = em->c->new_gp64();
    WOORT_JIT_CODE(mov(elem, qword_ptr(datas, idx_val, 3)));

    em->store_stack(dst, elem);
}

void _woort_JIT_Backend_x64_LDIDSTRUCT(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp obj_ptr = em->load_stack_gp(obj);

    const int32_t disp =
        WOORT_GCSTRUCT_OFFSETOF_DATAS +
        static_cast<int32_t>(idx) * static_cast<int32_t>(sizeof(woort_Value));

    const Gp field = em->c->new_gp64();
    WOORT_JIT_CODE(mov(field, qword_ptr(obj_ptr, disp)));

    em->store_stack(dst, field);
}

void _woort_JIT_Backend_x64_LDIDSTRING(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t str, woort_OpcodeStack_t idx)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp str_ptr = em->load_stack_gp(str);
    const Gp idx_val = em->load_stack_gp(idx);

    const Gp out_addr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(lea(out_addr, ptr(em->m_sb, static_cast<int32_t>(dst) * static_cast<int32_t>(sizeof(woort_Value)))));

    const Gp ok = em->c->new_gp32();
    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_ldidstring)),
        FuncSignature::build<bool, const woort_GCString_t*, woort_Int, woort_Value*>()));

    invoke_node->set_arg(0, str_ptr);
    invoke_node->set_arg(1, idx_val);
    invoke_node->set_arg(2, out_addr);
    invoke_node->set_ret(0, ok);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(test(ok.r8_lo(), ok.r8_lo()));
    WOORT_JIT_CODE(jnz(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));
}

/* -------------------------------------------------------------------------- */
/* LDIDSTBOX：结构体索引装箱到栈槽。与 PUSHIDSTBOXI/R/B 的装箱相同，
   区别仅在于不检查栈、不压栈，结果写入 [SB + dst]。 */

void _woort_JIT_Backend_x64_LDIDSTBOXI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp obj_ptr = em->load_stack_gp(obj);

    const int32_t disp =
        WOORT_GCSTRUCT_OFFSETOF_DATAS +
        static_cast<int32_t>(idx) * static_cast<int32_t>(sizeof(woort_Value));

    const Gp val = em->c->new_gp64();
    WOORT_JIT_CODE(mov(val, qword_ptr(obj_ptr, disp)));

    const Gp boxed = em->c->new_gp64();
    WOORT_JIT_CODE(mov(boxed, val));
    WOORT_JIT_CODE(shl(boxed, 2));
    WOORT_JIT_CODE(or_(boxed, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_INT))));

    const Gp check = em->c->new_gp64();
    WOORT_JIT_CODE(mov(check, boxed));
    WOORT_JIT_CODE(sar(check, 2));

    const Label L_fit = em->c->new_label();
    WOORT_JIT_CODE(cmp(check, val));
    WOORT_JIT_CODE(je(L_fit));

    {
        const Gp result = em->c->new_gp_ptr();
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_JIT_box_int_ex)),
            FuncSignature::build<woort_BoxedValue_t, woort_Int>()));

        invoke_node->set_arg(0, val);
        invoke_node->set_ret(0, result);

        WOORT_JIT_CODE(mov(boxed, result));
    }

    WOORT_JIT_CODE(bind(L_fit));

    em->store_stack(dst, boxed);
}

void _woort_JIT_Backend_x64_LDIDSTBOXR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp obj_ptr = em->load_stack_gp(obj);

    const int32_t disp =
        WOORT_GCSTRUCT_OFFSETOF_DATAS +
        static_cast<int32_t>(idx) * static_cast<int32_t>(sizeof(woort_Value));

    const Gp val = em->c->new_gp64();
    WOORT_JIT_CODE(mov(val, qword_ptr(obj_ptr, disp)));

    const Vec xmm_val = em->c->new_xmm_sd();
    WOORT_JIT_CODE(movq(xmm_val, val));

    const Gp bits = em->c->new_gp64();
    WOORT_JIT_CODE(movq(bits, xmm_val));

    const Gp exp_b = em->c->new_gp64();
    WOORT_JIT_CODE(mov(exp_b, bits));
    WOORT_JIT_CODE(shr(exp_b, 61));

    const Gp exp_t = em->c->new_gp64();
    WOORT_JIT_CODE(mov(exp_t, exp_b));
    WOORT_JIT_CODE(shr(exp_t, 1));
    WOORT_JIT_CODE(xor_(exp_b, exp_t));

    const Gp boxed = em->c->new_gp64();

    const Label L_ex = em->c->new_label();
    WOORT_JIT_CODE(test(exp_b, Imm(1)));
    WOORT_JIT_CODE(jz(L_ex));

    {
        const Gp sign = em->c->new_gp64();
        const Gp sign_mask = em->c->new_gp64();
        WOORT_JIT_CODE(mov(sign_mask, Imm(static_cast<int64_t>(0x8000000000000000ULL))));
        WOORT_JIT_CODE(mov(sign, bits));
        WOORT_JIT_CODE(and_(sign, sign_mask));

        const Gp low62 = em->c->new_gp64();
        const Gp low62_mask = em->c->new_gp64();
        WOORT_JIT_CODE(mov(low62_mask, Imm(static_cast<int64_t>(0x3FFFFFFFFFFFFFFFULL))));
        WOORT_JIT_CODE(mov(low62, bits));
        WOORT_JIT_CODE(and_(low62, low62_mask));
        WOORT_JIT_CODE(shl(low62, 1));

        WOORT_JIT_CODE(mov(boxed, sign));
        WOORT_JIT_CODE(or_(boxed, low62));
        WOORT_JIT_CODE(or_(boxed, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_REAL))));
    }

    const Label L_done = em->c->new_label();
    WOORT_JIT_CODE(jmp(L_done));

    WOORT_JIT_CODE(bind(L_ex));
    {
        const Gp result = em->c->new_gp_ptr();
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_JIT_box_real_ex)),
            FuncSignature::build<woort_BoxedValue_t, woort_Real>()));

        invoke_node->set_arg(0, xmm_val);
        invoke_node->set_ret(0, result);

        WOORT_JIT_CODE(mov(boxed, result));
    }

    WOORT_JIT_CODE(bind(L_done));

    em->store_stack(dst, boxed);
}

void _woort_JIT_Backend_x64_LDIDSTBOXB(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp obj_ptr = em->load_stack_gp(obj);

    const int32_t disp =
        WOORT_GCSTRUCT_OFFSETOF_DATAS +
        static_cast<int32_t>(idx) * static_cast<int32_t>(sizeof(woort_Value));

    const Gp val = em->c->new_gp64();
    WOORT_JIT_CODE(mov(val, qword_ptr(obj_ptr, disp)));

    const Gp boxed = em->c->new_gp64();
    WOORT_JIT_CODE(mov(boxed, val));
    WOORT_JIT_CODE(shl(boxed, 3));
    WOORT_JIT_CODE(or_(boxed, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_BOOL))));

    em->store_stack(dst, boxed);
}

void _woort_JIT_Backend_x64_LDIDDICTI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t map, woort_OpcodeStack_t idx)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp map_ptr = em->load_stack_gp(map);
    const Gp key_val = em->load_stack_gp(idx);

    const Gp val_ptr = em->c->new_gp_ptr();
    InvokeNode* lookup_node;
    WOORT_JIT_CODE(invoke(
        Out(lookup_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_map_get_int)),
        FuncSignature::build<woort_DynBox_t*, woort_GCMap_t*, woort_Int>()));

    lookup_node->set_arg(0, map_ptr);
    lookup_node->set_arg(1, key_val);
    lookup_node->set_ret(0, val_ptr);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(test(val_ptr, val_ptr));
    WOORT_JIT_CODE(jnz(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp elem = em->c->new_gp64();
    WOORT_JIT_CODE(mov(elem, qword_ptr(val_ptr)));

    const Gp result = em->c->new_gp64();
    InvokeNode* unbox_node;
    WOORT_JIT_CODE(invoke(
        Out(unbox_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_unbox_dyn_no_check)),
        FuncSignature::build<uint64_t, woort_BoxedValue_t>()));

    unbox_node->set_arg(0, elem);
    unbox_node->set_ret(0, result);

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LDIDDICTR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t map, woort_OpcodeStack_t idx)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp map_ptr = em->load_stack_gp(map);
    const Gp key_val = em->load_stack_gp(idx);

    const Gp val_ptr = em->c->new_gp_ptr();
    InvokeNode* lookup_node;
    WOORT_JIT_CODE(invoke(
        Out(lookup_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_map_get_real)),
        FuncSignature::build<woort_DynBox_t*, woort_GCMap_t*, woort_BoxedValue_t>()));

    lookup_node->set_arg(0, map_ptr);
    lookup_node->set_arg(1, key_val);
    lookup_node->set_ret(0, val_ptr);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(test(val_ptr, val_ptr));
    WOORT_JIT_CODE(jnz(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp elem = em->c->new_gp64();
    WOORT_JIT_CODE(mov(elem, qword_ptr(val_ptr)));

    const Gp result = em->c->new_gp64();
    InvokeNode* unbox_node;
    WOORT_JIT_CODE(invoke(
        Out(unbox_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_unbox_dyn_no_check)),
        FuncSignature::build<uint64_t, woort_BoxedValue_t>()));

    unbox_node->set_arg(0, elem);
    unbox_node->set_ret(0, result);

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LDIDDICTB(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t map, woort_OpcodeStack_t idx)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp map_ptr = em->load_stack_gp(map);
    const Gp key_val = em->load_stack_gp(idx);

    const Gp val_ptr = em->c->new_gp_ptr();
    InvokeNode* lookup_node;
    WOORT_JIT_CODE(invoke(
        Out(lookup_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_map_get_bool)),
        FuncSignature::build<woort_DynBox_t*, woort_GCMap_t*, woort_Int>()));

    lookup_node->set_arg(0, map_ptr);
    lookup_node->set_arg(1, key_val);
    lookup_node->set_ret(0, val_ptr);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(test(val_ptr, val_ptr));
    WOORT_JIT_CODE(jnz(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp elem = em->c->new_gp64();
    WOORT_JIT_CODE(mov(elem, qword_ptr(val_ptr)));

    const Gp result = em->c->new_gp64();
    InvokeNode* unbox_node;
    WOORT_JIT_CODE(invoke(
        Out(unbox_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_unbox_dyn_no_check)),
        FuncSignature::build<uint64_t, woort_BoxedValue_t>()));

    unbox_node->set_arg(0, elem);
    unbox_node->set_ret(0, result);

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LDIDDICTX(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t map, woort_OpcodeStack_t idx)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp map_ptr = em->load_stack_gp(map);
    const Gp key_val = em->load_stack_gp(idx);

    const Gp val_ptr = em->c->new_gp_ptr();
    InvokeNode* lookup_node;
    WOORT_JIT_CODE(invoke(
        Out(lookup_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_map_get_dyn)),
        FuncSignature::build<woort_DynBox_t*, woort_GCMap_t*, woort_BoxedValue_t>()));

    lookup_node->set_arg(0, map_ptr);
    lookup_node->set_arg(1, key_val);
    lookup_node->set_ret(0, val_ptr);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(test(val_ptr, val_ptr));
    WOORT_JIT_CODE(jnz(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp elem = em->c->new_gp64();
    WOORT_JIT_CODE(mov(elem, qword_ptr(val_ptr)));

    const Gp result = em->c->new_gp64();
    InvokeNode* unbox_node;
    WOORT_JIT_CODE(invoke(
        Out(unbox_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_unbox_dyn_no_check)),
        FuncSignature::build<uint64_t, woort_BoxedValue_t>()));

    unbox_node->set_arg(0, elem);
    unbox_node->set_ret(0, result);

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LDIDDICTIX(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t map, woort_OpcodeStack_t idx)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp map_ptr = em->load_stack_gp(map);
    const Gp key_val = em->load_stack_gp(idx);

    const Gp val_ptr = em->c->new_gp_ptr();
    InvokeNode* lookup_node;
    WOORT_JIT_CODE(invoke(
        Out(lookup_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_map_get_int)),
        FuncSignature::build<woort_DynBox_t*, woort_GCMap_t*, woort_Int>()));

    lookup_node->set_arg(0, map_ptr);
    lookup_node->set_arg(1, key_val);
    lookup_node->set_ret(0, val_ptr);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(test(val_ptr, val_ptr));
    WOORT_JIT_CODE(jnz(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp elem = em->c->new_gp64();
    WOORT_JIT_CODE(mov(elem, qword_ptr(val_ptr)));

    em->store_stack(dst, elem);
}

void _woort_JIT_Backend_x64_LDIDDICTRX(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t map, woort_OpcodeStack_t idx)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp map_ptr = em->load_stack_gp(map);
    const Gp key_val = em->load_stack_gp(idx);

    const Gp val_ptr = em->c->new_gp_ptr();
    InvokeNode* lookup_node;
    WOORT_JIT_CODE(invoke(
        Out(lookup_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_map_get_real)),
        FuncSignature::build<woort_DynBox_t*, woort_GCMap_t*, woort_BoxedValue_t>()));

    lookup_node->set_arg(0, map_ptr);
    lookup_node->set_arg(1, key_val);
    lookup_node->set_ret(0, val_ptr);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(test(val_ptr, val_ptr));
    WOORT_JIT_CODE(jnz(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp elem = em->c->new_gp64();
    WOORT_JIT_CODE(mov(elem, qword_ptr(val_ptr)));

    em->store_stack(dst, elem);
}

void _woort_JIT_Backend_x64_LDIDDICTBX(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t map, woort_OpcodeStack_t idx)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp map_ptr = em->load_stack_gp(map);
    const Gp key_val = em->load_stack_gp(idx);

    const Gp val_ptr = em->c->new_gp_ptr();
    InvokeNode* lookup_node;
    WOORT_JIT_CODE(invoke(
        Out(lookup_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_map_get_bool)),
        FuncSignature::build<woort_DynBox_t*, woort_GCMap_t*, woort_Int>()));

    lookup_node->set_arg(0, map_ptr);
    lookup_node->set_arg(1, key_val);
    lookup_node->set_ret(0, val_ptr);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(test(val_ptr, val_ptr));
    WOORT_JIT_CODE(jnz(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp elem = em->c->new_gp64();
    WOORT_JIT_CODE(mov(elem, qword_ptr(val_ptr)));

    em->store_stack(dst, elem);
}

void _woort_JIT_Backend_x64_LDIDDICTXX(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t map, woort_OpcodeStack_t idx)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp map_ptr = em->load_stack_gp(map);
    const Gp key_val = em->load_stack_gp(idx);

    const Gp val_ptr = em->c->new_gp_ptr();
    InvokeNode* lookup_node;
    WOORT_JIT_CODE(invoke(
        Out(lookup_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_map_get_dyn)),
        FuncSignature::build<woort_DynBox_t*, woort_GCMap_t*, woort_BoxedValue_t>()));

    lookup_node->set_arg(0, map_ptr);
    lookup_node->set_arg(1, key_val);
    lookup_node->set_ret(0, val_ptr);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(test(val_ptr, val_ptr));
    WOORT_JIT_CODE(jnz(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp elem = em->c->new_gp64();
    WOORT_JIT_CODE(mov(elem, qword_ptr(val_ptr)));

    em->store_stack(dst, elem);
}

/* -------------------------------------------------------------------------- */

void _woort_JIT_Backend_x64_STIDVECI(void* emitter, woort_OpcodeStack_t vec, woort_OpcodeStack_t idx, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp vec_ptr = em->load_stack_gp(vec);
    const Gp idx_val = em->load_stack_gp(idx);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(idx_val, qword_ptr(vec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_length)))));
    WOORT_JIT_CODE(jb(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp datas = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(datas, qword_ptr(vec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_datas)))));

    const Gp dst_addr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(lea(dst_addr, ptr(datas, idx_val, 3)));

    const Gp src_val = em->load_stack_gp(src);

    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_store_dynbox_int)),
        FuncSignature::build<void, woort_DynBox_t*, woort_Int>()));

    invoke_node->set_arg(0, dst_addr);
    invoke_node->set_arg(1, src_val);
}

void _woort_JIT_Backend_x64_STIDVECR(void* emitter, woort_OpcodeStack_t vec, woort_OpcodeStack_t idx, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp vec_ptr = em->load_stack_gp(vec);
    const Gp idx_val = em->load_stack_gp(idx);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(idx_val, qword_ptr(vec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_length)))));
    WOORT_JIT_CODE(jb(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp datas = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(datas, qword_ptr(vec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_datas)))));

    const Gp dst_addr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(lea(dst_addr, ptr(datas, idx_val, 3)));

    const Gp src_val = em->load_stack_gp(src);

    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_store_dynbox_real)),
        FuncSignature::build<void, woort_DynBox_t*, woort_BoxedValue_t>()));

    invoke_node->set_arg(0, dst_addr);
    invoke_node->set_arg(1, src_val);
}

void _woort_JIT_Backend_x64_STIDVECB(void* emitter, woort_OpcodeStack_t vec, woort_OpcodeStack_t idx, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp vec_ptr = em->load_stack_gp(vec);
    const Gp idx_val = em->load_stack_gp(idx);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(idx_val, qword_ptr(vec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_length)))));
    WOORT_JIT_CODE(jb(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp datas = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(datas, qword_ptr(vec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_datas)))));

    const Gp dst_addr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(lea(dst_addr, ptr(datas, idx_val, 3)));

    const Gp src_val = em->load_stack_gp(src);

    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_store_dynbox_bool)),
        FuncSignature::build<void, woort_DynBox_t*, woort_Int>()));

    invoke_node->set_arg(0, dst_addr);
    invoke_node->set_arg(1, src_val);
}

void _woort_JIT_Backend_x64_STIDVECX(void* emitter, woort_OpcodeStack_t vec, woort_OpcodeStack_t idx, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp vec_ptr = em->load_stack_gp(vec);
    const Gp idx_val = em->load_stack_gp(idx);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(idx_val, qword_ptr(vec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_length)))));
    WOORT_JIT_CODE(jb(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp datas = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(datas, qword_ptr(vec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_datas)))));

    const Gp dst_addr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(lea(dst_addr, ptr(datas, idx_val, 3)));

    const Gp src_val = em->load_stack_gp(src);

    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_store_dynbox_dyn)),
        FuncSignature::build<void, woort_DynBox_t*, woort_BoxedValue_t>()));

    invoke_node->set_arg(0, dst_addr);
    invoke_node->set_arg(1, src_val);
}

template <auto LookupFn, typename KeyT, auto StoreFn, typename ValT>
static void _jit_stid_dict_impl(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp map_ptr = em->load_stack_gp(map);
    const Gp key_val = em->load_stack_gp(key);

    const Gp val_ptr = em->c->new_gp_ptr();
    InvokeNode* lookup_node;
    WOORT_JIT_CODE(invoke(
        Out(lookup_node),
        Imm(reinterpret_cast<intptr_t>(LookupFn)),
        FuncSignature::build<woort_DynBox_t*, woort_GCMap_t*, KeyT>()));

    lookup_node->set_arg(0, map_ptr);
    lookup_node->set_arg(1, key_val);
    lookup_node->set_ret(0, val_ptr);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(test(val_ptr, val_ptr));
    WOORT_JIT_CODE(jnz(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp src_val = em->load_stack_gp(src);

    InvokeNode* store_node;
    WOORT_JIT_CODE(invoke(
        Out(store_node),
        Imm(reinterpret_cast<intptr_t>(StoreFn)),
        FuncSignature::build<void, woort_DynBox_t*, ValT>()));

    store_node->set_arg(0, val_ptr);
    store_node->set_arg(1, src_val);
}

template <auto LookupFn, typename KeyT, auto StoreFn, typename ValT>
static void _jit_stid_map_impl(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp map_ptr = em->load_stack_gp(map);
    const Gp key_val = em->load_stack_gp(key);

    const Gp val_ptr = em->c->new_gp_ptr();
    InvokeNode* lookup_node;
    WOORT_JIT_CODE(invoke(
        Out(lookup_node),
        Imm(reinterpret_cast<intptr_t>(LookupFn)),
        FuncSignature::build<woort_DynBox_t*, woort_GCMap_t*, KeyT>()));

    lookup_node->set_arg(0, map_ptr);
    lookup_node->set_arg(1, key_val);
    lookup_node->set_ret(0, val_ptr);

    const Gp src_val = em->load_stack_gp(src);

    InvokeNode* store_node;
    WOORT_JIT_CODE(invoke(
        Out(store_node),
        Imm(reinterpret_cast<intptr_t>(StoreFn)),
        FuncSignature::build<void, woort_DynBox_t*, ValT>()));

    store_node->set_arg(0, val_ptr);
    store_node->set_arg(1, src_val);
}

void _woort_JIT_Backend_x64_STIDDICTII(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_dict_impl<_woort_JIT_map_get_int, woort_Int, _woort_JIT_store_dynbox_int, woort_Int>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDDICTIR(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_dict_impl<_woort_JIT_map_get_int, woort_Int, _woort_JIT_store_dynbox_real, woort_BoxedValue_t>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDDICTIB(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_dict_impl<_woort_JIT_map_get_int, woort_Int, _woort_JIT_store_dynbox_bool, woort_Int>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDDICTIX(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_dict_impl<_woort_JIT_map_get_int, woort_Int, _woort_JIT_store_dynbox_dyn, woort_BoxedValue_t>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDDICTRI(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_dict_impl<_woort_JIT_map_get_real, woort_BoxedValue_t, _woort_JIT_store_dynbox_int, woort_Int>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDDICTRR(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_dict_impl<_woort_JIT_map_get_real, woort_BoxedValue_t, _woort_JIT_store_dynbox_real, woort_BoxedValue_t>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDDICTRB(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_dict_impl<_woort_JIT_map_get_real, woort_BoxedValue_t, _woort_JIT_store_dynbox_bool, woort_Int>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDDICTRX(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_dict_impl<_woort_JIT_map_get_real, woort_BoxedValue_t, _woort_JIT_store_dynbox_dyn, woort_BoxedValue_t>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDDICTBI(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_dict_impl<_woort_JIT_map_get_bool, woort_Int, _woort_JIT_store_dynbox_int, woort_Int>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDDICTBR(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_dict_impl<_woort_JIT_map_get_bool, woort_Int, _woort_JIT_store_dynbox_real, woort_BoxedValue_t>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDDICTBB(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_dict_impl<_woort_JIT_map_get_bool, woort_Int, _woort_JIT_store_dynbox_bool, woort_Int>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDDICTBX(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_dict_impl<_woort_JIT_map_get_bool, woort_Int, _woort_JIT_store_dynbox_dyn, woort_BoxedValue_t>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDDICTXI(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_dict_impl<_woort_JIT_map_get_dyn, woort_BoxedValue_t, _woort_JIT_store_dynbox_int, woort_Int>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDDICTXR(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_dict_impl<_woort_JIT_map_get_dyn, woort_BoxedValue_t, _woort_JIT_store_dynbox_real, woort_BoxedValue_t>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDDICTXB(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_dict_impl<_woort_JIT_map_get_dyn, woort_BoxedValue_t, _woort_JIT_store_dynbox_bool, woort_Int>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDDICTXX(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_dict_impl<_woort_JIT_map_get_dyn, woort_BoxedValue_t, _woort_JIT_store_dynbox_dyn, woort_BoxedValue_t>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDMAPII(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_map_impl<_woort_JIT_map_get_or_create_int, woort_Int, _woort_JIT_store_dynbox_int, woort_Int>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDMAPIR(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_map_impl<_woort_JIT_map_get_or_create_int, woort_Int, _woort_JIT_store_dynbox_real, woort_BoxedValue_t>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDMAPIB(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_map_impl<_woort_JIT_map_get_or_create_int, woort_Int, _woort_JIT_store_dynbox_bool, woort_Int>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDMAPIX(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_map_impl<_woort_JIT_map_get_or_create_int, woort_Int, _woort_JIT_store_dynbox_dyn, woort_BoxedValue_t>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDMAPRI(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_map_impl<_woort_JIT_map_get_or_create_real, woort_BoxedValue_t, _woort_JIT_store_dynbox_int, woort_Int>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDMAPRR(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_map_impl<_woort_JIT_map_get_or_create_real, woort_BoxedValue_t, _woort_JIT_store_dynbox_real, woort_BoxedValue_t>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDMAPRB(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_map_impl<_woort_JIT_map_get_or_create_real, woort_BoxedValue_t, _woort_JIT_store_dynbox_bool, woort_Int>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDMAPRX(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_map_impl<_woort_JIT_map_get_or_create_real, woort_BoxedValue_t, _woort_JIT_store_dynbox_dyn, woort_BoxedValue_t>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDMAPBI(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_map_impl<_woort_JIT_map_get_or_create_bool, woort_Int, _woort_JIT_store_dynbox_int, woort_Int>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDMAPBR(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_map_impl<_woort_JIT_map_get_or_create_bool, woort_Int, _woort_JIT_store_dynbox_real, woort_BoxedValue_t>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDMAPBB(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_map_impl<_woort_JIT_map_get_or_create_bool, woort_Int, _woort_JIT_store_dynbox_bool, woort_Int>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDMAPBX(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_map_impl<_woort_JIT_map_get_or_create_bool, woort_Int, _woort_JIT_store_dynbox_dyn, woort_BoxedValue_t>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDMAPXI(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_map_impl<_woort_JIT_map_get_or_create_dyn, woort_BoxedValue_t, _woort_JIT_store_dynbox_int, woort_Int>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDMAPXR(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_map_impl<_woort_JIT_map_get_or_create_dyn, woort_BoxedValue_t, _woort_JIT_store_dynbox_real, woort_BoxedValue_t>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDMAPXB(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_map_impl<_woort_JIT_map_get_or_create_dyn, woort_BoxedValue_t, _woort_JIT_store_dynbox_bool, woort_Int>(emitter, map, key, src);
}

void _woort_JIT_Backend_x64_STIDMAPXX(void* emitter, woort_OpcodeStack_t map, woort_OpcodeStack_t key, woort_OpcodeStack_t src)
{
    _jit_stid_map_impl<_woort_JIT_map_get_or_create_dyn, woort_BoxedValue_t, _woort_JIT_store_dynbox_dyn, woort_BoxedValue_t>(emitter, map, key, src);
}

/* -------------------------------------------------------------------------- */

void _woort_JIT_Backend_x64_STIDSTRUCT(void* emitter, woort_OpcodeStack_t obj, woort_OpcodeCount_t idx, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp obj_ptr = em->load_stack_gp(obj);

    const int32_t disp =
        WOORT_GCSTRUCT_OFFSETOF_DATAS +
        static_cast<int32_t>(idx) * static_cast<int32_t>(sizeof(woort_Value));

    const Gp dst_addr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(lea(dst_addr, ptr(obj_ptr, disp)));

    const Gp src_val = em->load_stack_gp(src);

    /* 与 STORE/POPC 一致：先探测 GC 标记状态。未标记时直接写槽，避免每次都发起调用。 */
    const Label L_fast = em->c->new_label();
    const Label L_end = em->c->new_label();

    const Gp flag_ptr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(flag_ptr, reinterpret_cast<uintptr_t>(&g_woort_mem_gc_marking_state_flag)));
    WOORT_JIT_CODE(cmp(byte_ptr(flag_ptr), 0));
    WOORT_JIT_CODE(je(L_fast));
    {
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_JIT_GC_mixed_write_barrier_value)),
            FuncSignature::build<void, woort_Value*, uint64_t>()));

        invoke_node->set_arg(0, dst_addr);
        invoke_node->set_arg(1, src_val);
    }
    WOORT_JIT_CODE(jmp(L_end));

    WOORT_JIT_CODE(bind(L_fast));
    WOORT_JIT_CODE(mov(qword_ptr(dst_addr), src_val));

    WOORT_JIT_CODE(bind(L_end));
}

void _woort_JIT_Backend_x64_UNPACKVEC(void* emitter, woort_OpcodeCount_t n, woort_OpcodeStack_t vec)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");
    static_assert(sizeof(woort_DynBox_t) == 8, "");

    const Gp gcvec_ptr = em->load_stack_gp(vec);

    const Gp vec_len = em->c->new_gp64();
    WOORT_JIT_CODE(mov(vec_len, qword_ptr(gcvec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_length)))));

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(vec_len, Imm(static_cast<int32_t>(n))));
    WOORT_JIT_CODE(jae(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    if (n != 0)
    {
        const Label L_retry = em->c->new_label();
        WOORT_JIT_CODE(bind(L_retry));

        const Gp new_sp = em->c->new_gp_ptr();
        WOORT_JIT_CODE(mov(new_sp, em->m_sp));
        WOORT_JIT_CODE(sub(new_sp, Imm(static_cast<int32_t>(n * static_cast<int32_t>(sizeof(woort_Value))))));

        const Label L_sok = em->c->new_label();
        WOORT_JIT_CODE(cmp(new_sp, em->m_stack));
        WOORT_JIT_CODE(jae(L_sok));

        em->emit_extern_stack(*em->m_ip, L_retry);

        WOORT_JIT_CODE(bind(L_sok));
        WOORT_JIT_CODE(mov(em->m_sp, new_sp));

        const Gp datas_ptr = em->c->new_gp_ptr();
        WOORT_JIT_CODE(mov(datas_ptr, qword_ptr(gcvec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_datas)))));

        for (woort_OpcodeCount_t i = 0; i < n; ++i)
        {
            const Gp dynbox_val = em->c->new_gp64();
            WOORT_JIT_CODE(mov(dynbox_val, qword_ptr(datas_ptr, static_cast<int32_t>(i * static_cast<int32_t>(sizeof(woort_DynBox_t))))));

            const Gp result = em->c->new_gp64();
            InvokeNode* invoke_node;
            WOORT_JIT_CODE(invoke(
                Out(invoke_node),
                Imm(reinterpret_cast<intptr_t>(_woort_JIT_unbox_dyn_no_check)),
                FuncSignature::build<uint64_t, woort_BoxedValue_t>()));

            invoke_node->set_arg(0, dynbox_val);
            invoke_node->set_ret(0, result);

            WOORT_JIT_CODE(mov(qword_ptr(em->m_sp, static_cast<int32_t>((i + 1) * static_cast<int32_t>(sizeof(woort_Value)))), result));
        }
    }
}

void _woort_JIT_Backend_x64_UNPACKVECX(void* emitter, woort_OpcodeCount_t n, woort_OpcodeStack_t vec)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");
    static_assert(sizeof(woort_DynBox_t) == 8, "");

    const Gp gcvec_ptr = em->load_stack_gp(vec);

    const Gp vec_len = em->c->new_gp64();
    WOORT_JIT_CODE(mov(vec_len, qword_ptr(gcvec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_length)))));

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(vec_len, Imm(static_cast<int32_t>(n))));
    WOORT_JIT_CODE(jae(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    if (n != 0)
    {
        const Label L_retry = em->c->new_label();
        WOORT_JIT_CODE(bind(L_retry));

        const Gp new_sp = em->c->new_gp_ptr();
        WOORT_JIT_CODE(mov(new_sp, em->m_sp));
        WOORT_JIT_CODE(sub(new_sp, Imm(static_cast<int32_t>(n * static_cast<int32_t>(sizeof(woort_Value))))));

        const Label L_sok = em->c->new_label();
        WOORT_JIT_CODE(cmp(new_sp, em->m_stack));
        WOORT_JIT_CODE(jae(L_sok));

        em->emit_extern_stack(*em->m_ip, L_retry);

        WOORT_JIT_CODE(bind(L_sok));
        WOORT_JIT_CODE(mov(em->m_sp, new_sp));

        const Gp datas_ptr = em->c->new_gp_ptr();
        WOORT_JIT_CODE(mov(datas_ptr, qword_ptr(gcvec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_datas)))));

        for (woort_OpcodeCount_t i = 0; i < n; ++i)
        {
            const Gp val = em->c->new_gp64();
            WOORT_JIT_CODE(mov(val, qword_ptr(datas_ptr, static_cast<int32_t>(i * static_cast<int32_t>(sizeof(woort_DynBox_t))))));
            WOORT_JIT_CODE(mov(qword_ptr(em->m_sp, static_cast<int32_t>((i + 1) * static_cast<int32_t>(sizeof(woort_Value)))), val));
        }
    }
}

void _woort_JIT_Backend_x64_UNPACKVECALL(void* emitter, woort_OpcodeStack_t count_dst, woort_OpcodeCount_t n, woort_OpcodeStack_t vec)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");
    static_assert(sizeof(woort_DynBox_t) == 8, "");

    const Gp gcvec_ptr = em->load_stack_gp(vec);

    const Gp vec_len = em->c->new_gp64();
    WOORT_JIT_CODE(mov(vec_len, qword_ptr(gcvec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_length)))));

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(vec_len, Imm(static_cast<int32_t>(n))));
    WOORT_JIT_CODE(jae(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Label L_retry = em->c->new_label();
    WOORT_JIT_CODE(bind(L_retry));

    const Gp byte_count = em->c->new_gp64();
    WOORT_JIT_CODE(mov(byte_count, vec_len));
    WOORT_JIT_CODE(shl(byte_count, 3));

    const Gp new_sp = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(new_sp, em->m_sp));
    WOORT_JIT_CODE(sub(new_sp, byte_count));

    const Label L_sok = em->c->new_label();
    WOORT_JIT_CODE(cmp(new_sp, em->m_stack));
    WOORT_JIT_CODE(jae(L_sok));

    em->emit_extern_stack(*em->m_ip, L_retry);

    WOORT_JIT_CODE(bind(L_sok));
    WOORT_JIT_CODE(mov(em->m_sp, new_sp));

    const Gp datas_ptr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(datas_ptr, qword_ptr(gcvec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_datas)))));

    for (woort_OpcodeCount_t i = 0; i < n; ++i)
    {
        const Gp dynbox_val = em->c->new_gp64();
        WOORT_JIT_CODE(mov(dynbox_val, qword_ptr(datas_ptr, static_cast<int32_t>(i * static_cast<int32_t>(sizeof(woort_DynBox_t))))));

        const Gp result = em->c->new_gp64();
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_JIT_unbox_dyn_no_check)),
            FuncSignature::build<uint64_t, woort_BoxedValue_t>()));

        invoke_node->set_arg(0, dynbox_val);
        invoke_node->set_ret(0, result);

        WOORT_JIT_CODE(mov(qword_ptr(em->m_sp, static_cast<int32_t>((i + 1) * static_cast<int32_t>(sizeof(woort_Value)))), result));
    }

    const Gp remaining = em->c->new_gp64();
    WOORT_JIT_CODE(mov(remaining, vec_len));
    WOORT_JIT_CODE(sub(remaining, Imm(static_cast<int32_t>(n))));

    const Gp rem_bytes = em->c->new_gp64();
    WOORT_JIT_CODE(mov(rem_bytes, remaining));
    WOORT_JIT_CODE(shl(rem_bytes, 3));

    const Gp rem_src = em->c->new_gp_ptr();
    WOORT_JIT_CODE(lea(rem_src, ptr(datas_ptr, static_cast<int32_t>(n * static_cast<int32_t>(sizeof(woort_DynBox_t))))));

    const Gp rem_dst = em->c->new_gp_ptr();
    WOORT_JIT_CODE(lea(rem_dst, ptr(em->m_sp, static_cast<int32_t>((n + 1) * static_cast<int32_t>(sizeof(woort_Value))))));

    {
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(WOORT_JIT_MEMCPY)),
            FuncSignature::build<void, void*, const void*, size_t>()));

        invoke_node->set_arg(0, rem_dst);
        invoke_node->set_arg(1, rem_src);
        invoke_node->set_arg(2, rem_bytes);
    }

    em->store_stack(count_dst, vec_len);
}

void _woort_JIT_Backend_x64_UNPACKVECXALL(void* emitter, woort_OpcodeStack_t count_dst, woort_OpcodeCount_t n, woort_OpcodeStack_t vec)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");
    static_assert(sizeof(woort_DynBox_t) == 8, "");

    const Gp gcvec_ptr = em->load_stack_gp(vec);

    const Gp vec_len = em->c->new_gp64();
    WOORT_JIT_CODE(mov(vec_len, qword_ptr(gcvec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_length)))));

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(vec_len, Imm(static_cast<int32_t>(n))));
    WOORT_JIT_CODE(jae(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));

    const Label L_retry = em->c->new_label();
    WOORT_JIT_CODE(bind(L_retry));

    const Gp byte_count = em->c->new_gp64();
    WOORT_JIT_CODE(mov(byte_count, vec_len));
    WOORT_JIT_CODE(shl(byte_count, 3));

    const Gp new_sp = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(new_sp, em->m_sp));
    WOORT_JIT_CODE(sub(new_sp, byte_count));

    const Label L_sok = em->c->new_label();
    WOORT_JIT_CODE(cmp(new_sp, em->m_stack));
    WOORT_JIT_CODE(jae(L_sok));

    em->emit_extern_stack(*em->m_ip, L_retry);

    WOORT_JIT_CODE(bind(L_sok));
    WOORT_JIT_CODE(mov(em->m_sp, new_sp));

    const Gp datas_ptr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(datas_ptr, qword_ptr(gcvec_ptr, static_cast<int32_t>(offsetof(woort_GCVec_t, m_datas)))));

    const Gp dst_ptr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(lea(dst_ptr, ptr(em->m_sp, static_cast<int32_t>(sizeof(woort_Value)))));

    {
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(WOORT_JIT_MEMCPY)),
            FuncSignature::build<void, void*, const void*, size_t>()));

        invoke_node->set_arg(0, dst_ptr);
        invoke_node->set_arg(1, datas_ptr);
        invoke_node->set_arg(2, byte_count);
    }

    em->store_stack(count_dst, vec_len);
}

void _woort_JIT_Backend_x64_PUSHIDSTRUCT(void* emitter, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Label L_retry = em->c->new_label();
    WOORT_JIT_CODE(bind(L_retry));

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(em->m_sp, em->m_stack));
    WOORT_JIT_CODE(ja(L_ok));

    em->emit_extern_stack(*em->m_ip, L_retry);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp obj_ptr = em->load_stack_gp(obj);

    const int32_t disp =
        WOORT_GCSTRUCT_OFFSETOF_DATAS +
        static_cast<int32_t>(idx) * static_cast<int32_t>(sizeof(woort_Value));

    const Gp field = em->c->new_gp64();
    WOORT_JIT_CODE(mov(field, qword_ptr(obj_ptr, disp)));

    WOORT_JIT_CODE(mov(qword_ptr(em->m_sp), field));
    WOORT_JIT_CODE(sub(em->m_sp, Imm(static_cast<int32_t>(sizeof(woort_Value)))));
}

void _woort_JIT_Backend_x64_PUSHIDSTBOXI(void* emitter, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Label L_retry = em->c->new_label();
    WOORT_JIT_CODE(bind(L_retry));

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(em->m_sp, em->m_stack));
    WOORT_JIT_CODE(ja(L_ok));

    em->emit_extern_stack(*em->m_ip, L_retry);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp obj_ptr = em->load_stack_gp(obj);

    const int32_t disp =
        WOORT_GCSTRUCT_OFFSETOF_DATAS +
        static_cast<int32_t>(idx) * static_cast<int32_t>(sizeof(woort_Value));

    const Gp val = em->c->new_gp64();
    WOORT_JIT_CODE(mov(val, qword_ptr(obj_ptr, disp)));

    const Gp boxed = em->c->new_gp64();
    WOORT_JIT_CODE(mov(boxed, val));
    WOORT_JIT_CODE(shl(boxed, 2));
    WOORT_JIT_CODE(or_(boxed, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_INT))));

    const Gp check = em->c->new_gp64();
    WOORT_JIT_CODE(mov(check, boxed));
    WOORT_JIT_CODE(sar(check, 2));

    const Label L_fit = em->c->new_label();
    WOORT_JIT_CODE(cmp(check, val));
    WOORT_JIT_CODE(je(L_fit));

    {
        const Gp result = em->c->new_gp_ptr();
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_JIT_box_int_ex)),
            FuncSignature::build<woort_BoxedValue_t, woort_Int>()));

        invoke_node->set_arg(0, val);
        invoke_node->set_ret(0, result);

        WOORT_JIT_CODE(mov(boxed, result));
    }

    WOORT_JIT_CODE(bind(L_fit));

    WOORT_JIT_CODE(mov(qword_ptr(em->m_sp), boxed));
    WOORT_JIT_CODE(sub(em->m_sp, Imm(static_cast<int32_t>(sizeof(woort_Value)))));
}

void _woort_JIT_Backend_x64_PUSHIDSTBOXR(void* emitter, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Label L_retry = em->c->new_label();
    WOORT_JIT_CODE(bind(L_retry));

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(em->m_sp, em->m_stack));
    WOORT_JIT_CODE(ja(L_ok));

    em->emit_extern_stack(*em->m_ip, L_retry);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp obj_ptr = em->load_stack_gp(obj);

    const int32_t disp =
        WOORT_GCSTRUCT_OFFSETOF_DATAS +
        static_cast<int32_t>(idx) * static_cast<int32_t>(sizeof(woort_Value));

    const Gp val = em->c->new_gp64();
    WOORT_JIT_CODE(mov(val, qword_ptr(obj_ptr, disp)));

    const Vec xmm_val = em->c->new_xmm_sd();
    WOORT_JIT_CODE(movq(xmm_val, val));

    const Gp bits = em->c->new_gp64();
    WOORT_JIT_CODE(movq(bits, xmm_val));

    const Gp exp_b = em->c->new_gp64();
    WOORT_JIT_CODE(mov(exp_b, bits));
    WOORT_JIT_CODE(shr(exp_b, 61));

    const Gp exp_t = em->c->new_gp64();
    WOORT_JIT_CODE(mov(exp_t, exp_b));
    WOORT_JIT_CODE(shr(exp_t, 1));
    WOORT_JIT_CODE(xor_(exp_b, exp_t));

    const Gp boxed = em->c->new_gp64();

    const Label L_ex = em->c->new_label();
    WOORT_JIT_CODE(test(exp_b, Imm(1)));
    WOORT_JIT_CODE(jz(L_ex));

    {
        const Gp sign = em->c->new_gp64();
        const Gp sign_mask = em->c->new_gp64();
        WOORT_JIT_CODE(mov(sign_mask, Imm(static_cast<int64_t>(0x8000000000000000ULL))));
        WOORT_JIT_CODE(mov(sign, bits));
        WOORT_JIT_CODE(and_(sign, sign_mask));

        const Gp low62 = em->c->new_gp64();
        const Gp low62_mask = em->c->new_gp64();
        WOORT_JIT_CODE(mov(low62_mask, Imm(static_cast<int64_t>(0x3FFFFFFFFFFFFFFFULL))));
        WOORT_JIT_CODE(mov(low62, bits));
        WOORT_JIT_CODE(and_(low62, low62_mask));
        WOORT_JIT_CODE(shl(low62, 1));

        WOORT_JIT_CODE(mov(boxed, sign));
        WOORT_JIT_CODE(or_(boxed, low62));
        WOORT_JIT_CODE(or_(boxed, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_REAL))));
    }

    const Label L_done = em->c->new_label();
    WOORT_JIT_CODE(jmp(L_done));

    WOORT_JIT_CODE(bind(L_ex));
    {
        const Gp result = em->c->new_gp_ptr();
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_JIT_box_real_ex)),
            FuncSignature::build<woort_BoxedValue_t, woort_Real>()));

        invoke_node->set_arg(0, xmm_val);
        invoke_node->set_ret(0, result);

        WOORT_JIT_CODE(mov(boxed, result));
    }

    WOORT_JIT_CODE(bind(L_done));

    WOORT_JIT_CODE(mov(qword_ptr(em->m_sp), boxed));
    WOORT_JIT_CODE(sub(em->m_sp, Imm(static_cast<int32_t>(sizeof(woort_Value)))));
}

void _woort_JIT_Backend_x64_PUSHIDSTBOXB(void* emitter, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Label L_retry = em->c->new_label();
    WOORT_JIT_CODE(bind(L_retry));

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(em->m_sp, em->m_stack));
    WOORT_JIT_CODE(ja(L_ok));

    em->emit_extern_stack(*em->m_ip, L_retry);

    WOORT_JIT_CODE(bind(L_ok));

    const Gp obj_ptr = em->load_stack_gp(obj);

    const int32_t disp =
        WOORT_GCSTRUCT_OFFSETOF_DATAS +
        static_cast<int32_t>(idx) * static_cast<int32_t>(sizeof(woort_Value));

    const Gp val = em->c->new_gp64();
    WOORT_JIT_CODE(mov(val, qword_ptr(obj_ptr, disp)));

    const Gp boxed = em->c->new_gp64();
    WOORT_JIT_CODE(mov(boxed, val));
    WOORT_JIT_CODE(shl(boxed, 3));
    WOORT_JIT_CODE(or_(boxed, Imm(static_cast<int32_t>(WOORT_BOX_VALUE_TYPE_BOOL))));

    WOORT_JIT_CODE(mov(qword_ptr(em->m_sp), boxed));
    WOORT_JIT_CODE(sub(em->m_sp, Imm(static_cast<int32_t>(sizeof(woort_Value)))));
}

void _woort_JIT_Backend_x64_PACKARG(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t skip)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");
    static_assert(sizeof(woort_DynBox_t) == 8, "");

    const Gp sb_3_val = em->load_stack_gp(3);
    const Gp pack_argc = em->c->new_gp64();
    WOORT_JIT_CODE(mov(pack_argc, sb_3_val));
    WOORT_JIT_CODE(sub(pack_argc, Imm(static_cast<int32_t>(skip))));

    /* 实例在数据区分配完成之前不向 GC 注册，不必先写进目的槽保活 */
    const Gp gcvec = em->c->new_gp_ptr();
    {
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(_woort_GCVec_new_sized_for_vm)),
            FuncSignature::build<woort_GCVec_t*, size_t>()));
        invoke_node->set_arg(0, pack_argc);
        invoke_node->set_ret(0, gcvec);
    }

    const Gp datas_ptr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(datas_ptr, qword_ptr(gcvec, static_cast<int32_t>(offsetof(woort_GCVec_t, m_datas)))));

    const Gp src_ptr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(lea(src_ptr, ptr(em->m_sb, static_cast<int32_t>((4 + skip) * static_cast<int32_t>(sizeof(woort_Value))))));

    const Gp byte_count = em->c->new_gp64();
    WOORT_JIT_CODE(mov(byte_count, pack_argc));
    WOORT_JIT_CODE(shl(byte_count, 3));

    {
        InvokeNode* invoke_node;
        WOORT_JIT_CODE(invoke(
            Out(invoke_node),
            Imm(reinterpret_cast<intptr_t>(WOORT_JIT_MEMCPY)),
            FuncSignature::build<void, void*, const void*, size_t>()));
        invoke_node->set_arg(0, datas_ptr);
        invoke_node->set_arg(1, src_ptr);
        invoke_node->set_arg(2, byte_count);
    }

    em->store_stack(dst, gcvec);
}

/* -------------------------------------------------------------------------- */

void _woort_JIT_Backend_x64_ASTORE(void* emitter, woort_OpcodeGlobal_t storage, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const woort_Value* const storage_addr = &em->m_cenv_static_storage[storage];

    const Gp val = em->load_stack_gp(src);

    const Gp storage_ptr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(storage_ptr, reinterpret_cast<uintptr_t>(storage_addr)));
    WOORT_JIT_CODE(mov(qword_ptr(storage_ptr), val));
}

void _woort_JIT_Backend_x64_ALOAD(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeGlobal_t storage)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const woort_Value* const storage_addr = &em->m_cenv_static_storage[storage];

    const Gp storage_ptr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(storage_ptr, reinterpret_cast<uintptr_t>(storage_addr)));

    em->store_stack(dst, qword_ptr(storage_ptr));
}

void _woort_JIT_Backend_x64_CAS(void* emitter, woort_OpcodeGlobal_t storage, woort_OpcodeStack_t desired, woort_OpcodeStack_t expected)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const woort_Value* const storage_addr = &em->m_cenv_static_storage[storage];

    const Gp expected_val = em->load_stack_gp(expected);
    const Gp desired_val = em->load_stack_gp(desired);

    const Gp storage_ptr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(storage_ptr, reinterpret_cast<uintptr_t>(storage_addr)));

    const Gp acc = em->c->new_gp64();
    WOORT_JIT_CODE(mov(acc, expected_val));
    WOORT_JIT_CODE(lock().cmpxchg(qword_ptr(storage_ptr), desired_val, acc));
    em->store_stack(expected, acc);
}

void _woort_JIT_Backend_x64_JIFINITED(void* emitter, woort_OpcodeGlobal_t flag, woort_OpcodeCodeAbs_t target)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const woort_Value* const flag_addr = &em->m_cenv_static_storage[flag];

    const Label target_lbl = em->get_label(em->m_cenv_codes + target);

    const Gp storage_ptr = em->c->new_gp_ptr();
    WOORT_JIT_CODE(mov(storage_ptr, reinterpret_cast<uintptr_t>(flag_addr)));

    const Gp flag_stat = em->c->new_gp64();
    WOORT_JIT_CODE(mov(flag_stat, qword_ptr(storage_ptr)));

    WOORT_JIT_CODE(cmp(flag_stat, Imm(2)));
    WOORT_JIT_CODE(je(target_lbl));

    WOORT_JIT_CODE(test(flag_stat, flag_stat));
    const Label L_spin = em->c->new_label();
    WOORT_JIT_CODE(jne(L_spin));

    const Gp expected = em->c->new_gp64();
    WOORT_JIT_CODE(xor_(expected, expected));
    const Gp desired = em->c->new_gp64();
    WOORT_JIT_CODE(mov(desired, Imm(1)));
    WOORT_JIT_CODE(lock().cmpxchg(qword_ptr(storage_ptr), desired, expected));

    const Label L_init = em->c->new_label();
    WOORT_JIT_CODE(je(L_init));

    WOORT_JIT_CODE(bind(L_spin));
    em->emit_checkpoint(*em->m_ip);
    WOORT_JIT_CODE(mov(flag_stat, qword_ptr(storage_ptr)));
    WOORT_JIT_CODE(cmp(flag_stat, Imm(2)));
    WOORT_JIT_CODE(jne(L_spin));

    WOORT_JIT_CODE(jmp(target_lbl));

    WOORT_JIT_CODE(bind(L_init));
}

void _woort_JIT_Backend_x64_DEBUGTRAP(void* emitter)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    em->emit_failed_fallback(*em->m_ip);
}

void _woort_JIT_Backend_x64_PANICS(void* emitter, woort_OpcodeStack_t src)
{
    (void)src;
    
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    em->emit_failed_fallback(*em->m_ip);
}

void _woort_JIT_Backend_x64_PANICC(void* emitter, woort_OpcodeGlobal_t src)
{
    (void)src;

    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    em->emit_failed_fallback(*em->m_ip);
}

void _woort_JIT_Backend_x64_CHKDIVIL(void* emitter, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp val = em->load_stack_gp(src);

    const Gp min_val = em->c->new_gp64();
    WOORT_JIT_CODE(mov(min_val, Imm(static_cast<int64_t>(INT64_MIN))));

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(cmp(val, min_val));
    WOORT_JIT_CODE(jne(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));
}

void _woort_JIT_Backend_x64_CHKDIVIR(void* emitter, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp val = em->load_stack_gp(src);

    const Label L_fail = em->c->new_label();
    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(test(val, val));
    WOORT_JIT_CODE(jz(L_fail));
    WOORT_JIT_CODE(cmp(val, Imm(-1)));
    WOORT_JIT_CODE(jne(L_ok));

    WOORT_JIT_CODE(bind(L_fail));
    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));
}

void _woort_JIT_Backend_x64_CHKDIVIRZ(void* emitter, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp val = em->load_stack_gp(src);

    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(test(val, val));
    WOORT_JIT_CODE(jnz(L_ok));

    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));
}

void _woort_JIT_Backend_x64_CHKDIVILR(void* emitter, woort_OpcodeStack_t divisor, woort_OpcodeStack_t dividend)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp divisor_val = em->load_stack_gp(divisor);
    const Gp dividend_val = em->load_stack_gp(dividend);

    const Label L_fail = em->c->new_label();
    const Label L_ok = em->c->new_label();
    WOORT_JIT_CODE(test(dividend_val, dividend_val));
    WOORT_JIT_CODE(jz(L_fail));
    WOORT_JIT_CODE(cmp(dividend_val, Imm(-1)));
    WOORT_JIT_CODE(jne(L_ok));

    const Gp min_val = em->c->new_gp64();
    WOORT_JIT_CODE(mov(min_val, Imm(static_cast<int64_t>(INT64_MIN))));
    WOORT_JIT_CODE(cmp(divisor_val, min_val));
    WOORT_JIT_CODE(jne(L_ok));

    WOORT_JIT_CODE(bind(L_fail));
    em->emit_failed_fallback(*em->m_ip);

    WOORT_JIT_CODE(bind(L_ok));
}

/* -------------------------------------------------------------------------- */
/* SUPER：超级指令族                                                          */

void _woort_JIT_Backend_x64_VECLEN(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp vec = em->load_stack_gp(src);
    const Gp result = em->c->new_gp64();
    WOORT_JIT_CODE(mov(result, qword_ptr(vec, static_cast<int32_t>(offsetof(woort_GCVec_t, m_length)))));
    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_MAPLEN(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp map = em->load_stack_gp(src);
    const Gp result = em->c->new_gp64();
    WOORT_JIT_CODE(mov(result, qword_ptr(map, static_cast<int32_t>(offsetof(woort_GCMap_t, m_size)))));
    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_STRLEN(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp str = em->load_stack_gp(src);
    const Gp result = em->c->new_gp64();

    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_string_char_len)),
        FuncSignature::build<woort_Int, const woort_GCString_t*>()));

    invoke_node->set_arg(0, str);
    invoke_node->set_ret(0, result);

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LDEXVECLEN(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeGlobal_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp vec = em->load_global_object_gp(src);
    const Gp result = em->c->new_gp64();
    WOORT_JIT_CODE(mov(result, qword_ptr(vec, static_cast<int32_t>(offsetof(woort_GCVec_t, m_length)))));
    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LDEXMAPLEN(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeGlobal_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp map = em->load_global_object_gp(src);
    const Gp result = em->c->new_gp64();
    WOORT_JIT_CODE(mov(result, qword_ptr(map, static_cast<int32_t>(offsetof(woort_GCMap_t, m_size)))));
    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LDEXSTRLEN(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeGlobal_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp str = em->load_global_object_gp(src);
    const Gp result = em->c->new_gp64();

    InvokeNode* invoke_node;
    WOORT_JIT_CODE(invoke(
        Out(invoke_node),
        Imm(reinterpret_cast<intptr_t>(_woort_JIT_string_char_len)),
        FuncSignature::build<woort_Int, const woort_GCString_t*>()));

    invoke_node->set_arg(0, str);
    invoke_node->set_ret(0, result);

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_VECEMPTY(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp vec = em->load_stack_gp(src);
    const Gp len = em->c->new_gp64();
    const Gp result = em->c->new_gp64();
    WOORT_JIT_CODE(mov(len, qword_ptr(vec, static_cast<int32_t>(offsetof(woort_GCVec_t, m_length)))));
    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(test(len, len));
    WOORT_JIT_CODE(sete(result.r8_lo()));
    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_MAPEMPTY(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp map = em->load_stack_gp(src);
    const Gp len = em->c->new_gp64();
    const Gp result = em->c->new_gp64();
    WOORT_JIT_CODE(mov(len, qword_ptr(map, static_cast<int32_t>(offsetof(woort_GCMap_t, m_size)))));
    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(test(len, len));
    WOORT_JIT_CODE(sete(result.r8_lo()));
    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LDEXVECEMPTY(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeGlobal_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp vec = em->load_global_object_gp(src);
    const Gp len = em->c->new_gp64();
    const Gp result = em->c->new_gp64();
    WOORT_JIT_CODE(mov(len, qword_ptr(vec, static_cast<int32_t>(offsetof(woort_GCVec_t, m_length)))));
    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(test(len, len));
    WOORT_JIT_CODE(sete(result.r8_lo()));
    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LDEXMAPEMPTY(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeGlobal_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp map = em->load_global_object_gp(src);
    const Gp len = em->c->new_gp64();
    const Gp result = em->c->new_gp64();
    WOORT_JIT_CODE(mov(len, qword_ptr(map, static_cast<int32_t>(offsetof(woort_GCMap_t, m_size)))));
    WOORT_JIT_CODE(xor_(result, result));
    WOORT_JIT_CODE(test(len, len));
    WOORT_JIT_CODE(sete(result.r8_lo()));
    em->store_stack(dst, result);
}

/* LDIDSTEX：结构体索引并计算。读取与 LDIDSTRUCT 相同，再与 [SB + src] 做运算后写入 [SB + dst]，
   [SB + dst] = [SB + obj].idx (op) [SB + src]，字段是左操作数。 */
void _woort_JIT_Backend_x64_LDIDSTEXADDI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp obj_ptr = em->load_stack_gp(obj);

    const int32_t disp =
        WOORT_GCSTRUCT_OFFSETOF_DATAS +
        static_cast<int32_t>(idx) * static_cast<int32_t>(sizeof(woort_Value));

    const Gp result = em->c->new_gp64();
    WOORT_JIT_CODE(mov(result, qword_ptr(obj_ptr, disp)));

    WOORT_JIT_CODE(add(result, em->sb_slot(src)));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LDIDSTEXSUBI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp obj_ptr = em->load_stack_gp(obj);

    const int32_t disp =
        WOORT_GCSTRUCT_OFFSETOF_DATAS +
        static_cast<int32_t>(idx) * static_cast<int32_t>(sizeof(woort_Value));

    const Gp result = em->c->new_gp64();
    WOORT_JIT_CODE(mov(result, qword_ptr(obj_ptr, disp)));

    WOORT_JIT_CODE(sub(result, em->sb_slot(src)));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LDIDSTEXMULI(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp obj_ptr = em->load_stack_gp(obj);

    const int32_t disp =
        WOORT_GCSTRUCT_OFFSETOF_DATAS +
        static_cast<int32_t>(idx) * static_cast<int32_t>(sizeof(woort_Value));

    const Gp result = em->c->new_gp64();
    WOORT_JIT_CODE(mov(result, qword_ptr(obj_ptr, disp)));

    WOORT_JIT_CODE(imul(result, em->sb_slot(src)));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_LDIDSTEXADDR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp obj_ptr = em->load_stack_gp(obj);

    const int32_t disp =
        WOORT_GCSTRUCT_OFFSETOF_DATAS +
        static_cast<int32_t>(idx) * static_cast<int32_t>(sizeof(woort_Value));

    const Vec xmm = em->c->new_xmm_sd();

    WOORT_JIT_CODE(movq(xmm, qword_ptr(obj_ptr, disp)));
    WOORT_JIT_CODE(addsd(xmm, em->sb_slot(src)));
    WOORT_JIT_CODE(movq(em->sb_slot(dst), xmm));
}

void _woort_JIT_Backend_x64_LDIDSTEXSUBR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp obj_ptr = em->load_stack_gp(obj);

    const int32_t disp =
        WOORT_GCSTRUCT_OFFSETOF_DATAS +
        static_cast<int32_t>(idx) * static_cast<int32_t>(sizeof(woort_Value));

    const Vec xmm = em->c->new_xmm_sd();

    WOORT_JIT_CODE(movq(xmm, qword_ptr(obj_ptr, disp)));
    WOORT_JIT_CODE(subsd(xmm, em->sb_slot(src)));
    WOORT_JIT_CODE(movq(em->sb_slot(dst), xmm));
}

void _woort_JIT_Backend_x64_LDIDSTEXMULR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeCount_t idx, woort_OpcodeStack_t obj, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    static_assert(sizeof(woort_Value) == 8, "");

    const Gp obj_ptr = em->load_stack_gp(obj);

    const int32_t disp =
        WOORT_GCSTRUCT_OFFSETOF_DATAS +
        static_cast<int32_t>(idx) * static_cast<int32_t>(sizeof(woort_Value));

    const Vec xmm = em->c->new_xmm_sd();

    WOORT_JIT_CODE(movq(xmm, qword_ptr(obj_ptr, disp)));
    WOORT_JIT_CODE(mulsd(xmm, em->sb_slot(src)));
    WOORT_JIT_CODE(movq(em->sb_slot(dst), xmm));
}

/* BIT*：整数位运算，[SB + dst] = [SB + a] op [SB + b]；BITNOT 是 [SB + dst] = ~[SB + src]。
   移位的计数操作数由指令库固定在 CL（kRegPhysId），传虚拟寄存器即可，分配器会把它搬进 rcx；
   移位量由硬件按低 6 位取。 */
void _woort_JIT_Backend_x64_BITOR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp result = em->load_stack_gp(a);

    WOORT_JIT_CODE(or_(result, em->sb_slot(b)));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_BITAND(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp result = em->load_stack_gp(a);

    WOORT_JIT_CODE(and_(result, em->sb_slot(b)));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_BITXOR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp result = em->load_stack_gp(a);

    WOORT_JIT_CODE(xor_(result, em->sb_slot(b)));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_BITNOT(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t src)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp result = em->load_stack_gp(src);

    WOORT_JIT_CODE(not_(result));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_BITSHL(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp result = em->load_stack_gp(a);
    const Gp count = em->load_stack_gp(b);

    WOORT_JIT_CODE(shl(result, count.r8()));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_BITSHR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp result = em->load_stack_gp(a);
    const Gp count = em->load_stack_gp(b);

    WOORT_JIT_CODE(shr(result, count.r8()));

    em->store_stack(dst, result);
}

void _woort_JIT_Backend_x64_BITASHR(void* emitter, woort_OpcodeStack_t dst, woort_OpcodeStack_t a, woort_OpcodeStack_t b)
{
    _woort_JITAsmjitX64Emitter_t* const em = static_cast<_woort_JITAsmjitX64Emitter_t*>(emitter);

    const Gp result = em->load_stack_gp(a);
    const Gp count = em->load_stack_gp(b);

    WOORT_JIT_CODE(sar(result, count.r8()));

    em->store_stack(dst, result);
}

#endif
