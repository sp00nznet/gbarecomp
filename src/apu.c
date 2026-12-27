/*
 * apu.c — GBA audio (APU) for the gbarecomp runtime.
 *
 * See apu.h for the interface. Integer-only, no float.
 *
 * Sample generation: one stereo int16 output frame per 512 CPU cycles
 * (32768 Hz, the rate SOUNDBIAS selects at reset; SOUNDBIAS writes are
 * latched but the output rate stays fixed). At each output frame the mixer
 * takes the FIFOs' held samples per SOUNDCNT_H/X. FIFO consumption is not
 * on this grid: each FIFO pops on an overflow of its timer
 * (apu_timer_overflow).
 *
 * The PSG channels (0x60-0x81) and wave RAM (0x90-0x9F) are not emulated:
 * writes are latched and the channels produce no output.
 *
 * Snapshot: guest-visible state is serialized by apu_snapshot_save/load as
 * little-endian u32/u16 fields in a fixed order (the X-macro list below),
 * so the bytes do not depend on struct layout. The output ring is not
 * serialized, and neither is the low half of a 32-bit FIFO write
 * (pending_lo): it lives only between the two hook calls of one 32-bit
 * store.
 */

#include "gba/apu.h"
#include <string.h>

/* ---- constants ---------------------------------------------------------- */

#define APU_CYCLES_PER_SAMPLE 512u   /* 2^24 Hz / 32768 Hz */
#define FIFO_ENTRIES     8           /* 8 x 32-bit words = 32 samples */
#define RING_FRAMES      4096        /* output ring, stereo frames, drop-oldest */

/* ---- state -------------------------------------------------------------- */

/* Fifo fields after data[] (all u32, all serialized except pending_lo). */
#define FIFO_FIELDS(X) \
    X(wr) X(rd)        /* ring cursors (word indices, 0..7) */               \
    X(level)           /* words stored (0..8) */                             \
    X(shift)           /* word being consumed, low byte first */             \
    X(shift_remaining) /* bytes left in `shift` (0..4) */                    \
    X(hold)            /* byte output until the next overflow (int8) */    \
    X(dma_source)      /* DMA channel linked as the refill source, 0 = none */

typedef struct {
    u32 data[FIFO_ENTRIES];
#define DECL(f) u32 f;
    FIFO_FIELDS(DECL)
#undef DECL
    u32 pending_lo;    /* low half of a 32-bit write (0xA0 -> 0xA2) */
} Fifo;

typedef struct {
    Fifo   fa, fb;
    u16    regs[0x50 / 2];             /* latched 0x60..0xAF, action bits clear */
    u32    sample_acc;                 /* cycles toward the next output frame */
} ApuState;

#define REG(off) apu.regs[((off) - 0x60) >> 1]

#define ONE(f) + 4u
#define APU_SNAP_CALC \
    (2u * (FIFO_ENTRIES * 4u FIFO_FIELDS(ONE)) + \
     (0x50u / 2u) * 2u + 4u)

static ApuState apu;

/* Output ring: interleaved stereo int16, drop-oldest. */
static s16 ring[RING_FRAMES * 2];
static u32 ring_wr, ring_rd, ring_count;

/* ---- helpers ------------------------------------------------------------ */

static s32 clamp_s16(s32 v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return v;
}

/* FIFO reset (SOUNDCNT_H bits 11/15) clears the queue; the word being
 * shifted out and the held sample stay, as in mGBA. */
static void fifo_reset(Fifo* f) {
    f->wr = f->rd = f->level = 0;
}

/* A write to a full FIFO is dropped. */
static void fifo_push_word(Fifo* f, u32 word) {
    if (f->level == FIFO_ENTRIES) return;
    f->data[f->wr] = word;
    f->wr = (f->wr + 1) & (FIFO_ENTRIES - 1);
    f->level++;
}

/* ---- register writes ---------------------------------------------------- */

/* GBATEK: while SOUNDCNT_X bit 7 is clear, "all PSG registers at
 * 4000060h..4000081h are reset to zero" (SOUNDCNT_L included). */
static void apu_master_off(void) {
    for (u32 off = 0x60; off < 0x82; off += 2) REG(off) = 0;
}

/* `v` is the halfword at `reg` after the write, `mask` the bytes written. */
static void apu_write_reg(u32 reg, u16 v, u16 mask) {
    switch (reg) {
    case 0x82:                                   /* SOUNDCNT_H */
        if ((mask & 0xFF00) && (v & 0x0800)) fifo_reset(&apu.fa);
        if ((mask & 0xFF00) && (v & 0x8000)) fifo_reset(&apu.fb);
        break;
    case 0x84:                                   /* SOUNDCNT_X */
        if (!(v & 0x80)) apu_master_off();
        break;
    default:
        break;
    }
}

/* Bits that act on a write and are not kept in the latch: the PSG start
 * bits (bit 15 of the three CNT_X registers and SOUND4CNT_H, write-only)
 * and the FIFO resets. */
static u16 action_bits(u32 reg) {
    switch (reg) {
    case 0x64: case 0x6C: case 0x74: case 0x7C: return 0x8000;
    case 0x82: return 0x8800;
    default: return 0;
    }
}

void apu_write(u32 offset, u32 value, int size) {
    /* FIFO data: 0xA0/0xA2 = A, 0xA4/0xA6 = B. The runtime hands a 32-bit
     * store to the hook as two calls (offset, value, 4) then (offset+2,
     * value>>16, 4): the low half is latched and the high half pushes the
     * pair as one word, data 0 in the low byte. A halfword or byte write
     * is pushed as a word of its own with the other bytes zero; that is
     * an approximation. */
    if (offset >= 0xA0 && offset <= 0xA7) {
        Fifo* f = (offset < 0xA4) ? &apu.fa : &apu.fb;
        int is_hi = (offset & 0x02) != 0;
        if (size >= 4) {
            if (!is_hi) f->pending_lo = value & 0xFFFF;
            else fifo_push_word(f, ((value << 16) & 0xFFFF0000u) | f->pending_lo);
        } else {
            u32 shift = (offset & 3) * 8;
            fifo_push_word(f, (value & (size == 1 ? 0xFFu : 0xFFFFu)) << shift);
        }
        return;
    }
    if (offset < 0x60 || offset > 0x9F) return;

    u32 reg = offset & ~1u;
    u16 mask, v;
    if (size == 1) {
        mask = (offset & 1) ? 0xFF00 : 0x00FF;
        v = (u16)((offset & 1) ? (value & 0xFF) << 8 : (value & 0xFF));
    } else {
        mask = 0xFFFF;
        v = (u16)value;
    }

    u16 nv = (u16)((REG(reg) & ~mask) | (v & mask));
    REG(reg) = (u16)(nv & ~action_bits(reg));
    apu_write_reg(reg, nv, mask);
}

/* ---- timer-driven consumption ------------------------------------------- */

int apu_fifo_tracks_timer(int fifo, int timer) {
    u16 h = REG(0x82);
    u32 sel = fifo ? ((h >> 14) & 1u) : ((h >> 10) & 1u);
    return sel == (u32)timer;
}

void apu_timer_overflow(int timer) {
    for (int c = 0; c < 2; c++) {
        if (!apu_fifo_tracks_timer(c, timer)) continue;
        Fifo* f = c ? &apu.fb : &apu.fa;
        /* Pull the next word when the last one is used up, output its low
         * byte, then shift (mGBA's GBAAudioSampleFIFO order). Empty with
         * nothing in flight: the held sample is 0. */
        if (f->shift_remaining == 0 && f->level != 0) {
            f->shift = f->data[f->rd];
            f->rd = (f->rd + 1) & (FIFO_ENTRIES - 1);
            f->level--;
            f->shift_remaining = 4;
        }
        f->hold = f->shift & 0xFFu;
        if (f->shift_remaining != 0) {
            f->shift >>= 8;
            f->shift_remaining--;
        }
    }
}

u32 apu_fifo_level(int fifo) {
    return (fifo ? &apu.fb : &apu.fa)->level;
}
u32 apu_fifo_dma_source(int fifo) {
    return (fifo ? &apu.fb : &apu.fa)->dma_source;
}
void apu_link_dma(int fifo, u32 channel) {
    (fifo ? &apu.fb : &apu.fa)->dma_source = channel;
}

/* ---- output ring -------------------------------------------------------- */

void gba_apu_ring_reset(void) {
    ring_wr = ring_rd = ring_count = 0;
}

static void ring_push(s16 l, s16 r) {
    ring[ring_wr * 2] = l;
    ring[ring_wr * 2 + 1] = r;
    ring_wr = (ring_wr + 1) % RING_FRAMES;
    if (ring_count == RING_FRAMES) ring_rd = (ring_rd + 1) % RING_FRAMES;
    else ring_count++;
}

u32 gba_apu_copy_out(s16* dst, u32 cap) {
    if (!dst || cap == 0 || ring_count == 0) return 0;
    u32 n = cap < ring_count ? cap : ring_count;
    for (u32 i = 0; i < n; i++) {
        u32 src = (ring_rd + i) % RING_FRAMES;
        dst[i * 2]     = ring[src * 2];
        dst[i * 2 + 1] = ring[src * 2 + 1];
    }
    ring_rd = (ring_rd + n) % RING_FRAMES;
    ring_count -= n;
    return n;
}

/* ---- mixer -------------------------------------------------------------- */

static s32 s8_of(u32 b) { return (s32)(b & 0xFF) - (s32)((b & 0x80) << 1); }

/* Levels are in 10-bit output units (a FIFO at 100 % spans -512..508, as
 * mGBA's `sample << 2`), scaled by 64 into int16 and clamped. */
static void apu_emit_sample(void) {
    s32 L = 0, R = 0;
    u16 chh = REG(0x82);

    if (REG(0x84) & 0x80) {
        s32 a = s8_of(apu.fa.hold) * ((chh & 0x4) ? 4 : 2);   /* bit 2: A 100 % */
        s32 b = s8_of(apu.fb.hold) * ((chh & 0x8) ? 4 : 2);   /* bit 3: B 100 % */
        if (chh & 0x0100) R += a;
        if (chh & 0x0200) L += a;
        if (chh & 0x1000) R += b;
        if (chh & 0x2000) L += b;
    }
    ring_push((s16)clamp_s16(L * 64), (s16)clamp_s16(R * 64));
}

void apu_step(u32 cycles) {
    apu.sample_acc += cycles;
    while (apu.sample_acc >= APU_CYCLES_PER_SAMPLE) {
        apu.sample_acc -= APU_CYCLES_PER_SAMPLE;
        apu_emit_sample();
    }
}

/* ---- init --------------------------------------------------------------- */

void apu_init(void) {
    memset(&apu, 0, sizeof(apu));
    gba_apu_ring_reset();
}

/* ---- snapshot ----------------------------------------------------------- */

u32 apu_snapshot_size(void) { return APU_SNAPSHOT_BYTES; }

static void put_u16(u8* p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void put_u32(u8* p, u32 v) {
    p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}
static u16 get_u16(const u8* p) { return (u16)(p[0] | (p[1] << 8)); }
static u32 get_u32(const u8* p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

u32 apu_snapshot_save(u8* dst) {
    u8* p = dst;
#define PUT(f) put_u32(p, s->f); p += 4;
    for (int c = 0; c < 2; c++) {
        const Fifo* s = c ? &apu.fb : &apu.fa;
        for (int i = 0; i < FIFO_ENTRIES; i++) { put_u32(p, s->data[i]); p += 4; }
        FIFO_FIELDS(PUT)
    }
#undef PUT
    for (int i = 0; i < 0x50 / 2; i++) { put_u16(p, apu.regs[i]); p += 2; }
    put_u32(p, apu.sample_acc); p += 4;
    return (u32)(p - dst);
}

u32 apu_snapshot_load(const u8* src) {
    const u8* p = src;
#define GET(f) s->f = get_u32(p); p += 4;
    for (int c = 0; c < 2; c++) {
        Fifo* s = c ? &apu.fb : &apu.fa;
        for (int i = 0; i < FIFO_ENTRIES; i++) { s->data[i] = get_u32(p); p += 4; }
        FIFO_FIELDS(GET)
        s->pending_lo = 0;
    }
#undef GET
    for (int i = 0; i < 0x50 / 2; i++) { apu.regs[i] = get_u16(p); p += 2; }
    apu.sample_acc = get_u32(p); p += 4;
    return (u32)(p - src);
}

_Static_assert(APU_SNAP_CALC == APU_SNAPSHOT_BYTES,
               "apu.h APU_SNAPSHOT_BYTES != serialized size; update both");
