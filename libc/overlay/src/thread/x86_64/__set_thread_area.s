/* Kern: the thread pointer is the FS base; set_fs_base is call 44. */
.text
.global __set_thread_area
.hidden __set_thread_area
.type __set_thread_area,@function
__set_thread_area:
	mov $44, %eax
	syscall
	ret
