/*---------------------------------------------------------------------------------

  Copyright (C) 2005
  	Dave Murphy (WinterMute)

  This software is provided 'as-is', without any express or implied
  warranty.  In no event will the authors be held liable for any
  damages arising from the use of this software.

  Permission is granted to anyone to use this software for any
  purpose, including commercial applications, and to alter it and
  redistribute it freely, subject to the following restrictions:

  1. The origin of this software must not be misrepresented; you
     must not claim that you wrote the original software. If you use
     this software in a product, an acknowledgment in the product
     documentation would be appreciated but is not required.
  2. Altered source versions must be plainly marked as such, and
     must not be misrepresented as being the original software.
  3. This notice may not be removed or altered from any source
     distribution.

---------------------------------------------------------------------------------*/
#include <nds/asminc.h>

	.text

	.arm

@---------------------------------------------------------------------------------
BEGIN_ASM_FUNC getCPSR
@---------------------------------------------------------------------------------
	mrs	r0,cpsr
	bx	r14

@---------------------------------------------------------------------------------
BEGIN_ASM_FUNC enterException
@---------------------------------------------------------------------------------
	// BIOS runs us with the MPU off, and then the data cache is bypassed. Everything stored in that state is
	// invisible to C code that reads it back through the cache later, so switch the MPU on before anything
	// is stored (r12 is free, BIOS has it on its stack)
	mrc	p15,0,r12,c1,c0,0
	orr	r12,r12,#1
	mcr	p15,0,r12,c1,c0,0

	// store context
	adr	r12, exceptionRegisters
	stmia	r12,{r0-r11}
	str	r13,[r12,#oldStack - exceptionRegisters]
	str	lr,[r12,#biosLr - exceptionRegisters]
	// assign a stack
	ldr	r13, exceptionStack

	// bios exception stack
	ldr 	r0, exceptionAddr

	// grab r15 from bios exception stack
	ldr	r2,[r0,#8]
	str	r2,[r12,#reg15 - exceptionRegisters]

	// grab stored r12 and SPSR from bios exception stack
	ldmia	r0,{r2,r12}


	// grab banked registers from correct processor mode
	mrs	r3,cpsr
	bic	r4,r3,#0x1F
	and	r2,r2,#0x1F

	// Check for user mode & use system mode instead
	cmp	r2, #0x10
	moveq	r2, #0x1F

	orr	r4,r4,r2
	msr	cpsr,r4
	adr	r0, reg12
	stmia	r0,{r12-r14}
	msr	cpsr,r3

	// Shadow register trap (shadow.c, not in every build): non-zero if it dealt with the exception
	ldr	r12, shadowTrapC
	cmp	r12, #0
	beq	callUserException
	blx	r12
	cmp	r0, #0
	bne	exceptionExit

callUserException:
	// Get C function & call it
	ldr	r12, exceptionC
	blx	r12

exceptionExit:
	// restore registers
	adr	r12, exceptionRegisters
	ldmia	r12,{r0-r11}
	ldr	r13,[r12,#oldStack - exceptionRegisters]
	ldr	lr,[r12,#biosLr - exceptionRegisters]

	// return through bios
	mov	pc,lr

	.weak	shadowTrap
shadowTrapC:
	.word	shadowTrap

@---------------------------------------------------------------------------------
	.global exceptionAddr
@---------------------------------------------------------------------------------
exceptionAddr:
@---------------------------------------------------------------------------------
	.word	0x02FFFD90
@---------------------------------------------------------------------------------
	.global exceptionC
@---------------------------------------------------------------------------------
exceptionC:
@---------------------------------------------------------------------------------
	.word	0x00000000
@---------------------------------------------------------------------------------
	.global exceptionStack
@---------------------------------------------------------------------------------
exceptionStack:
@---------------------------------------------------------------------------------
	.word	0x00000000
@---------------------------------------------------------------------------------
	.global exceptionRegisters
@---------------------------------------------------------------------------------
exceptionRegisters:
@---------------------------------------------------------------------------------
	.space	12 * 4
reg12:		.word	0
reg13:		.word	0
reg14:		.word	0
reg15:		.word	0
oldStack:	.word	0
biosLr:		.word	0
