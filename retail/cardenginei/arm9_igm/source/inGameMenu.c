#include "inGameMenu.h"

#include <nds/bios.h>
#include <nds/ndstypes.h>
#include <nds/input.h>
#include <nds/interrupts.h>
#include <nds/system.h>
#include <nds/arm9/background.h>
#include <nds/arm9/video.h>

#include "igm_text.h"
#include "shadow_regs.h"
#include "locations.h"
#include "cardengine_header_arm9.h"
#include "nds_header.h"
#include "tonccpy.h"

void DC_InvalidateRange(const void *base, u32 size);
void DC_FlushRange(const void *base, u32 size);

#ifndef B4DS
	#define MAX_BRIGHTNESS 5
#else
	#define MAX_BRIGHTNESS 4
#endif

static u8 bgBak[sizeof(igmText.font) * 4];
static u16 bgMapBak[0x300];
static u16 palBak[256];

// For RAM viewer, global so it's persistant
vu32 *address = (vu32*)0x02000000;
static bool arm7Ram = false;
static u8 arm7RamBak[0xC0];

// Sub engine state at menu entry, restored on exit and used by screenshot()
static u32 dispcnt;
static u16 bg0cnt, bg1cnt, bg2cnt, bg3cnt;
static u8 vramCCr, vramHCr;
static u16 powercnt;
static u16 masterBright;
// Read at menu entry, they are 0 if the hardware doesn't let us read them
static u16 bldcnt, bldalpha, bldy;

// Write-only registers of the sub engine as the game wrote them, 0 if they aren't tracked
static shadowRegs *shadow;

// Sub engine registers a running DMA is going to write, see applyDma()
static u16 dmaReg[0x38];
static u32 dmaSeen[2];

// Value of a sub engine register (0x04001xxx) if the game was seen writing it, def otherwise
static u16 shadowReg(u32 addr, u16 def) {
	const u32 i = (addr - SHADOW_PAGE) >> 1;
	if ((dmaSeen[i >> 5] >> (i & 31)) & 1) return dmaReg[i];
	return (shadow && shadow->state == SHADOW_ON && ((shadow->seen[i >> 5] >> (i & 31)) & 1)) ? shadow->reg[i] : def;
}

// Screenshot mode: 0 = both screens, 1 = main only, 2 = sub only
static u8 screenshotMode;
static const char *const screenshotModeText[] = {"Screen: both", "Screen: main only", "Screen: sub only"};

#ifndef B4DS
static u16* bmpBuffer = (u16*)(INGAME_MENU_EXT_LOCATION + 0x200);

#define refreshRateCount 5
static const char* refreshRateText[refreshRateCount] = {"29.9 Hz", "44.9 Hz", "50 Hz", "59.9 Hz", "74.9 Hz"};
static int refreshRates[refreshRateCount] = {30000, 45000, 50, 60000, 75000};
static int refreshRate = 3;
#else
cardengineArm9* volatile ce9 = NULL;

static u16* bmpBuffer = (u16*)(INGAME_MENU_EXT_LOCATION_B4DS + 0x200);
#endif

// Header for a 256x192 16 bit (RGBA 565) BMP
const static u8 bmpHeader[] = {
	0x42, 0x4D, 0x46, 0x80, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46, 0x00,
	0x00, 0x00, 0x38, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0xC0, 0x00,
	0x00, 0x00, 0x01, 0x00, 0x10, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x80,
	0x01, 0x00, 0x13, 0x0B, 0x00, 0x00, 0x13, 0x0B, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF8, 0x00, 0x00, 0xE0, 0x07,
	0x00, 0x00, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

#define KEYS sharedAddr[5]

bool swiDelayEnabled = true;
void mySwiDelay(int delay) {
	if (!swiDelayEnabled) {
		return;
	}

	swiDelay(delay);
}

void SetBrightness(u8 screen, s8 bright) {
	u8 mode = 1;

	if (bright < 0) {
		mode = 2;
		bright = -bright;
	}
	if (bright > 31) {
		bright = 31;
	}
	*(vu16*)(0x0400006C + (0x1000 * screen)) = bright | (mode << 14);
}

void print(int x, int y, const unsigned char *str, FontPalette palette, bool main) {
	u16 *dst = (main ? BG_MAP_RAM(15) : BG_MAP_RAM_SUB(15)) + y * 0x20 + x;
	while(*str)
		*(dst++) = *(str++) | palette << 12;
}

void printCenter(int x, int y, const unsigned char *str, FontPalette palette, bool main) {
	u16 *dst = (main ? BG_MAP_RAM(15) : BG_MAP_RAM_SUB(15)) + y * 0x20 + x;
	const unsigned char *start = str;
	while(*str)
		str++;
	dst += (str - start) / 2;
	while(str != start)
		*(--dst) = *(--str) | palette << 12;
}

void printRight(int x, int y, const unsigned char *str, FontPalette palette, bool main) {
	u16 *dst = (main ? BG_MAP_RAM(15) : BG_MAP_RAM_SUB(15)) + y * 0x20 + x;
	const unsigned char *start = str;
	while(*str)
		str++;
	while(str != start)
		*(dst--) = *(--str) | palette << 12;
}

int printMsg(int y, const unsigned char *str, FontPalette palette, bool main) {
	u16 *dst = main ? BG_MAP_RAM(15) : BG_MAP_RAM_SUB(15);
	while(*str) {
		bool endFound = false;
		int lineLen = 0;
		if (str[0] == 0x20) {
			str++;
		}
		for (int i = 0; i < 0x20; i++) {
			endFound = str[i] == 0;
			if (endFound) {
				break;
			}
			lineLen++;
		}
		if (!endFound) {
			for (int i = 0x20; i >= 0; i--) {
				if (str[i] == 0x20) {
					lineLen = i;
					break;
				}
			}
		}
		if (lineLen > 0) {
			if (igmText.rtl) {
				for (int i = 0; i < lineLen; i++) {
					dst[(y * 0x20) + (0x20 - lineLen) + i] = *(str++) | palette << 12;
				}
			} else {
				for (int i = 0; i < lineLen; i++) {
					dst[(y * 0x20) + i] = *(str++) | palette << 12;
				}
			}
			y++;
		}
		if (y == 0x18) break;
	}
	return y;
}

void printChar(int x, int y, unsigned char c, FontPalette palette, bool main) {
	(main ? BG_MAP_RAM(15) : BG_MAP_RAM_SUB(15))[y * 0x20 + x] = c | palette << 12;
}

void printDec(int x, int y, u32 val, int digits, FontPalette palette, bool main) {
	u16 *dst = (main ? BG_MAP_RAM(15) : BG_MAP_RAM_SUB(15)) + y * 0x20 + x;
	for(int i = digits - 1; i >= 0; i--) {
		*(dst + i) = ('0' + (val % 10)) | palette << 12;
		val /= 10;
	}
}

void printHex(int x, int y, u32 val, u8 bytes, FontPalette palette, bool main) {
	u16 *dst = (main ? BG_MAP_RAM(15) : BG_MAP_RAM_SUB(15)) + y * 0x20 + x;
	for(int i = bytes * 2 - 1; i >= 0; i--) {
		*(dst + i) = ((val & 0xF) >= 0xA ? 'A' + (val & 0xF) - 0xA : '0' + (val & 0xF)) | palette << 12;
		val >>= 4;
	}
}

static void printTime(void) {
	while (!(sharedAddr[7] & 0x10000000)) { // Wait for time to be received
		while (REG_VCOUNT != 191) mySwiDelay(100);
		while (REG_VCOUNT == 191) mySwiDelay(100);
	}
	#ifndef B4DS
	#define timeYpos 3
	#else
	#define timeYpos 2
	#endif

	u8 hours = (u8)sharedAddr[7];
	u8 minutes = (u8)sharedAddr[8];
	printDec(0x20 - 6, 0x18 - timeYpos, hours, 2, FONT_LIGHT_BLUE, false);
	printChar(0x20 - 4, 0x18 - timeYpos, ':', FONT_LIGHT_BLUE, false);
	printDec(0x20 - 3, 0x18 - timeYpos, minutes, 2, FONT_LIGHT_BLUE, false);
}

#ifndef B4DS
static void printBattery(void) {
	while ((u8)sharedAddr[6] == 0) { // Wait for battery level to be received
		while (REG_VCOUNT != 191) mySwiDelay(100);
		while (REG_VCOUNT == 191) mySwiDelay(100);
	}
	u8 batteryLevel = (u8)sharedAddr[6];
	const char *bars = "\3\3";
	if (batteryLevel & BIT(7)) {
		bars = "\6\6";	// Charging
	} else {
		switch (batteryLevel) {
			default:
				break;
			case 0x1:
			case 0x3:
				bars = "\3\4";
				break;
			case 0x7:
				bars = "\3\5";
				break;
			case 0xB:
				bars = "\4\5";
				break;
			case 0xF:
				bars = "\5\5";
				break;
		}
	}
	print(0x20 - 4, 0x18 - 2, (const unsigned char *)bars, FONT_LIGHT_BLUE, false);
}
#endif

// Wait until the keys have been up for a few frames, so that a key held from before, or still held after
// it was used, isn't taken as a new press
static void waitRelease(u16 keys) {
	for (int up = 0; up < 3;) {
		while (REG_VCOUNT != 191) mySwiDelay(100);
		while (REG_VCOUNT == 191) mySwiDelay(100);
		up = (KEYS & keys) ? 0 : up + 1;
	}
}

static void waitKeys(u16 keys) {
	// Prevent key repeat for 10 frames
	for(int i = 0; i < 10 && (KEYS & keys); i++) {
		while (REG_VCOUNT != 191) mySwiDelay(100);
		while (REG_VCOUNT == 191) mySwiDelay(100);
	}

	u32 status = sharedAddr[6]; // Battery, brightness, volume
	u8 hours = (u8)sharedAddr[7];
	u8 minutes = (u8)sharedAddr[8];

	do {
		while (REG_VCOUNT != 191) mySwiDelay(100);
		while (REG_VCOUNT == 191) mySwiDelay(100);
	} while(!(KEYS & keys) && sharedAddr[6] == status && (u8)sharedAddr[7] == hours && (u8)sharedAddr[8] == minutes);
}

void clearScreen(bool main) {
	toncset16(main ? BG_MAP_RAM(15) : BG_MAP_RAM_SUB(15), 0, 0x300);
}

bool boolQuestion(const unsigned char *str) {
	clearScreen(false);

	const int y = printMsg(0, str, FONT_WHITE, false) + 1;
	if (igmText.rtl) {
		printRight(0x20 - 1, y, igmText.aYes, FONT_WHITE, false);
		printRight(0x20 - 1, y + 1, igmText.bNo, FONT_WHITE, false);
	} else {
		print(0, y, igmText.aYes, FONT_WHITE, false);
		print(0, y + 1, igmText.bNo, FONT_WHITE, false);
	}

	do {
		while (REG_VCOUNT != 191) mySwiDelay(100);
		while (REG_VCOUNT == 191) mySwiDelay(100);
	} while(KEYS & KEY_A);

	waitKeys(KEY_A | KEY_B);

	if (KEYS & KEY_A) {
		do {
			while (REG_VCOUNT != 191) mySwiDelay(100);
			while (REG_VCOUNT == 191) mySwiDelay(100);
		} while(KEYS & KEY_A);
		return true;
	} else {
		do {
			while (REG_VCOUNT != 191) mySwiDelay(100);
			while (REG_VCOUNT == 191) mySwiDelay(100);
		} while(KEYS & KEY_B);
	}
	return false;
}

#define VRAM_x(bank) ((u16*)(0x6800000 + (0x0020000 * (bank))))
#define VRAM_x_CR(bank) (((vu8*)0x04000240)[bank])

// Tar header of screenshotNN.bmp, unit is the first unit used by the entry, note goes in the user name field
static void makeTarHeader(u8 *header, u32 unit, u32 size, const char *note) {
	toncset(header, 0, 0x200);
	tonccpy(header, "screenshot", 10);
	header[10] = '0' + (unit + 1) / 10;
	header[11] = '0' + (unit + 1) % 10;
	tonccpy(header + 12, ".bmp", 4);
	tonccpy(header + 100, "0100777\0" "0000000\0" "0000000\0", 24); // Mode, uid, gid
	for (int i = 10; i >= 0; i--) { // Size, octal
		header[124 + i] = '0' + (size & 7);
		size >>= 3;
	}
	tonccpy(header + 136, "14100616562", 11); // Modification time
	header[156] = '0'; // Regular file
	tonccpy(header + 257, "ustar\0" "00", 8); // Magic and version
	for (int i = 0; note && note[i] && i < 31; i++) {
		header[265 + i] = note[i];
	}

	// Checksum, the field itself counts as spaces
	toncset(header + 148, ' ', 8);
	u32 sum = 0;
	for (int i = 0; i < 0x200; i++) {
		sum += header[i];
	}
	for (int i = 5; i >= 0; i--) {
		header[148 + i] = '0' + (sum & 7);
		sum >>= 3;
	}
	header[154] = 0;
}

// ABGR 1555 -> RGB 565
static u16 toRgb565(u16 val) {
	return ((val >> 10) & 31) | ((val & (31 << 5)) << 1) | ((val & 31) << 11);
}

static const u16 *subPal = palBak; // Palette to draw with, the game's or the live one
static bool liveSub; // Draw what is in VRAM now, instead of what the game had

// Byte of VRAM H as the game had it. The menu replaced the start of H with its own data
static u8 hByte(u32 off) {
	if (liveSub) return ((u8*)BG_GFX_SUB)[off];
	if (off < sizeof(bgBak)) return bgBak[off];
	if (off - 0x7800 < sizeof(bgMapBak)) return ((u8*)bgMapBak)[off - 0x7800];
	return ((u8*)BG_GFX_SUB)[off];
}

// Byte of the sub BG VRAM as the game had it, off is relative to 0x06200000
static u8 subBgByte(u32 off) {
	if ((vramCCr & 0x87) == 0x84) // C, unmapped by the menu, read it as LCD
		return off < 0x20000 ? ((u8*)VRAM_x(2))[off] : 0;
	if (off < 0x8000 && (vramHCr & 0x87) == 0x81) return hByte(off);
	if (off - 0x8000 < 0x4000 && (VRAM_I_CR & 0x87) == 0x81) // I
		return ((u8*)BG_GFX_SUB)[off];
	return 0;
}

// Colour from the extended palette of a BG, in VRAM H
static int bgExtColor(int slot, int pal, int idx) {
	if ((vramHCr & 0x87) != 0x82) return 0;
	const u32 off = slot * 0x2000 + pal * 0x200 + idx * 2;
	return hByte(off) | (hByte(off + 1) << 8);
}

static u16 subBgScroll[4][2]; // BG0-3 horizontal and vertical offsets

// Colour of a text BG pixel, -1 if transparent
static int textBgPixel(int i, u16 cnt, int x, int y) {
	// BG sizes of 512 have 2 screen blocks per direction
	x = (x + subBgScroll[i][0]) & ((cnt & 0x4000) ? 511 : 255);
	y = (y + subBgScroll[i][1]) & ((cnt & 0x8000) ? 511 : 255);
	const u32 block = (x >> 8) + (y >> 8) * ((cnt & 0x4000) ? 2 : 1);
	const u32 map = (((cnt >> 8) & 31) + block) * 0x800 + (((y & 255) >> 3) * 32 + ((x & 255) >> 3)) * 2;
	const u16 entry = subBgByte(map) | (subBgByte(map + 1) << 8);
	int px = x & 7, py = y & 7;
	if (entry & 0x400) px = 7 - px;
	if (entry & 0x800) py = 7 - py;
	const u32 tile = ((cnt >> 2) & 15) * 0x4000 + (entry & 0x3FF) * ((cnt & 0x80) ? 64 : 32);
	int idx;
	if (cnt & 0x80) {
		idx = subBgByte(tile + py * 8 + px);
		if (idx && (dispcnt & 0x40000000))
			return bgExtColor((i < 2 && (cnt & 0x2000)) ? i + 2 : i, entry >> 12, idx);
	} else {
		idx = subBgByte(tile + py * 4 + (px >> 1));
		idx = (px & 1) ? idx >> 4 : idx & 15;
		if (idx) idx += (entry >> 12) * 16;
	}
	return idx ? subPal[idx] : -1;
}

static s32 bgAffine[2][6]; // BG2 and BG3: PA, PB, PC, PD, X and Y

// Colour of an affine or extended BG pixel, -1 if transparent
static int rotBgPixel(int i, u16 cnt, bool ext, int x, int y) {
	const bool bitmap = ext && (cnt & 0x80);
	const int size = cnt >> 14;
	int w = 128 << size, h = w;
	if (bitmap) {
		w = size == 3 ? 512 : w;
		h = size == 0 ? 128 : size == 3 ? 512 : 256;
	}
	// Rotation and scaling: source position of the screen pixel
	const s32 *m = bgAffine[i - 2];
	const int sx = (m[4] + m[0] * x + m[1] * y) >> 8, sy = (m[5] + m[2] * x + m[3] * y) >> 8;
	x = sx;
	y = sy;
	if ((u32)x >= (u32)w || (u32)y >= (u32)h) {
		if (!(cnt & 0x2000)) return -1; // No wrap
		x &= w - 1;
		y &= h - 1;
	}

	const u32 base = ((cnt >> 8) & 31) * (bitmap ? 0x4000 : 0x800);
	int idx;
	if (bitmap) {
		if (cnt & 4) { // Direct colour
			const u32 off = base + (y * w + x) * 2;
			const u16 color = subBgByte(off) | (subBgByte(off + 1) << 8);
			return (color & 0x8000) ? color & 0x7FFF : -1;
		}
		idx = subBgByte(base + y * w + x);
	} else {
		const u32 tileNum = (y >> 3) * (w >> 3) + (x >> 3);
		u16 entry = 0; // Affine maps have 8 bit entries, extended maps 16 bit ones
		int px = x & 7, py = y & 7;
		if (ext) {
			entry = subBgByte(base + tileNum * 2) | (subBgByte(base + tileNum * 2 + 1) << 8);
			if (entry & 0x400) px = 7 - px;
			if (entry & 0x800) py = 7 - py;
		} else {
			entry = subBgByte(base + tileNum);
		}
		idx = subBgByte(((cnt >> 2) & 15) * 0x4000 + (entry & 0x3FF) * 64 + py * 8 + px);
		if (idx && ext && (dispcnt & 0x40000000)) return bgExtColor(i, entry >> 12, idx);
	}
	return idx ? subPal[idx] : -1;
}

static u16 subMosaic; // MOSAIC: BG horizontal and vertical size - 1, then the same for sprites, 4 bits each
static u32 objLine[256]; // Sprite pixels of a line: colour | priority << 16 | semi transparent << 18 | 1 << 19, 0 for none
static bool objExtPal; // Sprites use the extended palettes in VRAM I, mapped as LCD

// Draws the sprites on one line into objLine, rotation and scaling are done from the OAM
static void renderObjLine(int y) {
	static const u8 sizes[3][4][2] = {{{8, 8}, {16, 16}, {32, 32}, {64, 64}}, {{16, 8}, {32, 8}, {32, 16}, {64, 32}}, {{8, 16}, {8, 32}, {16, 32}, {32, 64}}};
	const u16 *oam = (u16*)0x07000400;
	const u8 *gfx = (u8*)0x06600000;
	const u16 *pal = (u16*)0x05000600;

	toncset(objLine, 0, sizeof(objLine));
	for (int n = 0; n < 128; n++) {
		const u16 a0 = oam[n * 4], a1 = oam[n * 4 + 1], a2 = oam[n * 4 + 2];
		const bool rot = a0 & 0x100, c256 = a0 & 0x2000;
		const int mode = (a0 >> 10) & 3; // 0 normal, 1 semi transparent, 3 bitmap, 2 (OBJ window) not drawn
		if ((!rot && (a0 & 0x200)) || mode == 2 || (a0 >> 14) == 3) continue;

		const int w = sizes[a0 >> 14][a1 >> 14][0], h = sizes[a0 >> 14][a1 >> 14][1];
		const int bw = (a0 & 0x300) == 0x300 ? w * 2 : w, bh = (a0 & 0x300) == 0x300 ? h * 2 : h; // Double size
		const int ry = ((a0 & 0x1000 ? y - y % (((subMosaic >> 12) & 15) + 1) : y) - a0) & 255; // Mosaic uses the first line of its block
		if (ry >= bh) continue;
		int ox = a1 & 511;
		if (ox >= 256) ox -= 512;

		for (int sx = 0; sx < bw; sx++) {
			const int px = ox + sx;
			if (px < 0 || px > 255) continue;

			int msx = sx; // Mosaic uses the first pixel of its block
			if (a0 & 0x1000) {
				msx = px - px % (((subMosaic >> 8) & 15) + 1) - ox;
				if (msx < 0) msx = 0;
			}
			int u = (a1 & 0x1000) ? w - 1 - msx : msx, v = (a1 & 0x2000) ? h - 1 - ry : ry;
			if (rot) {
				const s16 *par = (s16*)oam + ((a1 >> 9) & 31) * 16 + 3;
				const int dx = msx - bw / 2, dy = ry - bh / 2;
				u = ((par[0] * dx + par[4] * dy) >> 8) + w / 2;
				v = ((par[8] * dx + par[12] * dy) >> 8) + h / 2;
				if (u < 0 || u >= w || v < 0 || v >= h) continue;
			}

			u16 color;
			int idx = 1, omode = mode;
			if (mode == 3) {
				// Direct colour bitmap, bit 15 set for a pixel that is drawn. Its alpha is in the palette bits:
				// 0 not drawn, 15 opaque, anything else is taken as semi transparent
				const u32 tile = a2 & 0x3FF, alpha = a2 >> 12, wd = (dispcnt & 0x20) ? 256 : 128;
				const u32 boff = (dispcnt & 0x40) ? tile * ((dispcnt & 0x400000) ? 256 : 128) + (v * w + u) * 2
				                                  : ((((tile >> (wd == 256 ? 5 : 4)) * 8 + v) * wd) + (tile & (wd / 8 - 1)) * 8 + u) * 2;
				color = *(u16*)(gfx + (boff & 0x1FFFE));
				if (!alpha || !(color & 0x8000)) continue;
				omode = alpha == 15 ? 0 : 1;
			} else {
				const u32 tile = a2 & 0x3FF, bytes = c256 ? 64 : 32;
				const u32 off = ((dispcnt & 0x10) ? (tile << (5 + ((dispcnt >> 20) & 3))) + ((v >> 3) * (w >> 3) + (u >> 3)) * bytes
				                                  : tile * 32 + (v >> 3) * 1024 + (u >> 3) * bytes) & 0x1FFFF;
				if (c256) {
					idx = gfx[off + (v & 7) * 8 + (u & 7)];
					color = objExtPal ? VRAM_x(5)[(a2 >> 12) * 256 + idx] : pal[idx];
				} else {
					idx = gfx[off + (v & 7) * 4 + ((u & 7) >> 1)];
					idx = (u & 1) ? idx >> 4 : idx & 15;
					color = pal[(a2 >> 12) * 16 + idx];
				}
			}

			const u32 prio = (a2 >> 10) & 3;
			if (idx && (!objLine[px] || prio < ((objLine[px] >> 16) & 3)))
				objLine[px] = (color & 0x7FFF) | prio << 16 | omode << 18 | 1 << 19;
		}
	}
}

// a * ea / 16 + b * eb / 16 for each colour component of ABGR 1555 colours
static u16 blend555(u16 a, u16 b, int ea, int eb) {
	u16 r = 0;
	for (int s = 0; s < 15; s += 5) {
		const int v = (((a >> s) & 31) * ea + ((b >> s) & 31) * eb) >> 4;
		r |= (v > 31 ? 31 : v) << s;
	}
	return r;
}

// Brighten (up) or darken a colour by y / 16
static u16 fade555(u16 c, int y, bool up) {
	if (y > 16) y = 16;
	u16 r = 0;
	for (int s = 0; s < 15; s += 5) {
		const int v = (c >> s) & 31;
		r |= (up ? v + (((31 - v) * y) >> 4) : v - ((v * y) >> 4)) << s;
	}
	return r;
}

// If a window coordinate register (start in the high byte, end in the low one) holds p
static bool inWindowRange(u16 reg, int p) {
	const int start = reg >> 8, end = reg & 255;
	return start <= end ? (p >= start && p < end) : (p >= start || p < end);
}

// Sub screen as the game showed it, in RGB565 and upside down like BMP data
// DMA writes to the sub engine registers aren't trapped. For a DMA channel that is enabled and aimed at them
// (typically HBlank, one value per line) take the values from the start of its source: the first lines.
// Whether the source register reads back as the start address is not known for every console.
static void applyDma(void) {
	dmaSeen[0] = dmaSeen[1] = 0;
	if (liveSub) return;
	for (int c = 0; c < 4; c++) {
		const vu32 *r = (vu32*)0x040000B0 + c * 3;
		const u32 cnt = r[2], dad = r[1], size = (cnt & 0x04000000) ? 4 : 2;
		u32 sad = r[0] & ~(size - 1), n = cnt & 0x1FFFFF;
		if (!(cnt & 0x80000000) || dad - SHADOW_PAGE >= 0x70 || (sad >> 24) - 2 > 1) continue; // Source is main RAM or shared WRAM
		if (!n || n > 0x400) n = 0x400;
		const u32 dd = ((cnt >> 21) & 3) == 1 ? -size : ((cnt >> 21) & 3) == 2 ? 0 : size;
		const u32 sd = ((cnt >> 23) & 3) == 1 ? -size : ((cnt >> 23) & 3) == 2 ? 0 : size;
		for (u32 i = 0; i < n; i++, sad += sd) {
			const u32 v = size == 4 ? *(vu32*)sad : *(vu16*)sad, d = dad + i * dd - SHADOW_PAGE;
			for (u32 k = 0; k < size / 2; k++) {
				const u32 j = (d >> 1) + k;
				if (d >= 0x70 || j >= 0x38) break;
				dmaReg[j] = v >> (k * 16);
				dmaSeen[j >> 5] |= 1u << (j & 31);
			}
		}
	}
}

static void renderSubScreen(u16 *dst) {
	applyDma();
	if ((dispcnt & 0x80) || !(dispcnt & 0x30000)) { // Forced blank or display off
		toncset16(dst, 0xFFFF, 256 * 192);
		return;
	}

	// Type of each BG in the BG modes: 1 text, 2 affine, 3 extended, 0 not used
	static const u8 bgTypes[8][4] = {{1, 1, 1, 1}, {1, 1, 1, 2}, {1, 1, 2, 2}, {1, 1, 1, 3}, {1, 1, 2, 3}, {1, 1, 3, 3}};
	const u8 *types = bgTypes[dispcnt & 7];
	const u16 cnts[4] = {bg0cnt, bg1cnt, bg2cnt, bg3cnt};
	u8 order[4]; // Enabled BGs, front to back
	int count = 0;
	for (int prio = 0; prio < 4; prio++) {
		for (int i = 0; i < 4; i++) {
			if (types[i] && (dispcnt & (0x100 << i)) && (cnts[i] & 3) == prio)
				order[count++] = i;
		}
	}

	const bool vramC = (vramCCr & 0x87) == 0x84;
	if (vramC) VRAM_C_CR = VRAM_ENABLE | VRAM_C_LCD;
	const u8 vramICr = VRAM_I_CR;
	objExtPal = (dispcnt & 0x80000000) && (vramICr & 0x87) == 0x83;
	if (objExtPal) VRAM_I_CR = VRAM_ENABLE;

	for (int i = 0; i < 4; i++) {
		subBgScroll[i][0] = shadowReg(0x04001010 + i * 4, 0) & 0x1FF;
		subBgScroll[i][1] = shadowReg(0x04001012 + i * 4, 0) & 0x1FF;
	}

	for (int k = 0; k < 2; k++) {
		const u32 a = 0x04001020 + k * 0x10;
		bgAffine[k][0] = (s16)shadowReg(a, 0x100);
		bgAffine[k][1] = (s16)shadowReg(a + 2, 0);
		bgAffine[k][2] = (s16)shadowReg(a + 4, 0);
		bgAffine[k][3] = (s16)shadowReg(a + 6, 0x100);
		for (int j = 0; j < 2; j++) { // X and Y, 28 bit signed
			const s32 v = shadowReg(a + 8 + j * 4, 0) | ((u32)shadowReg(a + 10 + j * 4, 0) << 16);
			bgAffine[k][4 + j] = (v << 4) >> 4;
		}
	}

	subMosaic = shadowReg(0x0400104C, 0);
	// Windows 0 and 1 are only known from the shadow registers or DMA (the OBJ window isn't drawn)
	const bool windows = ((shadow && shadow->state == SHADOW_ON) || dmaSeen[0] || dmaSeen[1]) && (dispcnt & 0x6000);
	const u16 winH[2] = {shadowReg(0x04001040, 0), shadowReg(0x04001042, 0)};
	const u16 winV[2] = {shadowReg(0x04001044, 0), shadowReg(0x04001046, 0)};
	const u16 winIn = shadowReg(0x04001048, *(vu16*)0x04001048), winOut = shadowReg(0x0400104A, *(vu16*)0x0400104A);

	const int effect = (bldcnt >> 6) & 3; // 1 alpha blending, 2 brighten, 3 darken
	for (int y = 0; y < 192; y++) {
		u16 *row = dst + (191 - y) * 256;
		if (dispcnt & 0x1000) renderObjLine(y);
		else toncset(objLine, 0, sizeof(objLine));

		const bool inY[2] = {inWindowRange(winV[0], y), inWindowRange(winV[1], y)};

		for (int x = 0; x < 256; x++) {
			// What the window the pixel is in shows: BG0-3, sprites, effects
			int mask = 0x3F;
			if (windows) {
				if ((dispcnt & 0x2000) && inY[0] && inWindowRange(winH[0], x)) mask = winIn;
				else if ((dispcnt & 0x4000) && inY[1] && inWindowRange(winH[1], x)) mask = winIn >> 8;
				else mask = winOut;
				mask &= 0x3F;
			}
			const int fx = (mask & 0x20) ? effect : 0;

			// The two front most pixels, as blending needs them: colour and layer (BG0-3, 4 sprite, 5 backdrop)
			u16 col[2] = {subPal[0], subPal[0]};
			int lay[2] = {5, 5}, found = 0, want = fx == 1 ? 2 : 1;
			bool semi = false;
			u32 obj = (mask & 0x10) ? objLine[x] : 0;
			for (int j = 0; j <= count && found < want; j++) {
				const int i = j < count ? order[j] : 4; // 4 is after the last BG
				if (obj && (i == 4 || ((obj >> 16) & 3) <= (cnts[i] & 3))) { // Sprite in front
					lay[found] = 4;
					col[found] = obj;
					if (found == 0 && (obj & 0x40000)) {
						semi = true;
						want = 2;
					}
					found++;
					obj = 0;
					if (found == want) break;
				}
				if (i == 4) break;
				if (!((mask >> i) & 1)) continue;
				int mx = x, my = y; // Mosaic uses the first pixel of its block
				if (cnts[i] & 0x40) {
					mx -= x % ((subMosaic & 15) + 1);
					my -= y % (((subMosaic >> 4) & 15) + 1);
				}
				const int pixel = types[i] == 1 ? textBgPixel(i, cnts[i], mx, my) : rotBgPixel(i, cnts[i], types[i] == 3, mx, my);
				if (pixel >= 0) {
					lay[found] = i;
					col[found++] = pixel;
				}
			}

			u16 color = col[0];
			if ((semi || (fx == 1 && ((bldcnt >> lay[0]) & 1))) && ((bldcnt >> (8 + lay[1])) & 1)) {
				int eva = bldalpha & 31, evb = (bldalpha >> 8) & 31;
				if (!bldalpha) eva = evb = 8; // Not known, half and half
				color = blend555(col[0], col[1], eva > 16 ? 16 : eva, evb > 16 ? 16 : evb);
			} else if (fx >= 2 && ((bldcnt >> lay[0]) & 1)) {
				color = fade555(color, bldy & 31, fx == 2);
			}
			if (masterBright & 0xC000) color = fade555(color, masterBright & 31, (masterBright >> 14) == 1);
			row[x] = toRgb565(color);
		}
	}

	if (objExtPal) VRAM_I_CR = vramICr;
	if (vramC) VRAM_C_CR = VRAM_C_LCD;
}

#ifndef B4DS
// Tracking of the sub engine registers, see shadow_regs.h. The menu owns the MPU region: it finds a free one,
// sets it up and gives it back. The ARM9 cardengine only switches it between read-only and read/write
static u8 trackRegion; // Free MPU region that can be used, 0 if there is none

static void getRegions(u32 *r) {
	#define GET(n) asm volatile("mrc p15, 0, %0, c6, c" #n ", 0" : "=r"(r[n]))
	GET(0); GET(1); GET(2); GET(3); GET(4); GET(5); GET(6); GET(7);
	#undef GET
}

static void setRegion(u32 n, u32 v) {
	#define SET(n) case n: asm volatile("mcr p15, 0, %0, c6, c" #n ", 0" :: "r"(v)); break
	switch (n) { SET(1); SET(2); SET(3); SET(4); SET(5); SET(6); SET(7); }
	#undef SET
}

// Looks at the MPU as the menu opens: gives back the region of tracking that is off, notes a region the game
// took away, and finds the free region that goes over the I/O one (higher numbers win)
static void checkRegions(void) {
	u32 r[8];
	getRegions(r);

	const u32 k = shadow->region & 7;
	const bool ours = k && r[k] == SHADOW_REGION;
	if (ours && shadow->state != SHADOW_ON) {
		setRegion(k, 0);
		r[k] = 0;
	} else if (!ours && shadow->state == SHADOW_ON) {
		shadow->state = SHADOW_LOST;
	}

	u32 io = 0; // The highest region that has the page
	for (u32 i = 0; i < 8; i++) {
		const u32 size = (r[i] >> 1) & 31;
		if ((r[i] & 1) && (size == 31 || !((SHADOW_PAGE ^ r[i]) >> (size + 1)))) io = i;
	}
	trackRegion = 0;
	for (u32 i = io + 1; i < 8; i++) {
		if (!(r[i] & 1)) {
			trackRegion = i;
			break;
		}
	}
}

static void startTracking(void) {
	const u32 k = trackRegion;
	if (!k) return;

	// Like the I/O region: not cached, not buffered, access for the game. The cardengine makes it read-only
	// when the menu closes. The attributes of a region that's off don't matter to the game, so these stay
	u32 v;
	asm volatile("mrc p15, 0, %0, c5, c0, 2" : "=r"(v));
	asm volatile("mcr p15, 0, %0, c5, c0, 2" :: "r"((v & ~(15u << k * 4)) | (1u << k * 4)));
	asm volatile("mrc p15, 0, %0, c2, c0, 0" : "=r"(v));
	asm volatile("mcr p15, 0, %0, c2, c0, 0" :: "r"(v & ~(1u << k)));
	asm volatile("mrc p15, 0, %0, c3, c0, 0" : "=r"(v));
	asm volatile("mcr p15, 0, %0, c3, c0, 0" :: "r"(v & ~(1u << k)));
	setRegion(k, SHADOW_REGION);

	toncset(shadow->reg, 0, sizeof(shadow->reg));
	shadow->seen[0] = shadow->seen[1] = 0;
	shadow->region = k;
	shadow->state = SHADOW_ON;
}

static void toggleTracking(void) {
	const bool wasOn = shadow->state == SHADOW_ON;
	shadow->state = SHADOW_OFF; // Also from stopped
	checkRegions(); // Gives the region back
	if (!wasOn) startTracking();
}
#endif

// If a DMA channel is set up to write to the registers of the sub engine, which tracking can't see
static bool dmaToSubRegs(void) {
	for (int i = 0; i < 4; i++) {
		if ((((vu32*)0x040000B8)[i * 3] & 0x80000000) && ((vu32*)0x040000B4)[i * 3] - SHADOW_PAGE < 0x70) return true;
	}
	return false;
}

// The menu as it is on the sub screen right now, not what the game showed
static void renderMenuScreen(u16 *dst) {
	// Use the registers, VRAM and palette as they are in place of the game's, then give the game's back
	const u32 oDispcnt = dispcnt;
	const u16 oBg[4] = {bg0cnt, bg1cnt, bg2cnt, bg3cnt}, oBldcnt = bldcnt, oBldalpha = bldalpha, oBldy = bldy, oBright = masterBright;
	const u8 oVramC = vramCCr, oVramH = vramHCr;
	shadowRegs *const oShadow = shadow;

	dispcnt = REG_DISPCNT_SUB;
	bg0cnt = REG_BG0CNT_SUB;
	bg1cnt = REG_BG1CNT_SUB;
	bg2cnt = REG_BG2CNT_SUB;
	bg3cnt = REG_BG3CNT_SUB;
	bldcnt = REG_BLDCNT_SUB;
	bldalpha = REG_BLDALPHA_SUB;
	bldy = REG_BLDY_SUB;
	masterBright = *(vu16*)0x0400106C;
	vramCCr = VRAM_C_CR;
	vramHCr = VRAM_H_CR;
	shadow = 0;
	subPal = BG_PALETTE_SUB;
	liveSub = true;

	renderSubScreen(dst);

	liveSub = false;
	subPal = palBak;
	shadow = oShadow;
	vramHCr = oVramH;
	vramCCr = oVramC;
	masterBright = oBright;
	bldy = oBldy;
	bldalpha = oBldalpha;
	bldcnt = oBldcnt;
	bg3cnt = oBg[3];
	bg2cnt = oBg[2];
	bg1cnt = oBg[1];
	bg0cnt = oBg[0];
	dispcnt = oDispcnt;
}

#define DUAL_SHOTS_TITLE "dual-shots v0.3"
//#define DUAL_SHOTS_DEBUG // Uncomment to show the registers from when the menu opened in the screenshot menu

// What the tracking of the sub engine registers is doing, and what to do about it
static void drawTrackStatus(void) {
	#define TEXT(s) ((const unsigned char *)(s))
	if (!shadow) {
		printCenter(15, 16, TEXT("Sub regs: not in this build"), FONT_LIGHT_GRAY, false);
		return;
	}

	#ifndef B4DS
	const u32 state = shadow->state;
	const bool on = state == SHADOW_ON;
	print(3, 16, TEXT("X: Track sub regs"), FONT_WHITE, false);
	print(21, 16, TEXT(on ? "[ON]" : state == SHADOW_OFF ? "[OFF]" : "[STOP]"), on ? FONT_LIME : state == SHADOW_OFF ? FONT_LIGHT_GRAY : FONT_RED, false);

	if (on) {
		u32 seen = 0;
		for (int i = 0; i < 2; i++) {
			for (u32 v = shadow->seen[i]; v; v &= v - 1) seen++;
		}
		if (seen) {
			print(3, 17, TEXT("Registers written:"), FONT_LIME, false);
			printDec(22, 17, seen, 2, FONT_LIME, false);
		} else {
			print(3, 17, TEXT("No writes seen yet"), FONT_LIGHT_GRAY, false);
		}
		if (dmaToSubRegs()) print(3, 18, TEXT("DMA: first values used"), FONT_LIGHT_GRAY, false);
	} else if (state == SHADOW_FAILED) {
		print(3, 17, TEXT("Stopped: unsupported store"), FONT_RED, false);
		print(1, 18, TEXT("PC:"), FONT_LIGHT_GRAY, false);
		printHex(4, 18, shadow->failPc, 4, FONT_WHITE, false);
		print(14, 18, TEXT("OP:"), FONT_LIGHT_GRAY, false);
		printHex(17, 18, shadow->failIns, 4, FONT_WHITE, false);
	} else if (state == SHADOW_LOST) {
		print(3, 17, TEXT("Stopped: game took the region"), FONT_RED, false);
		print(3, 18, TEXT("Press X to start again"), FONT_LIGHT_GRAY, false);
	} else if (!trackRegion) {
		print(3, 17, TEXT("No free MPU region found"), FONT_RED, false);
	} else {
		print(3, 17, TEXT("Press X, play, then come back"), FONT_LIGHT_GRAY, false);
	}
	#endif
	#undef TEXT
}

static void screenshot(void) {
	waitRelease(KEY_A | KEY_B | KEY_X | KEY_Y); // The key that opened this may still be down
	// Try to find the safest bank to capture to
	u8 vramBank = 2;
	if((VRAM_D_CR & 1) == 0) {
		vramBank = 3;
	} else if((VRAM_C_CR & 1) == 0) {
		vramBank = 2;
	} else if((VRAM_B_CR & 7) == 0) {
		vramBank = 1;
	} else if((VRAM_A_CR & 7) == 0) {
		vramBank = 0;
	}

	// Use capture mode B if no banks are mapped for main engine
	u8 captureMode = DCAP_MODE_B;
	for(int i = 0; i <= 6; i++) {
		if(VRAM_x_CR(i) & 1)
			captureMode = DCAP_MODE_A;
	}

	u8 vramCr = VRAM_x_CR(vramBank);

	#ifndef B4DS
	if (shadow) checkRegions();
	#endif

	// Select bank
	u8 cursorPosition = vramBank;
	u8 units; // 2 for both screens, 1 otherwise
	bool menuShot = false; // Save the menu screen itself
	while(1) {
		units = screenshotMode ? 1 : 2;

		// Configure VRAM
		VRAM_x_CR(vramBank) = vramCr; // LCD
		vramCr = VRAM_x_CR(cursorPosition);
		VRAM_x_CR(cursorPosition) = VRAM_ENABLE; // LCD
		vramBank = cursorPosition;

		clearScreen(false);

		printCenter(15, 1, (const unsigned char *)DUAL_SHOTS_TITLE, FONT_LIGHT_GRAY, false);
		printChar(15, 5, '^', screenshotMode > 0 ? FONT_WHITE : FONT_LIGHT_GRAY, false);
		printCenter(15, 6, (const unsigned char *)screenshotModeText[screenshotMode], FONT_WHITE, false);
		printChar(15, 7, 'v', screenshotMode < 2 ? FONT_WHITE : FONT_LIGHT_GRAY, false);

		toncset16(BG_MAP_RAM_SUB(15) + 0x20 * 9 + 5, '-', 20);
		printCenter(15, 10, igmText.selectBank, FONT_WHITE, false);
		printChar(13, 12, '<', vramBank > 0 ? FONT_WHITE : FONT_LIGHT_GRAY, false);
		printChar(15, 12, 'A' + vramBank, FONT_LIGHT_BLUE, false);
		printChar(17, 12, '>', vramBank < 3 ? FONT_WHITE : FONT_LIGHT_GRAY, false);
		toncset16(BG_MAP_RAM_SUB(15) + 0x20 * 13 + 5, '-', 20);

		FontPalette color = igmText.currentScreenshot + units > SCREENSHOT_UNITS ? FONT_RED : FONT_LIME;
		if(igmText.rtl) {
			printDec(6, 14, igmText.currentScreenshot, 2, color, false);
			printChar(8, 14, '/', color, false);
			printDec(9, 14, SCREENSHOT_UNITS, 2, color, false);
			printRight(23, 14, igmText.count, 0, false);
		} else {
			print(6, 14, igmText.count, 0, false);
			printDec(19, 14, igmText.currentScreenshot, 2, color, false);
			printChar(21, 14, '/', color, false);
			printDec(22, 14, SCREENSHOT_UNITS, 2, color, false);

		}

		drawTrackStatus();
		print(1, 20, (const unsigned char *)"Y: save screen  X: track regs", FONT_LIGHT_GRAY, false);
		print(1, 21, (const unsigned char *)"B: back   A: take screenshot", FONT_LIGHT_GRAY, false);

		#ifdef DUAL_SHOTS_DEBUG
		// Registers as they were when the menu opened, to see how a game sets up its screens
		#define DBG(x, y, t, v, b) print(x, y, (const unsigned char *)t, FONT_LIGHT_GRAY, false); printHex((x) + 1, y, v, b, FONT_WHITE, false)
		DBG(0, 19, "G", bg0cnt, 2); printHex(6, 19, bg1cnt, 2, FONT_WHITE, false); printHex(11, 19, bg2cnt, 2, FONT_WHITE, false); printHex(16, 19, bg3cnt, 2, FONT_WHITE, false);
		DBG(21, 19, "K", REG_DISPCAPCNT, 4);
		DBG(0, 22, "M", REG_DISPCNT, 4); DBG(11, 22, "S", dispcnt, 4); DBG(22, 22, "P", powercnt, 2);
		DBG(0, 23, "A", VRAM_A_CR, 1); DBG(5, 23, "B", VRAM_B_CR, 1); DBG(10, 23, "C", vramCCr, 1);
		DBG(15, 23, "D", VRAM_D_CR, 1); DBG(20, 23, "H", vramHCr, 1); DBG(25, 23, "I", VRAM_I_CR, 1);
		#endif

		waitKeys(KEY_UP | KEY_DOWN | KEY_LEFT | KEY_RIGHT | KEY_A | KEY_B | KEY_X | KEY_Y);

		if (KEYS & KEY_LEFT) {
			if(vramBank > 0)
				cursorPosition--;
		} else if (KEYS & KEY_RIGHT) {
			if(vramBank < 3)
				cursorPosition++;
		} else if (KEYS & KEY_UP) {
			if (screenshotMode > 0)
				screenshotMode--;
		} else if (KEYS & KEY_DOWN) {
			if (screenshotMode < 2)
				screenshotMode++;
		#ifndef B4DS
		} else if ((KEYS & KEY_X) && shadow) {
			toggleTracking();
			waitRelease(KEY_X); // Toggle once per press, not on every frame the key is held
		#endif
		} else if(KEYS & KEY_A && igmText.currentScreenshot + units <= SCREENSHOT_UNITS) {
			break;
		} else if(KEYS & KEY_Y && igmText.currentScreenshot < SCREENSHOT_UNITS) {
			menuShot = true;
			break;
		} else if(KEYS & KEY_B) {
			VRAM_x_CR(vramBank) = vramCr;
			waitRelease(KEY_B); // Or the menu this goes back to takes it as its own B
			return;
		}
	}

	// The menu screen is drawn from VRAM below, so leave it as it is for now
	if (menuShot) {
		units = 1;
	} else {
		clearScreen(false);
		printCenter(15, 11, (const unsigned char *)"Please wait...", FONT_WHITE, false);
	}

	#ifdef B4DS
	codeJumpWord = ce9->prepareScreenshot;
	(*codeJump)();
	#else
	sharedAddr[4] = 0x50505353;
	while (sharedAddr[4] == 0x50505353) {
		while (REG_VCOUNT != 191) mySwiDelay(100);
		while (REG_VCOUNT == 191) mySwiDelay(100);
	}
	#endif

	// BMPs are stored upside down, so for both screens the first half of the image data is the
	// bottom screen. The main engine is on the top screen if the LCDs were swapped.
	u8 *tarHeader = (u8*)bmpBuffer - 0x200;
	u16 *data = bmpBuffer + sizeof(bmpHeader) / sizeof(u16);
	u16 *secondHalf = data + 256 * 192;
	u16 *mainDst = data, *subDst = data;
	const u8 mode = menuShot ? 3 : screenshotMode; // 0 both, 1 main only, 2 sub only, 3 the menu
	if (mode == 0) {
		if (powercnt & POWER_SWAP_LCDS) {
			mainDst = secondHalf;
		} else {
			subDst = secondHalf;
		}
	}

	if (mode < 2 && ((REG_DISPCNT >> 16) & 3) == 2) {
		// The main engine shows a VRAM bank (display mode 2, some games do this with a bank that they capture
		// into), so that bank is the screen. Capturing would give what the engine draws now, not what is shown.
		const u16 *src = VRAM_x((REG_DISPCNT >> 18) & 3);
		u16 *bmp = mainDst;
		for (int i = 191; i >= 0; i--) {
			for (int x = 0; x < 256; x++) {
				*bmp++ = toRgb565(src[i * 256 + x]);
			}
		}
	} else if (mode < 2) {
		// Backup the VRAM bank in the half that the main screen doesn't use yet
		u16 *vramBak = (mainDst == data) ? secondHalf : data;
		tonccpy(vramBak, VRAM_x(vramBank), 0x18000);

		REG_DISPCAPCNT = DCAP_BANK(vramBank) | DCAP_SIZE(DCAP_SIZE_256x192) | DCAP_MODE(captureMode) | DCAP_ENABLE;
		while(REG_DISPCAPCNT & DCAP_ENABLE);

		for (int i = 0; i < 256 * 192; i++) {
			VRAM_x(vramBank)[i] = toRgb565(VRAM_x(vramBank)[i]);
		}

		// Write image data, upside down as that's how BMPs want it
		u16 *bmp = mainDst;
		for(int i = 191; i >= 0; i--) {
			tonccpy(bmp, VRAM_x(vramBank) + (i * 256), 256 * sizeof(u16));
			bmp += 256;
		}

		// Restore VRAM bank
		tonccpy(VRAM_x(vramBank), vramBak, 0x18000);
	}
	VRAM_x_CR(vramBank) = vramCr;

	if (mode == 3) {
		renderMenuScreen(data);
		clearScreen(false);
		printCenter(15, 11, (const unsigned char *)"Please wait...", FONT_WHITE, false);
	} else if (mode != 1) {
		renderSubScreen(subDst);
	}

	// Zero the padding up to the end of the entry's units and the tar terminator after it
	u16 *end = data + units * 256 * 192;
	toncset(end, 0, units * SCREENSHOT_UNIT + 0x400 - ((u8*)end - tarHeader));

	// The padded dual screen BMP takes 2 units
	// Say why the sub screen may not be exact
	const char *note = 0;
	if (mode == 3) {
		note = "menu-screen";
	} else if (mode != 1) {
		if (dmaToSubRegs()) note = "approx-sub:dma";
		else if (!(shadow && shadow->state == SHADOW_ON)) note = "approx-sub:no-regs";
	}
	makeTarHeader(tarHeader, igmText.currentScreenshot, units == 1 ? 0x18046 : 0x30446, note);
	tonccpy(bmpBuffer, bmpHeader, sizeof(bmpHeader));
	if (units == 2) {
		bmpBuffer[1] = 0x0446; // File size
		bmpBuffer[2] = 0x0003;
		bmpBuffer[11] = 0x0180; // Height
		bmpBuffer[17] = 0x0000; // Image size
		bmpBuffer[18] = 0x0003;
	}

	DC_FlushRange((char*)INGAME_MENU_EXT_LOCATION, units * SCREENSHOT_UNIT + 0x400); // ARM7 must see the data in RAM
	sharedAddr[0] = units; // Units used by the entry

	#ifdef B4DS
	codeJumpWord = ce9->saveScreenshot;
	(*codeJump)();
	#else
	sharedAddr[4] = 0x544F4853;
	while (sharedAddr[4] == 0x544F4853) {
		while (REG_VCOUNT != 191) mySwiDelay(100);
		while (REG_VCOUNT == 191) mySwiDelay(100);
	}
	DC_InvalidateRange(&igmText.currentScreenshot, 1);
	DC_InvalidateRange((char*)INGAME_MENU_EXT_LOCATION, 0x40000);
	#endif
	waitRelease(KEY_A | KEY_Y); // Or the menu this goes back to opens the screenshot menu again
}

static void manual(void) {
	#ifdef B4DS
	codeJumpWord = ce9->prepareManual;
	(*codeJump)();
	#else
	sharedAddr[4] = 0x4E414D50; // PMAN
	do {
		while (REG_VCOUNT != 191) mySwiDelay(100);
		while (REG_VCOUNT == 191) mySwiDelay(100);
	} while (sharedAddr[4] == 0x4E414D50);
	#endif

	while (1) {
		#ifdef B4DS
		codeJumpWord = ce9->readManual;
		(*codeJump1)(igmText.manualLine);

		print(0, 0, (unsigned char *)0x027FF200, FONT_WHITE, false);
		#else
		DC_InvalidateRange((unsigned char *)INGAME_MENU_EXT_LOCATION, 32 * 24);
		sharedAddr[0] = igmText.manualLine;
		sharedAddr[4] = 0x554E414D; // MANU
		do {
			while (REG_VCOUNT != 191) mySwiDelay(100);
			while (REG_VCOUNT == 191) mySwiDelay(100);
		} while (sharedAddr[4] == 0x554E414D);

		print(0, 0, (unsigned char *)INGAME_MENU_EXT_LOCATION, FONT_WHITE, false);
		#endif

		waitKeys(KEY_UP | KEY_DOWN | KEY_LEFT | KEY_RIGHT | KEY_B);
		if(KEYS & KEY_UP) {
			igmText.manualLine -= (KEYS & KEY_R) ? 100 : 1;
		} else if(KEYS & KEY_DOWN) {
			igmText.manualLine += (KEYS & KEY_R) ? 100 : 1;
		} else if(KEYS & KEY_LEFT) {
			igmText.manualLine -= (KEYS & KEY_R) ? 1000 : 23;
			
		} else if(KEYS & KEY_RIGHT) {
			igmText.manualLine += (KEYS & KEY_R) ? 1000 : 23;
		} else if(KEYS & KEY_B) {
			break;
		}

		if(igmText.manualLine < 0)
			igmText.manualLine = 0;
		else if(igmText.manualLine > igmText.manualMaxLine - 23)
			igmText.manualLine = igmText.manualMaxLine - 23 > 0 ? igmText.manualMaxLine - 23 : 0;
	}

	#ifdef B4DS
	codeJumpWord = ce9->restorePreManual;
	(*codeJump)();
	#else
	sharedAddr[4] = 0x4E414D52; // RMAN
	do {
		while (REG_VCOUNT != 191) mySwiDelay(100);
		while (REG_VCOUNT == 191) mySwiDelay(100);
	} while (sharedAddr[4] == 0x4E414D52);
	#endif
}

static void drawCursor(u8 line) {
	u8 pos = igmText.rtl ? 0x1F : 0;
	// Clear other cursors
	for(int i = 0; i < 0x18; i++)
		BG_MAP_RAM_SUB(15)[i * 0x20 + pos] = 0;

	// Set cursor on the selected line
	BG_MAP_RAM_SUB(15)[line * 0x20 + pos] = igmText.rtl ? '<' : '>';
}

static void drawMainMenu(MenuItem *menuItems, int menuItemCount) {
	clearScreen(false);

	// Print labels
	for(int i = 0; i < menuItemCount; i++) {
		if(igmText.rtl)
			printRight(0x1D, i, igmText.menu[menuItems[i]], FONT_WHITE, false);
		else
			print(2, i, igmText.menu[menuItems[i]], FONT_WHITE, false);
	}

	// Print info
	print(1, 0x18 - 3, igmText.ndsBootstrap, FONT_LIGHT_GRAY, false);
	print(1, 0x18 - 2, igmText.version, FONT_LIGHT_GRAY, false);

	#ifndef B4DS
	// Print battery
	printChar(0x20 - 5, 0x18 - 2, '\2', FONT_LIGHT_BLUE, false);
	printChar(0x20 - 2, 0x18 - 2, '\7', FONT_LIGHT_BLUE, false);
	#endif
}

static void optionsMenu(s32 *mainScreen, u32 consoleModel) {
	OptionsItem optionsItems[8];
	int optionsItemCount = 0;
	optionsItems[optionsItemCount++] = OPTIONS_MAIN_SCREEN;
	#ifndef B4DS
	if(consoleModel < 2) // Not on 3DS
	#endif
		optionsItems[optionsItemCount++] = OPTIONS_BRIGHTNESS;
	#ifndef B4DS
	optionsItems[optionsItemCount++] = OPTIONS_VOLUME;
	optionsItems[optionsItemCount++] = OPTIONS_REFRESH_RATE;
	optionsItems[optionsItemCount++] = OPTIONS_CLOCK_SPEED;
	optionsItems[optionsItemCount++] = OPTIONS_VRAM_MODE;
	#endif

	bool mainScreenChanged = false;

	u8 cursorPosition = 0;
	while(1) {
		clearScreen(false);

		// Print options
		for(int i = 0; i < optionsItemCount; i++) {
			const unsigned char *optionValue = NULL;
			int optionPercent = 0;
			bool isString = true;
			switch(optionsItems[i]) {
				case OPTIONS_MAIN_SCREEN:
					optionValue = igmText.optionsValues[*mainScreen];
					break;
				case OPTIONS_BRIGHTNESS:
					optionPercent = (u8)(sharedAddr[6] >> 8) * 100 / MAX_BRIGHTNESS;
					isString = false;
					break;
				#ifndef B4DS
				case OPTIONS_VOLUME:
					optionPercent = (u8)(sharedAddr[6] >> 16) * 100 / 31;
					isString = false;
					break;
				case OPTIONS_REFRESH_RATE:
					optionValue = (unsigned char*)refreshRateText[refreshRate];
					break;
				case OPTIONS_CLOCK_SPEED:
					optionValue = igmText.optionsValues[3 + ((REG_SCFG_CLK == 0 ? scfgClkBak : REG_SCFG_CLK) & 1)];
					break;
				case OPTIONS_VRAM_MODE:
					optionValue = igmText.optionsValues[5 + (((REG_SCFG_EXT == 0 ? scfgExtBak : REG_SCFG_EXT) & BIT(13)) >> 13)];
					break;
				#endif
			}

			int digits = optionPercent == 100 ? 3 : (optionPercent >= 10 ? 2 : 1);
			if(igmText.rtl) {
				printRight(0x1D, i, igmText.optionsLabels[optionsItems[i]], FONT_WHITE, false);
				if(isString) {
					print(0, i, optionValue, FONT_WHITE, false);
				} else {
					printDec(0, i, optionPercent, digits, FONT_WHITE, false);
					printChar(0 + digits, i, '%', FONT_WHITE, false);
				}
			} else {
				print(2, i, igmText.optionsLabels[optionsItems[i]], FONT_WHITE, false);
				if(isString) {
					printRight(0x1E, i, optionValue, FONT_WHITE, false);
				} else {
					printDec(0x1E - digits, i, optionPercent, digits, FONT_WHITE, false);
					printChar(0x1E, i, '%', FONT_WHITE, false);
				}
			}
		}
		drawCursor(cursorPosition);
		printMsg(17, igmText.optionsDescriptions[cursorPosition], FONT_WHITE, false);

		waitKeys(KEY_UP | KEY_DOWN | KEY_LEFT | KEY_RIGHT | KEY_B | KEY_SELECT);

		if (KEYS & KEY_UP) {
			if(cursorPosition > 0)
				cursorPosition--;
			else
				cursorPosition = optionsItemCount - 1;
		} else if (KEYS & KEY_DOWN) {
			if(cursorPosition < (optionsItemCount - 1))
				cursorPosition++;
			else
				cursorPosition = 0;
		} else if (KEYS & (KEY_LEFT | KEY_RIGHT)) {
			switch(optionsItems[cursorPosition]) {
				case OPTIONS_MAIN_SCREEN:
					(KEYS & KEY_LEFT) ? (*mainScreen)-- : (*mainScreen)++;
					if(*mainScreen > 2)
						*mainScreen = 0;
					else if(*mainScreen < 0)
						*mainScreen = 2;
					mainScreenChanged = true;
					break;
				case OPTIONS_BRIGHTNESS:
				{
					u8 brightness = (u8)(sharedAddr[6] >> 8);
					if(KEYS & KEY_LEFT && brightness > 0)
						brightness--;
					else if (KEYS & KEY_RIGHT && brightness < MAX_BRIGHTNESS)
						brightness++;

					sharedAddr[0] = brightness;
					sharedAddr[4] = 0x4554494C; // LITE
					while(sharedAddr[4] == 0x4554494C) {
						while (REG_VCOUNT != 191) mySwiDelay(100);
						while (REG_VCOUNT == 191) mySwiDelay(100);
					}
					break;
				}
				#ifndef B4DS
				case OPTIONS_VOLUME:
				{
					u8 volume = (u8)(sharedAddr[6] >> 16);
					if(KEYS & KEY_LEFT && volume > 0)
						volume--;
					else if (KEYS & KEY_RIGHT && volume < 31)
						volume++;

					sharedAddr[0] = volume;
					sharedAddr[4] = 0x554C4F56; // VOLU
					while(sharedAddr[4] == 0x554C4F56) {
						while (REG_VCOUNT != 191) mySwiDelay(100);
						while (REG_VCOUNT == 191) mySwiDelay(100);
					}
					break;
				}
				case OPTIONS_REFRESH_RATE:
					const int prevRefreshRate = refreshRate;
					if (KEYS & KEY_LEFT) {
						refreshRate--;
						if (refreshRate < 0) refreshRate = 0;
					} else {
						refreshRate++;
						if (refreshRate == refreshRateCount) refreshRate = refreshRateCount-1;
					}
					if (refreshRate != prevRefreshRate) {
						sharedAddr[0] = refreshRates[refreshRate];
						sharedAddr[4] = 0x41535046; // FPSA
						while(sharedAddr[4] == 0x41535046) {
							while (REG_VCOUNT != 191) mySwiDelay(100);
							while (REG_VCOUNT == 191) mySwiDelay(100);
						}
						if (sharedAddr[0] == 0xFFFFFFFF) {
							refreshRate = prevRefreshRate;
						} else {
							DC_FlushRange(&refreshRate, 4);
						}
					}
					break;
				case OPTIONS_CLOCK_SPEED:
					REG_SCFG_CLK ^= 1;
					if (waitSysCyclesLoc) {
						if (waitSysCyclesLoc[0] == 0xE92D4008) {
							waitSysCyclesLoc[1] = (REG_SCFG_CLK & BIT(1)) ? 0xE1A00100 : 0xE1A00080;
						} else {
							u16* offsetThumb = (u16*)waitSysCyclesLoc;
							offsetThumb[1] = (REG_SCFG_CLK & BIT(1)) ? 0x0080 : 0x0040;
						}
					}
					break;
				case OPTIONS_VRAM_MODE:
					REG_SCFG_EXT ^= BIT(13);
					break;
				#endif
				default:
					break;
			}
		} else if (KEYS & KEY_B) {
			if (mainScreenChanged) {
				sharedAddr[0] = *mainScreen;
				sharedAddr[4] = 0x53435049; // IPCS
				while(sharedAddr[4] == 0x53435049) {
					while (REG_VCOUNT != 191) mySwiDelay(100);
					while (REG_VCOUNT == 191) mySwiDelay(100);
				}
				#ifdef B4DS
				codeJumpWord = ce9->saveMainScreenSetting;
				(*codeJump)();
				#endif
			}
			return;
		}
	}
}

static void jumpToAddress(void) {
	clearScreen(false);

	u8 cursorPosition = 0;
	while(1) {
		toncset16(BG_MAP_RAM_SUB(15) + 0x20 * 9 + 5, '-', 20);
		printCenter(15, 10, igmText.jumpAddress, FONT_WHITE, false);
		printHex(11, 12, (u32)address, 4, FONT_LIGHT_BLUE, false);
		BG_MAP_RAM_SUB(15)[0x20 * 12 + 11 + 6 - cursorPosition] = (BG_MAP_RAM_SUB(15)[0x20 * 12 + 11 + 6 - cursorPosition] & ~(0xF << 12)) | 4 << 12;
		toncset16(BG_MAP_RAM_SUB(15) + 0x20 * 13 + 5, '-', 20);

		waitKeys(KEY_UP | KEY_DOWN | KEY_LEFT | KEY_RIGHT | KEY_A | KEY_B);

		if(KEYS & KEY_UP) {
			address = (vu32*)(((u32)address & ~(0xF0 << cursorPosition * 4)) | (((u32)address + (0x10 << (cursorPosition * 4))) & (0xF0 << cursorPosition * 4)));
		} else if(KEYS & KEY_DOWN) {
			address = (vu32*)(((u32)address & ~(0xF0 << cursorPosition * 4)) | (((u32)address - (0x10 << (cursorPosition * 4))) & (0xF0 << cursorPosition * 4)));
		} else if(KEYS & KEY_LEFT) {
			if(cursorPosition < 6)
				cursorPosition++;
		} else if(KEYS & KEY_RIGHT) {
			if(cursorPosition > 0)
				cursorPosition--;
		} else if(KEYS & (KEY_A | KEY_B)) {
			return;
		}
	}
}

static void ramViewer(void) {
	clearScreen(false);
	(*changeMpu)();

	u8 *arm7RamBuffer = ((u8*)sharedAddr) - 0x74C;
	tonccpy(arm7RamBak, arm7RamBuffer, 0xC0);
	bool ramLoaded = false;
	u8 cursorPosition = 0, mode = 0;
	while(1) {
		u8 *ramPtr = arm7Ram ? arm7RamBuffer : (u8*)address;

		unsigned char armText[5] = {'A', 'R', 'M', arm7Ram ? '7' : '9', 0};
		printCenter(14, 0, igmText.ramViewer, FONT_WHITE, false);
		print(27, 0, armText, FONT_LIGHT_BLUE, false);
		printHex(0, 0, (u32)address >> 0x10, 2, FONT_LIGHT_BLUE, false);

		if (arm7Ram && !ramLoaded) {
			sharedAddr[0] = (vu32)arm7RamBuffer;
			sharedAddr[1] = (vu32)address;
			sharedAddr[4] = 0x524D4152; // RAMR
			while (sharedAddr[4] == 0x524D4152) {
				while (REG_VCOUNT != 191) mySwiDelay(100);
				while (REG_VCOUNT == 191) mySwiDelay(100);
			}
		}
		ramLoaded = true;

		for(int i = 0; i < 23; i++) {
			printHex(0, i + 1, (u32)(address + (i * 2)) & 0xFFFF, 2, FONT_LIGHT_BLUE, false);
			for(int j = 0; j < 4; j++)
				printHex(5 + (j * 2), i + 1, ramPtr[(i * 8) + j], 1, 1 + j % 2, false);
			for(int j = 0; j < 4; j++)
				printHex(14 + (j * 2), i + 1, ramPtr[4 + (i * 8) + j], 1, 1 + j % 2, false);
			for(int j = 0; j < 8; j++)
				printChar(23 + j, i + 1, ramPtr[i * 8 + j], FONT_WHITE, false);
		}

		// Change color of selected byte
		if(mode > 0) {
			// Hex
			u16 loc = 0x20 * (1 + (cursorPosition / 8)) + 5 + ((cursorPosition % 8) * 2) + (cursorPosition % 8 >= 4);
			BG_MAP_RAM_SUB(15)[loc] = (BG_MAP_RAM_SUB(15)[loc] & ~(0xF << 12)) | (3 + mode) << 12;
			BG_MAP_RAM_SUB(15)[loc + 1] = (BG_MAP_RAM_SUB(15)[loc + 1] & ~(0xF << 12)) | (3 + mode) << 12;

			// Text
			loc = 0x20 * (1 + (cursorPosition / 8)) + 23 + (cursorPosition % 8);
			BG_MAP_RAM_SUB(15)[loc] = (BG_MAP_RAM_SUB(15)[loc] & ~(0xF << 12)) | (3 + mode) << 12;
		}

		waitKeys(KEY_UP | KEY_DOWN | KEY_LEFT | KEY_RIGHT | KEY_A | KEY_B | KEY_Y | KEY_SELECT);

		if(mode == 0) {
			if(KEYS & KEY_R && KEYS & (KEY_UP | KEY_DOWN | KEY_LEFT | KEY_RIGHT)) {
				if (KEYS & KEY_UP) {
					address -= 0x400;
					ramLoaded = false;
				} else if (KEYS & KEY_DOWN) {
					address += 0x400;
					ramLoaded = false;
				} else if (KEYS & KEY_LEFT) {
					address -= 0x4000;
					ramLoaded = false;
				} else if (KEYS & KEY_RIGHT) {
					address += 0x4000;
					ramLoaded = false;
				}
			} else {
				if (KEYS & KEY_UP) {
					address -= 2;
					ramLoaded = false;
				} else if (KEYS & KEY_DOWN) {
					address += 2;
					ramLoaded = false;
				} else if (KEYS & KEY_LEFT) {
					address -= 2 * 23;
					ramLoaded = false;
				} else if (KEYS & KEY_RIGHT) {
					address += 2 * 23;
					ramLoaded = false;
				} else if (KEYS & KEY_A) {
					mode = 1;
				} else if (KEYS & KEY_B) {
					return;
				} else if(KEYS & KEY_Y) {
					jumpToAddress();
					clearScreen(false);
					ramLoaded = false;
				}else if (KEYS & KEY_SELECT) {
					arm7Ram = !arm7Ram;
					ramLoaded = false;
				}
			}
		} else if(mode == 1) {
			if (KEYS & KEY_UP) {
				if(cursorPosition >= 8)
					cursorPosition -= 8;
				else
					address -= 2;
			} else if (KEYS & KEY_DOWN) {
				if(cursorPosition < 8 * 22)
					cursorPosition += 8;
				else
					address += 2;
			} else if (KEYS & KEY_LEFT) {
				if(cursorPosition > 0)
					cursorPosition--;
			} else if (KEYS & KEY_RIGHT) {
				if(cursorPosition < 8 * 23 - 1)
					cursorPosition++;
			} else if (KEYS & KEY_A) {
				mode = 2;
			} else if (KEYS & KEY_B) {
				mode = 0;
			} else if(KEYS & KEY_Y) {
				jumpToAddress();
				clearScreen(false);
			}
		} else if(mode == 2) {
			if (KEYS & KEY_UP) {
				ramPtr[cursorPosition]++;
			} else if (KEYS & KEY_DOWN) {
				ramPtr[cursorPosition]--;
			} else if (KEYS & KEY_LEFT) {
				ramPtr[cursorPosition] -= 0x10;
			} else if (KEYS & KEY_RIGHT) {
				ramPtr[cursorPosition] += 0x10;
			} else if (KEYS & (KEY_A | KEY_B)) {
				if(arm7Ram) {
					sharedAddr[0] = (vu32)arm7RamBuffer;
					sharedAddr[1] = (vu32)address;
					sharedAddr[2] = cursorPosition;
					sharedAddr[4] = 0x574D4152; // RAMW
					while (sharedAddr[4] == 0x574D4152) {
						while (REG_VCOUNT != 191) mySwiDelay(100);
						while (REG_VCOUNT == 191) mySwiDelay(100);
					}
					ramLoaded = false;
				}
				mode = 1;
			}
		}
	}
	tonccpy(arm7RamBuffer, arm7RamBak, 0xC0);
	(*revertMpu)();
}

u32 inGameMenu(s32 *mainScreen, u32 consoleModel, s32 *exceptionRegisters, shadowRegs *shadowData) {
	// If we were given exception registers, then we're handling an exception
	bool exception = (exceptionRegisters != 0);

	#ifdef B4DS
	static bool ce9Set = false;
	if (!ce9Set) {
		ce9 = (cardengineArm9*)consoleModel;
		ce9Set = true;
	}
	#endif

	u32 res = 0;

	// Builds that can't pass the shadow data leave r3 as it was, so make sure it's really the data
	shadow = (((u32)shadowData >> 24) == 0x02 && !((u32)shadowData & 3) && shadowData->magic == SHADOW_MAGIC) ? shadowData : 0;

	dispcnt = REG_DISPCNT_SUB;
	bg0cnt = REG_BG0CNT_SUB;
	bg1cnt = REG_BG1CNT_SUB;
	bg2cnt = REG_BG2CNT_SUB;
	bg3cnt = REG_BG3CNT_SUB;

	vramCCr = VRAM_C_CR;
	vramHCr = VRAM_H_CR;

	powercnt = REG_POWERCNT;

	masterBright = *(vu16*)0x0400106C;

	REG_DISPCNT_SUB = MODE_0_2D | DISPLAY_BG3_ACTIVE;
	REG_BG0CNT_SUB = 0;
	REG_BG1CNT_SUB = 0;
	REG_BG2CNT_SUB = 0;
	REG_BG3CNT_SUB = (u16)(BG_MAP_BASE(15) | BG_TILE_BASE(0) | BgSize_T_256x256);

	if(VRAM_C_CR & 4) // If VRAM C is mapped to sub bg, unmap it
		VRAM_C_CR = VRAM_C_LCD;
	VRAM_H_CR = VRAM_ENABLE | VRAM_H_SUB_BG;

	REG_BG3VOFS_SUB = 0;
	REG_BG3HOFS_SUB = 0;

	// If main screen is on auto, then force the bottom
	REG_POWERCNT |= POWER_SWAP_LCDS;

	SetBrightness(1, 0);
	bldcnt = REG_BLDCNT_SUB;
	bldalpha = REG_BLDALPHA_SUB;
	bldy = REG_BLDY_SUB;
	bldalpha = shadowReg(0x04001052, bldalpha);
	bldy = shadowReg(0x04001054, bldy);
	REG_MOSAIC_SUB = 0; // Register is write only, can't back up
	REG_BLDCNT_SUB = 0; // Register is write only, can't back up
	REG_BLDALPHA_SUB = 0; // Register is write only, can't back up
	REG_BLDY_SUB = 0; // Register is write only, can't back up

	tonccpy(bgMapBak, BG_MAP_RAM_SUB(15), sizeof(bgMapBak));	// Backup BG_MAP_RAM
	clearScreen(false);

	tonccpy(palBak, BG_PALETTE_SUB, sizeof(palBak));	// Backup the palette
	toncset16(BG_PALETTE_SUB, igmPal[exception ? 7 : 6], 256);
	for(int i = 0; i < 6; i++) {
		BG_PALETTE_SUB[i * 0x10 + 1] = igmPal[i];
	}

	tonccpy(bgBak, BG_GFX_SUB, sizeof(igmText.font) * 4);	// Backup the original graphics
	for(int i = 0; i < sizeof(igmText.font); i++) {	// Load font from 1bpp to 4bpp
		u8 val = igmText.font[i];
		BG_GFX_SUB[i * 2]     = (val & 1) | ((val & 2) << 3) | ((val & 4) << 6) | ((val & 8) << 9);
		val >>= 4;
		BG_GFX_SUB[i * 2 + 1] = (val & 1) | ((val & 2) << 3) | ((val & 4) << 6) | ((val & 8) << 9);
	}

	// Let ARM7 know the menu loaded
	sharedAddr[5] = 0x59444552; // 'REDY'

	MenuItem menuItems[8];
	int menuItemCount = 0;
	if(!exception)
		menuItems[menuItemCount++] = MENU_EXIT;
	menuItems[menuItemCount++] = MENU_RESET;
	menuItems[menuItemCount++] = MENU_SCREENSHOT;
	if(igmText.manualMaxLine > 0 && !exception)
		menuItems[menuItemCount++] = MENU_MANUAL;
	menuItems[menuItemCount++] = MENU_RAM_DUMP;
	if(!exception)
		menuItems[menuItemCount++] = MENU_OPTIONS;
	menuItems[menuItemCount++] = MENU_RAM_VIEWER;
	menuItems[menuItemCount++] = MENU_QUIT;

	if(exception) {
		showException(exceptionRegisters);
	}

	// Wait for keys to be released
	drawMainMenu(menuItems, menuItemCount);
	drawCursor(0);
	do {
		printTime();
		#ifndef B4DS
		printBattery();
		#endif
		while (REG_VCOUNT != 191) mySwiDelay(100);
		while (REG_VCOUNT == 191) mySwiDelay(100);
	} while(KEYS & igmText.hotkey);

	u8 cursorPosition = 0;
	while (sharedAddr[4] == 0x554E454D) {
		drawMainMenu(menuItems, menuItemCount);
		drawCursor(cursorPosition);
		printTime();
#ifndef B4DS
		printBattery();
#endif

		if(exception)
			waitKeys(KEY_UP | KEY_DOWN | KEY_A);
		else
			waitKeys(KEY_UP | KEY_DOWN | KEY_A | KEY_B);

		if (KEYS & KEY_UP) {
			if (cursorPosition > 0)
				cursorPosition--;
			else
				cursorPosition = menuItemCount - 1;
		} else if (KEYS & KEY_DOWN) {
			if (cursorPosition < (menuItemCount - 1))
				cursorPosition++;
			else
				cursorPosition = 0;
		} else if (KEYS & KEY_A) {
			switch(menuItems[cursorPosition]) {
				case MENU_EXIT:
					do {
						while (REG_VCOUNT != 191) mySwiDelay(100);
						while (REG_VCOUNT == 191) mySwiDelay(100);
					} while(KEYS & KEY_A);
					// sharedAddr[1] = 0;
					sharedAddr[4] = 0x54495845; // EXIT
					while (sharedAddr[4] != 0) swiDelay(100);
					break;
				case MENU_RESET:
					if (boolQuestion(igmText.resetGameMessage)) {
						extern bool exceptionPrinted;
						exceptionPrinted = false;
						res = 0x52534554; // TESR
						sharedAddr[3] = res;
						sharedAddr[4] = 0x54455352; // RSET
					}
					break;
				case MENU_SCREENSHOT:
					screenshot();
					break;
				case MENU_MANUAL:
					manual();
					break;
				case MENU_RAM_DUMP:
					#ifndef B4DS
					sharedAddr[4] = 0x444D4152; // RAMD
					while (sharedAddr[4] == 0x444D4152) {
						while (REG_VCOUNT != 191) mySwiDelay(100);
						while (REG_VCOUNT == 191) mySwiDelay(100);
					}
					#else
					// sharedAddr[1] = 0;
					res = 0x444D4152; // RAMD
					sharedAddr[3] = res;
					sharedAddr[4] = 0x54495845; // EXIT
					while (sharedAddr[4] != 0) swiDelay(100);
					#endif
					break;
				case MENU_OPTIONS:
					optionsMenu(mainScreen, consoleModel);
					break;
				case MENU_RAM_VIEWER:
					ramViewer();
					break;
				case MENU_QUIT:
					if (boolQuestion(igmText.quitGameMessage)) {
						res = 0x54495845; // EXIT
						sharedAddr[3] = res;
						sharedAddr[4] = 0x54495551; // QUIT
					}
					break;
				default:
					break;
			}
		} else if (KEYS & KEY_B && !exception) {
			do {
				while (REG_VCOUNT != 191) mySwiDelay(100);
				while (REG_VCOUNT == 191) mySwiDelay(100);
			} while(KEYS & KEY_B);
			// sharedAddr[1] = 0;
			sharedAddr[4] = 0x54495845; // EXIT
			while (sharedAddr[4] != 0) swiDelay(100);
		} /* else if (KEYS & KEY_R && !exception) {
			do {
				while (REG_VCOUNT != 191) mySwiDelay(100);
				while (REG_VCOUNT == 191) mySwiDelay(100);
			} while(KEYS & KEY_R);
			sharedAddr[1] = 1;
			sharedAddr[4] = 0x54495845; // EXIT
			while (sharedAddr[4] != 0) swiDelay(100);
		} */
	}

	tonccpy(BG_MAP_RAM_SUB(15), bgMapBak, sizeof(bgMapBak));	// Restore BG_MAP_RAM
	tonccpy(BG_PALETTE_SUB, palBak, sizeof(palBak));	// Restore the palette
	tonccpy(BG_GFX_SUB, bgBak, sizeof(igmText.font) * 4);	// Restore the original graphics

	*(vu16*)0x0400106C = masterBright;

	REG_DISPCNT_SUB = dispcnt;
	REG_BG0CNT_SUB = bg0cnt;
	REG_BG1CNT_SUB = bg1cnt;
	REG_BG2CNT_SUB = bg2cnt;
	REG_BG3CNT_SUB = bg3cnt;

	VRAM_C_CR = vramCCr;
	VRAM_H_CR = vramHCr;

	REG_POWERCNT = powercnt;

	if(*mainScreen == 1)
		REG_POWERCNT &= ~POWER_SWAP_LCDS;
	else if(*mainScreen == 2)
		REG_POWERCNT |= POWER_SWAP_LCDS;

	return res;
}