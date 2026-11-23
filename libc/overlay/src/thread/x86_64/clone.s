/* Kern: __clone(func, stack, flags, arg, ptid, tls, ctid), for threads only
   (CLONE_VM | CLONE_THREAD), on Kern's thread_create (41):

     thread_create(rip, rsp, arg, tls, exit_word)

   The new thread starts at 2: below with func, arg and ptid on its stack;
   it stores its id at ptid (CLONE_PARENT_SETTID: before it runs any code
   that could look) and calls func(arg). ctid is Kern's exit word, which the
   kernel zeroes and wakes when the thread ends (CLONE_CHILD_CLEARTID).
   Anything else, like fork-style clones, fails with EINVAL. */
.text
.global __clone
.hidden __clone
.type   __clone,@function
__clone:
	test $0x10000,%edx      /* CLONE_THREAD */
	jz 1f
	and $-16,%rsi
	sub $32,%rsi            /* func, arg, ptid, padding: stays 16-aligned */
	mov %rdi,(%rsi)
	mov %rcx,8(%rsi)
	mov %r8,16(%rsi)
	mov 8(%rsp),%r8         /* exit word = ctid */
	mov %r9,%r10            /* tls */
	lea 2f(%rip),%rdi       /* rip */
	xor %edx,%edx           /* arg (unused) */
	mov $41,%eax
	syscall
	ret
1:	mov $-22,%rax           /* -EINVAL */
	ret

2:	xor %ebp,%ebp
	mov $43,%eax            /* gettid */
	syscall
	mov 16(%rsp),%rcx       /* ptid */
	test %rcx,%rcx
	jz 3f
	mov %eax,(%rcx)
3:	mov (%rsp),%rax         /* func */
	mov 8(%rsp),%rdi        /* arg */
	add $32,%rsp            /* 16-aligned: right for a call */
	call *%rax
	mov %eax,%edi
	mov $42,%eax            /* thread_exit(func's result) */
	syscall
	hlt
