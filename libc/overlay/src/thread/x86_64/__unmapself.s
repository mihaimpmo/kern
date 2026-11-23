/* Kern: a detached thread frees its own stack and ends, with no stack left
   to run on in between: munmap (15), then thread_exit (42). */
.text
.global __unmapself
.type   __unmapself,@function
__unmapself:
	mov $15, %eax
	syscall         /* munmap(arg1, arg2) */
	xor %edi, %edi
	mov $42, %eax
	syscall         /* thread_exit(0) */
	ud2
