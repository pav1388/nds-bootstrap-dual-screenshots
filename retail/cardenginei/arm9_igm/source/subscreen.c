// Software renderer for a single still frame of the sub 2D engine.
//
// Scroll registers, affine background parameters, window positions, mosaic size and BLDY are
// write-only. If the caller has what the game wrote to them they are used, if not backgrounds are
// drawn unscrolled and without those effects, and where one of them is known to matter,
// renderSubScreen reports it.

#ifndef B4DS

#include "subscreen.h"
#include <stddef.h>

// A composited pixel: color, then the layer's bit as used by BLDCNT
#define LAYER(n) (0x10000 << (n))
#define LAYER_OBJ 4
#define LAYER_BACKDROP 5
// Sprite flags, in the same word
#define PIX_SEMI   0x01000000
#define PIX_ALPHA(a) ((u32)(a) << 25) // Bitmap sprite alpha, 1-14

#define NO_PIXEL 0xFFFFFFFF

// Line buffers, in memory given by the caller as the menu has little room
static u32 *top, *under, *objLine;
static u8 *objPrio;
static u8 winMask[256]; // Per pixel of the line: layers shown (bits 0-4), color effects (bit 5)
static u32 inexact; // SUBSCREEN_* flags found while drawing

// Write-only registers, by offset from 0x04001000
#define R_HOFS(n) (0x10 + (n) * 4)
#define R_BGPARAMS(n) ((n) == 2 ? 0x20 : 0x30) // PA PB PC PD, then X and Y as words
#define R_WINH(w) (0x40 + (w) * 2)
#define R_WINV(w) (0x44 + (w) * 2)
#define R_MOSAIC 0x4C
#define R_BLDY 0x54

static inline bool known(const struct SubScreen *s, u32 offset) {
	const u32 i = offset >> 1;
	return s->written && (s->writtenSeen[i >> 5] & (1u << (i & 31)));
}

static inline u16 written16(const struct SubScreen *s, u32 offset) {
	return known(s, offset) ? s->written[offset >> 1] : 0;
}

static inline s32 written32(const struct SubScreen *s, u32 offset) {
	return written16(s, offset) | (written16(s, offset + 2) << 16);
}

// Whether the matrix and origin of an affine background are known
static bool affineKnown(const struct SubScreen *s, int n) {
	const u32 base = R_BGPARAMS(n);
	for (u32 o = base; o < base + 0x10; o += 2) {
		if (!known(s, o)) return false;
	}
	return true;
}

// Mosaic size of backgrounds, 1 if it's not on or not known
static void bgMosaic(const struct SubScreen *s, int n, int *h, int *v) {
	*h = *v = 1;
	if ((s->bgcnt[n] & 0x40) && known(s, R_MOSAIC)) {
		const u16 m = s->written[R_MOSAIC >> 1];
		*h = (m & 15) + 1;
		*v = ((m >> 4) & 15) + 1;
	}
}

static inline u16 read16(const u8 *vram, u32 address) {
	return *(const u16*)(vram + (address & 0x1FFFE));
}

static inline void plot(int x, u32 pixel) {
	under[x] = top[x];
	top[x] = pixel;
}

static u32 color256(const struct SubScreen *s, int index, int bank, int slot) {
	if (!index) return NO_PIXEL;
	if (s->dispcnt & BIT(30)) {
		return s->bgExtPal ? s->bgExtPal[slot * 0x1000 + bank * 256 + index] & 0x7FFF : 0;
	}
	return s->bgPal[index] & 0x7FFF;
}

static void textLine(const struct SubScreen *s, int n, int line) {
	const u16 cnt = s->bgcnt[n];
	const u32 chars = ((cnt >> 2) & 15) * 0x4000;
	const u32 screen = ((cnt >> 8) & 31) * 0x800;
	const int slot = (n < 2 && (cnt & 0x2000)) ? n + 2 : n;
	const int size = cnt >> 14; // Bit 0: 512 wide, bit 1: 512 high

	const int hofs = written16(s, R_HOFS(n)) & 0x1FF, vofs = written16(s, R_HOFS(n) + 2) & 0x1FF;
	int mh, mv;
	bgMosaic(s, n, &mh, &mv);
	int ly = 0;
	while (ly + mv <= line) ly += mv;
	const int py = (ly + vofs) & ((size & 2) ? 511 : 255);

	int mx = 0, step = 0;
	for (int x = 0; x < 256; x++) {
		if (step == 0) mx = x;
		if (++step >= mh) step = 0;
		if (!(winMask[x] & BIT(n))) continue;

		const int px = (mx + hofs) & ((size & 1) ? 511 : 255);
		const int block = size == 1 ? px >> 8 : size == 2 ? py >> 8 : size == 3 ? (px >> 8) + ((py >> 8) << 1) : 0;
		const u16 entry = read16(s->bgVram, screen + block * 0x800 + ((py & 255) >> 3) * 64 + ((px & 255) >> 3) * 2);
		const int tx = (entry & 0x400) ? 7 - (px & 7) : px & 7;
		const int ty = (entry & 0x800) ? 7 - (py & 7) : py & 7;
		const int tile = entry & 0x3FF;
		u32 color;
		if (cnt & 0x80) {
			color = color256(s, s->bgVram[(chars + tile * 64 + ty * 8 + tx) & 0x1FFFF], entry >> 12, slot);
		} else {
			const u8 byte = s->bgVram[(chars + tile * 32 + ty * 4 + (tx >> 1)) & 0x1FFFF];
			const int index = (tx & 1) ? byte >> 4 : byte & 15;
			color = index ? s->bgPal[(entry >> 12) * 16 + index] & 0x7FFF : NO_PIXEL;
		}
		if (color != NO_PIXEL) plot(x, color | LAYER(n));
	}
}

// Affine, extended and bitmap backgrounds. With no known matrix it's the identity
static void affineLine(const struct SubScreen *s, int n, int line, bool extended) {
	const u16 cnt = s->bgcnt[n];
	const int size = cnt >> 14;
	const u32 chars = ((cnt >> 2) & 15) * 0x4000;
	const u32 screen = ((cnt >> 8) & 31) * 0x800;
	const bool bitmap = extended && (cnt & 0x80);

	int width, height;
	if (bitmap) {
		width = size == 0 ? 128 : size == 1 ? 256 : 512;
		height = size == 0 ? 128 : size == 3 ? 512 : 256;
	} else {
		width = height = 128 << size;
	}

	int pa = 0x100, pb = 0, pc = 0, pd = 0x100;
	s32 originX = 0, originY = 0;
	if (affineKnown(s, n)) {
		const u32 o = R_BGPARAMS(n);
		pa = (s16)written16(s, o);
		pb = (s16)written16(s, o + 2);
		pc = (s16)written16(s, o + 4);
		pd = (s16)written16(s, o + 6);
		originX = written32(s, o + 8) << 4 >> 4; // 28 bits, signed
		originY = written32(s, o + 12) << 4 >> 4;
	}

	int mh, mv;
	bgMosaic(s, n, &mh, &mv);
	int ly = 0;
	while (ly + mv <= line) ly += mv;
	// The position of the line's first pixel, 8 bits of fraction
	const s32 startX = originX + pb * ly, startY = originY + pd * ly;

	int mx = 0, step = 0;
	for (int sx = 0; sx < 256; sx++) {
		if (step == 0) mx = sx;
		if (++step >= mh) step = 0;
		if (!(winMask[sx] & BIT(n))) continue;

		int x = (startX + pa * mx) >> 8, y = (startY + pc * mx) >> 8;
		if (x < 0 || x >= width || y < 0 || y >= height) {
			if (!(cnt & 0x2000)) continue;
			x &= width - 1;
			y &= height - 1;
		}

		u32 color;
		if (bitmap) {
			const u32 base = ((cnt >> 8) & 31) * 0x4000;
			if (cnt & 4) { // Direct color
				const u16 c = read16(s->bgVram, base + (y * width + x) * 2);
				color = (c & 0x8000) ? c & 0x7FFF : NO_PIXEL;
			} else {
				const int index = s->bgVram[(base + y * width + x) & 0x1FFFF];
				color = index ? s->bgPal[index] & 0x7FFF : NO_PIXEL;
			}
		} else if (extended) { // 16 bit map entries
			const u16 entry = read16(s->bgVram, screen + ((y >> 3) * (width >> 3) + (x >> 3)) * 2);
			const int tx = (entry & 0x400) ? 7 - (x & 7) : x & 7;
			const int ty = (entry & 0x800) ? 7 - (y & 7) : y & 7;
			color = color256(s, s->bgVram[(chars + (entry & 0x3FF) * 64 + ty * 8 + tx) & 0x1FFFF], entry >> 12, n);
		} else {
			const int tile = s->bgVram[(screen + (y >> 3) * (width >> 3) + (x >> 3)) & 0x1FFFF];
			const int index = s->bgVram[(chars + tile * 64 + (y & 7) * 8 + (x & 7)) & 0x1FFFF];
			color = index ? s->bgPal[index] & 0x7FFF : NO_PIXEL;
		}
		if (color != NO_PIXEL) plot(sx, color | LAYER(n));
	}
}

static void spriteLine(const struct SubScreen *s, int line) {
	static const u8 widths[3][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}};
	static const u8 heights[3][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}};
	const u32 d = s->dispcnt;

	for (int x = 0; x < 256; x++) {
		objPrio[x] = 4; // Empty
	}
	if (!(d & 0x1000)) return;

	for (int i = 0; i < 128; i++) {
		const u16 a0 = s->oam[i * 4], a1 = s->oam[i * 4 + 1], a2 = s->oam[i * 4 + 2];
		const bool affine = a0 & 0x100;
		const int mode = (a0 >> 10) & 3;
		const int shape = a0 >> 14;
		// Disabled, window or invalid
		if ((!affine && (a0 & 0x200)) || mode == 2 || shape == 3) continue;

		const int w = widths[shape][a1 >> 14], h = heights[shape][a1 >> 14];
		const bool doubleSize = affine && (a0 & 0x200);
		const int boxW = doubleSize ? w * 2 : w, boxH = doubleSize ? h * 2 : h;
		const int ly = (line - (a0 & 0xFF)) & 0xFF;
		if (ly >= boxH) continue;

		int left = a1 & 0x1FF;
		if (left >= 256) left -= 512;
		if (left + boxW <= 0 || left >= 256) continue; // Off screen

		if (a0 & 0x1000) inexact |= SUBSCREEN_MOSAIC;

		const int tile = a2 & 0x3FF, prio = (a2 >> 10) & 3, pal = a2 >> 12;
		if (mode == 3 && !pal) continue; // Invisible bitmap sprite

		int pa = 0, pb = 0, pc = 0, pd = 0;
		if (affine) {
			const u16 *params = s->oam + ((a1 >> 9) & 31) * 16;
			pa = (s16)params[3];
			pb = (s16)params[7];
			pc = (s16)params[11];
			pd = (s16)params[15];
		}

		for (int lx = 0; lx < boxW; lx++) {
			const int sx = left + lx;
			if (sx < 0 || sx >= 256 || objPrio[sx] <= prio || !(winMask[sx] & BIT(LAYER_OBJ))) continue;

			int x, y;
			if (affine) {
				const int dx = lx - (boxW >> 1), dy = ly - (boxH >> 1);
				x = ((pa * dx + pb * dy) >> 8) + (w >> 1);
				y = ((pc * dx + pd * dy) >> 8) + (h >> 1);
				if (x < 0 || x >= w || y < 0 || y >= h) continue;
			} else {
				x = (a1 & 0x1000) ? w - 1 - lx : lx;
				y = (a1 & 0x2000) ? h - 1 - ly : ly;
			}

			u32 pixel;
			if (mode == 3) { // Bitmap sprite
				u32 address;
				if (d & 0x40) {
					address = tile * 128 + (y * w + x) * 2;
				} else {
					const int mask = (d & 0x20) ? 0x1F : 0x0F;
					address = (tile & mask) * 0x10 + (tile & ~mask) * 0x80 + (y * (mask + 1) * 8 + x) * 2;
				}
				const u16 c = read16(s->objVram, address);
				if (!(c & 0x8000)) continue;
				pixel = (c & 0x7FFF) | (pal < 15 ? PIX_ALPHA(pal) : 0);
			} else {
				const bool full = a0 & 0x2000; // 256 colors
				const int tileBytes = full ? 64 : 32;
				u32 address;
				if (d & 0x10) { // 1D mapping
					address = tile * (32 << ((d >> 20) & 3)) + ((y >> 3) * (w >> 3) + (x >> 3)) * tileBytes;
				} else {
					address = (full ? tile & ~1 : tile) * 32 + (y >> 3) * 1024 + (x >> 3) * tileBytes;
				}
				if (full) {
					const int index = s->objVram[(address + (y & 7) * 8 + (x & 7)) & 0x1FFFF];
					if (!index) continue;
					if (d & BIT(31)) {
						pixel = s->objExtPal ? s->objExtPal[pal * 256 + index] & 0x7FFF : 0;
					} else {
						pixel = s->objPal[index] & 0x7FFF;
					}
				} else {
					const u8 byte = s->objVram[(address + (y & 7) * 4 + ((x & 7) >> 1)) & 0x1FFFF];
					const int index = (x & 1) ? byte >> 4 : byte & 15;
					if (!index) continue;
					pixel = s->objPal[pal * 16 + index] & 0x7FFF;
				}
				if (mode == 1) pixel |= PIX_SEMI;
			}
			objLine[sx] = pixel | LAYER(LAYER_OBJ);
			objPrio[sx] = prio;
		}
	}
}

static int clamp16(int v) {
	return v > 16 ? 16 : v;
}

// Color effects, master brightness, then 555 BGR -> 565 RGB
static u16 finish(const struct SubScreen *s, int x, u32 pixel, u32 below) {
	int r = pixel & 31, g = (pixel >> 5) & 31, b = (pixel >> 10) & 31;

	const bool effects = winMask[x] & 0x20;

	// Fading to white or black by BLDY, for the first targets
	if (effects && ((s->bldcnt >> 6) & 3) >= 2 && (s->bldcnt & (pixel >> 16 & 0x3F)) && known(s, R_BLDY)) {
		const int evy = clamp16(s->written[R_BLDY >> 1] & 31);
		if (((s->bldcnt >> 6) & 3) == 2) {
			r += ((31 - r) * evy) >> 4;
			g += ((31 - g) * evy) >> 4;
			b += ((31 - b) * evy) >> 4;
		} else {
			r -= (r * evy) >> 4;
			g -= (g * evy) >> 4;
			b -= (b * evy) >> 4;
		}
	}

	// The layer below has to be a second target for any blending
	if (effects && (s->bldcnt & ((below >> 16 & 0x3F) << 8))) {
		int eva = -1, evb = 0;
		if (pixel >> 25 & 0xF) {
			eva = (pixel >> 25 & 0xF) + 1;
			evb = 16 - eva;
		} else if ((pixel & PIX_SEMI) || (((s->bldcnt >> 6) & 3) == 1 && (s->bldcnt & (pixel >> 16 & 0x3F)))) {
			eva = clamp16(s->bldalpha & 31);
			evb = clamp16((s->bldalpha >> 8) & 31);
			if (!eva && !evb) {
				// BLDALPHA is write-only, and reads as 0: assume an even mix
				eva = evb = 8;
				inexact |= SUBSCREEN_EFFECT;
			}
		}
		if (eva >= 0) {
			r = (r * eva + (below & 31) * evb) >> 4;
			g = (g * eva + ((below >> 5) & 31) * evb) >> 4;
			b = (b * eva + ((below >> 10) & 31) * evb) >> 4;
			if (r > 31) r = 31;
			if (g > 31) g = 31;
			if (b > 31) b = 31;
		}
	}

	const int factor = clamp16(s->masterBright & 31);
	if ((s->masterBright >> 14) == 1) {
		r += ((31 - r) * factor) >> 4;
		g += ((31 - g) * factor) >> 4;
		b += ((31 - b) * factor) >> 4;
	} else if ((s->masterBright >> 14) == 2) {
		r -= (r * factor) >> 4;
		g -= (g * factor) >> 4;
		b -= (b * factor) >> 4;
	}

	return (r << 11) | (g << 6) | b;
}

// Which layers show at each pixel of a line, with windows 0 and 1 (window 0 is above)
static void windowLine(const struct SubScreen *s, int line) {
	const u32 windows = (s->dispcnt >> 13) & 3;
	for (int x = 0; x < 256; x++) {
		winMask[x] = s->winout & 0x3F;
	}
	for (int w = 1; w >= 0; w--) {
		if (!(windows & BIT(w))) continue;
		const u16 h = s->written[R_WINH(w) >> 1], v = s->written[R_WINV(w) >> 1];
		const int y1 = v >> 8, y2 = v & 255, x1 = h >> 8, x2 = h & 255;
		if (y1 <= y2 ? (line < y1 || line >= y2) : (line < y1 && line >= y2)) continue;
		const u8 inside = (s->winin >> (w * 8)) & 0x3F;
		for (int x = 0; x < 256; x++) {
			if (x1 <= x2 ? (x >= x1 && x < x2) : (x >= x1 || x < x2)) winMask[x] = inside;
		}
	}
}

u32 renderSubScreen(const struct SubScreen *s, u16 *dst) {
	// Background types of modes 0-5: Text, Affine, Extended
	static const char kinds[6][5] = {"TTTT", "TTTA", "TTAA", "TTTE", "TTAE", "TTEE"};
	const int mode = s->dispcnt & 7;

	inexact = 0;
	top = s->scratch;
	under = top + 256;
	objLine = under + 256;
	objPrio = (u8*)(objLine + 256);

	// Forced blank or display off: white
	if ((s->dispcnt & 0x80) || !(s->dispcnt & 0x10000)) {
		for (int i = 0; i < 256 * 192; i++) {
			dst[i] = 0xFFFF;
		}
		return 0;
	}

	// Backgrounds that are drawn wrong if they are seen: rotation and scaling can't be read
	// and mosaic size neither, unless the game was seen writing them. They only count if some
	// pixel isn't covered by a layer above
	// (checked below, once the layers are drawn)
	u32 affineBgs = 0, mosaicBgs = 0, visibleBgs = 0;
	for (int n = 0; n < 4 && mode <= 5; n++) {
		if (!(s->dispcnt & (0x100 << n))) continue;
		if (kinds[mode][n] != 'T' && !affineKnown(s, n)) affineBgs |= BIT(n);
		if ((s->bgcnt[n] & 0x40) && !known(s, R_MOSAIC)) mosaicBgs |= BIT(n);
	}
	const u32 checkBgs = affineBgs | mosaicBgs;

	// Backgrounds and sprites that are enabled
	const u32 enabledLayers = (s->dispcnt >> 8) & 0x1F;

	// A window only matters if it shows different layers than outside the windows, and only
	// layers that are shown (and color effects if used) count. If the positions were seen
	// they are used, if not they're ignored. The window of sprites is not done.
	// If WININ and WINOUT read as zero they can't be trusted either
	const u32 windows = (s->dispcnt >> 13) & 7;
	bool useWindows = false;
	if (windows) {
		const u32 compared = enabledLayers | ((s->bldcnt & 0xC0) ? 0x20 : 0); // Bit 5: color effects
		const u32 outside = s->winout & compared;
		bool positions = true;
		for (int w = 0; w < 2; w++) {
			if ((windows & BIT(w)) && !(known(s, R_WINH(w)) && known(s, R_WINV(w)))) positions = false;
		}
		if ((!s->winin && !s->winout)
		 || ((windows & 4) && ((s->winout >> 8) & compared) != outside)) {
			inexact |= SUBSCREEN_WINDOW;
		} else if (((windows & 1) && (s->winin & compared) != outside)
		        || ((windows & 2) && ((s->winin >> 8) & compared) != outside)) {
			if (positions) useWindows = true; else inexact |= SUBSCREEN_WINDOW;
		}
	}

	// A DMA started by HBlank that repeats may be rewriting registers every line.
	// Without repeating it runs once
	for (int i = 0; i < 4; i++) {
		if ((s->dmaCnt[i] & 0x8000) && ((s->dmaCnt[i] >> 11) & 7) == 2 && (s->dmaCnt[i] & 0x200))
			inexact |= SUBSCREEN_HBLANK;
	}

	// Fading by BLDY, which can't be read, of layers that are shown (the backdrop always is),
	// if the game wasn't seen writing it
	if (((s->bldcnt >> 6) & 3) >= 2 && (s->bldcnt & (enabledLayers | BIT(LAYER_BACKDROP))) && !known(s, R_BLDY)) inexact |= SUBSCREEN_EFFECT;

	for (int x = 0; x < 256; x++) {
		winMask[x] = 0x3F; // Everything shows, unless windowLine says otherwise
	}

	for (int line = 0; line < 192; line++) {
		const u32 backdrop = (s->bgPal[0] & 0x7FFF) | LAYER(LAYER_BACKDROP);
		for (int x = 0; x < 256; x++) {
			top[x] = backdrop;
			under[x] = 0; // No layer
		}
		if (useWindows) windowLine(s, line);
		spriteLine(s, line);

		// Back to front, so the two topmost pixels remain
		for (int prio = 3; prio >= 0; prio--) {
			for (int n = 3; n >= 0; n--) {
				if (mode > 5 || !(s->dispcnt & (0x100 << n)) || (s->bgcnt[n] & 3) != prio) continue;
				if (kinds[mode][n] == 'T') {
					textLine(s, n, line);
				} else {
					affineLine(s, n, line, kinds[mode][n] == 'E');
				}
			}
			for (int x = 0; x < 256; x++) {
				if (objPrio[x] == prio) plot(x, objLine[x]);
			}
		}

		// Which of the checked backgrounds can be seen: any pixel where the top layer is not above it,
		// as it may be drawn there once its position is known, or that blends it as the lower layer
		if (checkBgs & ~visibleBgs) {
			for (int x = 0; x < 256; x++) {
				const u32 layers = top[x] >> 16;
				int rank = 100; // Backdrop
				if (layers & BIT(LAYER_OBJ)) {
					rank = objPrio[x] * 5;
				} else if (!(layers & BIT(LAYER_BACKDROP))) {
					for (int n = 0; n < 4; n++) {
						if (layers & BIT(n)) rank = (s->bgcnt[n] & 3) * 5 + n + 1;
					}
				}
				for (int n = 0; n < 4; n++) {
					if (!(checkBgs & BIT(n))) continue;
					if (rank >= (s->bgcnt[n] & 3) * 5 + n + 1
					 || (((under[x] >> 16) & BIT(n)) && (s->bldcnt & (0x100 << n))))
						visibleBgs |= BIT(n);
				}
			}
		}

		u16 *out = dst + (191 - line) * 256;
		for (int x = 0; x < 256; x++) {
			out[x] = finish(s, x, top[x], under[x]);
		}
	}

	if (visibleBgs & affineBgs) inexact |= SUBSCREEN_AFFINE;
	if (visibleBgs & mosaicBgs) inexact |= SUBSCREEN_MOSAIC;

	return inexact;
}

#endif // B4DS
