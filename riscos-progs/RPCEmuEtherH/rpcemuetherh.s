@ RPCEmuEtherH - start the emulated EtherH 600 with its chip stopped
@
@ Copyright (C) 2026 David Ramsden
@
@ This program is free software; you can redistribute it and/or modify it under
@ the terms of the GNU General Public License as published by the Free Software
@ Foundation; either version 2 of the License, or (at your option) any later
@ version. It is distributed in the hope that it will be useful, but WITHOUT ANY
@ WARRANTY; see the GNU General Public License (COPYING) for more details.
@
@ A real EtherH carries its RISC OS driver in the card's ROM, and the driver
@ puts the DP8390 into a known state when RISC OS starts. Only the hardware
@ reset line does that otherwise, and a restart that jumps back into the RISC OS
@ ROM does not assert it, so without a driver the chip is left as the previous
@ system left it: running, with its interrupts enabled, and interrupting as soon
@ as a frame arrives.
@
@ The emulated card has no driver to carry, so this is the part of one that
@ matters at start-up. Its initialisation stops the chip, masks and clears its
@ interrupts, and turns off the card's interrupt enable, and that is all it
@ does. It stays resident only so that *Modules shows where the card came from.
@
@ 32-bit compatible, and assembled to the ARMv3 floor like the other modules so
@ nothing appears that an ARM610/710 cannot run.

	.arch	armv3

	@ RISC OS SWIs (X-form: bit 17 set, so errors return via V and R0)
	XPodule_ReadInfo	= 0x6028d

	@ Podule_ReadInfo: the address of the card's MEMC space
	ReadInfo_MEMC		= 1 << 29

	@ The card's MEMC space: DP8390 registers one per word, and the control
	@ register, whose bit 0 is the card's interrupt enable
	MEMC_REGS		= 0x0800
	MEMC_CTRL		= 0x0a00

	@ DP8390 page 0 registers, as offsets in MEMC space
	REG_CR			= MEMC_REGS + (0x00 * 4)
	REG_ISR			= MEMC_REGS + (0x07 * 4)
	REG_IMR			= MEMC_REGS + (0x0f * 4)

	@ Command: page 0, abort remote DMA, stop
	CR_STOP			= 0x21


	.global	_start
_start:

module_start:
	.int	0		@ Start (not runnable)
	.int	init		@ Initialisation
	.int	0		@ Finalisation
	.int	0		@ Service Call
	.int	title		@ Title String
	.int	help		@ Help String
	.int	0		@ Help and Command keyword table
	.int	0		@ SWI Chunk base
	.int	0		@ SWI handler code
	.int	0		@ SWI decoding table
	.int	0		@ SWI decoding code
	.int	0		@ Message File
	.int	modflags	@ Module Flags

modflags:
	.int	1		@ 32-bit compatible

title:
	.string	"RPCEmuEtherH"
	.align

	@ Defines "help", the *Help and *Modules string, generated from VersionNum
	@ by the Makefile so the version and date live in one place.
	.include "version.inc"

@ Initialisation. R11 is the card's hardware address, which Podule_ReadInfo
@ accepts as a way of naming the card. Loaded any other way there is no card
@ to name, the SWI fails, and there is nothing to do.
init:
	stmfd	sp!, {r0-r3, lr}
	sub	sp, sp, #4

	mov	r0, #ReadInfo_MEMC
	mov	r1, sp
	mov	r2, #4
	mov	r3, r11
	swi	XPodule_ReadInfo
	bvs	init_done
	ldr	r1, [sp]
	teq	r1, #0
	beq	init_done

	@ The card's interrupt off first, so nothing below can raise one
	mov	r0, #0
	strb	r0, [r1, #MEMC_CTRL]

	@ Then the chip: stopped, every interrupt masked, every status bit cleared
	mov	r0, #CR_STOP
	strb	r0, [r1, #REG_CR]
	mov	r0, #0
	strb	r0, [r1, #REG_IMR]
	mov	r0, #0xff
	strb	r0, [r1, #REG_ISR]

init_done:
	add	sp, sp, #4
	cmp	r0, r0		@ clear V: a card that is not there is not an error
	ldmfd	sp!, {r0-r3, pc}
