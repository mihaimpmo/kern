/* Kern: a system call that is a cancellation point. As musl's, but the call
   goes through the translation layer (a function call) rather than the
   syscall instruction:

     __syscall_cp_asm(&self->cancel, nr, u, v, w, x, y, z)
       -> __kern_syscall(nr, u, v, w, x, y, z)

   Nothing redirects a thread to __cp_cancel from a signal handler (Kern
   has no SIGCANCEL): a cancellation request is seen here on entry, or as
   the call failing with EINTR, which pthread_cancel causes through Kern's
   thread_interrupt (see src/thread/pthread_cancel.c). */
.text
.global __cp_begin
.hidden __cp_begin
.global __cp_end
.hidden __cp_end
.global __cp_cancel
.hidden __cp_cancel
.hidden __cancel
.hidden __kern_syscall
.global __syscall_cp_asm
.hidden __syscall_cp_asm
.type   __syscall_cp_asm,@function
__syscall_cp_asm:
__cp_begin:
	mov (%rdi),%eax
	test %eax,%eax
	jnz __cp_cancel
__cp_end:
	mov 16(%rsp),%rax       /* z: the 7th argument, on the stack */
	mov %rsi,%rdi           /* nr */
	mov %rdx,%rsi           /* u */
	mov %rcx,%rdx           /* v */
	mov %r8,%rcx            /* w */
	mov %r9,%r8             /* x */
	mov 8(%rsp),%r9         /* y */
	push %rax
	call __kern_syscall
	add $8,%rsp
	ret
__cp_cancel:
	jmp __cancel
