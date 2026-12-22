/* Kern: thread cancellation without a cancellation signal.
 *
 * musl's pthread_cancel sends SIGCANCEL (33), whose handler sees from the
 * interrupted address whether the thread is at a cancellation point and,
 * if so, makes it act on the request. Kern's signals stop at 31, and a
 * handler gets Kern's register block rather than a ucontext. Instead,
 * pthread_cancel sets the thread's cancel flag and calls Kern's
 * thread_interrupt (49), which makes the thread's blocking system call
 * (or its next one) fail with EINTR. A cancellation point checks the flag
 * on entry, and when its call fails with EINTR (__syscall_cp_c below), so
 * the thread acts on the request whether it was blocked, about to block or
 * running.
 *
 * Asynchronous cancellation (PTHREAD_CANCEL_ASYNCHRONOUS) is only seen at
 * cancellation points and blocking calls, like deferred: a thread that
 * computes without making a system call can't be cancelled. */

#define _GNU_SOURCE
#include <string.h>
#include "pthread_impl.h"
#include "syscall.h"
#include "lock.h"

#define K_THREAD_INTERRUPT 49

hidden long __cancel(), __syscall_cp_asm(), __syscall_cp_c();

long __cancel()
{
	pthread_t self = __pthread_self();
	if (self->canceldisable == PTHREAD_CANCEL_ENABLE || self->cancelasync)
		pthread_exit(PTHREAD_CANCELED);
	self->canceldisable = PTHREAD_CANCEL_DISABLE;
	return -ECANCELED;
}

long __syscall_cp_asm(volatile void *, syscall_arg_t,
                      syscall_arg_t, syscall_arg_t, syscall_arg_t,
                      syscall_arg_t, syscall_arg_t, syscall_arg_t);

long __syscall_cp_c(syscall_arg_t nr,
                    syscall_arg_t u, syscall_arg_t v, syscall_arg_t w,
                    syscall_arg_t x, syscall_arg_t y, syscall_arg_t z)
{
	pthread_t self;
	long r;
	int st;

	if ((st=(self=__pthread_self())->canceldisable)
	    && (st==PTHREAD_CANCEL_DISABLE || nr==SYS_close))
		return __syscall(nr, u, v, w, x, y, z);

	r = __syscall_cp_asm(&self->cancel, nr, u, v, w, x, y, z);
	if (r==-EINTR && nr!=SYS_close && self->cancel &&
	    self->canceldisable != PTHREAD_CANCEL_DISABLE)
		r = __cancel();
	return r;
}

void __testcancel()
{
	pthread_t self = __pthread_self();
	if (self->cancel && !self->canceldisable)
		__cancel();
}

static long kern_interrupt(long tid)
{
	unsigned long ret;
	__asm__ __volatile__ ("syscall" : "=a"(ret) : "a"(K_THREAD_INTERRUPT), "D"(tid) : "rcx", "r11", "memory");
	return ret;
}

int pthread_cancel(pthread_t t)
{
	a_store(&t->cancel, 1);
	if (t == pthread_self()) {
		if (t->canceldisable == PTHREAD_CANCEL_ENABLE && t->cancelasync)
			pthread_exit(PTHREAD_CANCELED);
		return 0;
	}
	/* As pthread_kill: the kill lock keeps the thread from exiting (and its
	 * id from being reused) meanwhile. A thread that has exited already
	 * needs nothing more. */
	sigset_t set;
	__block_all_sigs(&set);
	LOCK(t->killlock);
	if (t->tid) kern_interrupt(t->tid);
	UNLOCK(t->killlock);
	__restore_sigs(&set);
	return 0;
}
