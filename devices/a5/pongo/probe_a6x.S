/*
 * A6X (p102ap) boot probe: replaces linux_boot_start for one diagnostic run.
 *   RED   band (rows    0..679)  = loader got control, MMU still on
 *   GREEN band (rows  680..1359) = survived MMU/cache teardown + WDT clear
 * Then spins forever (no kernel jump).  If the iPad stays on, the watchdog
 * clear works and the earlier reset happened later, in the kernel.
 */
	.arch	armv7-a
	.syntax	unified
	.arm
	.equ	FB,	0xBDB00000
	.equ	STRIDE,	8192
	.equ	BAND,	680

	.macro	PAINT row, color
	ldr	r0, =FB + (\row * STRIDE)
	ldr	r1, =(BAND * STRIDE / 4)
	ldr	r2, =\color
1:	str	r2, [r0], #4
	subs	r1, r1, #1
	bne	1b
	.endm

	.section .text.start, "ax"
	.global	_start
_start:
	cpsid	if
	msr	cpsr_c, #0xd3
	ldr	sp, =0x80007F00		/* inside the loader pad, below zImage */

	PAINT	0, 0xFFFF0000

	ldr	r3, =0xBFF231CC		/* iBEC arm_clean_invalidate_dcache */
	blx	r3
	dsb

	mrc	p15, 0, r0, c1, c0, 0
	bic	r0, r0, #(1 << 0)
	bic	r0, r0, #(1 << 2)
	bic	r0, r0, #(1 << 12)
	bic	r0, r0, #(1 << 11)
	mcr	p15, 0, r0, c1, c0, 0
	isb
	mov	r0, #0
	mcr	p15, 0, r0, c7, c5, 0
	mcr	p15, 0, r0, c8, c7, 0
	dsb
	isb

	ldr	r0, =0x3F103020
	mov	r1, #0
	str	r1, [r0, #0x00]
	str	r1, [r0, #0x04]
	str	r1, [r0, #0x08]
	str	r1, [r0, #0x0C]

	PAINT	BAND, 0xFF00FF00

2:	b	2b
	.ltorg
