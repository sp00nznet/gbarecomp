#ifndef GBA_DISPLAY_H
#define GBA_DISPLAY_H
#include "gba/types.h"

/* Parse runtime flags (--headless, --record out.mp4, --frames N,
 * --screenshot out.bmp, --input script.txt). Returns the ROM path or NULL. */
const char* display_parse_args(int argc, char* argv[]);

/* Frame pacing (16 ms) when a window is up; nothing when headless. */
void display_pace(void);

/* Nonzero when running without a window (no frame pacing either). */
int display_headless(void);

/* --log-every K: frame-status line interval (0 = only the first 5 frames). */
long display_log_every(void);

/* --dump-at N file: path to snapshot memory to at frame N, or NULL. */
const char* display_dump_path(long frame);

/* Initialize SDL2 window (240x160 at 3x scale). Returns 0 on success. */
int display_init(void);

/* Compose scanline y from the current VRAM/palette/OAM/registers. The runtime
 * calls it at each visible line's HBlank, so mid-frame register changes show. */
void display_render_line(int y);

/* Present the composed frame (window, --record, --screenshot). */
void display_render_frame(void);

/* Poll SDL events. Returns 0 normally, 1 if quit requested. */
int display_poll_events(void);

/* Get current GBA key state (KEYINPUT register format, active-low). */
u16 display_get_keys(void);

/* Shutdown SDL. */
void display_shutdown(void);

/* ---- Embedding API ----
 * For hosts that drive the runtime themselves (a libretro-style core, a
 * browser build, a test harness). Additive: every call is inert unless the
 * host uses it, so the SDL and --input-script behaviour above is unchanged. */

/* Key injection: set the key source directly (same bit order as the SDL
 * path: bit set = pressed; display_get_keys applies the active-low inversion
 * at each VBlank refresh of KEYINPUT, as always). */
void display_set_keys(u16 pressed);

/* Forced composition: compose every frame, not only the kept ones
 * (record/screenshot), for a host that presents every frame. */
void display_force_render(void);

/* Pixel access: the composed 240x160 frame (ARGB8888; memory bytes
 * B,G,R,A). Written by the emulation thread each frame; read between frames. */
const u32* display_framebuf(void);

/* Frame-boundary hook: called once per VBlank from display_pace(), after the
 * frame is composed: the one point per frame where a host can take the frame
 * and hand back input. Replaces the SDL_Delay pacing when set. */
void display_set_pace_hook(void (*fn)(void));

#endif
