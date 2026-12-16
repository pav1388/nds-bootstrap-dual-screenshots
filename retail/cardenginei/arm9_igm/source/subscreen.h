#ifndef SUBSCREEN_H
#define SUBSCREEN_H

#include <nds/ndstypes.h>

// The display capture unit only sees the main 2D engine, so the sub engine's
// picture has to be drawn in software for screenshots

// Memory needed for drawing a line: 3 arrays of 256 words and one of 256 bytes
#define SUBSCREEN_SCRATCH_SIZE (256 * 4 * 3 + 256)

// Why the picture may differ from what the screen showed. Those registers
// can't be read back, so the picture can only be drawn without them
#define SUBSCREEN_AFFINE 1 // Background rotation and scaling (matrix and origin), if the background can be seen
#define SUBSCREEN_WINDOW 2 // Window positions, if windows change which layers are shown
#define SUBSCREEN_MOSAIC 4 // Mosaic size, if a background or sprite with mosaic can be seen
#define SUBSCREEN_EFFECT 8 // Fade amount (BLDY) and blend coefficients (BLDALPHA)
#define SUBSCREEN_HBLANK 16 // A repeating HBlank DMA is running; it may change registers on every line
// Scrolling of backgrounds can't be told apart from no scrolling, so it's not listed.
// All of these only count when `written` doesn't have the registers.
// HBlank DMA can't be tied to the sub engine (its destination is write-only), so it's a guess

struct SubScreen {
	// Registers as the game left them
	u32 dispcnt;
	u16 bgcnt[4];
	u16 bldcnt, bldalpha, masterBright;
	u16 winin, winout;
	u16 dmaCnt[4]; // Upper half of DMA0-3 control, which can be read

	// What the game wrote to the registers that can't be read, as halfwords from 0x04001000,
	// and which of them it did write (bit n for halfword n). NULL if not known
	const u16 *written;
	u32 writtenSeen[2];

	// Memory
	const u8 *bgVram, *objVram; // 128KB each
	const u16 *bgPal, *objPal, *oam;
	const u16 *bgExtPal, *objExtPal; // NULL if not mapped

	u32 *scratch; // SUBSCREEN_SCRATCH_SIZE bytes
};

// Writes 256x192 RGB565 pixels, bottom line first, as in a BMP.
// Returns SUBSCREEN_* flags for what is known to be missing from the picture
u32 renderSubScreen(const struct SubScreen *s, u16 *dst);

#endif // SUBSCREEN_H
