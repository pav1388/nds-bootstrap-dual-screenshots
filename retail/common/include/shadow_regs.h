#ifndef SHADOW_REGS_H
#define SHADOW_REGS_H

#include <nds/ndstypes.h>

// Builds that have the shadow copy. The DLDI, GSDD and B4DS ones have no room, but the TWLSDK DLDI ones do.
#if !defined(GSDD) && !defined(B4DS) && (!defined(DLDI) || defined(TWLSDK))
#define SHADOW_TRACK
#endif

// Shadow copy of the write-only registers of the sub 2D engine (0x04001000-0x0400106F).
//
// A free MPU region is mapped over the page 0x04001000 and made read-only while the game runs. Every
// write the game does to the sub engine faults, the exception handler does the store for the game and
// keeps the value here. Writes by DMA don't go through the MPU, so those are never seen.
// The in-game menu reads this to draw the sub screen of screenshots.

#define SHADOW_MAGIC       0x57444853 // 'SHDW'
#define SHADOW_PAGE        0x04001000
#define SHADOW_REG_COUNT   0x38       // Halfwords, up to 0x0400106F
#define SHADOW_REGION      (SHADOW_PAGE | 0x17) // 4 KB, enabled

#define SHADOW_OFF    0
#define SHADOW_ON     1 // Trapping while the game runs
#define SHADOW_FAILED 2 // The trap met a store it can't do and switched itself off (failPc, failIns)
#define SHADOW_LOST   3 // The game took the region for itself

typedef struct shadowRegs {
	u32 magic;
	u32 state;
	u32 region;    // MPU region in use, 1-7
	u32 failPc;    // The last store that could not be done, and what it was
	u32 failIns;
	u32 rearms;    // Times the game had switched the trap off by writing the permissions, and it was switched on again
	u32 seen[2];   // Bit n: reg[n] was written while trapping
	u16 reg[SHADOW_REG_COUNT];
} shadowRegs;

#endif // SHADOW_REGS_H
