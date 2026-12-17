#ifndef SHADOW_REGS_H
#define SHADOW_REGS_H

#include <nds/ndstypes.h>

// Shadow copy of the write-only registers of the sub 2D engine (0x04001000-0x0400106F).
//
// The in-game menu picks a free MPU region (shadow.region) and maps the page 0x04001000 with it, then
// the ARM9 cardengine makes that region read-only while the game runs. Every write the game does to
// the sub engine faults, the exception handler decodes the store, does it for the game and keeps the
// value here. Writes by DMA don't go through the MPU, so those are never seen.
//
// Games write the permission register of the MPU as a whole now and then, which makes the region read/write
// again and nothing faults. The cardengine looks for that whenever the game calls into it (shadowRearm).
// What was written in between is unknown, so what was seen until then is forgotten.

#define SHADOW_MAGIC       0x57444853 // 'SHDW'
#define SHADOW_PAGE        0x04001000
#define SHADOW_REG_COUNT   0x38       // Halfwords, up to 0x0400106F
#define SHADOW_REGION      (SHADOW_PAGE | 0x17) // 4 KB, enabled

#define SHADOW_OFF    0
#define SHADOW_ON     1 // Asked for in the menu, trapping while the game runs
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

#endif
