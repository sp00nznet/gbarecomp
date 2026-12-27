#include "gba/translate.h"
#include "gba/disasm.h"
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

/* ---- Saved-LR returns (BX through a register that holds the entry LR) ----
 *
 * Code that keeps the caller's return address in a scratch register across
 * calls (`MOV r12, lr` ... `BL x` ... `BX r12`; the m4a sound driver in
 * Advance Wars 2 does this) returns to its caller through that BX. The
 * THUMB_BX/ARM_BX translation recognises BX lr, POP+BX and MOV lr,pc+BX,
 * but not this shape, and falls through to `cpu_bx(rN); return;`, the
 * call-dispatch path. cpu_bx only dispatches function entry addresses, so
 * a mid-function return address misses bx_table and falls into the ROM
 * interpreter, which runs the caller's continuation and leaves a
 * mismatched g_ret; the caller's RECOMP_CALLED then unwinds the whole C
 * stack (Advance Wars 2's main loop returned at frame 48).
 *
 * scan_saved_lr_returns is a forward must-dataflow over the function's
 * blocks. The state is the set of registers that hold the LR the function
 * was entered with: {lr} at the entry, empty at a longjmp landing. An
 * unconditional MOV rN, lr adds rN if lr is in the set and removes it
 * otherwise; any other write to a register removes it; a call (BL, or a
 * PC write right after MOV lr, pc) also removes r0-r3 and lr. Where paths
 * join the sets are intersected. A BX rN (other than BX lr) is a return
 * when rN is in the set on every path from the entry to that BX. The
 * edges are the blocks' recorded successors, the targets of their branch
 * instructions and jump tables, and the next block in emission order (the
 * generated C runs into it when a block ends without a goto or return), so
 * they include every way the emitted function moves between its labels.
 *
 * Callees are not analysed. Under the AAPCS a callee may change r0-r3,
 * r12 and lr; a call removes r0-r3 and lr but keeps r12. The idiom above
 * depends on the callee preserving r12 (compiled code never keeps a value
 * in r12 across a call), so code that has it is code written against that
 * assumption. A callee that did change r12 would turn what is today a
 * cpu_bx dispatch into a return to an address the caller does not expect. */

/* The block whose start == addr, or NULL. Blocks are sorted by start before
 * translation; on duplicate starts the first in array order wins, like the
 * linear scans elsewhere in this file. */
static const BasicBlock* saved_lr_find_block(const AnalysisCtx* an, u32 addr) {
    int lo = 0, hi = an->num_blocks - 1, found = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        u32 s = an->blocks[mid].start;
        if (s == addr) { found = mid; break; }
        if (s < addr) lo = mid + 1;
        else hi = mid - 1;
    }
    if (found < 0) return NULL;
    while (found > 0 && an->blocks[found - 1].start == addr) found--;
    return &an->blocks[found];
}

/* Registers written by a Thumb instruction (bits 0..15). */
static u32 thumb_writes_mask(const ThumbInsn* insn) {
    u32 m = 0;
    switch (insn->type) {
    case THUMB_MOVE_SHIFTED:
    case THUMB_ADD_SUB:
        m |= 1u << insn->rd;
        break;
    case THUMB_MOV_CMP_ADD_SUB_IMM:
        /* the decoder keeps the op in alu_op (CMP as THUMB_ALU_CMP);
         * CMP writes no register */
        if (insn->alu_op != THUMB_ALU_CMP) m |= 1u << insn->rd;
        break;
    case THUMB_ALU_OPS:
        /* TST/CMP/CMN only set flags; every other ALU op writes Rd */
        if (insn->alu_op != THUMB_ALU_TST && insn->alu_op != THUMB_ALU_CMP &&
            insn->alu_op != THUMB_ALU_CMN)
            m |= 1u << insn->rd;
        break;
    case THUMB_HI_REG_OPS:
        if (insn->hi_op == THUMB_HI_ADD || insn->hi_op == THUMB_HI_MOV) {
            if (insn->rd == REG_PC) m |= 1u << REG_PC;
            else m |= 1u << insn->rd;
        }
        break;
    case THUMB_BX:
        m |= 1u << REG_PC;
        break;
    case THUMB_PC_REL_LOAD:
    case THUMB_LOAD_ADDR:
        m |= 1u << insn->rd;
        break;
    case THUMB_LOAD_STORE_REG:
    case THUMB_LOAD_STORE_SIGN:
    case THUMB_LOAD_STORE_IMM:
    case THUMB_LOAD_STORE_HALF:
    case THUMB_SP_REL_LOAD_STORE:
        if (insn->is_load) m |= 1u << insn->rd;
        break;
    case THUMB_ADD_SP:
        m |= 1u << REG_SP;
        break;
    case THUMB_PUSH_POP:
        m |= 1u << REG_SP;
        if (insn->is_load) {
            for (int i = 0; i < 8; i++)
                if (insn->rlist & (1u << i)) m |= 1u << i;
            if (insn->pc_or_lr) m |= 1u << REG_PC;
        }
        break;
    case THUMB_MULTI_LOAD_STORE:
        m |= 1u << insn->rs;   /* base register write-back */
        if (insn->is_load) {
            for (int i = 0; i < 8; i++)
                if (insn->rlist & (1u << i)) m |= 1u << i;
        }
        break;
    case THUMB_SWI:
        /* BIOS SWI results land in the argument/return registers */
        m |= (1u << REG_R0) | (1u << REG_R1) | (1u << REG_R2) | (1u << REG_R3);
        break;
    case THUMB_COND_BRANCH:
    case THUMB_BRANCH:
    case THUMB_LONG_BRANCH:
    case THUMB_UNDEFINED:
        break;
    default:
        break;
    }
    return m;
}

/* Registers written by an ARM instruction (bits 0..15). */
static u32 arm_writes_mask(const ArmInsn* insn) {
    u32 m = 0;
    switch (insn->type) {
    case ARM_AND: case ARM_EOR: case ARM_SUB: case ARM_RSB:
    case ARM_ADD: case ARM_ADC: case ARM_SBC: case ARM_RSC:
    case ARM_ORR: case ARM_MOV: case ARM_BIC: case ARM_MVN:
        m |= 1u << insn->rd;
        break;
    case ARM_TST: case ARM_TEQ: case ARM_CMP: case ARM_CMN:
        break;   /* flags only */
    case ARM_MUL: case ARM_MLA:
        m |= 1u << insn->rd;
        break;
    case ARM_UMULL: case ARM_UMLAL: case ARM_SMULL: case ARM_SMLAL:
        m |= (1u << insn->rd) | (1u << insn->rn);  /* RdLo / RdHi */
        break;
    case ARM_B:
        break;
    case ARM_BL:
        m |= 1u << REG_LR;
        break;
    case ARM_BX:
        m |= 1u << REG_PC;
        break;
    case ARM_LDR: case ARM_LDRH: case ARM_LDRSB: case ARM_LDRSH:
        m |= 1u << insn->rd;
        /* LDR updates the base register with write-back, and the emitted
         * post-indexed form always updates it */
        if (insn->type == ARM_LDR && (!insn->p || insn->w))
            m |= 1u << insn->rn;
        break;
    case ARM_STR:
        if (!insn->p || insn->w) m |= 1u << insn->rn;
        break;
    case ARM_STRH:
        break;   /* emitted halfword stores never write the base back */
    case ARM_LDM:
        for (int i = 0; i < 16; i++)
            if (insn->reg_list & (1u << i)) m |= 1u << i;
        if (insn->w) m |= 1u << insn->rn;
        break;
    case ARM_STM:
        if (insn->w) m |= 1u << insn->rn;
        break;
    case ARM_SWP: case ARM_SWPB:
        m |= 1u << insn->rd;
        break;
    case ARM_MRS:
        m |= 1u << insn->rd;
        break;
    case ARM_MSR:
        break;
    case ARM_SWI:
        m |= (1u << REG_R0) | (1u << REG_R1) | (1u << REG_R2) | (1u << REG_R3);
        break;
    case ARM_UNDEFINED:
        break;
    default:
        break;
    }
    return m;
}

/* Registers a call may change, as far as this scan assumes (see above) */
#define SAVED_LR_CALL_CLOBBER (0xFu | (1u << REG_LR))

typedef struct { u32* v; int n, cap; } SavedLrList;

static void saved_lr_list_add(SavedLrList* l, u32 x) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 16;
        l->v = (u32*)realloc(l->v, (size_t)l->cap * sizeof(u32));
    }
    l->v[l->n++] = x;
}

static int saved_lr_cmp(const void* a, const void* b) {
    u32 x = *(const u32*)a, y = *(const u32*)b;
    return x < y ? -1 : x > y;
}

/* Index of addr in the function's sorted, duplicate-free block list, or -1 */
static int saved_lr_local_index(const u32* blocks, int nblocks, u32 addr) {
    int lo = 0, hi = nblocks - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (blocks[mid] == addr) return mid;
        if (blocks[mid] < addr) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

/* Run one block from state s (bit n = rn holds the entry LR) and return
 * the state at its end. With `ret`/`other` set, note each BX rN (rN != lr)
 * in `ret` when rN holds the entry LR there, else in `other`. With
 * `targets` set, collect the targets of the block's branch instructions. */
static u32 saved_lr_walk(const TranslateCtx* ctx, const BasicBlock* bb, u32 s,
                         SavedLrList* ret, SavedLrList* other, SavedLrList* targets) {
    if (bb->mode == CODE_ARM) {
        for (u32 addr = bb->start; addr < bb->end; addr += 4) {
            ArmInsn insn = arm_decode(rom_read32(ctx->rom, addr));
            bool after_mov_lr_pc = addr >= 4 && rom_read32(ctx->rom, addr - 4) == 0xE1A0E00Fu;
            if (ret && insn.type == ARM_BX && insn.rm != REG_LR) {
                if ((s & (1u << insn.rm)) && !after_mov_lr_pc) saved_lr_list_add(ret, addr);
                else saved_lr_list_add(other, addr);
            }
            if (targets && insn.type == ARM_B)
                saved_lr_list_add(targets, addr + 8 + (u32)insn.branch_offset);
            if (insn.type == ARM_MOV && insn.cond == COND_AL &&
                insn.rd != REG_PC && insn.rd != REG_LR && !insn.i &&
                insn.rm == REG_LR && insn.shift_type == SHIFT_LSL &&
                insn.shift_amount == 0 && !insn.shift_reg) {
                if (s & (1u << REG_LR)) s |= 1u << insn.rd;
                else s &= ~(1u << insn.rd);
            } else if (insn.type == ARM_BL) {
                s &= ~SAVED_LR_CALL_CLOBBER;
            } else {
                u32 w = arm_writes_mask(&insn);
                if ((w & (1u << REG_PC)) && after_mov_lr_pc) w |= SAVED_LR_CALL_CLOBBER;
                s &= ~w;
            }
        }
    } else {
        for (u32 addr = bb->start; addr < bb->end; addr += 2) {
            ThumbInsn insn = thumb_decode(rom_read16(ctx->rom, addr));
            bool after_mov_lr_pc = addr >= 2 && rom_read16(ctx->rom, addr - 2) == 0x46FE;
            if (ret && insn.type == THUMB_BX && insn.rs != REG_LR) {
                if ((s & (1u << insn.rs)) && !after_mov_lr_pc) saved_lr_list_add(ret, addr);
                else saved_lr_list_add(other, addr);
            }
            if (targets && (insn.type == THUMB_COND_BRANCH || insn.type == THUMB_BRANCH))
                saved_lr_list_add(targets, addr + 4 + (u32)insn.offset);
            if (insn.type == THUMB_HI_REG_OPS && insn.hi_op == THUMB_HI_MOV &&
                insn.rd != REG_PC && insn.rd != REG_LR && insn.rs == REG_LR) {
                if (s & (1u << REG_LR)) s |= 1u << insn.rd;
                else s &= ~(1u << insn.rd);
            } else if (insn.type == THUMB_LONG_BRANCH) {
                /* both halves write LR; the second one makes the call */
                s &= insn.is_suffix ? ~SAVED_LR_CALL_CLOBBER : ~(1u << REG_LR);
            } else {
                u32 w = thumb_writes_mask(&insn);
                if ((w & (1u << REG_PC)) && after_mov_lr_pc) w |= SAVED_LR_CALL_CLOBBER;
                s &= ~w;
            }
        }
    }
    return s;
}

/* Fill ctx->saved_lr_bx with the sorted addresses of the BX instructions
 * that return through a register holding the entry LR (see above). Needs
 * ctx->setjmp_resume. `blocks` is the sorted, duplicate-free block list. */
static void scan_saved_lr_returns(TranslateCtx* ctx, const u32* blocks, int nblocks, u32 entry) {
    ctx->saved_lr_bx = NULL;
    ctx->num_saved_lr_bx = 0;
    int e = saved_lr_local_index(blocks, nblocks, entry);
    if (e < 0) return;   /* the C body then starts at another block: no claim */

    const BasicBlock** bbs = (const BasicBlock**)malloc((size_t)nblocks * sizeof(*bbs));
    u32* in = (u32*)malloc((size_t)nblocks * sizeof(u32));
    bool* seen = (bool*)calloc((size_t)nblocks, sizeof(bool));
    bool* queued = (bool*)calloc((size_t)nblocks, sizeof(bool));
    int* work = (int*)malloc((size_t)nblocks * sizeof(int));
    int nwork = 0;
    for (int i = 0; i < nblocks; i++) bbs[i] = saved_lr_find_block(ctx->analysis, blocks[i]);

    /* Seeds: the entry with {lr}; a longjmp landing with nothing known */
    int resume = ctx->setjmp_resume
        ? saved_lr_local_index(blocks, nblocks, ctx->setjmp_resume & ~1u) : -1;
    in[e] = e == resume ? 0 : 1u << REG_LR;
    seen[e] = queued[e] = true;
    work[nwork++] = e;
    if (resume >= 0 && resume != e) {
        in[resume] = 0;
        seen[resume] = queued[resume] = true;
        work[nwork++] = resume;
    }

    /* The jump tables whose branch lies in this function's address span */
    SavedLrList jts = {0}, targets = {0};
    u32 lo = 0xFFFFFFFFu, hi = 0;
    for (int i = 0; i < nblocks; i++)
        if (bbs[i]) {
            if (bbs[i]->start < lo) lo = bbs[i]->start;
            if (bbs[i]->end > hi) hi = bbs[i]->end;
        }
    for (int t = 0; t < ctx->analysis->num_jump_tables; t++)
        if (ctx->analysis->jump_tables[t].branch_addr >= lo &&
            ctx->analysis->jump_tables[t].branch_addr < hi)
            saved_lr_list_add(&jts, (u32)t);

    while (nwork > 0) {
        int i = work[--nwork];
        queued[i] = false;
        if (!bbs[i]) continue;
        targets.n = 0;
        u32 out = saved_lr_walk(ctx, bbs[i], in[i], NULL, NULL, &targets);
        for (int s = 0; s < bbs[i]->num_successors; s++)
            saved_lr_list_add(&targets, bbs[i]->successors[s]);
        for (int t = 0; t < jts.n; t++) {
            const JumpTable* jt = &ctx->analysis->jump_tables[jts.v[t]];
            if (jt->branch_addr < bbs[i]->start || jt->branch_addr >= bbs[i]->end) continue;
            for (int k = 0; k < jt->num_entries; k++) saved_lr_list_add(&targets, jt->targets[k]);
        }
        for (int k = -1; k < targets.n; k++) {
            int j = k < 0 ? (i + 1 < nblocks ? i + 1 : -1)
                          : saved_lr_local_index(blocks, nblocks, targets.v[k]);
            if (j < 0) continue;
            u32 nv = seen[j] ? in[j] & out : out;
            if (seen[j] && nv == in[j]) continue;
            in[j] = nv;
            seen[j] = true;
            if (!queued[j]) { queued[j] = true; work[nwork++] = j; }
        }
    }

    /* A BX counts only if every copy of it (blocks can overlap) qualifies;
     * blocks no path reaches are noted with nothing known */
    SavedLrList ret = {0}, other = {0};
    for (int i = 0; i < nblocks; i++)
        if (bbs[i]) saved_lr_walk(ctx, bbs[i], seen[i] ? in[i] : 0, &ret, &other, NULL);
    if (ret.n > 1) qsort(ret.v, (size_t)ret.n, sizeof(u32), saved_lr_cmp);
    if (other.n > 1) qsort(other.v, (size_t)other.n, sizeof(u32), saved_lr_cmp);
    int n = 0;
    for (int i = 0, o = 0; i < ret.n; i++) {
        while (o < other.n && other.v[o] < ret.v[i]) o++;
        if (o < other.n && other.v[o] == ret.v[i]) continue;
        if (n > 0 && ret.v[n - 1] == ret.v[i]) continue;
        ret.v[n++] = ret.v[i];
    }
    if (n > 0) {
        ctx->saved_lr_bx = ret.v;
        ctx->num_saved_lr_bx = n;
    } else {
        free(ret.v);
    }
    free(other.v);
    free(targets.v);
    free(jts.v);
    free(work);
    free(queued);
    free(seen);
    free(in);
    free(bbs);
}

/* Is the BX at addr a saved-LR return (see scan_saved_lr_returns)? */
static bool is_saved_lr_return(const TranslateCtx* ctx, u32 addr) {
    return saved_lr_local_index(ctx->saved_lr_bx, ctx->num_saved_lr_bx, addr) >= 0;
}
/* ---- Goto target validation ---- */

/* Check if target address is a block owned by the current function */
static bool is_local_label(TranslateCtx* ctx, u32 addr) {
    for (int i = 0; i < ctx->num_local_blocks; i++) {
        if (ctx->local_blocks[i] == addr) return true;
    }
    return false;
}

/* Emit a goto or tail-call depending on whether the target is local */
/* True if `addr` lies inside one of the blocks of the function being translated */
static bool local_code_contains(TranslateCtx* ctx, u32 addr) {
    for (int i = 0; i < ctx->num_local_blocks; i++) {
        int lo = 0, hi = ctx->analysis->num_blocks - 1;
        while (lo <= hi) {   /* exact start lookup */
            int mid = (lo + hi) / 2;
            const BasicBlock* m = &ctx->analysis->blocks[mid];
            if (m->start == ctx->local_blocks[i]) {
                if (addr >= m->start && addr < m->end) return true;
                break;
            }
            if (m->start < ctx->local_blocks[i]) lo = mid + 1; else hi = mid - 1;
        }
    }
    return false;
}

static void emit_goto_or_tailcall(TranslateCtx* ctx, u32 target) {
    if (is_local_label(ctx, target)) {
        for (int i = 0; i < ctx->indent; i++) fprintf(ctx->out, "    ");
        fprintf(ctx->out, "goto label_%08X;\n", target);
    } else {
        /* Target is in a different function - emit tail call */
        for (int i = 0; i < ctx->indent; i++) fprintf(ctx->out, "    ");
        fprintf(ctx->out, "func_%08X(); return; /* tail branch */\n", target);
    }
}

/* Emit a conditional goto or tail-call */
static void emit_cond_goto_or_tailcall(TranslateCtx* ctx, const char* cond, u32 target) {
    if (is_local_label(ctx, target)) {
        for (int i = 0; i < ctx->indent; i++) fprintf(ctx->out, "    ");
        fprintf(ctx->out, "if (%s) goto label_%08X;\n", cond, target);
    } else {
        for (int i = 0; i < ctx->indent; i++) fprintf(ctx->out, "    ");
        fprintf(ctx->out, "if (%s) { func_%08X(); return; } /* tail branch */\n", cond, target);
    }
}

/* ---- Output helpers ---- */

static void emit(TranslateCtx* ctx, const char* fmt, ...) {
    for (int i = 0; i < ctx->indent; i++) fprintf(ctx->out, "    ");
    va_list args;
    va_start(args, fmt);
    vfprintf(ctx->out, fmt, args);
    va_end(args);
    fprintf(ctx->out, "\n");
}

/* setjmp, as newlib's ARM one starts: STMIA r0!, {.., lr}, possibly behind
 * a Thumb BX pc veneer and a B */
static bool is_setjmp(TranslateCtx* ctx, u32 target) {
    if (!(target & 1) && rom_read16(ctx->rom, target) == 0x4778)   /* BX pc */
        target = (target + 4) & ~3u;
    u32 w = rom_read32(ctx->rom, target);
    if ((w & 0xFF000000u) == 0xEA000000u)   /* B */
        w = rom_read32(ctx->rom, target + 8 + (u32)((s32)(w << 8) >> 6));
    return (w & 0xFFFF4000u) == 0xE8A04000u;
}

/* After a call: a return to somewhere else unwinds (RECOMP_CALLED), except
 * a longjmp back to this function's setjmp call, which lands on that
 * continuation wherever the function is now (all state is in r[]) */
static void emit_called(TranslateCtx* ctx, u32 retaddr) {
    if (ctx->setjmp_resume && is_local_label(ctx, ctx->setjmp_resume & ~1u))
        emit(ctx, "if (!((g_ret ^ 0x%08Xu) & ~1u)) { g_ret = 0; goto label_%08X; } /* longjmp */",
             ctx->setjmp_resume, ctx->setjmp_resume & ~1u);
    emit(ctx, "RECOMP_CALLED(0x%08Xu);", retaddr);
}

static void emit_raw(TranslateCtx* ctx, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vfprintf(ctx->out, fmt, args);
    va_end(args);
}

static void emit_comment(TranslateCtx* ctx, const char* fmt, ...) {
    for (int i = 0; i < ctx->indent; i++) fprintf(ctx->out, "    ");
    fprintf(ctx->out, "/* ");
    va_list args;
    va_start(args, fmt);
    vfprintf(ctx->out, fmt, args);
    va_end(args);
    fprintf(ctx->out, " */\n");
}

/* ---- Condition code generation ---- */

static const char* cond_to_c(ArmCondition cond) {
    switch (cond) {
        case COND_EQ: return "CPU_Z";
        case COND_NE: return "!CPU_Z";
        case COND_CS: return "CPU_C";
        case COND_CC: return "!CPU_C";
        case COND_MI: return "CPU_N";
        case COND_PL: return "!CPU_N";
        case COND_VS: return "CPU_V";
        case COND_VC: return "!CPU_V";
        case COND_HI: return "(CPU_C && !CPU_Z)";
        case COND_LS: return "(!CPU_C || CPU_Z)";
        case COND_GE: return "(CPU_N == CPU_V)";
        case COND_LT: return "(CPU_N != CPU_V)";
        case COND_GT: return "(!CPU_Z && CPU_N == CPU_V)";
        case COND_LE: return "(CPU_Z || CPU_N != CPU_V)";
        case COND_AL: return NULL; /* unconditional */
        case COND_NV: return "0";  /* never */
    }
    return "0";
}

/* Register name for C code: r[0] through r[15] */
static const char* reg_c(u8 reg) {
    static const char* names[] = {
        "r[0]",  "r[1]",  "r[2]",  "r[3]",
        "r[4]",  "r[5]",  "r[6]",  "r[7]",
        "r[8]",  "r[9]",  "r[10]", "r[11]",
        "r[12]", "r[13]", "r[14]", "r[15]",
    };
    if (reg > 15) return "r[0]";
    return names[reg];
}

/* Safe shift helpers - avoid C undefined behavior for shift >= 32.
 * ARM defines: LSL >= 32 = 0, LSR >= 32 = 0, ASR >= 32 = sign-fill.
 * These are emitted as inline helpers in the runtime header. */

/* Emit operand2 as C expression (written to a buffer) */
static void operand2_to_c(const ArmInsn* insn, char* buf, size_t size) {
    if (insn->i) {
        snprintf(buf, size, "0x%Xu", insn->imm);
    } else {
        if (insn->shift_reg) {
            /* Register-specified shift amount - can be 0-255 */
            switch (insn->shift_type) {
                case SHIFT_LSL:
                    snprintf(buf, size, "arm_lsl(%s, %s & 0xFF)",
                             reg_c(insn->rm), reg_c(insn->rs));
                    break;
                case SHIFT_LSR:
                    snprintf(buf, size, "arm_lsr(%s, %s & 0xFF)",
                             reg_c(insn->rm), reg_c(insn->rs));
                    break;
                case SHIFT_ASR:
                    snprintf(buf, size, "arm_asr(%s, %s & 0xFF)",
                             reg_c(insn->rm), reg_c(insn->rs));
                    break;
                case SHIFT_ROR:
                    snprintf(buf, size, "ROR32(%s, %s & 0xFF)",
                             reg_c(insn->rm), reg_c(insn->rs));
                    break;
            }
        } else if (insn->shift_amount == 0 && insn->shift_type == SHIFT_LSL) {
            /* LSL #0 = no shift */
            snprintf(buf, size, "%s", reg_c(insn->rm));
        } else {
            /* Immediate shift amount */
            switch (insn->shift_type) {
                case SHIFT_LSL:
                    snprintf(buf, size, "(%s << %u)", reg_c(insn->rm), insn->shift_amount);
                    break;
                case SHIFT_LSR:
                    /* LSR #0 encodes as LSR #32 in ARM */
                    if (insn->shift_amount == 0) {
                        snprintf(buf, size, "0u"); /* LSR #32 = 0 */
                    } else {
                        snprintf(buf, size, "(%s >> %u)", reg_c(insn->rm), insn->shift_amount);
                    }
                    break;
                case SHIFT_ASR:
                    /* ASR #0 encodes as ASR #32 in ARM */
                    if (insn->shift_amount == 0) {
                        snprintf(buf, size, "((s32)%s >> 31)", reg_c(insn->rm)); /* sign fill */
                    } else {
                        snprintf(buf, size, "(u32)((s32)%s >> %u)", reg_c(insn->rm), insn->shift_amount);
                    }
                    break;
                case SHIFT_ROR:
                    if (insn->shift_amount == 0) {
                        snprintf(buf, size, "RRX(%s)", reg_c(insn->rm));
                    } else {
                        snprintf(buf, size, "ROR32(%s, %u)", reg_c(insn->rm), insn->shift_amount);
                    }
                    break;
            }
        }
    }
}

/* ---- Condition wrapping ---- */

static void begin_cond(TranslateCtx* ctx, ArmCondition cond) {
    const char* c = cond_to_c(cond);
    if (c) {
        emit(ctx, "if (%s) {", c);
        ctx->indent++;
    }
}

static void end_cond(TranslateCtx* ctx, ArmCondition cond) {
    if (cond_to_c(cond)) {
        ctx->indent--;
        emit(ctx, "}");
    }
}

/* ---- ARM instruction translation ---- */

void translate_arm_insn(TranslateCtx* ctx, const ArmInsn* insn, u32 addr) {
    char disasm_buf[256];
    disasm_arm(insn, addr, disasm_buf, sizeof(disasm_buf));
    emit_comment(ctx, "0x%08X: %s", addr, disasm_buf);

    char op2[256];

    /* Set PC to the correct value for this instruction (ARM: addr+8) */
    /* This is needed for any instruction that reads r[15] */
    bool reads_pc = (insn->rn == REG_PC || insn->rm == REG_PC ||
                     (!insn->i && insn->shift_reg && insn->rs == REG_PC));
    if (insn->type == ARM_LDR || insn->type == ARM_STR) {
        reads_pc = (insn->rn == REG_PC);
    }
    if (insn->type == ARM_MOV || insn->type == ARM_MVN ||
        insn->type == ARM_ADD || insn->type == ARM_SUB) {
        if (!insn->i && insn->rm == REG_PC) reads_pc = true;
        if (insn->rn == REG_PC) reads_pc = true;
    }
    if (reads_pc) {
        emit(ctx, "r[15] = 0x%08Xu; /* PC */", addr + 8);
    }

    switch (insn->type) {
    /* ---- Data processing ---- */
    case ARM_MOV:
        begin_cond(ctx, insn->cond);
        operand2_to_c(insn, op2, sizeof(op2));
        emit(ctx, "%s = %s;", reg_c(insn->rd), op2);
        if (insn->s && insn->rd != REG_PC) {
            emit(ctx, "cpu_update_nz(%s);", reg_c(insn->rd));
        }
        /* MOV pc, X leaves the block: a return for lr, else a jump that
         * stays in ARM (newlib's setjmp/longjmp end in MOVEQ pc, lr) */
        if (insn->rd == REG_PC && !strcmp(op2, "r[14]"))
            emit(ctx, "RECOMP_RETURN(r[14]); /* MOV pc, lr */");
        else if (insn->rd == REG_PC)
            emit(ctx, "cpu_bx(r[15] & ~3u); return; /* MOV pc */");
        end_cond(ctx, insn->cond);
        break;

    case ARM_MVN:
        begin_cond(ctx, insn->cond);
        operand2_to_c(insn, op2, sizeof(op2));
        emit(ctx, "%s = ~(%s);", reg_c(insn->rd), op2);
        if (insn->s && insn->rd != REG_PC) {
            emit(ctx, "cpu_update_nz(%s);", reg_c(insn->rd));
        }
        end_cond(ctx, insn->cond);
        break;

    case ARM_AND:
        begin_cond(ctx, insn->cond);
        operand2_to_c(insn, op2, sizeof(op2));
        emit(ctx, "%s = %s & %s;", reg_c(insn->rd), reg_c(insn->rn), op2);
        if (insn->s) emit(ctx, "cpu_update_nz(%s);", reg_c(insn->rd));
        end_cond(ctx, insn->cond);
        break;

    case ARM_ORR:
        begin_cond(ctx, insn->cond);
        operand2_to_c(insn, op2, sizeof(op2));
        emit(ctx, "%s = %s | %s;", reg_c(insn->rd), reg_c(insn->rn), op2);
        if (insn->s) emit(ctx, "cpu_update_nz(%s);", reg_c(insn->rd));
        end_cond(ctx, insn->cond);
        break;

    case ARM_EOR:
        begin_cond(ctx, insn->cond);
        operand2_to_c(insn, op2, sizeof(op2));
        emit(ctx, "%s = %s ^ %s;", reg_c(insn->rd), reg_c(insn->rn), op2);
        if (insn->s) emit(ctx, "cpu_update_nz(%s);", reg_c(insn->rd));
        end_cond(ctx, insn->cond);
        break;

    case ARM_BIC:
        begin_cond(ctx, insn->cond);
        operand2_to_c(insn, op2, sizeof(op2));
        emit(ctx, "%s = %s & ~(%s);", reg_c(insn->rd), reg_c(insn->rn), op2);
        if (insn->s) emit(ctx, "cpu_update_nz(%s);", reg_c(insn->rd));
        end_cond(ctx, insn->cond);
        break;

    case ARM_ADD:
        begin_cond(ctx, insn->cond);
        operand2_to_c(insn, op2, sizeof(op2));
        if (insn->s && insn->rd != REG_PC) {
            emit(ctx, "cpu_add(&%s, %s, %s, true);",
                 reg_c(insn->rd), reg_c(insn->rn), op2);
        } else {
            emit(ctx, "%s = %s + %s;", reg_c(insn->rd), reg_c(insn->rn), op2);
        }
        end_cond(ctx, insn->cond);
        break;

    case ARM_ADC:
        begin_cond(ctx, insn->cond);
        operand2_to_c(insn, op2, sizeof(op2));
        emit(ctx, "cpu_adc(&%s, %s, %s, %s);",
             reg_c(insn->rd), reg_c(insn->rn), op2,
             insn->s ? "true" : "false");
        end_cond(ctx, insn->cond);
        break;

    case ARM_SUB:
        begin_cond(ctx, insn->cond);
        operand2_to_c(insn, op2, sizeof(op2));
        if (insn->s && insn->rd != REG_PC) {
            emit(ctx, "cpu_sub(&%s, %s, %s, true);",
                 reg_c(insn->rd), reg_c(insn->rn), op2);
        } else {
            emit(ctx, "%s = %s - %s;", reg_c(insn->rd), reg_c(insn->rn), op2);
        }
        end_cond(ctx, insn->cond);
        break;

    case ARM_RSB:
        begin_cond(ctx, insn->cond);
        operand2_to_c(insn, op2, sizeof(op2));
        if (insn->s && insn->rd != REG_PC) {
            emit(ctx, "cpu_sub(&%s, %s, %s, true);",
                 reg_c(insn->rd), op2, reg_c(insn->rn));
        } else {
            emit(ctx, "%s = %s - %s;", reg_c(insn->rd), op2, reg_c(insn->rn));
        }
        end_cond(ctx, insn->cond);
        break;

    case ARM_SBC:
        begin_cond(ctx, insn->cond);
        operand2_to_c(insn, op2, sizeof(op2));
        emit(ctx, "cpu_sbc(&%s, %s, %s, %s);",
             reg_c(insn->rd), reg_c(insn->rn), op2,
             insn->s ? "true" : "false");
        end_cond(ctx, insn->cond);
        break;

    case ARM_RSC:
        begin_cond(ctx, insn->cond);
        operand2_to_c(insn, op2, sizeof(op2));
        emit(ctx, "cpu_sbc(&%s, %s, %s, %s);",
             reg_c(insn->rd), op2, reg_c(insn->rn),
             insn->s ? "true" : "false");
        end_cond(ctx, insn->cond);
        break;

    case ARM_CMP:
        begin_cond(ctx, insn->cond);
        operand2_to_c(insn, op2, sizeof(op2));
        emit(ctx, "cpu_sub(NULL, %s, %s, true);", reg_c(insn->rn), op2);
        end_cond(ctx, insn->cond);
        break;

    case ARM_CMN:
        begin_cond(ctx, insn->cond);
        operand2_to_c(insn, op2, sizeof(op2));
        emit(ctx, "cpu_add(NULL, %s, %s, true);", reg_c(insn->rn), op2);
        end_cond(ctx, insn->cond);
        break;

    case ARM_TST:
        begin_cond(ctx, insn->cond);
        operand2_to_c(insn, op2, sizeof(op2));
        emit(ctx, "cpu_update_nz(%s & %s);", reg_c(insn->rn), op2);
        end_cond(ctx, insn->cond);
        break;

    case ARM_TEQ:
        begin_cond(ctx, insn->cond);
        operand2_to_c(insn, op2, sizeof(op2));
        emit(ctx, "cpu_update_nz(%s ^ %s);", reg_c(insn->rn), op2);
        end_cond(ctx, insn->cond);
        break;

    /* ---- Multiply ---- */
    case ARM_MUL:
        begin_cond(ctx, insn->cond);
        emit(ctx, "%s = %s * %s;", reg_c(insn->rd), reg_c(insn->rm), reg_c(insn->rs));
        if (insn->s) emit(ctx, "cpu_update_nz(%s);", reg_c(insn->rd));
        end_cond(ctx, insn->cond);
        break;

    case ARM_MLA:
        begin_cond(ctx, insn->cond);
        emit(ctx, "%s = %s * %s + %s;",
             reg_c(insn->rd), reg_c(insn->rm), reg_c(insn->rs), reg_c(insn->rn));
        if (insn->s) emit(ctx, "cpu_update_nz(%s);", reg_c(insn->rd));
        end_cond(ctx, insn->cond);
        break;

    case ARM_UMULL:
        begin_cond(ctx, insn->cond);
        emit(ctx, "{");
        ctx->indent++;
        emit(ctx, "u64 _result = (u64)%s * (u64)%s;", reg_c(insn->rm), reg_c(insn->rs));
        emit(ctx, "%s = (u32)_result;", reg_c(insn->rd));          /* RdLo */
        emit(ctx, "%s = (u32)(_result >> 32);", reg_c(insn->rn));  /* RdHi */
        ctx->indent--;
        emit(ctx, "}");
        end_cond(ctx, insn->cond);
        break;

    case ARM_SMULL:
        begin_cond(ctx, insn->cond);
        emit(ctx, "{");
        ctx->indent++;
        emit(ctx, "s64 _result = (s64)(s32)%s * (s64)(s32)%s;",
             reg_c(insn->rm), reg_c(insn->rs));
        emit(ctx, "%s = (u32)_result;", reg_c(insn->rd));
        emit(ctx, "%s = (u32)((u64)_result >> 32);", reg_c(insn->rn));
        ctx->indent--;
        emit(ctx, "}");
        end_cond(ctx, insn->cond);
        break;

    case ARM_UMLAL:
        begin_cond(ctx, insn->cond);
        emit(ctx, "{");
        ctx->indent++;
        emit(ctx, "u64 _acc = ((u64)%s << 32) | %s;", reg_c(insn->rn), reg_c(insn->rd));
        emit(ctx, "u64 _result = _acc + (u64)%s * (u64)%s;",
             reg_c(insn->rm), reg_c(insn->rs));
        emit(ctx, "%s = (u32)_result;", reg_c(insn->rd));
        emit(ctx, "%s = (u32)(_result >> 32);", reg_c(insn->rn));
        ctx->indent--;
        emit(ctx, "}");
        end_cond(ctx, insn->cond);
        break;

    case ARM_SMLAL:
        begin_cond(ctx, insn->cond);
        emit(ctx, "{");
        ctx->indent++;
        emit(ctx, "s64 _acc = ((s64)(s32)%s << 32) | (u32)%s;",
             reg_c(insn->rn), reg_c(insn->rd));
        emit(ctx, "s64 _result = _acc + (s64)(s32)%s * (s64)(s32)%s;",
             reg_c(insn->rm), reg_c(insn->rs));
        emit(ctx, "%s = (u32)_result;", reg_c(insn->rd));
        emit(ctx, "%s = (u32)((u64)_result >> 32);", reg_c(insn->rn));
        ctx->indent--;
        emit(ctx, "}");
        end_cond(ctx, insn->cond);
        break;

    /* ---- Branch ---- */
    case ARM_B: {
        u32 target = addr + 8 + (u32)insn->branch_offset;
        if (insn->cond == COND_AL) {
            emit_goto_or_tailcall(ctx, target);
        } else {
            const char* c = cond_to_c(insn->cond);
            if (c) emit_cond_goto_or_tailcall(ctx, c, target);
        }
        break;
    }

    case ARM_BL: {
        u32 target = addr + 8 + (u32)insn->branch_offset;
        begin_cond(ctx, insn->cond);
        emit(ctx, "r[14] = 0x%08Xu; /* return address */", addr + 4);
        emit(ctx, "g_ret = 0; func_%08X(); /* BL */", target);
        emit_called(ctx, addr + 4);
        end_cond(ctx, insn->cond);
        break;
    }

    case ARM_BX:
        begin_cond(ctx, insn->cond);
        if (insn->rm == REG_LR) {
            emit(ctx, "RECOMP_RETURN(r[14]); /* BX LR */");
        } else if (is_saved_lr_return(ctx, addr)) {
            /* rN holds the entry LR on every path here: a return */
            emit(ctx, "r[15] = %s; RECOMP_RETURN(%s); /* saved-lr return */",
                 reg_c(insn->rm), reg_c(insn->rm));
        } else if (addr >= 4 && rom_read32(ctx->rom, addr - 4) == 0xE1A0E00Fu) {
            /* MOV lr, pc; BX rN: an indirect call that comes back here */
            emit(ctx, "g_ret = 0; cpu_bx(%s); /* call via MOV lr, pc */", reg_c(insn->rm));
            emit_called(ctx, addr + 4);
        } else {
            emit(ctx, "cpu_bx(%s); return; /* indirect branch */", reg_c(insn->rm));
        }
        end_cond(ctx, insn->cond);
        break;

    /* ---- Memory access ---- */
    case ARM_LDR:
        begin_cond(ctx, insn->cond);
        if (insn->p) {
            /* Pre-indexed */
            if (!insn->i) {
                /* Immediate offset */
                if (insn->b) {
                    emit(ctx, "%s = bus_read8(%s %s 0x%X);",
                         reg_c(insn->rd), reg_c(insn->rn),
                         insn->u ? "+" : "-", insn->imm);
                } else {
                    emit(ctx, "%s = bus_read32(%s %s 0x%X);",
                         reg_c(insn->rd), reg_c(insn->rn),
                         insn->u ? "+" : "-", insn->imm);
                }
            } else {
                operand2_to_c(insn, op2, sizeof(op2));
                emit(ctx, "%s = bus_read%s(%s %s %s);",
                     reg_c(insn->rd), insn->b ? "8" : "32",
                     reg_c(insn->rn), insn->u ? "+" : "-", op2);
            }
            if (insn->w) {
                if (!insn->i) {
                    emit(ctx, "%s %s= 0x%X;",
                         reg_c(insn->rn), insn->u ? "+" : "-", insn->imm);
                } else {
                    operand2_to_c(insn, op2, sizeof(op2));
                    emit(ctx, "%s %s= %s;",
                         reg_c(insn->rn), insn->u ? "+" : "-", op2);
                }
            }
        } else {
            /* Post-indexed */
            emit(ctx, "%s = bus_read%s(%s);",
                 reg_c(insn->rd), insn->b ? "8" : "32", reg_c(insn->rn));
            if (!insn->i) {
                emit(ctx, "%s %s= 0x%X;",
                     reg_c(insn->rn), insn->u ? "+" : "-", insn->imm);
            } else {
                operand2_to_c(insn, op2, sizeof(op2));
                emit(ctx, "%s %s= %s;",
                     reg_c(insn->rn), insn->u ? "+" : "-", op2);
            }
        }
        end_cond(ctx, insn->cond);
        break;

    case ARM_STR:
        begin_cond(ctx, insn->cond);
        if (insn->p) {
            if (!insn->i) {
                emit(ctx, "bus_write%s(%s %s 0x%X, %s);",
                     insn->b ? "8" : "32",
                     reg_c(insn->rn), insn->u ? "+" : "-",
                     insn->imm, reg_c(insn->rd));
            } else {
                operand2_to_c(insn, op2, sizeof(op2));
                emit(ctx, "bus_write%s(%s %s %s, %s);",
                     insn->b ? "8" : "32",
                     reg_c(insn->rn), insn->u ? "+" : "-",
                     op2, reg_c(insn->rd));
            }
            if (insn->w) {
                if (!insn->i) {
                    emit(ctx, "%s %s= 0x%X;",
                         reg_c(insn->rn), insn->u ? "+" : "-", insn->imm);
                }
            }
        } else {
            emit(ctx, "bus_write%s(%s, %s);",
                 insn->b ? "8" : "32", reg_c(insn->rn), reg_c(insn->rd));
            if (!insn->i) {
                emit(ctx, "%s %s= 0x%X;",
                     reg_c(insn->rn), insn->u ? "+" : "-", insn->imm);
            }
        }
        end_cond(ctx, insn->cond);
        break;

    /* ---- Halfword loads/stores ---- */
    case ARM_LDRH:
        begin_cond(ctx, insn->cond);
        if (insn->i) {
            emit(ctx, "%s = bus_read16(%s %s 0x%X);",
                 reg_c(insn->rd), reg_c(insn->rn),
                 insn->u ? "+" : "-", insn->imm);
        } else {
            emit(ctx, "%s = bus_read16(%s %s %s);",
                 reg_c(insn->rd), reg_c(insn->rn),
                 insn->u ? "+" : "-", reg_c(insn->rm));
        }
        end_cond(ctx, insn->cond);
        break;

    case ARM_LDRSH:
        begin_cond(ctx, insn->cond);
        if (insn->i) {
            emit(ctx, "%s = (u32)(s32)(s16)bus_read16(%s %s 0x%X);",
                 reg_c(insn->rd), reg_c(insn->rn),
                 insn->u ? "+" : "-", insn->imm);
        } else {
            emit(ctx, "%s = (u32)(s32)(s16)bus_read16(%s %s %s);",
                 reg_c(insn->rd), reg_c(insn->rn),
                 insn->u ? "+" : "-", reg_c(insn->rm));
        }
        end_cond(ctx, insn->cond);
        break;

    case ARM_LDRSB:
        begin_cond(ctx, insn->cond);
        if (insn->i) {
            emit(ctx, "%s = (u32)(s32)(s8)bus_read8(%s %s 0x%X);",
                 reg_c(insn->rd), reg_c(insn->rn),
                 insn->u ? "+" : "-", insn->imm);
        } else {
            emit(ctx, "%s = (u32)(s32)(s8)bus_read8(%s %s %s);",
                 reg_c(insn->rd), reg_c(insn->rn),
                 insn->u ? "+" : "-", reg_c(insn->rm));
        }
        end_cond(ctx, insn->cond);
        break;

    case ARM_STRH:
        begin_cond(ctx, insn->cond);
        if (insn->i) {
            emit(ctx, "bus_write16(%s %s 0x%X, %s);",
                 reg_c(insn->rn), insn->u ? "+" : "-",
                 insn->imm, reg_c(insn->rd));
        } else {
            emit(ctx, "bus_write16(%s %s %s, %s);",
                 reg_c(insn->rn), insn->u ? "+" : "-",
                 reg_c(insn->rm), reg_c(insn->rd));
        }
        end_cond(ctx, insn->cond);
        break;

    /* ---- Block transfer ---- */
    case ARM_LDM: case ARM_STM:
        begin_cond(ctx, insn->cond);
        emit(ctx, "{");
        ctx->indent++;
    {
        /* Whatever the mode, the lowest register goes to the lowest address
         * (ARM ARM, LDM/STM addressing modes). Decrementing modes used to walk
         * registers upward from Rn, reversing every STMDB/LDMIA pair. */
        int n = 0;
        for (int i = 0; i < 16; i++) if (insn->reg_list & (1 << i)) n++;
        int start = insn->u ? (insn->p ? 4 : 0) : (insn->p ? -4 * n : -4 * n + 4);
        bool loads_rn = insn->type == ARM_LDM && (insn->reg_list & (1 << insn->rn));
        emit(ctx, "u32 _addr = %s + (u32)(%d);", reg_c(insn->rn), start);
        if (insn->w && !loads_rn)   /* ARM7: an LDM that loads Rn keeps the loaded value */
            emit(ctx, "%s = %s + (u32)(%d);", reg_c(insn->rn), reg_c(insn->rn), insn->u ? 4 * n : -4 * n);
        const char* rd32 = "bus_read32";   /* one internal cycle per LDM */
        for (int i = 0; i < 16; i++) {
            if (!(insn->reg_list & (1 << i))) continue;
            if (insn->type == ARM_LDM) {
                emit(ctx, "r[%d] = %s(_addr); _addr += 4;", i, rd32);
                rd32 = "bus_read32s";
            } else {
                emit(ctx, "bus_write32(_addr, r[%d]); _addr += 4;", i);
            }
        }
        if (insn->type == ARM_LDM && (insn->reg_list & (1 << REG_PC)))
            emit(ctx, "RECOMP_RETURN(r[15]); /* LDM {.., pc} */");
        ctx->indent--;
        emit(ctx, "}");
        end_cond(ctx, insn->cond);
        break;
    }

    /* ---- Status register ---- */
    case ARM_MRS:
        begin_cond(ctx, insn->cond);
        emit(ctx, "%s = cpu_get_%s();", reg_c(insn->rd), insn->r ? "spsr" : "cpsr");
        end_cond(ctx, insn->cond);
        break;

    case ARM_MSR:
        begin_cond(ctx, insn->cond);
        if (insn->i) {
            emit(ctx, "cpu_set_%s(0x%X, 0x%X);",
                 insn->r ? "spsr" : "cpsr", insn->imm, (u32)insn->msr_mask);
        } else {
            emit(ctx, "cpu_set_%s(%s, 0x%X);",
                 insn->r ? "spsr" : "cpsr", reg_c(insn->rm), (u32)insn->msr_mask);
        }
        end_cond(ctx, insn->cond);
        break;

    /* ---- Swap ---- */
    case ARM_SWP:
        begin_cond(ctx, insn->cond);
        emit(ctx, "{");
        ctx->indent++;
        emit(ctx, "u32 _tmp = bus_read32(%s);", reg_c(insn->rn));
        emit(ctx, "bus_write32(%s, %s);", reg_c(insn->rn), reg_c(insn->rm));
        emit(ctx, "%s = _tmp;", reg_c(insn->rd));
        ctx->indent--;
        emit(ctx, "}");
        end_cond(ctx, insn->cond);
        break;

    case ARM_SWPB:
        begin_cond(ctx, insn->cond);
        emit(ctx, "{");
        ctx->indent++;
        emit(ctx, "u32 _tmp = bus_read8(%s);", reg_c(insn->rn));
        emit(ctx, "bus_write8(%s, %s);", reg_c(insn->rn), reg_c(insn->rm));
        emit(ctx, "%s = _tmp;", reg_c(insn->rd));
        ctx->indent--;
        emit(ctx, "}");
        end_cond(ctx, insn->cond);
        break;

    /* ---- SWI ---- */
    case ARM_SWI:
        begin_cond(ctx, insn->cond);
        emit(ctx, "gba_swi(0x%X);", insn->swi_number);
        end_cond(ctx, insn->cond);
        break;

    case ARM_UNDEFINED:
    default:
        emit_comment(ctx, "UNHANDLED: 0x%08X", insn->raw);
        emit(ctx, "cpu_undefined(0x%08Xu);", insn->raw);
        break;
    }
}

/* ---- Thumb instruction translation ---- */

void translate_thumb_insn(TranslateCtx* ctx, const ThumbInsn* insn, u32 addr) {
    char disasm_buf[256];
    disasm_thumb(insn, addr, disasm_buf, sizeof(disasm_buf));
    emit_comment(ctx, "0x%08X: %s", addr, disasm_buf);

    switch (insn->type) {
    case THUMB_MOVE_SHIFTED:
        switch (insn->shift_type) {
            case SHIFT_LSL:
                if (insn->shift_amount == 0) {
                    emit(ctx, "%s = %s;", reg_c((u8)insn->rd), reg_c((u8)insn->rs));
                } else {
                    emit(ctx, "%s = %s << %u;", reg_c((u8)insn->rd), reg_c((u8)insn->rs), insn->shift_amount);
                }
                break;
            case SHIFT_LSR:
                if (insn->shift_amount == 0) {
                    emit(ctx, "%s = 0;", reg_c((u8)insn->rd)); /* LSR #0 = LSR #32 = 0 */
                } else {
                    emit(ctx, "%s = %s >> %u;", reg_c((u8)insn->rd), reg_c((u8)insn->rs), insn->shift_amount);
                }
                break;
            case SHIFT_ASR:
                if (insn->shift_amount == 0) {
                    emit(ctx, "%s = (u32)((s32)%s >> 31);", reg_c((u8)insn->rd), reg_c((u8)insn->rs)); /* ASR #32 = sign fill */
                } else {
                    emit(ctx, "%s = (u32)((s32)%s >> %u);", reg_c((u8)insn->rd), reg_c((u8)insn->rs), insn->shift_amount);
                }
                break;
            default:
                emit(ctx, "%s = %s;", reg_c((u8)insn->rd), reg_c((u8)insn->rs));
                break;
        }
        emit(ctx, "cpu_update_nz(%s);", reg_c((u8)insn->rd));
        break;

    case THUMB_ADD_SUB:
        if (insn->is_imm) {
            emit(ctx, "cpu_%s(&%s, %s, %uu, true);",
                 insn->is_subtract ? "sub" : "add",
                 reg_c((u8)insn->rd), reg_c((u8)insn->rs), insn->imm);
        } else {
            emit(ctx, "cpu_%s(&%s, %s, %s, true);",
                 insn->is_subtract ? "sub" : "add",
                 reg_c((u8)insn->rd), reg_c((u8)insn->rs), reg_c((u8)insn->rm));
        }
        break;

    case THUMB_MOV_CMP_ADD_SUB_IMM: {
        u32 op = (u32)insn->hi_op;
        switch (op) {
            case 0: /* MOV */
                emit(ctx, "%s = 0x%Xu;", reg_c((u8)insn->rd), insn->imm);
                emit(ctx, "cpu_update_nz(%s);", reg_c((u8)insn->rd));
                break;
            case 1: /* CMP */
                emit(ctx, "cpu_sub(NULL, %s, 0x%Xu, true);", reg_c((u8)insn->rd), insn->imm);
                break;
            case 2: /* ADD */
                emit(ctx, "cpu_add(&%s, %s, 0x%Xu, true);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rd), insn->imm);
                break;
            case 3: /* SUB */
                emit(ctx, "cpu_sub(&%s, %s, 0x%Xu, true);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rd), insn->imm);
                break;
        }
        break;
    }

    case THUMB_ALU_OPS:
        switch (insn->alu_op) {
            case THUMB_ALU_AND:
                emit(ctx, "%s &= %s; cpu_update_nz(%s);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rs), reg_c((u8)insn->rd));
                break;
            case THUMB_ALU_EOR:
                emit(ctx, "%s ^= %s; cpu_update_nz(%s);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rs), reg_c((u8)insn->rd));
                break;
            case THUMB_ALU_ORR:
                emit(ctx, "%s |= %s; cpu_update_nz(%s);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rs), reg_c((u8)insn->rd));
                break;
            case THUMB_ALU_BIC:
                emit(ctx, "%s &= ~%s; cpu_update_nz(%s);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rs), reg_c((u8)insn->rd));
                break;
            case THUMB_ALU_MVN:
                emit(ctx, "%s = ~%s; cpu_update_nz(%s);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rs), reg_c((u8)insn->rd));
                break;
            case THUMB_ALU_NEG:
                emit(ctx, "cpu_sub(&%s, 0, %s, true);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rs));
                break;
            case THUMB_ALU_CMP:
                emit(ctx, "cpu_sub(NULL, %s, %s, true);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rs));
                break;
            case THUMB_ALU_CMN:
                emit(ctx, "cpu_add(NULL, %s, %s, true);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rs));
                break;
            case THUMB_ALU_TST:
                emit(ctx, "cpu_update_nz(%s & %s);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rs));
                break;
            case THUMB_ALU_LSL:
                emit(ctx, "%s = arm_lsl(%s, %s & 0xFF); cpu_update_nz(%s);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rd),
                     reg_c((u8)insn->rs), reg_c((u8)insn->rd));
                break;
            case THUMB_ALU_LSR:
                emit(ctx, "%s = arm_lsr(%s, %s & 0xFF); cpu_update_nz(%s);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rd),
                     reg_c((u8)insn->rs), reg_c((u8)insn->rd));
                break;
            case THUMB_ALU_ASR:
                emit(ctx, "%s = arm_asr(%s, %s & 0xFF); cpu_update_nz(%s);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rd),
                     reg_c((u8)insn->rs), reg_c((u8)insn->rd));
                break;
            case THUMB_ALU_ROR:
                emit(ctx, "%s = ROR32(%s, %s & 0xFF); cpu_update_nz(%s);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rd),
                     reg_c((u8)insn->rs), reg_c((u8)insn->rd));
                break;
            case THUMB_ALU_ADC:
                emit(ctx, "cpu_adc(&%s, %s, %s, true);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rd), reg_c((u8)insn->rs));
                break;
            case THUMB_ALU_SBC:
                emit(ctx, "cpu_sbc(&%s, %s, %s, true);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rd), reg_c((u8)insn->rs));
                break;
            case THUMB_ALU_MUL:
                emit(ctx, "%s *= %s; cpu_update_nz(%s);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rs), reg_c((u8)insn->rd));
                break;
        }
        break;

    case THUMB_HI_REG_OPS:
        switch (insn->hi_op) {
            case THUMB_HI_ADD:
                if (insn->rd == 15) {
                    /* ADD pc, rN: PC = PC + 4 + rN, then branch */
                    emit(ctx, "cpu_bx(((0x%08Xu) + %s) | 1u); return; /* ADD pc, %s */",
                         addr + 4, reg_c((u8)insn->rs), reg_c((u8)insn->rs));
                } else {
                    emit(ctx, "%s += %s;", reg_c((u8)insn->rd), reg_c((u8)insn->rs));
                }
                break;
            case THUMB_HI_CMP:
                emit(ctx, "cpu_sub(NULL, %s, %s, true);",
                     reg_c((u8)insn->rd), reg_c((u8)insn->rs));
                break;
            case THUMB_HI_MOV:
                if (insn->rd == 15) {
                    /* MOV pc, rN: branch to rN, staying in Thumb. A detected
                     * jump table becomes a switch over this function's labels;
                     * anything else goes through cpu_bx with the Thumb bit set. */
                    const JumpTable* jt = NULL;
                    for (int i = 0; i < ctx->analysis->num_jump_tables && !jt; i++)
                        if (ctx->analysis->jump_tables[i].branch_addr == addr)
                            jt = &ctx->analysis->jump_tables[i];
                    if (insn->rs == REG_LR) {
                        emit(ctx, "RECOMP_RETURN(r[14]); /* MOV pc, lr */");
                        break;
                    }
                    if (jt) {
                        emit(ctx, "switch (%s & ~1u) { /* jump table @0x%08X */",
                             reg_c((u8)insn->rs), jt->table_addr);
                        for (int i = 0; i < jt->num_entries; i++) {
                            bool dup = false;
                            for (int k = 0; k < i && !dup; k++)
                                dup = jt->targets[k] == jt->targets[i];
                            if (!dup && is_local_label(ctx, jt->targets[i]))
                                emit(ctx, "case 0x%08Xu: goto label_%08X;",
                                     jt->targets[i], jt->targets[i]);
                        }
                        emit(ctx, "}");
                    }
                    emit(ctx, "cpu_bx(%s | 1u); return; /* MOV pc, %s */",
                         reg_c((u8)insn->rs), reg_c((u8)insn->rs));
                } else {
                    emit(ctx, "%s = %s;", reg_c((u8)insn->rd), reg_c((u8)insn->rs));
                }
                break;
            default:
                break;
        }
        break;

    case THUMB_BX:
        if (insn->rs == REG_LR) {
            emit(ctx, "RECOMP_RETURN(r[14]); /* BX LR */");
        } else if (insn->rs == REG_PC) {
            /* BX pc: Thumb->ARM interworking veneer. Execution continues in
             * ARM at the next word, and whatever runs there returns to our
             * caller, so it's a tail call. */
            emit(ctx, "func_%08X(); return; /* BX pc -> ARM */", (addr + 4) & ~3u);
        } else {
            /* Check if this is a POP {rN}; BX rN return pattern.
             * If the previous instruction is POP {rN} where rN matches,
             * this is a function return - just return instead of cpu_bx. */
            bool is_pop_bx_return = false;
            /* The POP must be this function's code: m4a BLs straight to the
             * BX of another function's "POP {r3}; BX r3" as a call-via-r3,
             * and that BX alone is a call, not a return */
            if (addr >= 2 && local_code_contains(ctx, addr - 2)) {
                u16 prev_raw = rom_read16(ctx->rom, addr - 2);
                /* POP {single reg} encoding: 0xBC00 | (1 << rN) */
                if ((prev_raw & 0xFF00) == 0xBC00) {
                    u8 rlist = prev_raw & 0xFF;
                    if (rlist == (1u << insn->rs))
                        is_pop_bx_return = true;
                }
            }
            if (is_pop_bx_return) {
                /* The popped address is where this returns to; usually our
                 * caller, but not always (see RECOMP_RETURN) */
                emit(ctx, "r[15] = %s; RECOMP_RETURN(%s); /* POP+BX return */",
                     reg_c((u8)insn->rs), reg_c((u8)insn->rs));
            } else if (is_saved_lr_return(ctx, addr)) {
                /* rN holds the entry LR on every path here: a return */
                emit(ctx, "r[15] = %s; RECOMP_RETURN(%s); /* saved-lr return */",
                     reg_c((u8)insn->rs), reg_c((u8)insn->rs));
            } else if (addr >= 2 && rom_read16(ctx->rom, addr - 2) == 0x46FE) {
                /* MOV lr, pc; BX rN: an indirect call that comes back here */
                emit(ctx, "g_ret = 0; cpu_bx(%s); /* call via MOV lr, pc */", reg_c((u8)insn->rs));
                emit_called(ctx, addr + 2);
            } else {
                /* Otherwise BX never falls through: without the return, a call
                 * veneer (_call_via_rN) ran on into the next veneer */
                emit(ctx, "cpu_bx(%s); return;", reg_c((u8)insn->rs));
            }
        }
        break;

    case THUMB_PC_REL_LOAD: {
        u32 base = (addr + 4) & ~3u;
        u32 pool_addr = base + insn->imm;
        emit(ctx, "%s = bus_read32(0x%08Xu); /* [0x%08X] */",
             reg_c((u8)insn->rd), pool_addr, pool_addr);
        break;
    }

    case THUMB_LOAD_STORE_REG:
        if (insn->is_load) {
            emit(ctx, "%s = bus_read%s(%s + %s);",
                 reg_c((u8)insn->rd), insn->is_byte ? "8" : "32",
                 reg_c((u8)insn->rs), reg_c((u8)insn->rm));
        } else {
            emit(ctx, "bus_write%s(%s + %s, %s);",
                 insn->is_byte ? "8" : "32",
                 reg_c((u8)insn->rs), reg_c((u8)insn->rm), reg_c((u8)insn->rd));
        }
        break;

    case THUMB_LOAD_STORE_SIGN:
        if (!insn->is_load) {
            emit(ctx, "bus_write16(%s + %s, %s);",
                 reg_c((u8)insn->rs), reg_c((u8)insn->rm), reg_c((u8)insn->rd));
        } else if (insn->is_half && !insn->is_signed) {
            emit(ctx, "%s = bus_read16(%s + %s);",
                 reg_c((u8)insn->rd), reg_c((u8)insn->rs), reg_c((u8)insn->rm));
        } else if (insn->is_byte && insn->is_signed) {
            emit(ctx, "%s = (u32)(s32)(s8)bus_read8(%s + %s);",
                 reg_c((u8)insn->rd), reg_c((u8)insn->rs), reg_c((u8)insn->rm));
        } else {
            emit(ctx, "%s = (u32)(s32)(s16)bus_read16(%s + %s);",
                 reg_c((u8)insn->rd), reg_c((u8)insn->rs), reg_c((u8)insn->rm));
        }
        break;

    case THUMB_LOAD_STORE_IMM:
        if (insn->is_load) {
            emit(ctx, "%s = bus_read%s(%s + 0x%Xu);",
                 reg_c((u8)insn->rd), insn->is_byte ? "8" : "32",
                 reg_c((u8)insn->rs), insn->imm);
        } else {
            emit(ctx, "bus_write%s(%s + 0x%Xu, %s);",
                 insn->is_byte ? "8" : "32",
                 reg_c((u8)insn->rs), insn->imm, reg_c((u8)insn->rd));
        }
        break;

    case THUMB_LOAD_STORE_HALF:
        if (insn->is_load) {
            emit(ctx, "%s = bus_read16(%s + 0x%Xu);",
                 reg_c((u8)insn->rd), reg_c((u8)insn->rs), insn->imm);
        } else {
            emit(ctx, "bus_write16(%s + 0x%Xu, %s);",
                 reg_c((u8)insn->rs), insn->imm, reg_c((u8)insn->rd));
        }
        break;

    case THUMB_SP_REL_LOAD_STORE:
        if (insn->is_load) {
            emit(ctx, "%s = bus_read32(r[13] + 0x%Xu);",
                 reg_c((u8)insn->rd), insn->imm);
        } else {
            emit(ctx, "bus_write32(r[13] + 0x%Xu, %s);",
                 insn->imm, reg_c((u8)insn->rd));
        }
        break;

    case THUMB_LOAD_ADDR:
        if (insn->is_sp) {
            emit(ctx, "%s = r[13] + 0x%Xu;", reg_c((u8)insn->rd), insn->imm);
        } else {
            u32 base = (addr + 4) & ~3u;
            emit(ctx, "%s = 0x%08Xu; /* PC + 0x%X */",
                 reg_c((u8)insn->rd), base + insn->imm, insn->imm);
        }
        break;

    case THUMB_ADD_SP:
        if (insn->is_subtract) {
            emit(ctx, "r[13] -= 0x%Xu;", insn->imm);
        } else {
            emit(ctx, "r[13] += 0x%Xu;", insn->imm);
        }
        break;

    case THUMB_PUSH_POP:
        emit(ctx, "{");
        ctx->indent++;
        if (insn->is_load) {
            /* POP */
            const char* rd32 = "bus_read32";   /* one internal cycle per POP */
            for (int i = 0; i < 8; i++) {
                if (insn->rlist & (1 << i)) {
                    emit(ctx, "r[%d] = %s(r[13]); r[13] += 4;", i, rd32);
                    rd32 = "bus_read32s";
                }
            }
            if (insn->pc_or_lr) {
                emit(ctx, "r[15] = %s(r[13]); r[13] += 4;", rd32);
                emit(ctx, "RECOMP_RETURN(r[15]); /* POP {PC} */");
            }
        } else {
            /* PUSH */
            if (insn->pc_or_lr) {
                emit(ctx, "r[13] -= 4; bus_write32(r[13], r[14]);");
            }
            for (int i = 7; i >= 0; i--) {
                if (insn->rlist & (1 << i)) {
                    emit(ctx, "r[13] -= 4; bus_write32(r[13], r[%d]);", i);
                }
            }
        }
        ctx->indent--;
        emit(ctx, "}");
        break;

    case THUMB_MULTI_LOAD_STORE:
        emit(ctx, "{");
        ctx->indent++;
        emit(ctx, "u32 _addr = %s;", reg_c((u8)insn->rs));
        const char* rd32 = "bus_read32";   /* one internal cycle per LDMIA */
        for (int i = 0; i < 8; i++) {
            if (!(insn->rlist & (1 << i))) continue;
            if (insn->is_load) {
                emit(ctx, "r[%d] = %s(_addr); _addr += 4;", i, rd32);
                rd32 = "bus_read32s";
            } else {
                emit(ctx, "bus_write32(_addr, r[%d]); _addr += 4;", i);
            }
        }
        emit(ctx, "%s = _addr;", reg_c((u8)insn->rs));
        ctx->indent--;
        emit(ctx, "}");
        break;

    case THUMB_COND_BRANCH: {
        u32 target = addr + 4 + (u32)insn->offset;
        const char* c = cond_to_c(insn->cond);
        if (c) {
            emit_cond_goto_or_tailcall(ctx, c, target);
        } else {
            emit_goto_or_tailcall(ctx, target);
        }
        break;
    }

    case THUMB_SWI:
        emit(ctx, "gba_swi(0x%02X);", insn->swi_num);
        break;

    case THUMB_BRANCH: {
        u32 target = addr + 4 + (u32)insn->offset;
        emit_goto_or_tailcall(ctx, target);
        break;
    }

    case THUMB_LONG_BRANCH:
        if (insn->is_suffix) {
            emit(ctx, "/* BL suffix - handled with prefix */");
        } else {
            emit(ctx, "/* BL prefix - see next instruction */");
        }
        break;

    case THUMB_UNDEFINED:
    default:
        emit_comment(ctx, "UNHANDLED: 0x%04X", insn->raw);
        emit(ctx, "cpu_undefined(0x%04Xu);", insn->raw);
        break;
    }
}

/* ---- File-level generation ---- */

TranslateCtx* translate_create(const GbaRom* rom, const AnalysisCtx* analysis, FILE* out) {
    TranslateCtx* ctx = calloc(1, sizeof(TranslateCtx));
    ctx->rom = rom;
    ctx->analysis = analysis;
    ctx->out = out;
    ctx->indent = 0;
    return ctx;
}

void translate_free(TranslateCtx* ctx) {
    free(ctx);
}

void translate_emit_header(TranslateCtx* ctx) {
    emit_raw(ctx, "/*\n");
    emit_raw(ctx, " * Auto-generated by gbarecomp\n");
    emit_raw(ctx, " * ROM: %s (%s)\n", ctx->rom->title, ctx->rom->game_code);
    emit_raw(ctx, " * DO NOT EDIT - this file is generated from the ROM binary\n");
    emit_raw(ctx, " */\n\n");
    emit_raw(ctx, "#include \"gba_runtime.h\"\n\n");
    emit_raw(ctx, "/* Forward declarations */\n");

    /* Forward-declare all functions */
    for (int i = 0; i < ctx->analysis->num_functions; i++) {
        const Function* f = &ctx->analysis->functions[i];
        emit_raw(ctx, "void func_%08X(void);\n", f->entry);
    }
    emit_raw(ctx, "\n");
}

void translate_emit_footer(TranslateCtx* ctx) {
    emit_raw(ctx, "\n/* Entry point */\n");
    emit_raw(ctx, "void game_entry(void) {\n");

    /* Find the entry function */
    u32 entry_raw = rom_read32(ctx->rom, GBA_ROM_START);
    ArmInsn entry = arm_decode(entry_raw);
    u32 target = GBA_ROM_START;
    if (entry.type == ARM_B) {
        target = GBA_ROM_START + 8 + (u32)entry.branch_offset;
    }
    emit_raw(ctx, "    func_%08X();\n", target);
    emit_raw(ctx, "}\n");
}

/* MSVC's optimizer is superlinear in function size: Advance Wars' 14k-line
 * func_0809E6D2 (under 200 blocks, ~5k instructions) held one TU at /O1 for
 * over an hour. Functions above this many instructions compile unoptimized;
 * they are rare and mostly straight-line, so little speed is lost. */
#define HUGE_FUNC_INSNS 1500
#define HUGE_FUNC_BLOCKS 250

static bool function_is_huge(TranslateCtx* ctx, const Function* func) {
    u32 insns = 0;
    for (int b = 0; b < func->num_blocks; b++)
        for (int j = 0; j < ctx->analysis->num_blocks; j++)
            if (ctx->analysis->blocks[j].start == func->block_addrs[b]) {
                const BasicBlock* bb = &ctx->analysis->blocks[j];
                insns += (bb->end - bb->start) / (bb->mode == CODE_ARM ? 4 : 2);
                break;
            }
    /* Many blocks alone can do it too: a 314-label LttP function (data
     * decoded as code, under the instruction limit) overflowed cl's own
     * stack at /O1 (exit 0xC00000FD) */
    return insns > HUGE_FUNC_INSNS || func->num_blocks > HUGE_FUNC_BLOCKS;
}

void translate_function(TranslateCtx* ctx, const Function* func) {
    bool huge = function_is_huge(ctx, func);
    emit_raw(ctx, "\n/* Function at 0x%08X (%s) */\n",
             func->entry, func->mode == CODE_ARM ? "ARM" : "Thumb");
    if (huge) emit_raw(ctx, "#ifdef _MSC_VER\n#pragma optimize(\"\", off)\n#endif\n");
    emit_raw(ctx, "void func_%08X(void) {\n", func->entry);
    emit_raw(ctx, "    RECOMP_ENTER(0x%08Xu);\n", func->entry);
    ctx->indent = 1;

    /* Sort blocks by address for correct emission order.
     * Blocks must be emitted in address order so that fallthrough
     * between blocks works correctly (BEQ skipping over code, etc). */
    u32* sorted_blocks = (u32*)malloc(func->num_blocks * sizeof(u32));
    memcpy(sorted_blocks, func->block_addrs, func->num_blocks * sizeof(u32));
    for (int i = 0; i < func->num_blocks - 1; i++) {
        for (int j = i + 1; j < func->num_blocks; j++) {
            if (sorted_blocks[j] < sorted_blocks[i]) {
                u32 tmp = sorted_blocks[i];
                sorted_blocks[i] = sorted_blocks[j];
                sorted_blocks[j] = tmp;
            }
        }
    }

    /* Keep only addresses that are real blocks: Phase 7 copies successor
     * addresses as they are, including branch targets out of ROM when the
     * "code" was data. A label that's never emitted can't be a goto target. */
    int nblocks = 0;
    for (int i = 0; i < func->num_blocks; i++) {
        /* exact-start lookup: blocks are sorted by start address */
        int lo = 0, hi = ctx->analysis->num_blocks - 1;
        bool exists = false;
        while (lo <= hi && !exists) {
            int mid = (lo + hi) / 2;
            u32 s = ctx->analysis->blocks[mid].start;
            if (s == sorted_blocks[i]) exists = true;
            else if (s < sorted_blocks[i]) lo = mid + 1;
            else hi = mid - 1;
        }
        if (exists && (nblocks == 0 || sorted_blocks[nblocks - 1] != sorted_blocks[i]))
            sorted_blocks[nblocks++] = sorted_blocks[i];
    }

    /* Build local block address set for goto validation */
    ctx->local_blocks = sorted_blocks;
    ctx->num_local_blocks = nblocks;

    /* A Thumb BL to setjmp: its continuation is where a longjmp resumes */
    ctx->setjmp_resume = 0;
    for (int b = 0; b < nblocks && !ctx->setjmp_resume; b++)
        for (int j = 0; j < ctx->analysis->num_blocks; j++) {
            const BasicBlock* bb = &ctx->analysis->blocks[j];
            if (bb->start != sorted_blocks[b]) continue;
            for (u32 a = bb->start; bb->mode == CODE_THUMB && a + 2 < bb->end; a += 2) {
                u16 hi = rom_read16(ctx->rom, a), lo = rom_read16(ctx->rom, a + 2);
                if ((hi & 0xF800) != 0xF000 || (lo & 0xF800) != 0xF800) continue;
                u32 t = a + 4 + (u32)((s32)((u32)hi << 21) >> 9) + ((lo & 0x7FFu) << 1);
                if (is_setjmp(ctx, t)) { ctx->setjmp_resume = (a + 4) | 1; break; }
            }
            break;
        }

    /* BX instructions that return through a register holding the entry LR
     * (MOV rN, lr on every path to them): returns, not cpu_bx dispatch */
    scan_saved_lr_returns(ctx, sorted_blocks, nblocks, func->entry);

    /* Blocks are emitted in address order, so a function that also owns code
     * below its entry (merged predecessors, Phase 7 copies) must jump to the
     * entry first or it would start running at its lowest block */
    if (nblocks > 0 && sorted_blocks[0] != func->entry && is_local_label(ctx, func->entry))
        emit_raw(ctx, "    goto label_%08X; /* entry */\n", func->entry);

    /* Translate each block (in address order) */
    for (int b = 0; b < nblocks; b++) {
        u32 block_addr = sorted_blocks[b];

        /* Find the block */
        BasicBlock* block = NULL;
        for (int j = 0; j < ctx->analysis->num_blocks; j++) {
            if (ctx->analysis->blocks[j].start == block_addr) {
                block = &ctx->analysis->blocks[j];
                break;
            }
        }
        if (!block) continue;

        /* Emit label for this block */
        emit_raw(ctx, "label_%08X: ;\n", block->start);
        emit(ctx, "cpu_fetches(%uu);", (block->end - block->start) / 2 + 2);  /* + a refill */

        if (block->mode == CODE_ARM) {
            for (u32 addr = block->start; addr < block->end; addr += 4) {
                u32 raw = rom_read32(ctx->rom, addr);
                ArmInsn insn = arm_decode(raw);
                translate_arm_insn(ctx, &insn, addr);
            }
        } else {
            u32 addr = block->start;
            while (addr < block->end) {
                u16 raw = rom_read16(ctx->rom, addr);
                ThumbInsn insn = thumb_decode(raw);

                /* Handle BL (two-part) */
                if (insn.type == THUMB_LONG_BRANCH && !insn.is_suffix) {
                    u16 next_raw = rom_read16(ctx->rom, addr + 2);
                    if (thumb_is_bl_suffix(next_raw)) {
                        ThumbInsn suffix = thumb_decode(next_raw);
                        u32 bl_target = (addr + 4) + (u32)insn.offset + suffix.imm;

                        char disasm_buf[256];
                        snprintf(disasm_buf, sizeof(disasm_buf), "BL 0x%08X", bl_target);
                        emit_comment(ctx, "0x%08X: %s", addr, disasm_buf);
                        emit(ctx, "r[14] = 0x%08Xu; /* return address */", (addr + 4) | 1);
                        emit(ctx, "g_ret = 0; func_%08X(); /* BL */", bl_target);
                        emit_called(ctx, (addr + 4) | 1);
                        addr += 4;
                        continue;
                    }
                }

                translate_thumb_insn(ctx, &insn, addr);
                addr += 2;
            }
        }

        /* A block that falls through must land on its successor even when
         * that isn't the next label emitted (blocks are emitted in address
         * order, and Phase 7 copies can interleave). Fall-through into code
         * owned by another function still just returns, as it always has:
         * tail-calling it broke Advance Wars' boot, because the analyzer
         * decodes past calls that never return (SWI 0, panics) into literal
         * pools that then "fall through" into the next function. Needs
         * noreturn detection first (ROADMAP). */
        bool falls_through = false;
        for (int s = 0; s < block->num_successors; s++)
            if (block->successors[s] == block->end) falls_through = true;
        u32 next_emitted = b + 1 < nblocks ? sorted_blocks[b + 1] : 0;
        if (falls_through && next_emitted != block->end) {
            /* Falling into code another function owns: follow it when that
             * code is a real prologue (m4a's SoundMain checks its lock, then
             * runs into a PUSH the prologue scan made a function of; without
             * this it returned holding the lock and the sound driver went
             * dead). A call's continuation is excluded: when it isn't ours,
             * the callee doesn't return. */
            bool ends_in_call = false, into_prologue = false;
            if (block->mode == CODE_THUMB) {
                u16 last = rom_read16(ctx->rom, block->end - 2);
                ends_in_call = (last & 0xF800) == 0xF800 || (last & 0xFF00) == 0xDF00;
                into_prologue = (rom_read16(ctx->rom, block->end) & 0xFE00) == 0xB400;
            } else {
                u32 last = rom_read32(ctx->rom, block->end - 4);
                ends_in_call = (last & 0x0F000000) == 0x0B000000 || (last & 0x0F000000) == 0x0F000000;
                into_prologue = (rom_read32(ctx->rom, block->end) & 0xFFFF0000) == 0xE92D0000;
            }
            if (is_local_label(ctx, block->end))
                emit(ctx, "goto label_%08X; /* fall through */", block->end);
            else if (into_prologue && !ends_in_call)
                emit(ctx, "func_%08X(); return; /* fall through into a function prologue */", block->end);
        }
        emit_raw(ctx, "\n");
    }

    ctx->indent = 0;
    ctx->local_blocks = NULL;
    ctx->num_local_blocks = 0;
    free(ctx->saved_lr_bx);
    ctx->saved_lr_bx = NULL;
    ctx->num_saved_lr_bx = 0;
    free(sorted_blocks);
    emit_raw(ctx, "}\n");
    if (huge) emit_raw(ctx, "#ifdef _MSC_VER\n#pragma optimize(\"\", on)\n#endif\n");
}

void translate_all(TranslateCtx* ctx) {
    translate_emit_header(ctx);

    for (int i = 0; i < ctx->analysis->num_functions; i++) {
        translate_function(ctx, &ctx->analysis->functions[i]);
    }

    translate_emit_footer(ctx);
}

/* ---- Multi-file translation ---- */

#ifdef _WIN32
#include <direct.h>
#define MKDIR(path) _mkdir(path)
#else
#include <sys/stat.h>
#define MKDIR(path) mkdir(path, 0755)
#endif

/* Collect all block start addresses that are branch targets but not function entries.
 * These need stub functions generated for them. */
static void collect_missing_targets(const AnalysisCtx* analysis,
                                    u32** out_stubs, int* out_count) {
    /* For each function, find branch targets that are NOT in that function's block list
     * and NOT already known function entries. These will become tail calls needing stubs. */
    int cap = 4096;
    u32* targets = malloc(sizeof(u32) * cap);
    int count = 0;

    for (int fi = 0; fi < analysis->num_functions; fi++) {
        const Function* func = &analysis->functions[fi];

        for (int bi = 0; bi < func->num_blocks; bi++) {
            /* Find this block */
            const BasicBlock* block = NULL;
            for (int j = 0; j < analysis->num_blocks; j++) {
                if (analysis->blocks[j].start == func->block_addrs[bi]) {
                    block = &analysis->blocks[j];
                    break;
                }
            }
            if (!block) continue;

            for (int s = 0; s < block->num_successors; s++) {
                u32 target = block->successors[s];
                if (target == 0) continue;

                /* Is it in this function's blocks? (would be a goto, not a call) */
                bool is_local = false;
                for (int k = 0; k < func->num_blocks; k++) {
                    if (func->block_addrs[k] == target) {
                        is_local = true;
                        break;
                    }
                }
                if (is_local) continue;

                /* Is it a known function entry? (already has implementation) */
                bool is_function = false;
                for (int j = 0; j < analysis->num_functions; j++) {
                    if (analysis->functions[j].entry == target) {
                        is_function = true;
                        break;
                    }
                }
                if (is_function) continue;

                /* Check for duplicates */
                bool dup = false;
                for (int j = 0; j < count; j++) {
                    if (targets[j] == target) { dup = true; break; }
                }
                if (dup) continue;

                if (count >= cap) {
                    cap *= 2;
                    targets = realloc(targets, sizeof(u32) * cap);
                }
                targets[count++] = target;
            }
        }
    }

    *out_stubs = targets;
    *out_count = count;
}

int translate_multi(const GbaRom* rom, const AnalysisCtx* analysis, const char* outdir) {
    MKDIR(outdir);

    int funcs_per_file = 100;
    int num_func_files = (analysis->num_functions + funcs_per_file - 1) / funcs_per_file;

    /* Collect block addresses that need stub functions */
    u32* stubs = NULL;
    int num_stubs = 0;
    int cap = 4096;
    collect_missing_targets(analysis, &stubs, &num_stubs);
    cap = num_stubs > cap ? num_stubs * 2 : cap;
    stubs = realloc(stubs, sizeof(u32) * cap);

    /* Also collect BL targets not in function list */
    for (int i = 0; i < analysis->num_blocks; i++) {
        const BasicBlock* block = &analysis->blocks[i];
        if (block->mode == CODE_THUMB) {
            for (u32 addr = block->start; addr + 4 <= block->end; addr += 2) {
                u16 raw = rom_read16(rom, addr);
                if (thumb_is_bl_prefix(raw)) {
                    u16 next = rom_read16(rom, addr + 2);
                    if (thumb_is_bl_suffix(next)) {
                        ThumbInsn prefix = thumb_decode(raw);
                        ThumbInsn suffix = thumb_decode(next);
                        u32 bl_target = (addr + 4) + (u32)prefix.offset + suffix.imm;

                        bool known = false;
                        for (int j = 0; j < analysis->num_functions && !known; j++)
                            if (analysis->functions[j].entry == bl_target) known = true;
                        for (int j = 0; j < num_stubs && !known; j++)
                            if (stubs[j] == bl_target) known = true;

                        if (!known) {
                            if (num_stubs >= cap) { cap *= 2; stubs = realloc(stubs, sizeof(u32) * cap); }
                            stubs[num_stubs++] = bl_target;
                        }
                        addr += 2;
                    }
                }
            }
        }
        if (block->mode == CODE_ARM) {
            for (u32 addr = block->start; addr < block->end; addr += 4) {
                u32 raw32 = rom_read32(rom, addr);
                ArmInsn insn = arm_decode(raw32);
                if (insn.type == ARM_BL) {
                    u32 bl_target = addr + 8 + (u32)insn.branch_offset;
                    bool known = false;
                    for (int j = 0; j < analysis->num_functions && !known; j++)
                        if (analysis->functions[j].entry == bl_target) known = true;
                    for (int j = 0; j < num_stubs && !known; j++)
                        if (stubs[j] == bl_target) known = true;
                    if (!known) {
                        if (num_stubs >= cap) { cap *= 2; stubs = realloc(stubs, sizeof(u32) * cap); }
                        stubs[num_stubs++] = bl_target;
                    }
                }
            }
        }
    }
    printf("[translate] %d stub functions needed\n", num_stubs);

    /* 1. Write game.h - forward declarations (including stubs) */
    {
        char path[512];
        snprintf(path, sizeof(path), "%s/game.h", outdir);
        FILE* f = fopen(path, "w");
        if (!f) return -1;

        fprintf(f, "/* Auto-generated by gbarecomp - %s (%s) */\n", rom->title, rom->game_code);
        fprintf(f, "#ifndef GAME_H\n#define GAME_H\n\n");
        fprintf(f, "#include \"gba_runtime.h\"\n\n");
        for (int i = 0; i < analysis->num_functions; i++) {
            fprintf(f, "void func_%08X(void);\n", analysis->functions[i].entry);
        }
        for (int i = 0; i < num_stubs; i++) {
            fprintf(f, "void func_%08X(void);\n", stubs[i]);
        }
        fprintf(f, "\nvoid game_entry(void);\n");
        fprintf(f, "\n#endif /* GAME_H */\n");
        fclose(f);
    }

    /* 2. Write function files (funcs_000.c, funcs_001.c, ...) */
    for (int file_idx = 0; file_idx < num_func_files; file_idx++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/funcs_%03d.c", outdir, file_idx);
        FILE* f = fopen(path, "w");
        if (!f) return -1;

        fprintf(f, "/* Auto-generated by gbarecomp - %s (%s) - Part %d/%d */\n",
                rom->title, rom->game_code, file_idx + 1, num_func_files);
        fprintf(f, "#include \"game.h\"\n\n");

        TranslateCtx* ctx = translate_create(rom, analysis, f);

        int start = file_idx * funcs_per_file;
        int end = start + funcs_per_file;
        if (end > analysis->num_functions) end = analysis->num_functions;

        for (int i = start; i < end; i++) {
            translate_function(ctx, &analysis->functions[i]);
        }

        translate_free(ctx);
        fclose(f);
    }

    /* 3. Write stub files with real translated code where possible */
    {
        int stubs_per_file = 200;
        int num_stub_files = (num_stubs + stubs_per_file - 1) / stubs_per_file;

        for (int sf = 0; sf < num_stub_files; sf++) {
            char path[512];
            snprintf(path, sizeof(path), "%s/stubs_%03d.c", outdir, sf);
            FILE* f = fopen(path, "w");
            if (!f) continue;

            fprintf(f, "/* Stub functions - part %d/%d */\n", sf + 1, num_stub_files);
            fprintf(f, "#include \"game.h\"\n\n");

            TranslateCtx* stub_ctx = translate_create(rom, analysis, f);

            int start_idx = sf * stubs_per_file;
            int end_idx = start_idx + stubs_per_file;
            if (end_idx > num_stubs) end_idx = num_stubs;

            for (int i = start_idx; i < end_idx; i++) {
                u32 addr = stubs[i];

                /* Try to find the block at this address and translate it */
                bool found = false;
                for (int j = 0; j < analysis->num_blocks; j++) {
                    if (analysis->blocks[j].start == addr) {
                        /* Build a mini-function with this block and reachable successors */
                        Function temp_func;
                        memset(&temp_func, 0, sizeof(temp_func));
                        temp_func.entry = addr;
                        temp_func.mode = analysis->blocks[j].mode;

                        /* Bounded only as a runaway guard: a stub is a whole
                         * function body (a fixed 32 truncated big ones, and
                         * their missing blocks fell back to the interpreter). */
                        int temp_cap = 4096;
                        temp_func.block_addrs = malloc(sizeof(u32) * temp_cap);
                        temp_func.num_blocks = 0;

                        /* BFS: collect this block and reachable non-function blocks,
                         * including jump-table cases */
                        u32* queue = malloc(sizeof(u32) * temp_cap);
                        int qh = 0, qt = 0;
                        queue[qt++] = addr;

                        while (qh < qt && temp_func.num_blocks < temp_cap) {
                            u32 cur = queue[qh++];

                            /* Skip if already added */
                            bool dup = false;
                            for (int k = 0; k < temp_func.num_blocks; k++) {
                                if (temp_func.block_addrs[k] == cur) { dup = true; break; }
                            }
                            if (dup) continue;

                            /* Find this block in analysis */
                            const BasicBlock* blk = NULL;
                            for (int k = 0; k < analysis->num_blocks; k++) {
                                if (analysis->blocks[k].start == cur) {
                                    blk = &analysis->blocks[k];
                                    break;
                                }
                            }
                            if (!blk) continue;

                            temp_func.block_addrs[temp_func.num_blocks++] = cur;

                            /* Successors that aren't function entries, plus the
                             * cases of a jump table ending this block */
                            u32 succs[2 + 256];
                            int nsucc = 0;
                            for (int s = 0; s < blk->num_successors; s++)
                                if (blk->successors[s]) succs[nsucc++] = blk->successors[s];
                            for (int t = 0; t < analysis->num_jump_tables; t++) {
                                const JumpTable* jt = &analysis->jump_tables[t];
                                if (jt->branch_addr < blk->start || jt->branch_addr >= blk->end) continue;
                                for (int e = 0; e < jt->num_entries && nsucc < 2 + 256; e++)
                                    succs[nsucc++] = jt->targets[e];
                            }
                            for (int s = 0; s < nsucc && qt < temp_cap; s++) {
                                u32 succ = succs[s];
                                bool is_func = false;
                                for (int k = 0; k < analysis->num_functions; k++) {
                                    if (analysis->functions[k].entry == succ) {
                                        is_func = true;
                                        break;
                                    }
                                }
                                if (!is_func) {
                                    queue[qt++] = succ;
                                }
                            }
                        }
                        free(queue);

                        if (temp_func.num_blocks > 0) {
                            translate_function(stub_ctx, &temp_func);
                            found = true;
                        }
                        free(temp_func.block_addrs);
                        break;
                    }
                }

                if (!found) {
                    fprintf(f, "void func_%08X(void) { /* no block found */ }\n", addr);
                }
            }

            translate_free(stub_ctx);
            fclose(f);
        }

        /* Update CMakeLists to use stub files */
        /* (handled below in CMakeLists generation) */
    }

    /* 3b. Write unresolved.c - empty bodies for ALL functions declared in
     * game.h that don't have a definition in funcs_*.c or stubs_*.c.
     * This catches functions referenced by translated code that weren't
     * in the analysis (e.g., calls from stub functions into unanalyzed code). */
    {
        char path[512];
        snprintf(path, sizeof(path), "%s/unresolved.c", outdir);
        FILE* f = fopen(path, "w");
        if (f) {
            fprintf(f, "/* Unresolved functions - trap stubs for unanalyzed code */\n");
            fprintf(f, "#include \"game.h\"\n");
            fprintf(f, "#include <stdio.h>\n\n");

            /* Build set of all defined function addresses (funcs + stubs) */
            int defined_cap = analysis->num_functions + num_stubs;
            u32* defined = malloc(sizeof(u32) * defined_cap);
            int ndef = 0;
            for (int i = 0; i < analysis->num_functions; i++)
                defined[ndef++] = analysis->functions[i].entry;
            for (int i = 0; i < num_stubs; i++)
                defined[ndef++] = stubs[i];

            /* Scan ALL generated C files for func_XXXXXXXX references and
             * generate stubs for any that aren't in the defined set.
             * This is the most reliable approach - catches BL targets,
             * tail branch targets, and any other references. */
            int unresolved_cap = 2048;
            u32* unresolved = malloc(sizeof(u32) * unresolved_cap);
            int num_unresolved = 0;

            /* Scan funcs_*.c and stubs_*.c files */
            const char* scan_prefixes[] = { "funcs_", "stubs_", NULL };
            for (int pi = 0; scan_prefixes[pi]; pi++) {
                for (int fi2 = 0; fi2 < 999; fi2++) {
                    char scan_path[512];
                    snprintf(scan_path, sizeof(scan_path), "%s/%s%03d.c", outdir, scan_prefixes[pi], fi2);
                    FILE* sf = fopen(scan_path, "rb");
                    if (!sf) break;

                    /* Read file and scan for func_XXXXXXXX( patterns */
                    fseek(sf, 0, SEEK_END);
                    long file_sz = ftell(sf);
                    fseek(sf, 0, SEEK_SET);
                    char* file_buf = malloc(file_sz + 1);
                    fread(file_buf, 1, file_sz, sf);
                    file_buf[file_sz] = '\0';
                    fclose(sf);

                    char* p = file_buf;
                    while ((p = strstr(p, "func_")) != NULL) {
                        /* Parse the hex address */
                        char* hex_start = p + 5;
                        u32 addr = 0;
                        int digits = 0;
                        while (digits < 8 && ((hex_start[digits] >= '0' && hex_start[digits] <= '9') ||
                               (hex_start[digits] >= 'A' && hex_start[digits] <= 'F') ||
                               (hex_start[digits] >= 'a' && hex_start[digits] <= 'f'))) {
                            char c = hex_start[digits];
                            addr = addr * 16;
                            if (c >= '0' && c <= '9') addr += c - '0';
                            else if (c >= 'A' && c <= 'F') addr += c - 'A' + 10;
                            else addr += c - 'a' + 10;
                            digits++;
                        }
                        p = hex_start + digits;
                        if (digits != 8) continue;
                        /* Accept any addr the translator emitted as a function call.
                         * Previously restricted to ROM (0x08), but translator can emit
                         * calls to garbage targets (e.g. BL after a misanalyzed undefined
                         * instruction). Skipping them here produces link errors; better
                         * to emit a trap stub so the link succeeds and the call faults
                         * at runtime if ever reached. */

                        /* Check if defined */
                        bool is_def = false;
                        for (int j = 0; j < ndef && !is_def; j++)
                            if (defined[j] == addr) is_def = true;
                        if (is_def) continue;

                        /* Check not already unresolved */
                        bool dup = false;
                        for (int j = 0; j < num_unresolved && !dup; j++)
                            if (unresolved[j] == addr) dup = true;
                        if (dup) continue;

                        if (num_unresolved >= unresolved_cap) {
                            unresolved_cap *= 2;
                            unresolved = realloc(unresolved, sizeof(u32) * unresolved_cap);
                        }
                        unresolved[num_unresolved++] = addr;
                    }
                    free(file_buf);
                }
            }

            fprintf(f, "/* %d unresolved function targets */\n\n", num_unresolved);
            for (int i = 0; i < num_unresolved; i++) {
                fprintf(f, "void func_%08X(void) {\n", unresolved[i]);
                fprintf(f, "    static int warn = 0;\n");
                fprintf(f, "    if (++warn <= 3) {\n");
                fprintf(f, "        fprintf(stderr, \"[unresolved] func_%08X called\\n\");\n", unresolved[i]);
                fprintf(f, "    }\n");
                fprintf(f, "}\n\n");
            }

            fclose(f);
            printf("[translate] %d unresolved function stubs generated\n", num_unresolved);

            /* Append unresolved declarations to game.h (before the #endif) */
            if (num_unresolved > 0) {
                char gameh_path[512];
                snprintf(gameh_path, sizeof(gameh_path), "%s/game.h", outdir);
                FILE* gh = fopen(gameh_path, "a");
                if (gh) {
                    /* Rewind past the #endif line we already wrote */
                    /* Actually, just append - the #endif already closed the guard,
                     * so reopen without the guard by just declaring in the file.
                     * Simplest: write the file fresh with all declarations. */
                    fclose(gh);

                    gh = fopen(gameh_path, "w");
                    if (gh) {
                        fprintf(gh, "/* Auto-generated by gbarecomp - %s (%s) */\n", rom->title, rom->game_code);
                        fprintf(gh, "#ifndef GAME_H\n#define GAME_H\n\n");
                        fprintf(gh, "#include \"gba_runtime.h\"\n\n");
                        for (int i = 0; i < analysis->num_functions; i++)
                            fprintf(gh, "void func_%08X(void);\n", analysis->functions[i].entry);
                        for (int i = 0; i < num_stubs; i++)
                            fprintf(gh, "void func_%08X(void);\n", stubs[i]);
                        fprintf(gh, "\n/* Unresolved function declarations (%d) */\n", num_unresolved);
                        for (int i = 0; i < num_unresolved; i++)
                            fprintf(gh, "void func_%08X(void);\n", unresolved[i]);
                        fprintf(gh, "\nvoid game_entry(void);\n");
                        fprintf(gh, "\n#endif /* GAME_H */\n");
                        fclose(gh);
                    }
                }
            }

            free(unresolved);
            free(defined);
        }
    }

    /* 4. Write game_entry.c with BX dispatch table */
    {
        char path[512];
        snprintf(path, sizeof(path), "%s/game_entry.c", outdir);
        FILE* f = fopen(path, "w");
        if (!f) return -1;

        fprintf(f, "/* Auto-generated by gbarecomp - %s (%s) */\n", rom->title, rom->game_code);
        fprintf(f, "#include \"game.h\"\n");
        fprintf(f, "#include \"gba/display.h\"\n");
        fprintf(f, "#include <stdio.h>\n\n");

        TranslateCtx* ctx = translate_create(rom, analysis, f);
        translate_emit_footer(ctx);
        translate_free(ctx);

        /* Generate BX dispatch table */
        fprintf(f, "\n/* BX dispatch table - maps runtime addresses to recompiled functions */\n");
        fprintf(f, "typedef struct { u32 addr; void (*func)(void); } BxEntry;\n\n");
        fprintf(f, "static const BxEntry bx_table[] = {\n");
        for (int i = 0; i < analysis->num_functions; i++) {
            u32 entry = analysis->functions[i].entry;
            /* Thumb functions have bit 0 set in BX target */
            u32 bx_addr = entry;
            if (analysis->functions[i].mode == CODE_THUMB) {
                bx_addr |= 1;
            }
            fprintf(f, "    { 0x%08Xu, func_%08X },\n", bx_addr, entry);
        }
        fprintf(f, "};\n");
        fprintf(f, "static const int bx_table_size = %d;\n\n", analysis->num_functions);

        /* Lookups by entry address (either Thumb bit), for the validator */
        fprintf(f, "static int bx_find(u32 addr) {\n");
        fprintf(f, "    int lo = 0, hi = bx_table_size - 1;\n");
        fprintf(f, "    while (lo <= hi) {\n");
        fprintf(f, "        int mid = (lo + hi) / 2;\n");
        fprintf(f, "        u32 a = bx_table[mid].addr & ~1u;\n");
        fprintf(f, "        if (a == addr) return mid;\n");
        fprintf(f, "        if (a < addr) lo = mid + 1; else hi = mid - 1;\n");
        fprintf(f, "    }\n");
        fprintf(f, "    return -1;\n");
        fprintf(f, "}\n");
        fprintf(f, "u32 recomp_lookup(u32 addr) { int i = bx_find(addr); return i < 0 ? 0 : bx_table[i].addr; }\n");
        fprintf(f, "void (*recomp_lookup_fn(u32 addr))(void) { int i = bx_find(addr); return i < 0 ? 0 : bx_table[i].func; }\n\n");

        /* Binary search BX dispatcher */
        fprintf(f, "int g_bx_depth = 0;\n");
        fprintf(f, "void cpu_bx(u32 target) {\n");
        fprintf(f, "    /* NULL targets */\n");
        fprintf(f, "    if (target == 0 || target == 1) return;\n");
        fprintf(f, "    /* Runaway-recursion guard only: real code nests callbacks, and a\n");
        fprintf(f, "     * dropped call is silent corruption, so say so when it happens. */\n");
        fprintf(f, "    if (g_bx_depth > 512) {\n");
        fprintf(f, "        static int warned = 0;\n");
        fprintf(f, "        if (warned++ < 5) fprintf(stderr, \"[cpu_bx] depth limit: dropping call to 0x%%08X\\n\", target);\n");
        fprintf(f, "        r[15] = target; return;\n");
        fprintf(f, "    }\n");
        fprintf(f, "    /* RAM targets: pre-compiled IWRAM functions or stub */\n");
        fprintf(f, "    if ((target >> 24) == 0x02 || (target >> 24) == 0x03) {\n");
        fprintf(f, "        run_iwram_function(target);\n");
        fprintf(f, "        return;\n");
        fprintf(f, "    }\n");
        fprintf(f, "    /* Binary search the dispatch table */\n");
        fprintf(f, "    int lo = 0, hi = bx_table_size - 1;\n");
        fprintf(f, "    while (lo <= hi) {\n");
        fprintf(f, "        int mid = (lo + hi) / 2;\n");
        fprintf(f, "        if (bx_table[mid].addr == target) {\n");
        fprintf(f, "            g_bx_depth++;\n");
        fprintf(f, "            bx_table[mid].func();\n");
        fprintf(f, "            g_bx_depth--;\n");
        fprintf(f, "            return;\n");
        fprintf(f, "        } else if (bx_table[mid].addr < target) {\n");
        fprintf(f, "            lo = mid + 1;\n");
        fprintf(f, "        } else {\n");
        fprintf(f, "            hi = mid - 1;\n");
        fprintf(f, "        }\n");
        fprintf(f, "    }\n");
        fprintf(f, "    /* ROM target not in bx_table - could be a function pointer to a handler\n");
        fprintf(f, "     * that the static analyzer didn't discover (e.g. entry in a state-dispatch\n");
        fprintf(f, "     * table reached only by indirect call). Run it through the interpreter so\n");
        fprintf(f, "     * the call actually executes. Falls back to r[15] for non-code targets. */\n");
        fprintf(f, "    if ((target >> 24) >= 0x08 && (target >> 24) <= 0x0D) {\n");
        fprintf(f, "        run_iwram_function(target);\n");
        fprintf(f, "        return;\n");
        fprintf(f, "    }\n");
        fprintf(f, "    r[15] = target;\n");
        fprintf(f, "}\n\n");

        /* main() - static recomp entry point. No emulator, just init and go. */
        fprintf(f, "int main(int argc, char* argv[]) {\n");
        fprintf(f, "    const char* rom_path = display_parse_args(argc, argv);\n");
        fprintf(f, "    if (!rom_path) rom_path = \"game.gba\";\n");
        fprintf(f, "    gba_init(rom_path);\n");
        fprintf(f, "    /* Run the recompiled game with SoftReset support */\n");
        fprintf(f, "    gba_run(game_entry);\n");
        fprintf(f, "    gba_shutdown();\n");
        fprintf(f, "    return 0;\n");
        fprintf(f, "}\n");
        fclose(f);
    }

    /* 4. Write CMakeLists.txt */
    {
        char path[512];
        snprintf(path, sizeof(path), "%s/CMakeLists.txt", outdir);
        FILE* f = fopen(path, "w");
        if (!f) return -1;

        fprintf(f, "# Auto-generated by gbarecomp\n");
        fprintf(f, "cmake_minimum_required(VERSION 3.16)\n");
        fprintf(f, "project(%s C CXX)\n\n", rom->game_code);
        fprintf(f, "set(CMAKE_C_STANDARD 11)\n");
        fprintf(f, "set(CMAKE_C_STANDARD_REQUIRED ON)\n\n");
        fprintf(f, "if(MSVC)\n");
        fprintf(f, "    # /O1 not /O2: huge generated TUs (>2MB) make /O2's regalloc burn 20+ min/file.\n");
        fprintf(f, "    # /MP enables parallel cl.exe across files.\n");
        fprintf(f, "    add_compile_options(/W2 /wd4244 /wd4146 /wd4018 /wd4047 /wd4024 /O1 /MP)\n");
        fprintf(f, "    # clang-cl (a build farm): every block gets a label, most unused\n");
        fprintf(f, "    if(CMAKE_C_COMPILER_ID STREQUAL \"Clang\")\n");
        fprintf(f, "        add_compile_options(-Wno-unused-label)\n");
        fprintf(f, "    endif()\n");
        fprintf(f, "else()\n");
        fprintf(f, "    add_compile_options(-Wall -Wno-unused-label -Wno-pointer-to-int-cast -O1)\n");
        fprintf(f, "endif()\n\n");
        fprintf(f, "# No ImGui or mGBA dependencies - pure static recomp\n\n");
        fprintf(f, "set(SOURCES\n");
        fprintf(f, "    game_entry.c\n");
        fprintf(f, "    runtime.c\n");
        fprintf(f, "    display.c\n");
        fprintf(f, "    unresolved.c\n");
        {
            int stubs_per_file = 200;
            int nsf = (num_stubs + stubs_per_file - 1) / stubs_per_file;
            for (int i = 0; i < nsf; i++) {
                fprintf(f, "    stubs_%03d.c\n", i);
            }
        }
        for (int i = 0; i < num_func_files; i++) {
            fprintf(f, "    funcs_%03d.c\n", i);
        }
        fprintf(f, ")\n\n");
        fprintf(f, "add_executable(%s ${SOURCES})\n", rom->game_code);
        fprintf(f, "target_include_directories(%s PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})\n\n", rom->game_code);
        /* SDL2 integration */
        fprintf(f, "# SDL2 display\n");
        fprintf(f, "find_package(SDL2 CONFIG QUIET)\n");
        fprintf(f, "if(SDL2_FOUND)\n");
        fprintf(f, "    target_link_libraries(%s PRIVATE SDL2::SDL2 SDL2::SDL2main)\n", rom->game_code);
        fprintf(f, "elseif(EXISTS C:/vcpkg/installed/x64-windows/include/SDL2/SDL.h)\n");
        fprintf(f, "    target_include_directories(%s PRIVATE C:/vcpkg/installed/x64-windows/include)\n", rom->game_code);
        fprintf(f, "    target_link_directories(%s PRIVATE C:/vcpkg/installed/x64-windows/lib)\n", rom->game_code);
        fprintf(f, "    target_link_libraries(%s PRIVATE SDL2 SDL2main)\n", rom->game_code);
        fprintf(f, "else()\n");
        fprintf(f, "    # No SDL2 (a build farm, CI): a headless-only build, enough for\n");
        fprintf(f, "    # --headless runs, --record and the conformance harness\n");
        fprintf(f, "    message(STATUS \"SDL2 not found: building headless-only\")\n");
        fprintf(f, "    target_compile_definitions(%s PRIVATE GBA_NO_SDL)\n", rom->game_code);
        fprintf(f, "endif()\n\n");
        /* Stack size for deep call chains */
        fprintf(f, "if(MSVC)\n");
        fprintf(f, "    target_link_options(%s PRIVATE /STACK:16777216 /SUBSYSTEM:CONSOLE)\n", rom->game_code);
        fprintf(f, "endif()\n");
        fclose(f);
    }

    /* 5. Copy headers into output directory for standalone build */
    {
        char src_path[512], dst_path[512];
        char buf[8192];
        size_t n;
        FILE *fin, *fout;

        /* Copy gba_runtime.h */
        snprintf(dst_path, sizeof(dst_path), "%s/gba_runtime.h", outdir);
        /* Find the gbarecomp include directory relative to the executable.
         * For robustness, try environment variable or known paths. */
        const char* header_files[] = {
            "include/gba/gba_runtime.h",
            "../include/gba/gba_runtime.h",
            "../../include/gba/gba_runtime.h",
            NULL
        };
        fin = NULL;
        for (int i = 0; header_files[i] && !fin; i++) {
            fin = fopen(header_files[i], "rb");
        }
        if (fin) {
            fout = fopen(dst_path, "wb");
            if (fout) {
                while ((n = fread(buf, 1, sizeof(buf), fin)) > 0)
                    fwrite(buf, 1, n, fout);
                fclose(fout);
            }
            fclose(fin);
        }

        /* Create gba/ subdirectory and copy types.h, display.h */
        snprintf(dst_path, sizeof(dst_path), "%s/gba", outdir);
        MKDIR(dst_path);

        const char* sub_headers[] = { "types.h", "display.h", "gba_runtime.h", NULL };
        for (int i = 0; sub_headers[i]; i++) {
            fin = NULL;
            const char* sub_paths[] = {
                "include/gba/%s",
                "../include/gba/%s",
                "../../include/gba/%s",
                NULL
            };
            for (int j = 0; sub_paths[j] && !fin; j++) {
                snprintf(src_path, sizeof(src_path), sub_paths[j], sub_headers[i]);
                fin = fopen(src_path, "rb");
            }
            if (fin) {
                snprintf(dst_path, sizeof(dst_path), "%s/gba/%s", outdir, sub_headers[i]);
                fout = fopen(dst_path, "wb");
                if (fout) {
                    while ((n = fread(buf, 1, sizeof(buf), fin)) > 0)
                        fwrite(buf, 1, n, fout);
                    fclose(fout);
                }
                fclose(fin);
            }
        }

        /* Copy runtime.c and display.c so the generated project builds standalone
         * without manual file copies. */
        const char* runtime_files[] = { "runtime.c", "display.c", NULL };
        for (int i = 0; runtime_files[i]; i++) {
            const char* search[] = {
                "src/%s", "../src/%s", "../../src/%s", NULL
            };
            fin = NULL;
            for (int j = 0; search[j] && !fin; j++) {
                snprintf(src_path, sizeof(src_path), search[j], runtime_files[i]);
                fin = fopen(src_path, "rb");
            }
            if (fin) {
                snprintf(dst_path, sizeof(dst_path), "%s/%s", outdir, runtime_files[i]);
                fout = fopen(dst_path, "wb");
                if (fout) {
                    while ((n = fread(buf, 1, sizeof(buf), fin)) > 0)
                        fwrite(buf, 1, n, fout);
                    fclose(fout);
                }
                fclose(fin);
            }
        }
    }

    free(stubs);
    return num_func_files + 3 + (num_stubs > 0 ? 1 : 0);
}
