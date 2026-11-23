/* Kern: a signal handler returns here (sa_restorer), which hands the
   frame back to the kernel with Kern's sigreturn (39). */
.global __restore_rt
.hidden __restore_rt
.type __restore_rt,@function
__restore_rt:
	mov $39, %eax
	syscall
	ud2
.size __restore_rt,.-__restore_rt
