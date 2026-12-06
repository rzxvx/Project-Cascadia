	.text
	.align 2
	.globl _start
_start:
	ldr	r0, [sp]		@ argc (sp -> argc, argv[0].., 0, envp.., 0, apple..)
	add	r1, sp, #4		@ argv
	add	r2, r1, r0, lsl #2
	add	r2, r2, #4		@ envp
	mov	r3, r2
	bic	sp, sp, #7
	bl	_main
	ldr	ip, L_pexit
	ldr	ip, [ip]
	bx	ip
L_pexit:	.long	_p_exit

@ same as the old crt1.o: dyld fills word 1 of __DATA,__dyld with its lazy binder
	.globl dyld_stub_binding_helper
dyld_stub_binding_helper:
	str	ip, [sp, #-4]!
	ldr	ip, L_cache
	str	ip, [sp, #-4]!
	ldr	ip, L_binder
	ldr	pc, [ip]
L_cache:	.long	L_dyld
L_binder:	.long	L_dyld + 4

	.section __DATA,__dyld
	.align 2
L_dyld:
	.long	0
	.long	dyld_stub_binding_helper
