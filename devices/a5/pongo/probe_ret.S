/* Returning probe: paint a red band under iBoot's MMU, clean D-cache, return. */
	.arch	armv7-a
	.syntax	unified
	.arm
	.section .text.start, "ax"
	.global	_start
_start:
	push	{r4-r7, lr}
	ldr	r0, =0xBDB00000
	ldr	r1, =(680 * 8192 / 4)
	ldr	r2, =0xFFFF0000
1:	str	r2, [r0], #4
	subs	r1, r1, #1
	bne	1b
	ldr	r3, =0xBFF231CC
	blx	r3
	pop	{r4-r7, pc}
	.ltorg
