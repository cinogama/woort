/*
 * woort_irv2_loop_rotation.c
 *
 * IRv2 的一个插槽：循环旋转（模块层·函数层，在尾递归消除之后、lowering 之前）。开关是 --woort-optimize-loop-rotation。
 *
 * 循环头的指令只有条件的计算时，把回边改成直接回到条件跳转的两边，条件在循环尾再算一遍：
 *
 *   entry → H: c = f(…); cond_br(c, A, B)        entry → H: c = f(…); cond_br(c, A, B)
 *   …                                             …
 *   L: br H                                       L: c' = f'(…); cond_br(c', A, B)
 *
 * 每轮迭代少一条无条件的回边跳转；woolang 的 for / while 循环（条件在循环头）由此与手写 LIR 的
 * 循环（条件在底部）每轮指令数相同。H 里的指令必须可以重算（运算与比较，不会陷入、没有副作用），
 * 结果只在 H 里用（后面的指令、条件、H 出边上的实参）：回边不再经过 H，别处读到的会是上一轮的值。
 * 在 H 里创建的变量读取、H 自己声明的参数，在 L 里换成读 L 末尾的变量、读回边上的实参——那正是
 * 下一轮进 H 时的值；H 用的是在之前块里创建的值（比如循环前读出一次的变量）时照用那个值，
 * 那次读取发生在循环之前，不是每轮重读。在 H 里创建、却在 H 之外用的读取换不了，这样的回边不旋转。
 *
 * 这里只读终结指令的目标与实参。旋转之后 CFG 变了：分析作废重算，下一条回边能不能转看新的支配树。
 * 新的块参数由 lowering 的变量提升补上。
 */

#include "woort.h"

#include "woort_irv2.h"
#include "woort_irv2_cfg.h"
#include "woort_irv2_core.h"
#include "woort_irv2_pipeline.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

/* 可以搬到最后再算一遍的指令：运算、比较与逻辑，INT 转 BOOL 的 cast（与 0 比较），不会陷入、没有副作用 */
static bool _recomputable(const woort_IRv2Op* op)
{
    switch (op->m_kind)
    {
    case WOORT_IRV2_OP_ADD:
    case WOORT_IRV2_OP_SUB:
    case WOORT_IRV2_OP_MUL:
    case WOORT_IRV2_OP_NEG:
    case WOORT_IRV2_OP_CMP:
    case WOORT_IRV2_OP_AND:
    case WOORT_IRV2_OP_OR:
    case WOORT_IRV2_OP_NOT:
        return true;

    case WOORT_IRV2_OP_CAST:
        return op->m_type == WOORT_IRv2_TYPE_BOOL && op->m_a->m_type == WOORT_IRv2_TYPE_INT;

    default:
        return false;
    }
}

typedef struct _woort_IRv2Rotation
{
    const woort_IRv2Block* m_head;          /* 循环头 */
    const woort_IRv2Op* m_back;             /* 回边 latch → head 的终结指令，带着 head 声明的参数的实参 */
    woort_IRv2Block* m_latch;               /* 循环尾：拷贝追加在它后面 */
    /* OPTIONAL */ const woort_IRv2Value* const* m_copies;   /* head 第 k 条指令的结果在 latch 里的拷贝 */

} _woort_IRv2Rotation;

/*
 * head 里用的值，在 latch 里对应什么。别名换成同样类型的别名。NULL 表示出错（不认识的值或 OOM）。
 * 变量读取按读取位置区分：在 head 里创建的是每轮进 head 时的重读，换成 latch 末尾的读取；
 * 在别的块（循环之前）创建的读取只发生过一次，照用那个值。
 */
static const woort_IRv2Value* _at_latch(const _woort_IRv2Rotation* r, const woort_IRv2Value* value)
{
    const woort_IRv2Value* const root = _woort_IRv2_root(value);
    const woort_IRv2Value* mapped = NULL;

    switch (root->m_kind)
    {
    case WOORT_IRv2_VALUE_RESULT:
        mapped = root->m_def_block == r->m_head ? r->m_copies[root->m_def_op] : value;
        break;

    case WOORT_IRv2_VALUE_BLOCK_PARAM:
        /* head 声明的参数：回边上的实参 */
        if (root->m_def_block != r->m_head || root->m_index >= r->m_back->m_argc)
            mapped = value;
        else
            mapped = _woort_IRv2_root(r->m_back->m_args[root->m_index]);
        break;

    case WOORT_IRv2_VALUE_VAR_REF:
        /* 读取位置在 head 里才是下一轮进 head 时的重读 */
        mapped = root->m_def_block == r->m_head
                     ? woort_IRv2_load_var(r->m_latch, (const woort_IRv2Variable*)root->m_extra)
                     : value;
        break;

    default:
        /* 常量、函数参数、捕获值、别的块的参数：latch 里照用 */
        mapped = value;
        break;
    }

    if (mapped == NULL)
        return NULL;

    return value == root ? mapped : woort_IRv2_cast(r->m_latch, mapped, value->m_type);
}

/* 在 latch 里照 op 的样子再算一遍，操作数已经换好 */
static const woort_IRv2Value* _copy_op(
    woort_IRv2Block* latch,
    const woort_IRv2Op* op,
    const woort_IRv2Value* a,
    /* OPTIONAL */ const woort_IRv2Value* b)
{
    switch (op->m_kind)
    {
    case WOORT_IRV2_OP_ADD:
        return woort_IRv2_add(latch, a, b);

    case WOORT_IRV2_OP_SUB:
        return woort_IRv2_sub(latch, a, b);

    case WOORT_IRV2_OP_MUL:
        return woort_IRv2_mul(latch, a, b);

    case WOORT_IRV2_OP_NEG:
        return woort_IRv2_neg(latch, a);

    case WOORT_IRV2_OP_CMP:
        return woort_IRv2_cmp(latch, op->m_predicate, a, b);

    case WOORT_IRV2_OP_AND:
        return woort_IRv2_and(latch, a, b);

    case WOORT_IRV2_OP_OR:
        return woort_IRv2_or(latch, a, b);

    case WOORT_IRV2_OP_CAST:
        /* 只有 INT 转 BOOL 会到这里（_recomputable） */
        return woort_IRv2_cast(latch, a, op->m_type);

    default:
    {
        assert(op->m_kind == WOORT_IRV2_OP_NOT);
        return woort_IRv2_not(latch, a);
    }
    }
}

/*
 * 值在 head 里的使用次数：head 的指令、条件、两条出边上的实参。返回 -1 表示 OOM。
 */
static int _uses_in_head(
    const woort_IRv2Block* head,
    const woort_IRv2Value* value,
    woort_Vector* operands)
{
    int uses = _woort_IRv2_root(head->m_term.m_a) == value;

    for (uint32_t k = 0; k < woort_vector_size(&head->m_ops) && uses >= 0; ++k)
    {
        const int n = _woort_IRv2_count_reads((const woort_IRv2Op*)woort_vector_at(&head->m_ops, k),
            WOORT_IRv2_TERM_NONE, value, operands);
        uses = n < 0 ? -1 : uses + n;
    }

    if (uses < 0)
        return -1;

    for (uint32_t j = 0; j < head->m_term.m_argc; ++j)
        uses += _woort_IRv2_root(head->m_term.m_args[j]) == value;

    for (uint32_t j = 0; j < head->m_term.m_argc2; ++j)
        uses += _woort_IRv2_root(head->m_term.m_args2[j]) == value;

    return uses;
}

/*
 * 每个块里有没有在它里面创建、却在它之外使用的变量读取，按块下标记进 escaping（都先清零）：
 * 扫一遍各块用到的值（指令的操作数、条件、出边上的实参），读到别的块里创建的读取就给那个块打上标记。
 * 旋转回边时循环头里创建的读取得留在头里用（_rotatable）。返回 false 表示 OOM。
 */
static bool _mark_escaping_reads(
    const _woort_IRv2Cfg* cfg,
    bool* escaping,
    woort_Vector* operands)
{
    const woort_IRv2Function* const f = cfg->m_f;

    (void)memset(escaping, 0, woort_vector_size(&f->m_blocks) * sizeof(bool));

    for (uint32_t i = 0; i < woort_vector_size(&f->m_blocks); ++i)
    {
        if (!cfg->m_reach[i])
            continue;

        const woort_IRv2Block* const b = _woort_IRv2_block_at(f, i);

        woort_vector_clear(operands);
        bool ok = true;
        for (size_t k = 0; ok && k < woort_vector_size(&b->m_ops); ++k)
        {
            ok = _woort_IRv2_operands((const woort_IRv2Op*)woort_vector_at(&b->m_ops, k),
                WOORT_IRv2_TERM_NONE, operands);
        }

        ok = ok && _woort_IRv2_operands(&b->m_term, b->m_terminator, operands);
        if (!ok)
            return false;

        for (size_t j = 0; j < woort_vector_size(operands); ++j)
        {
            const woort_IRv2Value* const root =
                *(const woort_IRv2Value* const*)woort_vector_at(operands, j);

            if (root->m_kind == WOORT_IRv2_VALUE_VAR_REF && root->m_def_block != b)
                escaping[root->m_def_block->m_index] = true;
        }
    }

    return true;
}

/*
 * 回边 latch → head 能不能旋转：head 以条件跳转结尾、两边不是它自己也不相同；latch 被 head
 * 支配、以 br 回到 head；head 的指令都可以重算。head 的指令结果、它声明的参数、在它里面创建的变量读取
 * （escaping）只能在 head 里用（指令、条件、出边上的实参）：回边不再经过 head，别处读到的会是进循环
 * 那一轮的值。返回 1 表示可以，0 表示不可以，-1 表示 OOM。
 */
static int _rotatable(
    const _woort_IRv2Cfg* cfg,
    const woort_IRv2Block* head,
    const woort_IRv2Block* latch,
    const bool* escaping,
    woort_Vector* operands)
{
    if (head->m_terminator != WOORT_IRv2_TERM_COND_BR || latch->m_terminator != WOORT_IRv2_TERM_BR ||
        latch->m_term.m_target != head ||
        !_woort_IRv2_cfg_dominates(cfg, head->m_index, latch->m_index) ||
        head->m_term.m_if_true == head || head->m_term.m_if_false == head ||
        head->m_term.m_if_true == head->m_term.m_if_false || escaping[head->m_index])
    {
        return 0;
    }

    int ok = 1;
    for (uint32_t k = 0; ok == 1 && k < woort_vector_size(&head->m_ops); ++k)
    {
        const woort_IRv2Op* const op = (const woort_IRv2Op*)woort_vector_at(&head->m_ops, k);
        if (!_recomputable(op))
            return 0;

        const int uses = _uses_in_head(head, op->m_result, operands);
        if (uses < 0)
            ok = -1;
        else if (uses != (int)op->m_result->m_use_count)
            return 0;
    }

    for (size_t k = 0; ok == 1 && k < woort_vector_size(&head->m_params); ++k)
    {
        const woort_IRv2Value* const param =
            *(const woort_IRv2Value* const*)woort_vector_at(&head->m_params, k);

        const int uses = _uses_in_head(head, param, operands);
        if (uses < 0)
            ok = -1;
        else if (uses != (int)param->m_use_count)
            return 0;
    }

    return ok;
}

/* 旋转一条回边：latch 的 br head 换成「head 的指令的拷贝 + cond_br(head 的两边)」 */
static bool _rotate(
    woort_IRv2Block* head,
    woort_IRv2Block* latch)
{
    const size_t count = woort_vector_size(&head->m_ops);
    const size_t arg_count = (size_t)head->m_term.m_argc + head->m_term.m_argc2;

    /* 拷贝的结果，之后是两边上映射过的实参 */
    const woort_IRv2Value** const block =
        (const woort_IRv2Value**)malloc((count + arg_count + 1) * sizeof(const woort_IRv2Value*));
    if (block == NULL)
        return false;

    const woort_IRv2Value** const copies = block;
    const woort_IRv2Value** const mapped = block + count;

    /* 回边原来的实参不再使用（映射还要读它们，数组等映射完再放掉） */
    for (uint32_t k = 0; k < latch->m_term.m_argc; ++k)
        --((woort_IRv2Value*)_woort_IRv2_root(latch->m_term.m_args[k]))->m_use_count;

    /* 拿掉终结指令，拷贝追加在 latch 的指令后面 */
    latch->m_terminator = WOORT_IRv2_TERM_NONE;

    const _woort_IRv2Rotation r = { head, &latch->m_term, latch, copies };
    const woort_IRv2Op* const ops = (const woort_IRv2Op*)head->m_ops.m_data;
    bool ok = true;

    for (size_t k = 0; ok && k < count; ++k)
    {
        const woort_IRv2Value* const a = _at_latch(&r, ops[k].m_a);
        const woort_IRv2Value* const b = ops[k].m_b != NULL ? _at_latch(&r, ops[k].m_b) : NULL;

        ok = a != NULL && (ops[k].m_b == NULL || b != NULL);
        copies[k] = ok ? _copy_op(latch, &ops[k], a, b) : NULL;
        ok = ok && copies[k] != NULL;

        if (ok)
            ((woort_IRv2Op*)woort_vector_at(&latch->m_ops, copies[k]->m_def_op))->m_srcloc = ops[k].m_srcloc;
    }

    const woort_IRv2Value* const cond = ok ? _at_latch(&r, head->m_term.m_a) : NULL;

    size_t n = 0;
    for (uint32_t j = 0; ok && j < head->m_term.m_argc; ++j)
        ok = (mapped[n++] = _at_latch(&r, head->m_term.m_args[j])) != NULL;

    for (uint32_t j = 0; ok && j < head->m_term.m_argc2; ++j)
        ok = (mapped[n++] = _at_latch(&r, head->m_term.m_args2[j])) != NULL;

    /* cond_br 把实参拷走，回边原来的实参数组在这里放掉 */
    free((void*)latch->m_term.m_args);

    ok = ok && cond != NULL &&
        woort_IRv2_cond_br(latch, cond, head->m_term.m_if_true, mapped, head->m_term.m_argc,
            head->m_term.m_if_false, mapped + head->m_term.m_argc, head->m_term.m_argc2);

    free(block);

    if (ok)
        latch->m_term.m_srcloc = head->m_term.m_srcloc;

    return ok;
}

/*
 * 对每个循环头、每条回边试一次——头按块的下标，同一个头的回边按尾块的下标；旋转之后 CFG 变了，
 * 分析重算之后再找。回边旋转之后就不再是 br，所以总会停。返回 1 表示旋转过，0 表示没有可旋转的回边，
 * -1 表示 OOM。
 */
static int _rotate_loops(
    const woort_IRv2Function* f,
    _woort_IRv2Cfg* cfg)
{
    const uint32_t blocks = (uint32_t)woort_vector_size(&f->m_blocks);

    woort_Vector operands;
    woort_vector_init(&operands, sizeof(const woort_IRv2Value*));

    /*
     * 各块里创建、却在块外使用的变量读取。旋转只在尾块里新建读取，它们都用在尾块里，
     * 所以标记算一次就够；旋转让某个读取不再越出所在块时标记偏保守，只是少转一条回边。
     */
    bool* const escaping = (bool*)calloc(blocks, sizeof(bool));

    /*
     * 以 br 结尾的块按目标归并：先数每个目标的块数（记在 start[t + 2]），块数不随旋转变。
     * 前缀和之后 start[t + 1] 是目标 t 的第一块在 latches 里的位置。
     */
    uint32_t* const start = (uint32_t*)calloc((size_t)blocks + 2, sizeof(uint32_t));
    uint32_t* const latches = (uint32_t*)malloc(((size_t)blocks + 1) * sizeof(uint32_t));

    int result = escaping != NULL && start != NULL && latches != NULL &&
        _mark_escaping_reads(cfg, escaping, &operands) ? 0 : -1;
    bool again = true;

    while (result >= 0 && again)
    {
        again = false;

        (void)memset(start, 0, ((size_t)blocks + 2) * sizeof(uint32_t));
        for (uint32_t p = 0; p < blocks; ++p)
        {
            const woort_IRv2Block* const b = _woort_IRv2_block_at(f, p);
            if (cfg->m_reach[p] && b->m_terminator == WOORT_IRv2_TERM_BR)
                ++start[b->m_term.m_target->m_index + 2];
        }

        for (uint32_t i = 1; i <= blocks + 1; ++i)
            start[i] += start[i - 1];

        /* 填的时候 start[t + 1] 往后走：填完之后跳到 t 的块是 latches[start[t] .. start[t + 1]) */
        uint32_t* const cursor = start + 1;
        for (uint32_t p = 0; p < blocks; ++p)
        {
            const woort_IRv2Block* const b = _woort_IRv2_block_at(f, p);
            if (cfg->m_reach[p] && b->m_terminator == WOORT_IRv2_TERM_BR)
                latches[cursor[b->m_term.m_target->m_index]++] = p;
        }

        for (uint32_t i = 0; i < blocks && result >= 0 && !again; ++i)
        {
            if (!cfg->m_reach[i])
                continue;

            woort_IRv2Block* const head = _woort_IRv2_block_at(f, i);

            for (uint32_t k = start[i]; k < start[i + 1] && result >= 0 && !again; ++k)
            {
                woort_IRv2Block* const latch = _woort_IRv2_block_at(f, latches[k]);

                const int rotatable = _rotatable(cfg, head, latch, escaping, &operands);
                if (rotatable < 0)
                {
                    result = -1;
                    break;
                }

                if (rotatable == 0)
                    continue;

                if (!_rotate(head, latch))
                {
                    result = -1;
                    break;
                }

                result = 1;
                again = true;
            }
        }

        if (result >= 0 && again)
        {
            _woort_IRv2_cfg_invalidate(cfg, _WOORT_IRV2_ANALYSIS_ALL);
            if (!_woort_IRv2_cfg_ensure(cfg, _WOORT_IRV2_ANALYSIS_ALL))
                result = -1;
        }
    }

    free(latches);
    free(start);
    free(escaping);
    woort_vector_deinit(&operands);
    return result;
}

WOORT_NODISCARD bool _woort_IRv2_rotate_loops(
    woort_IRv2Function* f,
    _woort_IRv2Cfg* cfg,
    bool* out_changed)
{
    *out_changed = false;

    const int rotated = _rotate_loops(f, cfg);
    *out_changed = rotated > 0;
    return rotated >= 0;
}
