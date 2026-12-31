/*
 * Copyright (c) 2026, The XTC Project
 * Use of this source code is governed by the ISC License.
 *
 * src/os/asm/fctx_x86_64_sysv_macho.S
 *	make_fcontext / jump_fcontext for x86-64 System V on the Mach-O
 *	ABI (macOS on Intel).  The same instructions, saved-context layout,
 *	and alignment rules as fctx_x86_64_sysv.S (the ELF variant); see
 *	that file for the layout and the reasoning.  Only the assembler
 *	dialect differs:
 *	  - Mach-O prepends an underscore to C symbols, so the C names
 *	    __xtc_make_fcontext / __xtc_jump_fcontext are the assembler
 *	    symbols ___xtc_make_fcontext / ___xtc_jump_fcontext.
 *	  - no .type / .size (ELF-only directives); the .note.GNU-stack
 *	    at the end is under __ELF__, so a Mach-O build never emits it.
 *	  - .p2align (log2) instead of ELF .align.
 *
 *	It exists because the other substrate cannot be used on macOS:
 *	swapcontext there restores the signal mask with sigprocmask,
 *	which sets the mask of every thread in the process, so each fiber
 *	switch blocked the application's signals in all of its threads.
 *	This file touches no mask.
 *
 *	The default substrate on Apple x86-64 (src/inc/coro_select.h).
 *	Empty TU elsewhere.
 */

#if defined(__x86_64__) && defined(__APPLE__)

	.text

/*
 * void *__xtc_make_fcontext(void *stack_top, size_t size,
 *                           void (*fn)(void *transfer));
 *   rdi = stack_top, rsi = size (advisory), rdx = fn
 *   returns: rax = saved-sp; pass to __xtc_jump_fcontext as `to`.
 */
	.globl ___xtc_make_fcontext
	.p2align 4
___xtc_make_fcontext:
	movq    %rdi, %rax
	andq    $-16, %rax               /* %rax % 16 == 0            */
	subq    $72, %rax                /* % 16 == 8; offsets 0..56  */
	                                  /* (64 bytes), top 8 slack.  */
	                                  /* pop 6 + 8 + ret = +72, so  */
	                                  /* fn is entered at % 16 == 8 */
	movq    %rdx, 56(%rax)           /* saved RIP = fn */
	xorq    %rcx, %rcx
	movq    %rcx, 0(%rax)            /* clear the pad bytes too */
	stmxcsr 0(%rax)                  /* the creator's MXCSR ...  */
	fnstcw  4(%rax)                  /* ... and x87 control word */
	movq    %rcx, 8(%rax)            /* rbx */
	movq    %rcx, 16(%rax)           /* rbp */
	movq    %rcx, 24(%rax)           /* r12 */
	movq    %rcx, 32(%rax)           /* r13 */
	movq    %rcx, 40(%rax)           /* r14 */
	movq    %rcx, 48(%rax)           /* r15 */
	ret


/*
 * void *__xtc_jump_fcontext(void **from, void *to, void *transfer);
 *   rdi = &from, rsi = to, rdx = transfer
 *   returns: the `transfer` value passed by whoever later jumps to us.
 */
	.globl ___xtc_jump_fcontext
	.p2align 4
___xtc_jump_fcontext:
	pushq   %r15
	pushq   %r14
	pushq   %r13
	pushq   %r12
	pushq   %rbp
	pushq   %rbx
	leaq    -8(%rsp), %rsp           /* FP control slot */
	stmxcsr (%rsp)
	fnstcw  4(%rsp)

	movq    %rsp, (%rdi)             /* *from = current sp */
	movq    %rsi, %rsp               /* sp = to            */

	ldmxcsr (%rsp)
	fldcw   4(%rsp)
	leaq    8(%rsp), %rsp
	popq    %rbx
	popq    %rbp
	popq    %r12
	popq    %r13
	popq    %r14
	popq    %r15

	/* rdi = arg0 for a first jump into fn; rax = the return value of
	 * a resumed __xtc_jump_fcontext.  Only one matters per jump. */
	movq    %rdx, %rdi
	movq    %rdx, %rax

	/* An indirect jump, not `ret`, as in the ELF file: the return
	 * address was pushed on the other context's stack. */
	popq    %r8
	jmpq    *%r8

#endif  /* __x86_64__ && __APPLE__ */

/*
 * Outside the arch #if on purpose, as in the other fcontext files: on
 * every ELF target this object is empty, and an ELF object with no
 * .note.GNU-stack makes ld mark the whole output (libxtc.so) as needing
 * an executable stack (test/dist/test_gnu_stack.sh).
 */
#if defined(__ELF__)
	.section .note.GNU-stack,"",%progbits
#endif
