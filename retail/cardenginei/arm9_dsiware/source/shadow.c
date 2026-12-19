// Shadow copy of the write-only sub engine registers, see shadow_regs.h
//
// How it works: BIOS calls enterException (exceptionHandler.s) on a data abort with the MPU switched
// off, and when that returns BIOS goes back to "lr - 4", with lr being the aborted instruction + 8.
// That is the instruction after the aborted one for ARM code. So the trap only has to do the store
// itself and give the game's registers back; for Thumb code the saved lr is moved back by 2.
//
// The in-game menu maps the page with a free MPU region and leaves it enabled, with read and write access.
// All that's done here is switching its permissions between read-only (trapping) and read/write (menu open,
// or the trap doing the store), so no CP15 region register is needed here.
//
// Not compiled in the DLDI and GSDD builds (no room); there exceptionHandler.s finds no shadowTrap.

#if (!defined(DLDI) && !defined(GSDD) && !defined(B4DS)) || defined(SHADOW_HOST_TEST)

#pragma GCC optimize ("Os") // Space is tight in the main build

#include <nds/ndstypes.h>
#include "shadow_regs.h"

#ifndef SHADOW_HOST_TEST
shadowRegs shadowData = { SHADOW_MAGIC }; // Initialised, so it's in the binary and not in the bss

extern u32 exceptionRegisters[16]; // r0-r14 of the game, then the aborted instruction + 8
extern u32 exceptionAddr;          // BIOS exception stack: SPSR, r12, lr

extern u32 shadowPerm(u32 region, u32 perm);
extern u32 shadowGetRegion(u32 n);
extern u32 shadowGetCpsr(void);
extern void shadowCleanDc(u32 addr);

#define PERM_RW 1 // Privileged read/write
#define PERM_RO 5 // Privileged read-only: the trap
#endif

typedef struct {
	u32 addr;   // Of the first item, aligned
	u32 val[16];
	u8 n, size; // Items and bytes per item
	s8 wbReg;   // Register that gets wbVal, or -1
	u32 wbVal;
} StoreOp;

// Works out what a store instruction does without doing it. 0 if it's one we know how to do
static int decode(u32 ins, bool thumb, const u32 *r, StoreOp *op) {
	u32 base, off, rn = 0, rd = 0, list = 0, p = 0, u = 0, w = 0;
	op->n = 1;
	op->size = 4;
	op->wbReg = -1;
	op->wbVal = 0;

	if (thumb) {
		const u32 t5 = ins >> 11;
		if (t5 == 0x0C || t5 == 0x0E || t5 == 0x10) { // STR, STRB, STRH with an immediate
			op->size = t5 == 0x0C ? 4 : t5 == 0x0E ? 1 : 2;
			base = r[(ins >> 3) & 7];
			off = ((ins >> 6) & 31) * op->size;
			rd = ins & 7;
		} else if (t5 == 0x12) { // STR rd, [sp, #imm]
			base = r[13];
			off = (ins & 0xFF) * 4;
			rd = (ins >> 8) & 7;
		} else if ((ins >> 9) == 0x28 || (ins >> 9) == 0x29 || (ins >> 9) == 0x2A) { // STR, STRH, STRB with a register
			op->size = (ins >> 9) == 0x28 ? 4 : (ins >> 9) == 0x29 ? 2 : 1;
			base = r[(ins >> 3) & 7];
			off = r[(ins >> 6) & 7];
			rd = ins & 7;
		} else if (t5 == 0x18) { // STMIA
			rn = (ins >> 8) & 7;
			list = ins & 0xFF;
			base = r[rn];
			off = 0;
		} else {
			return -1;
		}
		if (t5 == 0x18) {
			op->wbReg = rn;
		} else {
			op->val[0] = r[rd];
		}
		op->addr = base + off;
	} else {
		if ((ins >> 28) == 0xF) return -1;
		p = ins & 0x01000000;
		u = ins & 0x00800000;
		w = ins & 0x00200000;
		rn = (ins >> 16) & 15;
		rd = (ins >> 12) & 15;
		if (rn == 15) return -1;
		base = r[rn];
		if ((ins & 0x0E100000) == 0x08000000) { // STM
			if ((ins & 0x00408000) || (ins & 0xFFFF) == 0) return -1; // User registers, pc in the list
			list = ins & 0xFFFF;
			op->wbReg = w ? rn : -1;
			off = 0;
		} else {
			if ((ins & 0x0C100000) == 0x04000000) { // STR, STRB
				if (!p && w) return -1; // STRT
				op->size = (ins & 0x00400000) ? 1 : 4;
				if (!(ins & 0x02000000)) {
					off = ins & 0xFFF;
				} else {
					const u32 m = r[ins & 15], amt = (ins >> 7) & 31;
					if (ins & 0x10) return -1;
					switch ((ins >> 5) & 3) {
						case 0: off = m << amt; break;
						case 1: off = amt ? m >> amt : 0; break;
						case 2: off = amt ? (u32)((s32)m >> amt) : (u32)((s32)m >> 31); break;
						default: if (!amt) return -1; off = (m >> amt) | (m << (32 - amt)); break;
					}
				}
			} else if ((ins & 0x0E1000F0) == 0x000000B0 || (ins & 0x0E1000F0) == 0x000000F0) { // STRH, STRD
				if (!p && w) return -1;
				if (ins & 0x00400000) {
					off = ((ins >> 4) & 0xF0) | (ins & 0xF);
				} else {
					if (ins & 0xF00) return -1;
					off = r[ins & 15];
				}
				if (ins & 0x40) { // STRD
					if ((rd & 1) || rd > 12) return -1;
					op->n = 2;
					op->val[1] = r[rd + 1];
				} else {
					op->size = 2;
				}
			} else {
				return -1;
			}
			op->val[0] = r[rd];
			const u32 nb = u ? base + off : base - off;
			if (p) {
				op->wbReg = w ? rn : -1;
				op->wbVal = nb;
				base = nb;
			} else {
				op->wbReg = rn;
				op->wbVal = nb;
			}
			off = 0;
		}
	}

	if (list) { // STM and STMIA
		u32 n = 0;
		for (u32 i = 0; i < 16; i++) {
			if (list & (1u << i)) op->val[n++] = r[i];
		}
		op->n = n;
		if (thumb) {
			op->wbVal = base + n * 4;
		} else {
			op->wbVal = u ? base + n * 4 : base - n * 4;
			base = u ? (p ? base + 4 : base) : (p ? base - n * 4 : base - n * 4 + 4);
		}
		off = 0;
	}

	op->addr = (base + off) & ~(u32)(op->size - 1);
	return op->wbReg > 12 ? -1 : 0;
}

#ifndef SHADOW_HOST_TEST
// Does one store of the instruction for the game, and keeps the value if it's one we track
static void doStore(u32 a, u32 v, u32 size) {
	if (size == 4) *(vu32*)a = v; else if (size == 2) *(vu16*)a = v; else *(vu8*)a = v;

	if (a - SHADOW_PAGE >= SHADOW_REG_COUNT * 2) return;
	u32 i = (a - SHADOW_PAGE) >> 1;
	if (size == 1) {
		const u32 s = (a & 1) * 8;
		shadowData.reg[i] = (shadowData.reg[i] & ~(0xFF << s)) | ((v & 0xFF) << s);
	} else {
		shadowData.reg[i] = v;
		shadowData.seen[i >> 5] |= 1u << (i & 31);
		if (size == 4 && ++i < SHADOW_REG_COUNT) {
			shadowData.reg[i] = v >> 16;
		} else {
			return;
		}
	}
	shadowData.seen[i >> 5] |= 1u << (i & 31);
}

// Called by enterException for every exception (only from assembly, so LTO must keep it). Non-zero if it was ours and is dealt with
__attribute__((used, externally_visible)) u32 shadowTrap(void) {
	if (shadowData.state != SHADOW_ON) return 0;
	const u32 region = shadowData.region;
	if (shadowPerm(region, 16) != PERM_RO || (shadowGetCpsr() & 0x1F) != 0x17) return 0; // Not trapping, or not an abort

	u32 *bios = (u32*)exceptionAddr;
	const bool thumb = bios[0] & 0x20;
	const u32 lr = bios[2];
	const u32 pc = lr - 8;
	const u32 ins = thumb ? *(u16*)pc : *(u32*)pc;

	StoreOp op;
	if (decode(ins, thumb, exceptionRegisters, &op) < 0) {
		// Don't know this one. Stop and let the game do it itself, this time without a fault.
		// If it was a real crash it'll come back here and then go to the crash screen
		shadowData.state = SHADOW_FAILED;
		shadowData.failPc = pc;
		shadowData.failIns = ins;
		shadowPerm(region, PERM_RW);
		bios[2] = pc + 4;
		shadowCleanDc((u32)bios);
		return 1;
	}

	const u32 bytes = op.n * op.size;
	if (op.addr + bytes <= SHADOW_PAGE || op.addr >= SHADOW_PAGE + 0x1000) return 0; // A real fault

	shadowPerm(region, PERM_RW); // Or the stores below fault too
	for (u32 i = 0; i < op.n; i++) {
		const u32 a = op.addr + i * op.size;
		if (a - SHADOW_PAGE < 0x1000) doStore(a, op.val[i], op.size);
	}
	shadowPerm(region, PERM_RO);

	if (op.wbReg >= 0) {
		exceptionRegisters[op.wbReg] = op.wbVal;
		if (op.wbReg == 12) bios[1] = op.wbVal; // BIOS gives r12 back from here
	}
	if (thumb) bios[2] = lr - 2; // BIOS goes to lr - 4
	shadowCleanDc((u32)bios);
	return 1;
}

// The game may have written the permissions of the MPU as a whole, which switches the trap off. If the region is
// still ours, switch it on again. What the game wrote while it wasn't trapping is lost, so forget what was seen
// (they would be the values of an earlier scene). If the region is gone, the game uses it for something else
static bool menuOpen; // The trap is off on purpose
void shadowRearm(void) {
	if (menuOpen || shadowData.state != SHADOW_ON) return;
	const u32 region = shadowData.region;
	if (shadowPerm(region, 16) == PERM_RO) return;
	if (shadowGetRegion(region) != SHADOW_REGION) {
		shadowData.state = SHADOW_LOST;
		return;
	}
	shadowData.seen[0] = shadowData.seen[1] = 0;
	shadowData.rearms++;
	shadowPerm(region, PERM_RO);
}

// A permission register value that someone is about to write for the whole MPU, with the trap's region as it is now
u32 shadowDperm(u32 perms) {
	if (shadowData.state != SHADOW_ON) return perms;
	const u32 shift = shadowData.region * 4;
	return (perms & ~(0xFu << shift)) | ((menuOpen ? PERM_RW : PERM_RO) << shift);
}

// The menu is going to open (or the game crashed): the trap must be off, the menu writes to the sub engine too
void shadowEnter(void) {
	shadowRearm(); // So that what the game did is noted, the menu may start from it
	menuOpen = true;
	if (shadowData.state == SHADOW_ON) shadowPerm(shadowData.region, PERM_RW);
}

// The menu closed: trap again if it was asked for
void shadowLeave(void) {
	menuOpen = false;
	if (shadowData.state == SHADOW_ON) shadowPerm(shadowData.region, PERM_RO);
}
#endif

#endif
