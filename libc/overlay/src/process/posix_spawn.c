/* Kern: posix_spawn on Kern's spawn (7), which starts a program in a new
 * process in one step:
 *
 *   spawn(path, len, argv, argc, actions, count) -> pid
 *
 * The child gets the caller's descriptors and working directory, changed
 * by `count` actions that the kernel carries out for it, in order: records
 * of five words (kind, fd, arg, path, path length). Besides the file
 * actions they give the child its process group, signal mask, ignored
 * signals and environment, which Kern's spawn otherwise starts empty.
 * musl's own version clones a child sharing the parent's memory, which
 * then sets itself up and execs; Kern has no such clone, and doesn't need
 * it.
 *
 * As POSIX says, the child has the caller's signal mask (or the attribute's,
 * with POSIX_SPAWN_SETSIGMASK) and ignores what the caller ignores (except
 * the POSIX_SPAWN_SETSIGDEF signals); handled signals start at the default.
 *
 * Where it differs from POSIX:
 *   - POSIX_SPAWN_SETSID gives a new process group (Kern has no sessions);
 *   - posix_spawn_file_actions_addfchdir_np fails with ENOSYS;
 *   - posix_spawnp doesn't search PATH: a name without a '/' is a program
 *     in /bin, which is where Kern keeps them all. */

#define _GNU_SOURCE
#include <spawn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <string.h>
#include "fdop.h"

#define K_SPAWN 7
#define K_SIGACTION 37
#define K_SIGPROCMASK 38
#define MAX_ARGS 64
#define MAX_ACTIONS (64 + 256) /* the kernel's: 64, plus one per environment string */
#define MAX_SIGNAL 31          /* Kern's signals are 1..31 */

enum { ACT_CLOSE = 1, ACT_DUP2, ACT_OPEN, ACT_CHDIR, ACT_SETPGID, ACT_SIGMASK, ACT_SIGIGNORE, ACT_ENV };

struct action {
	unsigned long kind, fd, arg;
	const char *path;
	unsigned long path_len;
};

static long kern_spawn(const char *path, const void *argv, long argc, const void *actions, long count)
{
	unsigned long ret;
	/* Before the register variables: a call would clobber them. */
	long len = strlen(path);
	register long r10 __asm__("r10") = argc;
	register long r8 __asm__("r8") = (long)actions;
	register long r9 __asm__("r9") = count;
	__asm__ __volatile__ ("syscall" : "=a"(ret)
	                      : "a"(K_SPAWN), "D"(path), "S"(len), "d"(argv), "r"(r10), "r"(r8), "r"(r9)
	                      : "rcx", "r11", "memory");
	return ret;
}

static long kern3(long n, long a, long b, long c)
{
	unsigned long ret;
	__asm__ __volatile__ ("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
	return ret;
}

/* The signals this process ignores, as a Kern signal set. */
static unsigned long ignored_now(void)
{
	struct { unsigned long handler, flags, restorer, mask; } old;
	unsigned long set = 0;
	for (int sig = 1; sig <= MAX_SIGNAL; sig++)
		if (sig != SIGKILL && sig != SIGSTOP && !kern3(K_SIGACTION, sig, 0, (long)&old)
		    && old.handler == (unsigned long)SIG_IGN)
			set |= 1UL << (sig - 1);
	return set;
}

static void add(struct action *a, unsigned long kind, unsigned long fd, unsigned long arg, const char *path)
{
	*a = (struct action){ kind, fd, arg, path, path ? strlen(path) : 0 };
}

int posix_spawn(pid_t *restrict res, const char *restrict path,
	const posix_spawn_file_actions_t *fa,
	const posix_spawnattr_t *restrict attr,
	char *const argv[restrict], char *const envp[restrict])
{
	static const long open_flags = O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_APPEND | O_DIRECTORY | O_CLOEXEC;
	unsigned long args[MAX_ARGS][2];
	struct action actions[MAX_ACTIONS];
	char local[PATH_MAX];
	long argc = 0, count = 0;

	for (; argv[argc]; argc++) {
		if (argc == MAX_ARGS) return E2BIG;
		args[argc][0] = (unsigned long)argv[argc];
		args[argc][1] = strlen(argv[argc]);
	}

	/* The actions were added at the front of the list: run them from the
	 * back, oldest first. */
	if (fa && fa->__actions) {
		struct fdop *op;
		for (op = fa->__actions; op->next; op = op->next);
		for (; op; op = op->prev) {
			if (count == MAX_ACTIONS) return E2BIG;
			struct action *a = &actions[count++];
			switch (op->cmd) {
			case FDOP_CLOSE: add(a, ACT_CLOSE, op->fd, 0, 0); break;
			case FDOP_DUP2: add(a, ACT_DUP2, op->fd, op->srcfd, 0); break;
			case FDOP_OPEN: add(a, ACT_OPEN, op->fd, op->oflag & open_flags, op->path); break;
			case FDOP_CHDIR: add(a, ACT_CHDIR, 0, 0, op->path); break;
			default: return ENOSYS;
			}
		}
	}
	if (count + 3 > MAX_ACTIONS) return E2BIG;
	short flags = attr ? attr->__flags : 0;
	if (flags & (POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSID)) {
		long pgid = flags & POSIX_SPAWN_SETSID ? 0 : attr->__pgrp;
		add(&actions[count++], ACT_SETPGID, 0, pgid, 0);
	}

	unsigned long mask;
	if (flags & POSIX_SPAWN_SETSIGMASK) memcpy(&mask, &attr->__mask, sizeof mask);
	else kern3(K_SIGPROCMASK, SIG_BLOCK, 0, (long)&mask);
	add(&actions[count++], ACT_SIGMASK, 0, mask, 0);

	unsigned long ignored = ignored_now(), reset;
	if (flags & POSIX_SPAWN_SETSIGDEF) {
		memcpy(&reset, &attr->__def, sizeof reset);
		ignored &= ~reset;
	}
	add(&actions[count++], ACT_SIGIGNORE, 0, ignored, 0);

	for (long i = 0; envp && envp[i]; i++) {
		if (count == MAX_ACTIONS) return E2BIG;
		add(&actions[count++], ACT_ENV, 0, 0, envp[i]);
	}

	/* Kern takes a bare name to mean /bin/NAME, which is posix_spawnp's
	 * search (it sets __fn); for posix_spawn it is a relative path. */
	if (!strchr(path, '/') && !(attr && attr->__fn)) {
		if (strlen(path) + 3 > sizeof local) return ENAMETOOLONG;
		strcpy(local, "./");
		strcat(local, path);
		path = local;
	}

	long pid = kern_spawn(path, args, argc, actions, count);
	if (pid < 0) return -pid;
	if (res) *res = pid;
	return 0;
}
