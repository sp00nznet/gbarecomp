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
 * For hosts that drive the runtime themselves. Nothing here changes
 * behaviour unless the host calls it. */

/* Set the pressed keys (bit set = pressed, KEYINPUT bit order). KEYINPUT
 * takes them, inverted, at the next VBlank. SDL input and an --input
 * script also write this state. */
void display_set_keys(u16 pressed);

/* Headless: compose every frame, not only recorded/screenshot ones. */
void display_force_render(void);

/* The composed 240x160 frame, ARGB8888 (alpha 0xFF), row-major. Lines are
 * drawn as the machine runs (headless: only with display_force_render or
 * on recorded/screenshot frames); read it from the pace hook. */
const u32* display_framebuf(void);

/* Called from display_pace() once per VBlank, after the frame is complete,
 * instead of the SDL_Delay pacing. */
void display_set_pace_hook(void (*fn)(void));

#endif
