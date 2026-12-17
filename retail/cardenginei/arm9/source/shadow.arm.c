// CP15 and CPSR access for shadow.c, which is Thumb and can't do these
#if (!defined(DLDI) && !defined(GSDD) && !defined(B4DS))

#include <nds/ndstypes.h>

// Data access permissions of an MPU region (4 bits each in c5,c0,2). Gives the old ones, and sets
// the new ones if perm is below 16. The region itself stays as the menu left it
u32 shadowPerm(u32 region, u32 perm) {
	const u32 shift = region * 4;
	u32 v;
	asm volatile("mrc p15, 0, %0, c5, c0, 2" : "=r"(v));
	if (perm < 16) {
		const u32 n = (v & ~(0xFu << shift)) | (perm << shift);
		asm volatile("mcr p15, 0, %0, c5, c0, 2" :: "r"(n));
	}
	return (v >> shift) & 15;
}

// BIOS reads its exception stack with the MPU off, so what was changed in the cache has to get to memory
void shadowCleanDc(u32 addr) {
	asm volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(addr));
	asm volatile("mcr p15, 0, %0, c7, c10, 4" :: "r"(0));
}

u32 shadowGetCpsr(void) {
	u32 v;
	asm volatile("mrs %0, cpsr" : "=r"(v));
	return v;
}

#endif
