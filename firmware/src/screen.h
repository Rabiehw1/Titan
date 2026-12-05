/* Titan's boot screen on VDP2: NBG0 as a 512x256, 16-colour bitmap over
 * the back screen colour. Register layouts follow Titan's VDP2 emulation
 * (vdp2_regs.hpp, vdp2_defs.hpp). */
#ifndef TITAN_SCREEN_H
#define TITAN_SCREEN_H
#include <stdint.h>

#define COLOR_TEXT   1
#define COLOR_ACCENT 2
#define COLOR_DIM    3

void screen_init(void);
void screen_clear_rows(int y, int height);
void screen_text(int x, int y, int scale, int color, const char *s);
/* Text centred on the 320-pixel-wide screen. */
void screen_text_centered(int y, int scale, int color, const char *s);
#endif
