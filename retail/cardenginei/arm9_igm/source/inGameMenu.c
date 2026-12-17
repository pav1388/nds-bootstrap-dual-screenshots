#include "inGameMenu.h"

#include <nds/bios.h>
#include <nds/ndstypes.h>
#include <nds/input.h>
#include <nds/interrupts.h>
#include <nds/system.h>
#include <nds/arm9/background.h>
#include <nds/arm9/video.h>

#include "igm_text.h"
#include "locations.h"
#include "cardengine_header_arm9.h"
#include "nds_header.h"
#include "screenshot.h"
#include "shadow_regs.h"
#include "subscreen.h"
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

#ifndef B4DS
// For drawing the sub screen into screenshots
static struct SubScreen subScreen;
static u8 vramCBak, vramHBak;
static u16 powercntBak;
static s32 *mainScreenSetting;
static bool exceptionPalette;
static u32 subReasons; // SUBSCREEN_* flags of the last screenshot
#define SHOT_BOTH 0 // Screens that go into a screenshot
#define SHOT_MAIN 1
#define SHOT_SUB  2
static u8 screenshotMode; // SHOT_BOTH is 0, so it's the default
static shadowRegs *shadow; // Resident shadow of the sub engine registers, if this build has one
static u32 dumpRegion; // A free MPU region the dump could use, 0 if there isn't one
static u32 dumpStopped; // Why the dump had stopped when the menu opened (SHADOW_FAILED: bad store, SHADOW_LOST: the game took the region), else 0
#endif

// For RAM viewer, global so it's persistant
vu32 *address = (vu32*)0x02000000;
static bool arm7Ram = false;
static u8 arm7RamBak[0xC0];

#ifndef B4DS
// The tar header goes before the BMP
static u16* bmpBuffer = (u16*)(INGAME_MENU_EXT_LOCATION + SCREENSHOT_TAR_HEADER_SIZE);

#define refreshRateCount 5
static const char* refreshRateText[refreshRateCount] = {"29.9 Hz", "44.9 Hz", "50 Hz", "59.9 Hz", "74.9 Hz"};
static int refreshRates[refreshRateCount] = {30000, 45000, 50, 60000, 75000};
static int refreshRate = 3;
#else
cardengineArm9* volatile ce9 = NULL;

static u16* vramBak = (u16*)INGAME_MENU_EXT_LOCATION_B4DS+(0x18200/sizeof(u16));
static u16* bmpBuffer = (u16*)INGAME_MENU_EXT_LOCATION_B4DS;
#endif

// Header for a 16 bit (RGBA 565) BMP, 256x192, or 256x384 with both screens
#ifndef B4DS
#define BMP_BYTE1 0x00 // Image size is 0x30000
#define BMP_BYTE2 0x03
#define BMP_HEIGHT 0x80, 0x01
#else
#define BMP_BYTE1 0x80 // Image size is 0x18000
#define BMP_BYTE2 0x01
#define BMP_HEIGHT 0xC0, 0x00
#endif
const static u8 bmpHeader[] = {
	0x42, 0x4D, 0x46, BMP_BYTE1, BMP_BYTE2, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46, 0x00,
	0x00, 0x00, 0x38, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, BMP_HEIGHT,
	0x00, 0x00, 0x01, 0x00, 0x10, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, BMP_BYTE1,
	BMP_BYTE2, 0x00, 0x13, 0x0B, 0x00, 0x00, 0x13, 0x0B, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF8, 0x00, 0x00, 0xE0, 0x07,
	0x00, 0x00, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};
_Static_assert(sizeof(bmpHeader) == 0x46, "BMP header must be 70 bytes");

#ifndef B4DS
// The header above is for both screens, 256x384. One screen is 256x192
static void writeBmpHeader(bool both) {
	u8 *header = (u8*)bmpBuffer;
	tonccpy(header, bmpHeader, sizeof(bmpHeader));
	if (!both) {
		header[3] = 0x80; // File size is 0x18046
		header[4] = 0x01;
		header[22] = 0xC0; // Height
		header[23] = 0x00;
		header[35] = 0x80; // Image size is 0x18000
		header[36] = 0x01;
	}
}
#endif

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

static void loadMenuGraphics(bool exception) {
	toncset16(BG_PALETTE_SUB, igmPal[exception ? 7 : 6], 256);
	for(int i = 0; i < 6; i++) {
		BG_PALETTE_SUB[i * 0x10 + 1] = igmPal[i];
	}

	for(int i = 0; i < sizeof(igmText.font); i++) {	// Load font from 1bpp to 4bpp
		u8 val = igmText.font[i];
		BG_GFX_SUB[i * 2]     = (val & 1) | ((val & 2) << 3) | ((val & 4) << 6) | ((val & 8) << 9);
		val >>= 4;
		BG_GFX_SUB[i * 2 + 1] = (val & 1) | ((val & 2) << 3) | ((val & 4) << 6) | ((val & 8) << 9);
	}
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

#ifndef B4DS
// screenshots.tar is created empty, so each entry brings its own tar header
static void makeTarHeader(u8 *header, int number, u32 reasons, u32 bmpSize) {
	toncset(header, 0, SCREENSHOT_TAR_HEADER_SIZE);
	tonccpy(header, "screenshot", 10);
	header[10] = '0' + number / 100;
	header[11] = '0' + (number / 10) % 10;
	header[12] = '0' + number % 10;
	tonccpy(header + 13, ".bmp", 4);
	tonccpy(header + 100, "0000644", 7); // Mode
	tonccpy(header + 108, "0000000", 7); // Owner
	tonccpy(header + 116, "0000000", 7); // Group
	u32 size = bmpSize;
	for (int i = 10; i >= 0; i--) {
		header[124 + i] = '0' + (size & 7); // Octal
		size >>= 3;
	}
	tonccpy(header + 136, "00000000000", 11); // Time
	toncset(header + 148, ' ', 8); // Checksum is counted as spaces
	header[156] = '0'; // Regular file
	tonccpy(header + 257, "ustar", 5);
	tonccpy(header + 263, "00", 2);

	// The owner name tells which parts of the sub screen may be inexact
	if (reasons) {
		u8 *name = header + 265; // 32 bytes
		tonccpy(name, "approx-sub:", 11);
		name += 11;
		static const char *const words[] = {"aff", "win", "mos", "fx", "dma"};
		bool first = true;
		for (int i = 0; i < 5; i++) {
			if (!(reasons & BIT(i))) continue;
			if (!first) *name++ = ',';
			first = false;
			for (const char *c = words[i]; *c; c++) *name++ = *c;
		}
	}

	u32 sum = 0;
	for (int i = 0; i < SCREENSHOT_TAR_HEADER_SIZE; i++) {
		sum += header[i];
	}
	for (int i = 5; i >= 0; i--) {
		header[148 + i] = '0' + (sum & 7);
		sum >>= 3;
	}
	header[154] = 0; // Followed by a space
}

// Draw the sub screen as the game left it, which means temporarily removing the menu
static u32 drawSubScreen(u16 *dst) {
	SetBrightness(1, -31); // Hide the screen meanwhile

	// Give the game its graphics and VRAM mapping back
	tonccpy(BG_MAP_RAM_SUB(15), bgMapBak, sizeof(bgMapBak));
	tonccpy(BG_GFX_SUB, bgBak, sizeof(igmText.font) * 4);
	tonccpy(BG_PALETTE_SUB, palBak, sizeof(palBak));
	VRAM_C_CR = vramCBak;
	VRAM_H_CR = vramHBak;

	// Extended palettes can only be read while mapped to LCD
	const u8 vramICr = VRAM_I_CR;
	subScreen.bgExtPal = NULL;
	subScreen.objExtPal = NULL;
	if ((vramHBak & 0x83) == 0x82) {
		VRAM_H_CR = VRAM_ENABLE;
		subScreen.bgExtPal = (u16*)0x06898000;
	}
	if ((vramICr & 0x83) == 0x83) {
		VRAM_I_CR = VRAM_ENABLE;
		subScreen.objExtPal = (u16*)0x068A0000;
	}

	subScreen.bgVram = (u8*)0x06200000;
	subScreen.objVram = (u8*)0x06600000;
	subScreen.bgPal = BG_PALETTE_SUB;
	subScreen.objPal = BG_PALETTE_SUB + 0x100;
	subScreen.oam = (u16*)0x07000400;
	// Last bytes of the buffer, the VRAM backup is no longer needed
	subScreen.scratch = (u32*)(INGAME_MENU_EXT_LOCATION + 0x3E000);
	const u32 reasons = renderSubScreen(&subScreen, dst);

	// Bring the menu back
	VRAM_I_CR = vramICr;
	if (vramCBak & 4) VRAM_C_CR = VRAM_C_LCD;
	VRAM_H_CR = VRAM_ENABLE | VRAM_H_SUB_BG;
	clearScreen(false);
	loadMenuGraphics(exceptionPalette);
	SetBrightness(1, 0);
	return reasons;
}
#endif

static void screenshot(void) {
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

	// Select bank
	u8 cursorPosition = vramBank;
	while(1) {
		// Configure VRAM
		VRAM_x_CR(vramBank) = vramCr; // LCD
		vramCr = VRAM_x_CR(cursorPosition);
		VRAM_x_CR(cursorPosition) = VRAM_ENABLE; // LCD
		vramBank = cursorPosition;

		clearScreen(false);

		#ifndef B4DS
		// Slots of the archive that this screenshot takes, and what is left of them
		const int needed = screenshotMode == SHOT_BOTH ? 2 : 1;
		const int free = SCREENSHOT_SLOTS - igmText.currentScreenshot;
		// The bank is not used when only the sub screen is saved
		const FontPalette bankColor = screenshotMode == SHOT_SUB ? FONT_DARKER_GRAY : FONT_WHITE;
		static const unsigned char *const modeNames[] = {
			(const unsigned char *)"both screens",
			(const unsigned char *)"only main-screen",
			(const unsigned char *)"only sub-screen"
		};

		print(5, 2, (const unsigned char *)"Take a screenshot of:", FONT_LIGHT_GRAY, false);
		toncset16(BG_MAP_RAM_SUB(15) + 0x20 * 3 + 5, '-', 20);
		printCenter(15, 4, modeNames[screenshotMode], FONT_LIME, false);
		toncset16(BG_MAP_RAM_SUB(15) + 0x20 * 5 + 5, '-', 20);
		#else
		const int needed = 1;
		const int free = 50 - igmText.currentScreenshot;
		const FontPalette bankColor = FONT_WHITE;
		#endif

		toncset16(BG_MAP_RAM_SUB(15) + 0x20 * 9 + 5, '-' | (bankColor << 12), 20);
		printCenter(15, 10, igmText.selectBank, bankColor, false);
		printChar(15, 12, 'A' + vramBank, bankColor == FONT_WHITE ? FONT_LIGHT_BLUE : bankColor, false);
		toncset16(BG_MAP_RAM_SUB(15) + 0x20 * 13 + 5, '-' | (bankColor << 12), 20);

		FontPalette color = free < needed ? FONT_RED : FONT_LIME;
		#ifndef B4DS
		// Up to 100, so three digits
		if(igmText.rtl) {
			printDec(5, 14, igmText.currentScreenshot, 3, color, false);
			printChar(8, 14, '/', color, false);
			printDec(9, 14, SCREENSHOT_SLOTS, 3, color, false);
			printRight(24, 14, igmText.count, 0, false);
		} else {
			print(5, 14, igmText.count, 0, false);
			printDec(18, 14, igmText.currentScreenshot, 3, color, false);
			printChar(21, 14, '/', color, false);
			printDec(22, 14, SCREENSHOT_SLOTS, 3, color, false);
		}

		if(free < needed) {
			print(5, 16, (const unsigned char *)(free == 0 ? "Archive is full" : "Needs 2 free slots"), FONT_RED, false);
		}
		print(5, 20, (const unsigned char *)"Up/Down: screens", FONT_LIGHT_GRAY, false);
		print(5, 21, (const unsigned char *)"Left/Right: bank", FONT_LIGHT_GRAY, false);
		#else
		if(igmText.rtl) {
			printDec(6, 14, igmText.currentScreenshot, 2, color, false);
			printChar(8, 14, '/', color, false);
			printDec(9, 14, 50, 2, color, false);
			printRight(23, 14, igmText.count, 0, false);
		} else {
			print(6, 14, igmText.count, 0, false);
			printDec(19, 14, igmText.currentScreenshot, 2, color, false);
			printChar(21, 14, '/', color, false);
			printDec(22, 14, 50, 2, color, false);

		}
		#endif

		waitKeys(KEY_UP | KEY_DOWN | KEY_LEFT | KEY_RIGHT | KEY_A | KEY_B);

		#ifndef B4DS
		if (KEYS & KEY_UP) {
			screenshotMode = (screenshotMode + 2) % 3;
		} else if (KEYS & KEY_DOWN) {
			screenshotMode = (screenshotMode + 1) % 3;
		} else if (KEYS & KEY_LEFT) {
			if(vramBank > 0)
				cursorPosition--;
		} else if (KEYS & KEY_RIGHT) {
			if(vramBank < 3)
				cursorPosition++;
		}
		#else
		if (KEYS & (KEY_UP | KEY_LEFT)) {
			if(vramBank > 0)
				cursorPosition--;
		} else if (KEYS & (KEY_DOWN | KEY_RIGHT)) {
			if(vramBank < 3)
				cursorPosition++;
		}
		#endif
		else if(KEYS & KEY_A && free >= needed) {
			break;
		} else if(KEYS & KEY_B) {
			VRAM_x_CR(vramBank) = vramCr;
			return;
		}
	}

	#ifndef B4DS
	const bool useMain = screenshotMode != SHOT_SUB;
	const bool useSub = screenshotMode != SHOT_MAIN;
	const bool both = useMain && useSub;
	const u32 slots = both ? 2 : 1; // Of screenshots.tar
	#endif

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

	#ifndef B4DS
	// The BMP is stored bottom line first, so the top screen is its second half.
	// With only one screen, it's the only half
	const bool mainOnTop = *mainScreenSetting == 2 || (*mainScreenSetting != 1 && (powercntBak & POWER_SWAP_LCDS));
	u16 *pixels = bmpBuffer + sizeof(bmpHeader) / sizeof(u16);
	u16 *mainPixels = pixels + (both && mainOnTop ? 256 * 192 : 0);
	u16 *subPixels = pixels + (both && !mainOnTop ? 256 * 192 : 0);
	// Keep the VRAM backup clear of the main screen's half of the buffer
	u16 *vramBak = (u16*)(INGAME_MENU_EXT_LOCATION + (both && mainOnTop ? 0 : 0x28000));
	#else
	u16 *mainPixels = bmpBuffer + sizeof(bmpHeader) / sizeof(u16);
	#endif

	#ifndef B4DS
	if (useMain) {
	#endif
		// Backup VRAM bank
		tonccpy(vramBak, VRAM_x(vramBank), 0x18000);

		REG_DISPCAPCNT = DCAP_BANK(vramBank) | DCAP_SIZE(DCAP_SIZE_256x192) | DCAP_MODE(captureMode) | DCAP_ENABLE;
		while(REG_DISPCAPCNT & DCAP_ENABLE);

		// ABGR 1555 -> RGB 565
		for (int i = 0; i < 256 * 192; i++) {
			u16 val = VRAM_x(vramBank)[i];
			VRAM_x(vramBank)[i] = ((val >> 10) & 31) | ((val & (31 << 5)) << 1) | ((val & 31) << 11);
		}

		// Write image data, upside down as that's how BMPs want it
		u16 *bmp = mainPixels;
		for(int i = 191; i >= 0; i--) {
			tonccpy(bmp, VRAM_x(vramBank) + (i * 256), 256 * sizeof(u16));
			bmp += 256;
		}

		// Restore VRAM bank
		tonccpy(VRAM_x(vramBank), vramBak, 0x18000);
	#ifndef B4DS
	}
	#endif
	VRAM_x_CR(vramBank) = vramCr;

	#ifndef B4DS
	subReasons = useSub ? drawSubScreen(subPixels) : 0; // After this the VRAM backup may be overwritten
	#endif

	#ifndef B4DS
	writeBmpHeader(both);
	// The number in the name counts the screenshots, not the slots
	makeTarHeader((u8*)INGAME_MENU_EXT_LOCATION, igmText.currentScreenshot - igmText.screenshotBoth + 1, subReasons, SCREENSHOT_BMP_SIZE(slots));
	DC_FlushRange((char*)INGAME_MENU_EXT_LOCATION, SCREENSHOT_WRITE_SIZE(slots));
	sharedAddr[0] = slots; // For ARM7
	#else
	tonccpy(bmpBuffer, bmpHeader, sizeof(bmpHeader));
	#endif

	#ifdef B4DS
	codeJumpWord = ce9->saveScreenshot;
	(*codeJump)();
	#else
	sharedAddr[4] = 0x544F4853;
	while (sharedAddr[4] == 0x544F4853) {
		while (REG_VCOUNT != 191) mySwiDelay(100);
		while (REG_VCOUNT == 191) mySwiDelay(100);
	}
	DC_InvalidateRange(&igmText.currentScreenshot, 2); // And screenshotBoth, next to it
	DC_InvalidateRange((char*)INGAME_MENU_EXT_LOCATION, 0x40000);
	#endif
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

#ifndef B4DS
// The dump of the sub engine registers, see shadow_regs.h. The menu owns the MPU region: it finds a free one,
// sets it up and gives it back. The ARM9 cardengine only switches it between read-only and read/write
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

// Looks at the MPU as the menu opens: gives back the region of a dump that has stopped, notes one the game
// took away (permissions the game rewrote are put back by the cardengine, not here), and finds the free region that goes over the I/O one (higher numbers win)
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
	dumpRegion = 0;
	for (u32 i = io + 1; i < 8; i++) {
		if (!(r[i] & 1)) {
			dumpRegion = i;
			break;
		}
	}
}

static void startDump(void) {
	const u32 k = dumpRegion;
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

static void toggleDump(void) {
	dumpStopped = 0;
	if (shadow->state == SHADOW_ON) {
		shadow->state = SHADOW_OFF;
		checkRegions(); // Gives the region back
	} else {
		startDump();
	}
}

static const unsigned char *dumpLabel(void) {
	return (const unsigned char *)(shadow->state == SHADOW_OFF ? "dual-shots v0.5 - dump OFF" :
		shadow->state == SHADOW_ON ? "dual-shots v0.5 - dump ON" : "dual-shots v0.5 - dump STOPPED");
}
#endif

static void drawMainMenu(MenuItem *menuItems, int menuItemCount) {
	clearScreen(false);

	// Print labels
	for(int i = 0; i < menuItemCount; i++) {
		#ifndef B4DS
		// Not translated, it's not part of the text file
		const unsigned char *label = menuItems[i] == MENU_DUMP ? dumpLabel() : igmText.menu[menuItems[i]];
		#else
		const unsigned char *label = igmText.menu[menuItems[i]];
		#endif
		if(igmText.rtl)
			printRight(0x1D, i, label, FONT_WHITE, false);
		else
			print(2, i, label, FONT_WHITE, false);
	}

	// Print info
	print(1, 0x18 - 3, igmText.ndsBootstrap, FONT_LIGHT_GRAY, false);
	print(1, 0x18 - 2, igmText.version, FONT_LIGHT_GRAY, false);

	#ifndef B4DS
	// Print battery
	printChar(0x20 - 5, 0x18 - 2, '\2', FONT_LIGHT_BLUE, false);
	printChar(0x20 - 2, 0x18 - 2, '\7', FONT_LIGHT_BLUE, false);

	// Say what may be missing from the sub screen of the last screenshot, with the first letter of each
	// reason: Rotation, Windows, Mosaic, Effects, Hblank DMA (English only). And where to look for more
	static const char line1[] = "Sub-screen may differ: ";
	unsigned char note[sizeof(line1) + 10];
	unsigned char *dst = note;
	const char *hint = NULL;
	if (subReasons) {
		for (const char *c = line1; *c; c++) *dst++ = *c;
		const unsigned char *list = dst;
		for (int i = 0; i < 5; i++) {
			if (!(subReasons & BIT(i))) continue;
			if (dst != list) *dst++ = ',';
			*dst++ = "RWMEH"[i];
		}
		// Only the dump can tell about the rest, DMA writes don't go through it
		if (shadow && !exceptionPalette && shadow->state != SHADOW_ON && (subReasons & ~SUBSCREEN_HBLANK)) {
			hint = "Turn dump ON, then retake shot";
		}
	}
	*dst = 0;
	if (shadow && !exceptionPalette && shadow->state == SHADOW_OFF && !dumpRegion) {
		hint = "No free MPU region for dump";
	}

	// A dump the game stopped (it's started again when the menu opens, if there is a region), and what stopped it
	if (dumpStopped && shadow) {
		const char *what = shadow->state == SHADOW_ON ? "Dump restarted: " : "Dump stopped: ";
		print(1, 0x14, (const unsigned char*)what, FONT_LIGHT_GRAY, false);
		if (dumpStopped == SHADOW_LOST) {
			print(1 + (shadow->state == SHADOW_ON ? 16 : 14), 0x14, (const unsigned char*)"region gone", FONT_LIGHT_GRAY, false);
		} else {
			print(1 + (shadow->state == SHADOW_ON ? 16 : 14), 0x14, (const unsigned char*)"bad store", FONT_LIGHT_GRAY, false);
			print(1, 0x15, (const unsigned char*)"pc", FONT_LIGHT_BLUE, false);
			printHex(4, 0x15, shadow->failPc, 4, FONT_WHITE, false);
			print(14, 0x15, (const unsigned char*)"ins", FONT_LIGHT_BLUE, false);
			printHex(18, 0x15, shadow->failIns, 4, FONT_WHITE, false);
		}
	} else if (shadow && shadow->state == SHADOW_ON) {
		// Shows that the dump is alive: how many registers it has caught since it was (re)armed, and how
		// many times the cardengine had to arm it again because the game had undone it
		u32 seen = 0;
		for (u32 i = 0; i < 2; i++) {
			for (u32 v = shadow->seen[i]; v; v &= v - 1) seen++;
		}
		print(1, 0x14, (const unsigned char*)"Regs seen", FONT_LIGHT_BLUE, false);
		printDec(11, 0x14, seen, 2, FONT_WHITE, false);
		print(15, 0x14, (const unsigned char*)"Re-armed", FONT_LIGHT_BLUE, false);
		printDec(24, 0x14, shadow->rearms > 999 ? 999 : shadow->rearms, 3, FONT_WHITE, false);
	}

	const int x = dst - note > 31 ? 0 : 1; // Fits the screen even with all five
	if (igmText.rtl) {
		if (subReasons) printRight(0x1F - x, 0x12, note, FONT_LIGHT_GRAY, false);
		if (hint) printRight(0x1E, 0x13, (const unsigned char*)hint, FONT_LIGHT_GRAY, false);
	} else {
		if (subReasons) print(x, 0x12, note, FONT_LIGHT_GRAY, false);
		if (hint) print(1, 0x13, (const unsigned char*)hint, FONT_LIGHT_GRAY, false);
	}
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

u32 inGameMenu(s32 *mainScreen, u32 consoleModel, s32 *exceptionRegisters, shadowRegs *shadowPtr) {
	// If we were given exception registers, then we're handling an exception
	bool exception = (exceptionRegisters != 0);

	#ifdef B4DS
	static bool ce9Set = false;
	if (!ce9Set) {
		ce9 = (cardengineArm9*)consoleModel;
		ce9Set = true;
	}
	#endif

	#ifndef B4DS
	// Builds that can't pass the shadow leave r3 as it was, so make sure it's really it before reading
	shadow = NULL;
	dumpStopped = 0;
	if (((u32)shadowPtr >> 24) == 0x02 && !((u32)shadowPtr & 3) && shadowPtr->magic == SHADOW_MAGIC) {
		shadow = shadowPtr;
		checkRegions();
		// The user asked for the dump and it stopped, so start it again. The values it had are from before
		// the game changed something and aren't to be trusted, so it begins empty
		dumpStopped = (!exception && (shadow->state == SHADOW_FAILED || shadow->state == SHADOW_LOST)) ? shadow->state : 0;
		if (dumpStopped) startDump();
	}
	#endif

	u32 res = 0;

	u32 dispcnt = REG_DISPCNT_SUB;
	u16 bg0cnt = REG_BG0CNT_SUB;
	u16 bg1cnt = REG_BG1CNT_SUB;
	u16 bg2cnt = REG_BG2CNT_SUB;
	u16 bg3cnt = REG_BG3CNT_SUB;

	u8 vramCCr = VRAM_C_CR;
	u8 vramHCr = VRAM_H_CR;

	u16 powercnt = REG_POWERCNT;

	u16 masterBright = *(vu16*)0x0400106C;

	#ifndef B4DS
	// Read before the menu changes them
	subScreen.dispcnt = dispcnt;
	subScreen.bgcnt[0] = bg0cnt;
	subScreen.bgcnt[1] = bg1cnt;
	subScreen.bgcnt[2] = bg2cnt;
	subScreen.bgcnt[3] = bg3cnt;
	subScreen.bldcnt = REG_BLDCNT_SUB;
	subScreen.bldalpha = REG_BLDALPHA_SUB;
	subScreen.masterBright = masterBright;
	// What the game was seen writing to the registers that can't be read, if the trap has been on since
	subScreen.written = NULL;
	subScreen.writtenSeen[0] = subScreen.writtenSeen[1] = 0;
	if (shadow && shadow->state == SHADOW_ON) {
		subScreen.written = shadow->reg;
		subScreen.writtenSeen[0] = shadow->seen[0];
		subScreen.writtenSeen[1] = shadow->seen[1];
	}
	subScreen.winin = *(vu16*)0x04001048;
	subScreen.winout = *(vu16*)0x0400104A;
	for (int i = 0; i < 4; i++) {
		subScreen.dmaCnt[i] = *(vu16*)(0x040000BA + i * 12);
	}
	subReasons = 0;
	vramCBak = vramCCr;
	vramHBak = vramHCr;
	powercntBak = powercnt;
	mainScreenSetting = mainScreen;
	exceptionPalette = exception;
	#endif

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
	REG_MOSAIC_SUB = 0; // Register is write only, can't back up
	REG_BLDCNT_SUB = 0; // Register is write only, can't back up
	REG_BLDALPHA_SUB = 0; // Register is write only, can't back up
	REG_BLDY_SUB = 0; // Register is write only, can't back up

	tonccpy(bgMapBak, BG_MAP_RAM_SUB(15), sizeof(bgMapBak));	// Backup BG_MAP_RAM
	clearScreen(false);

	tonccpy(palBak, BG_PALETTE_SUB, sizeof(palBak));	// Backup the palette
	tonccpy(bgBak, BG_GFX_SUB, sizeof(igmText.font) * 4);	// Backup the original graphics
	loadMenuGraphics(exception);

	// Let ARM7 know the menu loaded
	sharedAddr[5] = 0x59444552; // 'REDY'

	MenuItem menuItems[9];
	int menuItemCount = 0;
	if(!exception)
		menuItems[menuItemCount++] = MENU_EXIT;
	menuItems[menuItemCount++] = MENU_RESET;
	menuItems[menuItemCount++] = MENU_SCREENSHOT;
	#ifndef B4DS
	if(!exception && shadow && (shadow->state != SHADOW_OFF || dumpRegion))
		menuItems[menuItemCount++] = MENU_DUMP;
	#endif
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
				#ifndef B4DS
				case MENU_DUMP:
					toggleDump();
					break;
				#endif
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
		}
		/* else if (KEYS & KEY_R && !exception) {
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