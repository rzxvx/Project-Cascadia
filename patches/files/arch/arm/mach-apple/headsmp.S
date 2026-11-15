/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Where a core coming out of reset lands, through the trampoline in the first
 * page of DRAM (platsmp.c).  MMU and caches are off; the core is not in SMP
 * mode yet.
 */
#include <linux/linkage.h>
#include <asm/assembler.h>

	.arm

/*
 * Invalidate this core's duplicate tags in the SCU (SCU + 0x0c, four bits
 * per core), as iBoot does when it resets a core: nothing the SCU remembers
 * about this core's L1 from before the power went is true any more.
 * Corrupts r0-r2.
 */
apple_s5l_scu_inv_self:
	mrc	p15, 4, r0, c15, c0, 0		@ CBAR: the SCU
	mrc	p15, 0, r1, c0, c0, 5		@ MPIDR
	and	r1, r1, #3
	lsl	r1, r1, #2
	mov	r2, #0xf
	lsl	r2, r2, r1
	str	r2, [r0, #0x0c]
	dsb
	ret	lr

/*
 * Cortex-A9 errata 743622 (r2p*, diagnostic bit 6) and 751472 (before r3p0,
 * bit 11), which multi_v7 leaves out: the diagnostic register is secure-only,
 * and this kernel runs secure.  apple.c does the same for CPU0.  Corrupts
 * r0-r2.
 */
apple_s5l_a9_errata:
	mrc	p15, 0, r0, c0, c0, 0		@ MIDR
	ubfx	r1, r0, #20, #4			@ variant
	mrc	p15, 0, r2, c15, c0, 1		@ diagnostic register
	cmp	r1, #2
	orreq	r2, r2, #(1 << 6)
	cmp	r1, #3
	orrlt	r2, r2, #(1 << 11)
	mcr	p15, 0, r2, c15, c0, 1
	ret	lr

/* First start of a secondary: __v7_ca9mp_setup cleans its L1 itself. */
ENTRY(apple_s5l_secondary_startup)
	mrc	p15, 0, r0, c0, c0, 0		@ MIDR
	lsr	r0, r0, #24
	cmp	r0, #0x61			@ Apple (Swift, A6/A6X): no A9 SCU/errata
	beq	apple_s5l_swift_startup
	bl	apple_s5l_a9_errata
	bl	apple_s5l_scu_inv_self
	b	secondary_startup
ENDPROC(apple_s5l_secondary_startup)

/*
 * Swift's implementation-defined tuning registers, the sequence iOS's kernel runs at every core's start
 * (12H321 kernelcache, xnu start code at 0x800b3370, the path for variant >= 3).  iBoot leaves them at
 * reset values, and the one that matters is the write to c15,c2,c0 below: without it the L2 cache does
 * nothing under Linux (180 ns for a load that hits in L2, instead of 28 ns -- tools/p102/lat, measured
 * 2026-11-15 by applying the steps one at a time through apple_probe's `tune` parameter).  A reset core
 * loses them, so this runs at secondary start, at resume from power-down idle, and for the boot CPU.
 * Clobbers r0, r1.  Cores older than variant 3 are left alone.
 */
ENTRY(apple_s5l_swift_tune)
	mrc	p15, 0, r0, c0, c0, 0		@ MIDR
	lsr	r1, r0, #24
	cmp	r1, #0x61
	bxne	lr
	ubfx	r0, r0, #20, #4			@ variant
	cmp	r0, #3
	bxlo	lr
	mrc	p15, 3, r1, c15, c0, 3
	orr	r1, r1, #0x08000000
	mcr	p15, 3, r1, c15, c0, 3
	isb
	mrc	p15, 1, r1, c15, c0, 2
	orr	r1, r1, #0x800
	mcr	p15, 1, r1, c15, c0, 2
	isb
	mrc	p15, 1, r1, c15, c0, 1
	orr	r1, r1, #1
	mcr	p15, 1, r1, c15, c0, 1
	isb
	mrc	p15, 1, r1, c15, c2, 2
	orr	r1, r1, #0xe000
	mcr	p15, 1, r1, c15, c2, 2
	isb
	ldr	r1, =0xff00ff01			@ the L2 enable
	mcr	p15, 1, r1, c15, c2, 0
	isb
	mrc	p15, 1, r1, c15, c0, 1
	orr	r1, r1, #0x01000000
	mcr	p15, 1, r1, c15, c0, 1
	isb
	mrc	p15, 1, r1, c15, c3, 6
	orr	r1, r1, #4
	mcr	p15, 1, r1, c15, c3, 6
	isb
	mrc	p15, 1, r1, c15, c0, 3
	orr	r1, r1, #0x00080000
	orr	r1, r1, #0x01800000
	orr	r1, r1, #0x80000000
	mcr	p15, 1, r1, c15, c0, 3
	isb
	bx	lr
ENDPROC(apple_s5l_swift_tune)

/*
 * Swift: nothing A9 about it.  Knobs the boot CPU left in the reset page
 * (platsmp.c, runtime-tunable through /sys/module/apple_smp/parameters):
 *   0x80000f80  ACTLR bits to set before anything else
 * and a footprint for the boot CPU to read back:
 *   0x80000f84  MPIDR as seen by this core
 *   0x80000f88  ACTLR after the knob
 */
apple_s5l_swift_startup:
	bl	apple_s5l_swift_tune
	ldr	r4, =0x80000f80
	mrc	p15, 0, r1, c0, c0, 5		@ MPIDR
	str	r1, [r4, #4]
	ldr	r2, [r4]
	mrc	p15, 0, r0, c1, c0, 1		@ ACTLR
	orr	r0, r0, r2
	mcr	p15, 0, r0, c1, c0, 1
	isb
	mrc	p15, 0, r0, c1, c0, 1
	str	r0, [r4, #8]
	dsb
	b	secondary_startup

/*
 * Back from power-down idle: L1 holds garbage (an A9's L1 is not cleared by
 * reset), so invalidate it before cpu_resume turns SMP and the caches on.
 */
ENTRY(apple_s5l_cpu_resume)
	mrc	p15, 0, r7, c0, c0, 0		@ MIDR
	lsr	r7, r7, #24
	cmp	r7, #0x61			@ Swift: no A9 errata, no SCU
	blne	apple_s5l_a9_errata
	cmp	r7, #0x61
	bleq	apple_s5l_swift_tune		@ a reset core has lost these
	bl	v7_invalidate_l1
	cmp	r7, #0x61
	blne	apple_s5l_scu_inv_self
	b	cpu_resume
ENDPROC(apple_s5l_cpu_resume)
