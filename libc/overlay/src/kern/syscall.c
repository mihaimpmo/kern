/* Kern: the system-call translation layer.
 *
 * musl makes every system call with Linux's number and arguments
 * (syscall_arch.h sends them all here). This file carries each one out
 * with Kern's own system calls (see kernel/src/syscall/mod.rs for those),
 * converting what differs:
 *
 *   - paths are passed to Kern as (pointer, length), not NUL-terminated;
 *   - Kern's stat, directory entry and exit status formats are its own;
 *   - some calls have no Kern counterpart and are emulated (writev as
 *     several writes, pread as seek-read-seek) or answered with a fixed
 *     value (getuid: 0, umask: 022);
 *   - calls Kern can't do at all fail with ENOSYS (fork, sockets);
 *   - select and pselect are done with poll, and ppoll and pselect set
 *     their signal mask around the wait, not atomically with it.
 *
 * posix_spawn doesn't come through here: src/process/posix_spawn.c calls
 * Kern's spawn directly.
 *
 * Errors keep Linux's numbers, which are also Kern's. */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <poll.h>
#include <time.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sched.h>
#include "syscall.h"
#include "kstat.h"

/* Kern's system call numbers. */
enum {
	K_EXIT = 0, K_WRITE = 1, K_READ = 2, K_GETPID = 3, K_SLEEP_MS = 4,
	K_YIELD = 5, K_UPTIME_MS = 6, K_WAIT = 8, K_SYSINFO = 10,
	K_BRK = 13, K_MMAP = 14, K_MUNMAP = 15, K_MPROTECT = 16, K_OPEN = 17,
	K_CLOSE = 18, K_LSEEK = 19, K_STAT = 20, K_FSTAT = 21, K_READDIR = 22,
	K_MKDIR = 23, K_UNLINK = 24, K_CHDIR = 25, K_GETCWD = 26, K_DUP = 27,
	K_DUP2 = 28, K_PIPE = 29, K_KILL = 30, K_SETPGID = 31, K_TIME_MS = 33,
	K_RENAME = 34, K_EXEC = 36, K_SIGACTION = 37, K_SIGPROCMASK = 38,
	K_SIGSUSPEND = 40, K_THREAD_EXIT = 42, K_GETTID = 43, K_SET_FS_BASE = 44,
	K_FUTEX_WAIT = 45, K_FUTEX_WAKE = 46, K_POLL = 47, K_TTY_MODE = 48,
	K_THREAD_INTERRUPT = 49,
};

/* Kern's console modes (tty_mode). */
enum { TTY_CANONICAL = 1, TTY_ECHO = 2 };

/* Kern's stat kinds. */
enum { KIND_FILE = 1, KIND_DIR = 2, KIND_DEVICE = 3, KIND_PIPE = 4 };

/* Longest name in a Kern directory entry, most arguments and environment
 * strings for exec, and most open descriptors. */
#define KERN_MAX_NAME 255
#define KERN_MAX_ARGS 64
#define KERN_MAX_ENV 256
#define KERN_MAX_FDS 64

static long kern(long n, long a, long b, long c, long d, long e)
{
	unsigned long ret;
	register long r10 __asm__("r10") = d;
	register long r8 __asm__("r8") = e;
	__asm__ __volatile__ ("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c),
	                      "r"(r10), "r"(r8) : "rcx", "r11", "memory");
	return ret;
}

static long kern6(long n, long a, long b, long c, long d, long e, long f)
{
	unsigned long ret;
	register long r10 __asm__("r10") = d;
	register long r8 __asm__("r8") = e;
	register long r9 __asm__("r9") = f;
	__asm__ __volatile__ ("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c),
	                      "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
	return ret;
}

/* Kern's calls on a path: (pointer, length). */
static long kpath(long n, const char *path, long a, long b)
{
	return kern(n, (long)path, strlen(path), a, b, 0);
}

/* *at() calls: only relative to the working directory, or absolute paths. */
static int at_ok(long dirfd, const char *path)
{
	return dirfd == AT_FDCWD || path[0] == '/';
}

/* ------------------------------------------------------------------ files */

static long do_open(const char *path, long flags)
{
	long keep = O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_APPEND | O_DIRECTORY | O_CLOEXEC;
	return kpath(K_OPEN, path, flags & keep, 0);
}

static void fill_kstat(struct kstat *st, const unsigned long raw[3])
{
	static const mode_t modes[] = {
		[KIND_FILE] = S_IFREG | 0755, [KIND_DIR] = S_IFDIR | 0755,
		[KIND_DEVICE] = S_IFCHR | 0666, [KIND_PIPE] = S_IFIFO | 0600,
	};
	memset(st, 0, sizeof *st);
	st->st_mode = raw[0] <= KIND_PIPE && raw[0] ? modes[raw[0]] : S_IFCHR | 0666;
	st->st_nlink = 1;
	st->st_ino = 1;
	st->st_size = raw[1];
	st->st_blksize = 4096;
	st->st_blocks = (raw[1] + 511) / 512;
	st->st_atime_sec = st->st_mtime_sec = st->st_ctime_sec = raw[2];
}

static long do_stat(const char *path, struct kstat *st)
{
	unsigned long raw[3];
	long r = kpath(K_STAT, path, (long)raw, 0);
	if (r == 0) fill_kstat(st, raw);
	return r;
}

static long do_fstat(long fd, struct kstat *st)
{
	unsigned long raw[3];
	long r = kern(K_FSTAT, fd, (long)raw, 0, 0, 0);
	if (r == 0) fill_kstat(st, raw);
	return r;
}

static long fd_kind(long fd)
{
	unsigned long raw[3];
	long r = kern(K_FSTAT, fd, (long)raw, 0, 0, 0);
	return r < 0 ? r : (long)raw[0];
}

static long do_rw_vec(long n, long fd, const struct iovec *iov, long count)
{
	long total = 0;
	for (long i = 0; i < count; i++) {
		if (!iov[i].iov_len) continue;
		long r = kern(n, fd, (long)iov[i].iov_base, iov[i].iov_len, 0, 0);
		if (r < 0) return total ? total : r;
		total += r;
		if ((size_t)r < iov[i].iov_len) break;
	}
	return total;
}

/* pread / pwrite: not atomic with respect to other users of the offset. */
static long do_rw_at(long n, long fd, long buf, long len, long off)
{
	long cur = kern(K_LSEEK, fd, 0, SEEK_CUR, 0, 0);
	if (cur < 0) return cur;
	long r = kern(K_LSEEK, fd, off, SEEK_SET, 0, 0);
	if (r >= 0) r = kern(n, fd, buf, len, 0, 0);
	kern(K_LSEEK, fd, cur, SEEK_SET, 0, 0);
	return r;
}

struct dirent64_k {
	unsigned long d_ino;
	long d_off;
	unsigned short d_reclen;
	unsigned char d_type;
	char d_name[];
};

/* Kern hands out one entry per call (a kind byte, then the name) and an
 * entry it returns is consumed, so only ask while one surely fits. */
static long do_getdents(long fd, char *buf, long len)
{
	static const unsigned char types[] = {
		[KIND_FILE] = DT_REG, [KIND_DIR] = DT_DIR, [KIND_DEVICE] = DT_CHR, [KIND_PIPE] = DT_FIFO,
	};
	const long biggest = (sizeof(struct dirent64_k) + KERN_MAX_NAME + 1 + 7) & ~7L;
	char entry[1 + KERN_MAX_NAME];
	long used = 0;
	while (len - used >= biggest) {
		long r = kern(K_READDIR, fd, (long)entry, sizeof entry, 0, 0);
		if (r < 0) return used ? used : r;
		if (r == 0) break;
		long name_len = r - 1;
		struct dirent64_k *d = (void *)(buf + used);
		d->d_reclen = (sizeof *d + name_len + 1 + 7) & ~7;
		d->d_ino = used + 1; /* never 0: some programs skip those */
		d->d_off = used + d->d_reclen;
		d->d_type = entry[0] <= KIND_PIPE ? types[(int)entry[0]] : DT_UNKNOWN;
		memcpy(d->d_name, entry + 1, name_len);
		d->d_name[name_len] = 0;
		used += d->d_reclen;
	}
	return used;
}

/* The console is the only terminal. Its termios settings are fixed but for
 * ICANON and ECHO, which are Kern's console modes (TCGETS's struct is
 * musl's struct termios, which is what tcgetattr passes). */
static long do_ioctl(long fd, long req, long arg)
{
	long kind = fd_kind(fd);
	if (kind < 0) return kind;
	if (kind != KIND_DEVICE) return -ENOTTY;
	long mode = kern(K_TTY_MODE, fd, -1, 0, 0, 0);
	if (mode < 0) return mode; /* /dev/null: ENOTTY */
	switch (req) {
	case TIOCGWINSZ: {
		struct winsize *ws = (void *)arg;
		*ws = (struct winsize){ .ws_row = 25, .ws_col = 80 };
		return 0;
	}
	case TCGETS: {
		struct termios *t = (void *)arg;
		memset(t, 0, sizeof *t);
		t->c_iflag = ICRNL;
		t->c_oflag = OPOST | ONLCR;
		t->c_cflag = CS8 | CREAD | B38400;
		t->c_lflag = ISIG | IEXTEN | (mode & TTY_CANONICAL ? ICANON | ECHOE | ECHOK : 0)
		             | (mode & TTY_ECHO ? ECHO : 0);
		t->c_cc[VINTR] = 3;
		t->c_cc[VERASE] = 8;
		t->c_cc[VKILL] = 0x15;
		t->c_cc[VEOF] = 4;
		t->c_cc[VMIN] = 1;
		t->__c_ispeed = t->__c_ospeed = B38400;
		return 0;
	}
	case TCSETS: case TCSETSW: case TCSETSF: {
		const struct termios *t = (const void *)arg;
		mode = (t->c_lflag & ICANON ? TTY_CANONICAL : 0) | (t->c_lflag & ECHO ? TTY_ECHO : 0);
		return kern(K_TTY_MODE, fd, mode, 0, 0, 0) < 0 ? -EINVAL : 0;
	}
	}
	return -EINVAL;
}

static long do_fcntl(long fd, long cmd, long arg)
{
	long kind = fd_kind(fd);
	if (kind < 0) return kind;
	switch (cmd) {
	case F_DUPFD: return kern(K_DUP, fd, 0, 0, 0, 0);
	case F_DUPFD_CLOEXEC: return kern(K_DUP, fd, O_CLOEXEC, 0, 0, 0);
	case F_GETFD: return 0;
	case F_SETFD: return 0; /* Kern can't change O_CLOEXEC after the fact */
	case F_GETFL: return O_RDWR;
	case F_SETFL: return 0;
	case F_GETLK: case F_SETLK: case F_SETLKW: return 0;
	}
	(void)arg;
	return -EINVAL;
}

static long do_pipe(int *fds, long flags)
{
	unsigned long k[2];
	long r = kern(K_PIPE, (long)k, flags & O_CLOEXEC, 0, 0, 0);
	if (r == 0) fds[0] = k[0], fds[1] = k[1];
	return r;
}

static long do_getcwd(char *buf, long size)
{
	if (size < 2) return -ERANGE;
	long n = kern(K_GETCWD, (long)buf, size - 1, 0, 0, 0);
	if (n < 0) return n;
	buf[n] = 0;
	return n + 1;
}

/* -------------------------------------------------------------- processes */

/* Kern: the code in the low 32 bits, or 1 << 32 | signal. Linux: code << 8,
 * or the signal. */
static int wait_status(unsigned long raw)
{
	return raw >> 32 ? (raw & 0x7f) : (raw & 0xff) << 8;
}

/* pid as Linux's: a child, -1 any, 0 our group, -g group g. */
static long do_wait4(long pid, int *status, long options)
{
	unsigned long raw;
	long r = kern(K_WAIT, pid, (long)&raw, options & WNOHANG ? 1 : 0, 0, 0);
	if (r > 0 && status) *status = wait_status(raw);
	return r;
}

/* A NULL-terminated string list as Kern's (pointer, length) pairs. */
static long to_pairs(char *const list[], unsigned long (*pairs)[2], long max)
{
	long n = 0;
	for (; list && list[n]; n++) {
		if (n == max) return -E2BIG;
		pairs[n][0] = (unsigned long)list[n];
		pairs[n][1] = strlen(list[n]);
	}
	return n;
}

static long do_execve(const char *path, char *const argv[], char *const envp[])
{
	unsigned long args[KERN_MAX_ARGS][2], env[KERN_MAX_ENV][2];
	long argc = to_pairs(argv, args, KERN_MAX_ARGS);
	long envc = to_pairs(envp, env, KERN_MAX_ENV);
	if (argc < 0 || envc < 0) return -E2BIG;
	long len = strlen(path);
	return kern6(K_EXEC, (long)path, len, (long)args, argc, (long)env, envc);
}

static long do_uname(struct utsname *u)
{
	memset(u, 0, sizeof *u);
	strcpy(u->sysname, "Kern");
	strcpy(u->nodename, "kern");
	strcpy(u->release, "0");
	strcpy(u->version, "Kern");
	strcpy(u->machine, "x86_64");
	return 0;
}

static long cpu_count(void)
{
	unsigned long info[9] = {0};
	kern(K_SYSINFO, (long)info, 0, 0, 0, 0);
	return info[4] ? info[4] : 1;
}

static long do_getaffinity(long size, unsigned char *mask)
{
	long cpus = cpu_count();
	if (size < 8) return -EINVAL;
	memset(mask, 0, size);
	for (long i = 0; i < cpus && i < size * 8; i++)
		mask[i / 8] |= 1 << (i % 8);
	return 8;
}

/* ---------------------------------------------------------------- signals */

/* The kernel's sigaction layout is Kern's too; Kern takes fewer flags.
 * Every handler gets (signal, siginfo, registers): SA_SIGINFO needs no
 * flag, and the third argument is Kern's register block, not a ucontext. */
struct ksigaction {
	unsigned long handler, flags, restorer, mask;
};

static long do_sigaction(long sig, const struct ksigaction *act, struct ksigaction *old)
{
	struct ksigaction mine;
	if (act) {
		mine = *act;
		mine.flags &= SA_RESTORER | SA_NODEFER | SA_RESETHAND;
		act = &mine;
	}
	return kern(K_SIGACTION, sig, (long)act, (long)old, 0, 0);
}

/* ------------------------------------------------------------------- time */

static long ms_of(const struct timespec *ts)
{
	if (ts->tv_sec < 0 || ts->tv_nsec < 0) return 0;
	return ts->tv_sec * 1000 + (ts->tv_nsec + 999999) / 1000000;
}

static long now_ms(long clock)
{
	return clock == CLOCK_REALTIME || clock == CLOCK_REALTIME_COARSE
		? kern(K_TIME_MS, 0, 0, 0, 0, 0)
		: kern(K_UPTIME_MS, 0, 0, 0, 0, 0);
}

static long do_clock_gettime(long clock, struct timespec *ts)
{
	long ms = now_ms(clock);
	ts->tv_sec = ms / 1000;
	ts->tv_nsec = ms % 1000 * 1000000;
	return 0;
}

static long do_sleep(long clock, long flags, const struct timespec *req, struct timespec *rem)
{
	long ms = ms_of(req);
	if (flags & TIMER_ABSTIME) ms -= now_ms(clock);
	if (ms <= 0) return 0;
	long start = now_ms(CLOCK_MONOTONIC);
	long r = kern(K_SLEEP_MS, ms, 0, 0, 0, 0);
	if (r == -EINTR && rem && !(flags & TIMER_ABSTIME)) {
		long left = ms - (now_ms(CLOCK_MONOTONIC) - start);
		if (left < 0) left = 0;
		*rem = (struct timespec){ .tv_sec = left / 1000, .tv_nsec = left % 1000 * 1000000 };
	}
	return r;
}

/* ------------------------------------------------------------ poll, select */

static long ms_or_forever(const struct timespec *ts)
{
	return ts ? ms_of(ts) : -1;
}

/* Run a wait with `mask` as the signal mask, if there is one. */
static long masked_poll(struct pollfd *fds, long n, long ms, const unsigned long *mask)
{
	unsigned long old;
	if (mask) kern(K_SIGPROCMASK, SIG_SETMASK, (long)mask, (long)&old, 0, 0);
	long r = kern(K_POLL, (long)fds, n, ms, 0, 0);
	if (mask) kern(K_SIGPROCMASK, SIG_SETMASK, (long)&old, 0, 0, 0);
	return r;
}

static long do_select(long n, fd_set *rd, fd_set *wr, fd_set *ex, long ms, const unsigned long *mask)
{
	struct pollfd fds[KERN_MAX_FDS];
	long count = 0, ready = 0;
	if (n < 0) return -EINVAL;
	if (n > FD_SETSIZE) n = FD_SETSIZE;
	for (int fd = 0; fd < n; fd++) {
		short events = (rd && FD_ISSET(fd, rd) ? POLLIN : 0) | (wr && FD_ISSET(fd, wr) ? POLLOUT : 0)
		             | (ex && FD_ISSET(fd, ex) ? POLLPRI : 0);
		if (!events) continue;
		if (fd >= KERN_MAX_FDS) return -EBADF;
		fds[count++] = (struct pollfd){ .fd = fd, .events = events };
	}
	long r = masked_poll(fds, count, ms, mask);
	if (r < 0) return r;
	for (int fd = 0; fd < n; fd++) {
		if (rd) FD_CLR(fd, rd);
		if (wr) FD_CLR(fd, wr);
		if (ex) FD_CLR(fd, ex);
	}
	for (long i = 0; i < count; i++) {
		short got = fds[i].revents, asked = fds[i].events;
		if (got & POLLNVAL) return -EBADF;
		if (asked & POLLIN && got & (POLLIN | POLLHUP | POLLERR)) FD_SET(fds[i].fd, rd), ready++;
		if (asked & POLLOUT && got & (POLLOUT | POLLERR)) FD_SET(fds[i].fd, wr), ready++;
	}
	return ready;
}

static long timeval_ms(const struct timeval *tv)
{
	if (!tv) return -1;
	struct timespec ts = { tv->tv_sec, tv->tv_usec * 1000 };
	return ms_of(&ts);
}

/* --------------------------------------------------------------- futexes */

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_REQUEUE 3
#define FUTEX_CMP_REQUEUE 4
#define FUTEX_CMD_MASK 127

/* FUTEX_WAIT's timeout is relative; Kern's is in milliseconds, 0 for none. */
static long do_futex(volatile int *addr, long op, long val, const struct timespec *timeout)
{
	switch (op & FUTEX_CMD_MASK) {
	case FUTEX_WAIT: {
		long ms = 0;
		if (timeout && !(ms = ms_of(timeout)))
			return *addr == (int)val ? -ETIMEDOUT : -EAGAIN;
		return kern(K_FUTEX_WAIT, (long)addr, (unsigned)val, ms, 0, 0);
	}
	case FUTEX_WAKE:
		return kern(K_FUTEX_WAKE, (long)addr, (unsigned)val, 0, 0, 0);
	case FUTEX_REQUEUE:
	case FUTEX_CMP_REQUEUE:
		/* Wake them all instead of moving them: they all re-check. */
		return kern(K_FUTEX_WAKE, (long)addr, 0x7fffffff, 0, 0, 0);
	}
	return -ENOSYS;
}

/* ------------------------------------------------------------------ table */

hidden long __kern_syscall(long n, long a, long b, long c, long d, long e, long f)
{
	switch (n) {
	/* files */
	case SYS_read: return kern(K_READ, a, b, c, 0, 0);
	case SYS_write: return kern(K_WRITE, a, b, c, 0, 0);
	case SYS_readv: return do_rw_vec(K_READ, a, (void *)b, c);
	case SYS_writev: return do_rw_vec(K_WRITE, a, (void *)b, c);
	case SYS_pread64: return do_rw_at(K_READ, a, b, c, d);
	case SYS_pwrite64: return do_rw_at(K_WRITE, a, b, c, d);
	case SYS_open: return do_open((void *)a, b);
	case SYS_openat: return at_ok(a, (void *)b) ? do_open((void *)b, c) : -ENOSYS;
	case SYS_close: return kern(K_CLOSE, a, 0, 0, 0, 0);
	case SYS_lseek: return kern(K_LSEEK, a, b, c, 0, 0);
	case SYS_stat: case SYS_lstat: return do_stat((void *)a, (void *)b);
	case SYS_fstat: return do_fstat(a, (void *)b);
	case SYS_newfstatat:
		if (d & AT_EMPTY_PATH && !*(char *)b) return do_fstat(a, (void *)c);
		return at_ok(a, (void *)b) ? do_stat((void *)b, (void *)c) : -ENOSYS;
	case SYS_access: return do_stat((void *)a, &(struct kstat){0});
	case SYS_faccessat: case SYS_faccessat2:
		return at_ok(a, (void *)b) ? do_stat((void *)b, &(struct kstat){0}) : -ENOSYS;
	case SYS_readlink: {
		long r = do_stat((void *)a, &(struct kstat){0});
		return r < 0 ? r : -EINVAL; /* exists, and isn't a symbolic link */
	}
	case SYS_readlinkat: {
		if (!at_ok(a, (void *)b)) return -ENOSYS;
		long r = do_stat((void *)b, &(struct kstat){0});
		return r < 0 ? r : -EINVAL;
	}
	case SYS_getdents64: return do_getdents(a, (void *)b, c);
	case SYS_mkdir: return kpath(K_MKDIR, (void *)a, 0, 0);
	case SYS_mkdirat: return at_ok(a, (void *)b) ? kpath(K_MKDIR, (void *)b, 0, 0) : -ENOSYS;
	case SYS_unlink: case SYS_rmdir: return kpath(K_UNLINK, (void *)a, 0, 0);
	case SYS_unlinkat: return at_ok(a, (void *)b) ? kpath(K_UNLINK, (void *)b, 0, 0) : -ENOSYS;
	case SYS_rename: return kern(K_RENAME, a, strlen((void *)a), b, strlen((void *)b), 0);
	case SYS_renameat: case SYS_renameat2:
		if (!at_ok(a, (void *)b) || !at_ok(c, (void *)d)) return -ENOSYS;
		return kern(K_RENAME, b, strlen((void *)b), d, strlen((void *)d), 0);
	case SYS_chdir: return kpath(K_CHDIR, (void *)a, 0, 0);
	case SYS_getcwd: return do_getcwd((void *)a, b);
	case SYS_dup: return kern(K_DUP, a, 0, 0, 0, 0);
	case SYS_dup2: return kern(K_DUP2, a, b, 0, 0, 0);
	case SYS_dup3: return a == b ? -EINVAL : kern(K_DUP2, a, b, 0, 0, 0);
	case SYS_fcntl: return do_fcntl(a, b, c);
	case SYS_pipe: return do_pipe((void *)a, 0);
	case SYS_pipe2: return do_pipe((void *)a, b);
	case SYS_ioctl: return do_ioctl(a, b, c);
	case SYS_poll: return kern(K_POLL, a, b, (int)c, 0, 0);
	case SYS_ppoll: return masked_poll((void *)a, b, ms_or_forever((void *)c), (void *)d);
	case SYS_select: return do_select(a, (void *)b, (void *)c, (void *)d, timeval_ms((void *)e), 0);
	case SYS_pselect6: {
		const unsigned long *mask = f ? *(const unsigned long **)f : 0; /* {mask, size} */
		return do_select(a, (void *)b, (void *)c, (void *)d, ms_or_forever((void *)e), mask);
	}
	case SYS_umask: return 022;
	case SYS_chmod: case SYS_fchmod: case SYS_fchmodat: case SYS_utimensat:
	case SYS_fsync: case SYS_fdatasync: case SYS_sync:
		return 0; /* nothing to change or flush (KFS writes through) */

	/* memory */
	case SYS_brk: return kern(K_BRK, a, 0, 0, 0, 0);
	case SYS_mmap:
		if (!(d & MAP_ANONYMOUS)) return -ENODEV;
		return kern(K_MMAP, a, b, c, MAP_PRIVATE | MAP_ANONYMOUS | (d & MAP_FIXED), 0);
	case SYS_munmap: return kern(K_MUNMAP, a, b, 0, 0, 0);
	case SYS_mprotect: return kern(K_MPROTECT, a, b, c, 0, 0);
	case SYS_madvise: return 0;

	/* processes and threads */
	case SYS_exit: return kern(K_THREAD_EXIT, a, 0, 0, 0, 0);
	case SYS_exit_group: return kern(K_EXIT, a, 0, 0, 0, 0);
	case SYS_getpid: return kern(K_GETPID, 0, 0, 0, 0, 0);
	case SYS_gettid: case SYS_set_tid_address: return kern(K_GETTID, 0, 0, 0, 0, 0);
	case SYS_getppid: return 0; /* Kern doesn't say */
	case SYS_getuid: case SYS_geteuid: case SYS_getgid: case SYS_getegid: return 0;
	case SYS_setpgid: return kern(K_SETPGID, a, b, 0, 0, 0);
	case SYS_wait4: return do_wait4(a, (void *)b, c);
	case SYS_execve: return do_execve((void *)a, (void *)b, (void *)c);
	case SYS_sched_yield: return kern(K_YIELD, 0, 0, 0, 0, 0);
	case SYS_sched_getaffinity: return do_getaffinity(b, (void *)c);
	case SYS_uname: return do_uname((void *)a);
	case SYS_arch_prctl: return a == 0x1002 ? kern(K_SET_FS_BASE, b, 0, 0, 0, 0) : -EINVAL;
	case SYS_set_robust_list: return 0;
	case SYS_futex: return do_futex((void *)a, b, c, (void *)d);

	/* signals */
	case SYS_kill: return b ? kern(K_KILL, a, b, 0, 0, 0) : 0;
	/* Kern can't signal one thread: the process gets it. */
	case SYS_tkill: return kern(K_KILL, kern(K_GETPID, 0, 0, 0, 0, 0), b, 0, 0, 0);
	case SYS_tgkill: return kern(K_KILL, a, c, 0, 0, 0);
	case SYS_rt_sigaction: return do_sigaction(a, (void *)b, (void *)c);
	case SYS_rt_sigprocmask: return kern(K_SIGPROCMASK, a, b, c, 0, 0);
	case SYS_rt_sigsuspend: return kern(K_SIGSUSPEND, *(unsigned long *)a, 0, 0, 0, 0);

	/* time */
	case SYS_clock_gettime: return do_clock_gettime(a, (void *)b);
	case SYS_nanosleep: return do_sleep(CLOCK_MONOTONIC, 0, (void *)a, (void *)b);
	case SYS_clock_nanosleep: return do_sleep(a, b, (void *)c, (void *)d);
	}
	return -ENOSYS;
}
