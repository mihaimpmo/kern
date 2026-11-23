/* Kern: no vfork (nor fork); this fails with ENOSYS through fork(). */
.global vfork
.type vfork,@function
vfork:
	jmp fork
