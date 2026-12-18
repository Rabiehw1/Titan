#include "screen.h"
#include "font.h"
#include "titan.h"

#define BITMAP_WIDTH  512
#define BITMAP_HEIGHT 256
#define BITMAP_PITCH  (BITMAP_WIDTH / 2) /* 4 bits per pixel */
#define BACK_COLOR_OFFSET 0x7FFFEu      /* last word of VRAM */

static uint16_t rgb(unsigned r, unsigned g, unsigned b)
{
    /* RGB555: red in bits 0-4, green 5-9, blue 10-14. */
    return (uint16_t)((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10));
}

void screen_init(void)
{
    REG16(VDP2_REG(0x000)) = 0x0000; /* TVMD: display off, 320x224 */
    REG16(VDP2_REG(0x00E)) = 0x0000; /* RAMCTL: colour RAM mode 0 */

    /* VRAM cycle patterns: NBG0 bitmap data on A0's first slot, the CPU on
     * the rest. */
    REG16(VDP2_REG(0x010)) = 0x4EEE; /* CYCA0L */
    REG16(VDP2_REG(0x012)) = 0xEEEE; /* CYCA0U */
    for (uint32_t o = 0x014; o <= 0x01E; o += 2) {
        REG16(VDP2_REG(o)) = 0xEEEE; /* CYCA1, CYCB0, CYCB1 */
    }

    for (uint32_t i = 0; i < BITMAP_PITCH * BITMAP_HEIGHT; i += 4) {
        REG32(VDP2_VRAM + i) = 0;
    }

    REG16(VDP2_CRAM + 0 * 2) = 0;
    REG16(VDP2_CRAM + COLOR_TEXT * 2) = rgb(240, 240, 240);
    REG16(VDP2_CRAM + COLOR_ACCENT * 2) = rgb(232, 184, 72);
    REG16(VDP2_CRAM + COLOR_DIM * 2) = rgb(136, 148, 176);

    REG16(VDP2_VRAM + BACK_COLOR_OFFSET) = 0; /* black until the game or a disc error */
    REG16(VDP2_REG(0x0AC)) = (uint16_t)((BACK_COLOR_OFFSET >> 17) & 7); /* BKTAU */
    REG16(VDP2_REG(0x0AE)) = (uint16_t)(BACK_COLOR_OFFSET >> 1);       /* BKTAL */

    REG16(VDP2_REG(0x028)) = 0x0002; /* CHCTLA: NBG0 bitmap, 512x256, 16 colours */
    REG16(VDP2_REG(0x02C)) = 0x0000; /* BMPNA: palette 0 */
    REG16(VDP2_REG(0x03C)) = 0x0000; /* MPOFN: bitmap at VRAM 0 */
    REG16(VDP2_REG(0x070)) = 0;      /* SCXIN0 */
    REG16(VDP2_REG(0x074)) = 0;      /* SCYIN0 */
    REG16(VDP2_REG(0x078)) = 1;      /* ZMXIN0: scale 1.0 */
    REG16(VDP2_REG(0x07A)) = 0;
    REG16(VDP2_REG(0x07C)) = 1;      /* ZMYIN0 */
    REG16(VDP2_REG(0x07E)) = 0;
    REG16(VDP2_REG(0x0F8)) = 0x0006; /* PRINA: NBG0 priority 6 */
    REG16(VDP2_REG(0x020)) = 0x0001; /* BGON: NBG0 on */

    REG16(VDP2_REG(0x000)) = 0x8000; /* TVMD: display on */
}

static void plot(int x, int y, int color)
{
    if (x < 0 || y < 0 || x >= BITMAP_WIDTH || y >= BITMAP_HEIGHT) {
        return;
    }
    const uint32_t offset = (uint32_t)y * BITMAP_PITCH + (uint32_t)(x >> 1);
    volatile uint16_t *word = (volatile uint16_t *)(VDP2_VRAM + (offset & ~1u));
    /* Two pixels per byte, the left one in the high nibble. */
    const unsigned shift = ((offset & 1) ? 0 : 8) + ((x & 1) ? 0 : 4);
    *word = (uint16_t)((*word & ~(0xFu << shift)) | ((unsigned)color << shift));
}

void screen_clear_rows(int y, int height)
{
    for (int row = y; row < y + height && row < BITMAP_HEIGHT; row++) {
        if (row < 0) {
            continue;
        }
        for (uint32_t i = 0; i < BITMAP_PITCH; i += 4) {
            REG32(VDP2_VRAM + (uint32_t)row * BITMAP_PITCH + i) = 0;
        }
    }
}

void screen_text(int x, int y, int scale, int color, const char *s)
{
    for (; *s; s++, x += 6 * scale) {
        const unsigned c = (unsigned char)*s;
        if (c < 32 || c > 127) {
            continue;
        }
        const uint8_t *glyph = font_glyphs[c - 32];
        for (int row = 0; row < 7; row++) {
            for (int col = 0; col < 5; col++) {
                if (!(glyph[row] & (0x10 >> col))) {
                    continue;
                }
                for (int dy = 0; dy < scale; dy++) {
                    for (int dx = 0; dx < scale; dx++) {
                        plot(x + col * scale + dx, y + row * scale + dy, color);
                    }
                }
            }
        }
    }
}

void screen_text_centered(int y, int scale, int color, const char *s)
{
    int n = 0;
    while (s[n]) {
        n++;
    }
    const int width = n * 6 * scale - scale;
    screen_text((320 - width) / 2, y, scale, color, s);
}
