	.arch	armv7-a
	.syntax	unified
	.arm

	.equ	KERNEL_ENTRY,	0x80008000
#ifndef BOOT_WDT_BASE
/* 0x3F103020 physical; the ADT's 0x0F103020 is relative to arm-io (0x30000000) */
#define BOOT_WDT_BASE 0x3F103020
#endif
#ifndef BOOT_STACK_TOP
#define BOOT_STACK_TOP 0x8000F000
#endif
	.equ	WDT_BASE,	BOOT_WDT_BASE
	.equ	PL310_BASE,	0x3e000000


#ifdef CASCADIA_MARK
/* Debug: paint rows [row, row+340) of the A6X scanout (0xBDB00000, stride 8192). 250 rows. Clobbers r1-r3. */
	.macro	MARK row, color
	ldr	r1, =0xBDB00000 + (\row * 8192)
	ldr	r2, =(16 * 8192 / 4)
	ldr	r3, =\color
1:	str	r3, [r1], #4
	subs	r2, r2, #1
	bne	1b
	.endm
#else
	.macro	MARK row, color
	.endm
#endif

	.section .text.start, "ax"
	.global	_start
	.global	main
	.global	linux_boot_jump
_start:
	cpsid	if
	msr	cpsr_c, #0xd3

#ifdef CASCADIA_A6X
	ldr	sp, =0x8000F000
	.include "staging-generated.inc"
	MARK	0, 0xFFFF0000	/* red: loader entered */
#ifdef CASCADIA_MARK
	ldr	r3, =0xBFF231CC	/* iBEC clean+invalidate D-cache, so the mark reaches DRAM */
	blx	r3
#endif
	ldr	r0, =DTB_PHYS
	b	linux_boot_jump
#endif
	/* Only the boot CPU runs this.  Started from the NAND, by iBEC's own jump
	 * to a kernel, the loader ran twice over itself until the other core
	 * was stopped here (docs/research/p105-pcless-boot.md).  Linux starts
	 * that core itself later. */
	mrc	p15, 0, r0, c0, c0, 5	/* MPIDR */
	ands	r0, r0, #3
	bne	.Lpark_secondary

	ldr	r0, =WDT_BASE
	mov	r1, #0
	str	r1, [r0, #0x0C]
	dsb
	str	r1, [r0, #0x00]
#ifdef BOOT_WDT_SECONDS
	ldr	r1, =(BOOT_WDT_SECONDS * 24000000)
	str	r1, [r0, #0x04]
	mov	r1, #0
	str	r1, [r0, #0x08]
	mov	r1, #4
	str	r1, [r0, #0x0C]
	dsb
#else
	str	r1, [r0, #0x04]
	str	r1, [r0, #0x08]
#endif

	ldr	sp, =BOOT_STACK_TOP
	bl	main
	/* main returns DTB phys in r0 */
	b	linux_boot_jump

/*
 * r0 = DTB physical address
 * Tear down MMU/caches, then bx KERNEL_ENTRY with
 *   r0=0, r1=~0, r2=DTB
 */
linux_boot_jump:
	mov	r4, r0			/* save DTB */

#ifdef K93_BOOT_TRACE
	mov	r0, #0
	bl	k93_trace_block
#endif
#ifndef CASCADIA_A6X
	bl	v7_flush_dcache_all
#ifdef K93_BOOT_TRACE
	mov	r0, #1
	bl	k93_trace_block
#endif
	bl	l2x0_flush_all
#endif
#ifdef K93_BOOT_TRACE
	mov	r0, #2
	bl	k93_trace_block
#endif

	mrc	p15, 0, r0, c1, c0, 0
	bic	r0, r0, #(1 << 0)	/* MMU */
	bic	r0, r0, #(1 << 2)	/* D-cache */
	bic	r0, r0, #(1 << 12)	/* I-cache */
	bic	r0, r0, #(1 << 11)	/* Z */
	mcr	p15, 0, r0, c1, c0, 0
	isb

	mov	r0, #0
	mcr	p15, 0, r0, c7, c5, 0
	mcr	p15, 0, r0, c7, c5, 6
	mcr	p15, 0, r0, c8, c7, 0
	dsb
	isb

#ifdef K93_BOOT_TRACE
	mov	r0, #3
	bl	k93_trace_block
#endif
#ifdef CASCADIA_A6X
	MARK	20, 0xFFFFFF00	/* yellow: MMU+caches off */
	/* Disable hardware watchdog now that MMU is off (physical addressing) */
	ldr	r0, =0x3F103020
	mov	r1, #0
#ifdef CASCADIA_KEEPWDT	/* debug: arm a 90 s reset (CUR=0, BITE=90*24MHz, CTRL.RESET_EN) so a hung kernel self-resets */
	str	r1, [r0, #0x0C]
	str	r1, [r0, #0x00]
	ldr	r2, =2160000000
	str	r2, [r0, #0x04]
	mov	r2, #4
	str	r2, [r0, #0x0C]
#else
	str	r1, [r0, #0x00]
	str	r1, [r0, #0x04]
	str	r1, [r0, #0x08]
	str	r1, [r0, #0x0C]
#endif
	MARK	40, 0xFF00FF00	/* green: torn down, jumping to kernel */
#endif

	mov	r0, #0
	mvn	r1, #0
	mov	r2, r4
	ldr	r3, =KERNEL_ENTRY
	bx	r3

1:	wfi
	b	1b

	/* a core that is not the boot CPU never leaves here */
.Lpark_secondary:
	wfi
	b	.Lpark_secondary

#ifdef K93_BOOT_TRACE
/* Trace only: known framebuffer RAM, no peripheral register accesses.
 * No stack writes; preserve r4 (DTB) and r5-r11. Clean each modified L1 line
 * while caching is enabled. A missing block alone is not proof of a stall:
 * external-cache/scanout visibility is still being validated on this board.
 */
k93_trace_block:
	ldr	r1, =(0x9f6fc000 + 280 * 4096 + 8 * 4)
	add	r1, r1, r0, lsl #7
	ldr	r2, =0xff00ff88
	mov	r3, #16
1:
	mov	r12, #16
	mov	r0, r1
2:
	str	r2, [r0], #4
	subs	r12, r12, #1
	bne	2b
	mrc	p15, 0, r12, c1, c0, 0
	tst	r12, #(1 << 2)
	beq	3f
	mcr	p15, 0, r1, c7, c10, 1
	add	r0, r1, #32
	mcr	p15, 0, r0, c7, c10, 1
3:
	add	r1, r1, #4096
	subs	r3, r3, #1
	bne	1b
	dsb
	bx	lr
#endif

v7_flush_dcache_all:
	push	{r4-r11, lr}
	dmb
	mrc	p15, 1, r0, c0, c0, 1
	ands	r3, r0, #0x7000000
	mov	r3, r3, lsr #23
	beq	.Lfinished
	mov	r10, #0
.Lloop_level:
	add	r2, r10, r10, lsr #1
	mov	r1, r0, lsr r2
	and	r1, r1, #7
	cmp	r1, #2
	blt	.Lskip_level
	mcr	p15, 2, r10, c0, c0, 0
	isb
	mrc	p15, 1, r1, c0, c0, 0
	and	r2, r1, #7
	add	r2, r2, #4
	movw	r4, #0x3ff
	ands	r4, r4, r1, lsr #3
	clz	r5, r4
	movw	r7, #0x7fff
	ands	r7, r7, r1, lsr #13
.Lloop_way:
	mov	r9, r7
.Lloop_set:
	orr	r11, r10, r4, lsl r5
	orr	r11, r11, r9, lsl r2
	mcr	p15, 0, r11, c7, c14, 2
	subs	r9, r9, #1
	bge	.Lloop_set
	subs	r4, r4, #1
	bge	.Lloop_way
.Lskip_level:
	add	r10, r10, #2
	cmp	r3, r10
	bgt	.Lloop_level
.Lfinished:
	mov	r10, #0
	mcr	p15, 2, r10, c0, c0, 0
	dsb
	isb
	pop	{r4-r11, pc}

l2x0_flush_all:
	push	{r0, r1, r2, lr}
	ldr	r0, =PL310_BASE
	ldr	r1, [r0]
	lsr	r2, r1, #6
	and	r2, r2, #0x3f
	cmp	r2, #3
	cmpne	r2, #2
	cmpne	r2, #1
	bne	2f
	ldr	r1, [r0, #0x100]
	tst	r1, #1
	beq	2f
	mov	r1, #0xff00
	orr	r1, r1, #0xff
	str	r1, [r0, #0x7fc]
1:	ldr	r1, [r0, #0x7fc]
	tst	r1, #1
	bne	1b
2:	dsb
	pop	{r0, r1, r2, pc}
