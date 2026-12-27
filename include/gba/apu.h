/*
 * apu.h — GBA audio (APU) for the gbarecomp runtime.
 *
 * The two Direct Sound FIFOs (A/B: signed 8-bit samples, 8 x 32-bit words
 * each), SOUNDCNT_H/X and SOUNDBIAS, and a mixer that writes stereo int16 at
 * 32768 Hz into an output ring. The PSG registers are latched but the PSG
 * channels are not emulated. translate copies apu.c into the generated
 * project beside runtime.c/display.c and apu.h into gba/.
 *
 * Direct Sound follows GBATEK's description of the FIFO timing mode: on
 * an overflow of the timer a FIFO is attached to (SOUNDCNT_H bit 10 for A,
 * bit 14 for B; 0 = timer 0, 1 = timer 1) the FIFO moves one sample to the
 * output, where it is held until the next overflow, and a FIFO that is
 * running low requests 4 x 32-bit words from its sound DMA (DMA1/DMA2,
 * start timing 3). runtime.c does the DMA side: timer_overflow() refills a
 * FIFO holding fewer than 4 words (mGBA's threshold) before calling
 * apu_timer_overflow().
 *
 * Guest-visible APU state is serialized into the runtime's MachineState;
 * the output ring is not.
 */
#ifndef GBA_APU_H
#define GBA_APU_H

#include "gba/types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Size of the block apu_snapshot_save writes and apu_snapshot_load reads
 * (little-endian fields in a fixed order; apu.c checks it at compile time). */
#define APU_SNAPSHOT_BYTES 204u

/* Reset the APU to power-on state (FIFOs empty, registers
 * zero) and empty the output ring. */
void apu_init(void);

/* One write to a sound register, `offset` 0x60..0xAF in the I/O block,
 * `size` the access width in bytes (1/2/4). The runtime splits a 32-bit
 * store into two calls (offset, value, 4) and (offset + 2, value >> 16, 4).
 * Reads are not dispatched: they return the stored io_regs value, so the
 * SOUNDCNT_X channel status bits (0-3) are not updated. */
void apu_write(u32 offset, u32 value, int size);

/* Call on every overflow of timer 0 or 1. Each FIFO attached to `timer`
 * pops one sample (taking the next word when the current one is used up)
 * and holds it for the mixer until its next overflow. The caller does any
 * sound-DMA refill before this call. */
void apu_timer_overflow(int timer);

/* Sound-DMA refill support for runtime.c.
 * apu_fifo_tracks_timer: 1 when FIFO `fifo` (0 = A, 1 = B) pops on
 *   overflows of `timer`.
 * apu_fifo_level: words stored in the FIFO (0..8).
 * apu_fifo_dma_source / apu_link_dma: the DMA channel that refills the
 *   FIFO (0 = none). */
int  apu_fifo_tracks_timer(int fifo, int timer);
u32  apu_fifo_level(int fifo);
u32  apu_fifo_dma_source(int fifo);
void apu_link_dma(int fifo, u32 channel);

/* Snapshot of the guest-visible state (the output ring is not included).
 * save writes APU_SNAPSHOT_BYTES to dst; load reads as many from src. Both
 * return the byte count. */
u32 apu_snapshot_size(void);
u32 apu_snapshot_save(u8* dst);
u32 apu_snapshot_load(const u8* src);

/* ---- Host audio output ----
 *
 * gba_apu_copy_out: move up to `cap` stereo frames out of the output ring
 * into dst (room for 2 * cap s16: L, R, L, R, ...), 32768 Hz. Returns the
 * frames copied (0 when the ring is empty, dst is NULL or cap is 0). The
 * ring holds 4096 frames and drops the oldest when full. Not thread-safe:
 * call it from the thread that runs the machine. apu_step only runs when
 * the runtime is not validating (GBA_VALIDATE), so nothing is produced
 * during a validated call. */
u32 gba_apu_copy_out(s16* dst, u32 cap);

/* gba_apu_ring_reset: discard frames not yet copied out. A host that
 * restores a snapshot will usually want to call this. */
void gba_apu_ring_reset(void);

#ifdef __cplusplus
}
#endif
#endif /* GBA_APU_H */
