/* ctest: checks the C library (musl on Kern's system calls). selftest runs
 * it; the exit code is the number of failed checks. Other modes, which the
 * checks start as child processes:
 *
 *   ctest exec PROGRAM ARGS...   execv() PROGRAM (it should not return)
 *   ctest exit N                 exit with code N
 *   ctest sleep MS               sleep, then exit with code 0
 *   ctest cwd                    print the working directory
 *   ctest env NAME               print environment variable NAME
 *   ctest execenv                execve "ctest env KERN_X" with KERN_X set
 *   ctest raise SIG              raise signal SIG, then exit with code 0
 *   ctest mask                   exit with code 1 if SIGUSR2 is blocked
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <semaphore.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int failed, run;

#define CHECK(name, cond) check(name, !!(cond), #cond)

static void check(const char *name, int ok, const char *expr)
{
	run++;
	if (ok) {
		printf("  c: ok %d - %s\n", run, name);
	} else {
		failed++;
		printf("\x1b[91m  c: not ok %d - %s: %s (errno %d: %s)\x1b[0m\n", run, name, expr, errno, strerror(errno));
	}
}

static long ms_now(clockid_t clock)
{
	struct timespec ts;
	clock_gettime(clock, &ts);
	return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int compare_ints(const void *a, const void *b)
{
	return *(const int *)a - *(const int *)b;
}

static void formatting(void)
{
	char buf[128];
	snprintf(buf, sizeof buf, "%d %s %5.2f %x %c %lu", -42, "str", 3.14159, 255, 'k', 1ul << 40);
	CHECK("printf formats", !strcmp(buf, "-42 str  3.14 ff k 1099511627776"));
	CHECK("strtol and atof", strtol("-0x1f", NULL, 16) == -31 && atof("2.5e3") == 2500.0);
	int v[] = {5, 3, 9, 1, 7};
	qsort(v, 5, sizeof v[0], compare_ints);
	CHECK("qsort", v[0] == 1 && v[2] == 5 && v[4] == 9);
	struct utsname u;
	CHECK("uname says Kern", uname(&u) == 0 && !strcmp(u.sysname, "Kern"));
}

static void memory(void)
{
	char *small = malloc(100), *big = malloc(10 << 20);
	CHECK("malloc small and big", small && big);
	if (small && big) {
		memset(big, 0xab, 10 << 20);
		CHECK("big allocation is usable", (unsigned char)big[(10 << 20) - 1] == 0xab);
	}
	free(small);
	free(big);
	int *z = calloc(1000, sizeof *z);
	int zero = 1;
	for (int i = 0; z && i < 1000; i++) zero &= z[i] == 0;
	CHECK("calloc zeroes", z && zero);
	int *grown = realloc(z, 100000 * sizeof *z);
	CHECK("realloc keeps contents", grown && grown[999] == 0);
	free(grown);
	void *m = mmap(0, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK("mmap anonymous", m != MAP_FAILED && munmap(m, 1 << 20) == 0);
	void *f = mmap(0, 4096, PROT_READ, MAP_PRIVATE, 0, 0);
	CHECK("mmap of a file is refused", f == MAP_FAILED && errno == ENODEV);
}

static void files(void)
{
	const char *path = "/tmp/ctest.txt";
	FILE *f = fopen(path, "w");
	CHECK("fopen for writing", f);
	if (!f) return;
	for (int i = 0; i < 1000; i++) fprintf(f, "line %d\n", i);
	CHECK("fclose", fclose(f) == 0);

	struct stat st;
	CHECK("stat a file", stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 8890);
	f = fopen(path, "r");
	char line[64] = "";
	int lines = 0;
	while (f && fgets(line, sizeof line, f)) lines++;
	CHECK("read it back line by line", lines == 1000 && !strcmp(line, "line 999\n"));
	CHECK("fseek and ftell", f && fseek(f, 5, SEEK_SET) == 0 && ftell(f) == 5 && fgetc(f) == '0');
	if (f) fclose(f);

	int fd = open(path, O_RDONLY);
	char c[4];
	CHECK("pread doesn't move the offset", fd >= 0 && pread(fd, c, 4, 7) == 4 && !memcmp(c, "line", 4) && lseek(fd, 0, SEEK_CUR) == 0);
	CHECK("fstat", fstat(fd, &st) == 0 && st.st_size == 8890);
	close(fd);

	errno = 0;
	CHECK("open of a missing file is ENOENT", open("/tmp/no/such", O_RDONLY) < 0 && errno == ENOENT);
	CHECK("access", access(path, R_OK) == 0 && access("/tmp/nope", F_OK) < 0);
	CHECK("rename", rename(path, "/tmp/ctest2.txt") == 0 && stat("/tmp/ctest2.txt", &st) == 0);
	CHECK("unlink", unlink("/tmp/ctest2.txt") == 0 && stat("/tmp/ctest2.txt", &st) < 0 && errno == ENOENT);

	CHECK("mkdir and rmdir", mkdir("/tmp/cdir", 0755) == 0 && stat("/tmp/cdir", &st) == 0 && S_ISDIR(st.st_mode) && rmdir("/tmp/cdir") == 0);
	char cwd[256];
	CHECK("chdir and getcwd", chdir("/bin") == 0 && getcwd(cwd, sizeof cwd) && !strcmp(cwd, "/bin") && chdir("/") == 0);

	DIR *d = opendir("/bin");
	int seen = 0, entries = 0;
	struct dirent *e;
	while (d && (e = readdir(d))) {
		entries++;
		seen += !strcmp(e->d_name, "ctest") && e->d_type == DT_REG;
		seen += !strcmp(e->d_name, "selftest");
	}
	CHECK("readdir lists /bin", d && seen == 2 && entries > 10);
	if (d) closedir(d);

	int p[2];
	char msg[6] = "";
	CHECK("pipe", pipe(p) == 0 && write(p[1], "hello", 5) == 5 && read(p[0], msg, 5) == 5 && !strcmp(msg, "hello"));
	close(p[0]);
	close(p[1]);
	CHECK("a file is not a terminal", (fd = open("/bin/ctest", O_RDONLY)) >= 0 && !isatty(fd));
	close(fd);
}

static volatile sig_atomic_t caught;
static void on_signal(int sig)
{
	caught = sig;
}

static void process(void)
{
	CHECK("getpid", getpid() > 1);
	errno = 0;
	CHECK("fork fails with ENOSYS", fork() < 0 && errno == ENOSYS);

	signal(SIGUSR1, on_signal);
	raise(SIGUSR1);
	CHECK("signal handler runs", caught == SIGUSR1);
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	caught = 0;
	signal(SIGUSR2, on_signal);
	sigprocmask(SIG_BLOCK, &set, NULL);
	raise(SIGUSR2);
	int held = caught == 0;
	sigprocmask(SIG_UNBLOCK, &set, NULL);
	CHECK("sigprocmask holds a signal back", held && caught == SIGUSR2);
}

static void timing(void)
{
	CHECK("time is after 2020", time(NULL) > 1577836800);
	long t0 = ms_now(CLOCK_MONOTONIC);
	struct timespec ts = {0, 30 * 1000000};
	nanosleep(&ts, NULL);
	long slept = ms_now(CLOCK_MONOTONIC) - t0;
	CHECK("nanosleep sleeps", slept >= 30 && slept < 200);
	usleep(1000);
}

static __thread int tls_value = 42;
static __thread char tls_zero[64];

static void tls(void)
{
	CHECK("thread-local storage is initialised", tls_value == 42 && tls_zero[63] == 0);
	tls_value++;
	CHECK("thread-local storage is writable", tls_value == 43);
	CHECK("errno is per thread storage", (errno = 7, errno == 7));
}

/* ------------------------------------------------------------- threads */

static void *give_back(void *arg)
{
	return (char *)arg + 1;
}

static pthread_mutex_t counter_lock = PTHREAD_MUTEX_INITIALIZER;
static long counter;

static void *count_up(void *arg)
{
	for (long i = 0; i < (long)arg; i++) {
		pthread_mutex_lock(&counter_lock);
		counter++;
		pthread_mutex_unlock(&counter_lock);
	}
	return 0;
}

/* A one-slot queue between a producer and a consumer. */
static pthread_mutex_t slot_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t slot_changed = PTHREAD_COND_INITIALIZER;
static int slot, slot_full;
#define ITEMS 2000

static void *produce(void *arg)
{
	(void)arg;
	for (int i = 1; i <= ITEMS; i++) {
		pthread_mutex_lock(&slot_lock);
		while (slot_full) pthread_cond_wait(&slot_changed, &slot_lock);
		slot = i;
		slot_full = 1;
		pthread_cond_broadcast(&slot_changed);
		pthread_mutex_unlock(&slot_lock);
	}
	return 0;
}

static void *tls_thread(void *arg)
{
	(void)arg;
	int fresh = tls_value == 42 && tls_zero[0] == 0;
	tls_value = 1000;
	tls_zero[0] = 1;
	errno = 99;
	return (void *)(long)(fresh && tls_value == 1000 && errno == 99);
}

static sem_t detached_done;
static void *detached(void *arg)
{
	(void)arg;
	sem_post(&detached_done);
	return 0;
}

static pthread_once_t once = PTHREAD_ONCE_INIT;
static int once_runs;
static void run_once(void)
{
	once_runs++;
}
static void *call_once(void *arg)
{
	(void)arg;
	pthread_once(&once, run_once);
	return 0;
}

static void threads(void)
{
	pthread_t t;
	void *ret = 0;
	char base[2];
	CHECK("pthread_create and join", pthread_create(&t, 0, give_back, base) == 0 && pthread_join(t, &ret) == 0 && ret == base + 1);

	enum { N = 4, EACH = 20000 };
	pthread_t ts[N];
	int made = 0;
	for (int i = 0; i < N; i++) made += pthread_create(&ts[i], 0, count_up, (void *)(long)EACH) == 0;
	for (int i = 0; i < made; i++) pthread_join(ts[i], 0);
	CHECK("a mutex keeps 4 threads' counts", made == N && counter == N * EACH);

	pthread_t producer;
	long sum = 0, expect = (long)ITEMS * (ITEMS + 1) / 2;
	int ok = pthread_create(&producer, 0, produce, 0) == 0;
	for (int i = 0; ok && i < ITEMS; i++) {
		pthread_mutex_lock(&slot_lock);
		while (!slot_full) pthread_cond_wait(&slot_changed, &slot_lock);
		sum += slot;
		slot_full = 0;
		pthread_cond_broadcast(&slot_changed);
		pthread_mutex_unlock(&slot_lock);
	}
	if (ok) pthread_join(producer, 0);
	CHECK("condition variables hand over every item", ok && sum == expect);

	struct timespec until;
	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_nsec += 50 * 1000000;
	if (until.tv_nsec >= 1000000000) until.tv_sec++, until.tv_nsec -= 1000000000;
	long t0 = ms_now(CLOCK_MONOTONIC);
	pthread_mutex_lock(&slot_lock);
	int r = pthread_cond_timedwait(&slot_changed, &slot_lock, &until);
	pthread_mutex_unlock(&slot_lock);
	long waited = ms_now(CLOCK_MONOTONIC) - t0;
	CHECK("pthread_cond_timedwait times out", r == ETIMEDOUT && waited >= 40 && waited < 500);

	sem_t sem;
	sem_init(&sem, 0, 0);
	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_nsec += 20 * 1000000;
	if (until.tv_nsec >= 1000000000) until.tv_sec++, until.tv_nsec -= 1000000000;
	errno = 0;
	CHECK("sem_timedwait times out", sem_timedwait(&sem, &until) < 0 && errno == ETIMEDOUT);
	sem_post(&sem);
	CHECK("sem_post then sem_wait", sem_wait(&sem) == 0);

	ret = 0;
	tls_value = 7;
	CHECK("each thread has its own TLS and errno",
	      pthread_create(&t, 0, tls_thread, 0) == 0 && pthread_join(t, &ret) == 0 && ret == (void *)1 && tls_value == 7);

	sem_init(&detached_done, 0, 0);
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	CHECK("a detached thread runs", pthread_create(&t, &attr, detached, 0) == 0 && sem_wait(&detached_done) == 0);
	pthread_attr_destroy(&attr);

	made = 0;
	for (int i = 0; i < N; i++) made += pthread_create(&ts[i], 0, call_once, 0) == 0;
	for (int i = 0; i < made; i++) pthread_join(ts[i], 0);
	CHECK("pthread_once runs once", made == N && once_runs == 1);
	CHECK("pthread_self and pthread_equal", pthread_equal(pthread_self(), pthread_self()) && !pthread_equal(pthread_self(), ts[0]));
}

/* ---------------------------------------------------------- cancellation */

static int cancel_pipe[2];
static sem_t cancel_ready;
static pthread_mutex_t cancel_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cancel_never = PTHREAD_COND_INITIALIZER;
static volatile int cleaned_up, survived;

static void *block_in_read(void *arg)
{
	char c;
	(void)arg;
	sem_post(&cancel_ready);
	read(cancel_pipe[0], &c, 1);
	return 0;
}

static void *block_in_sleep(void *arg)
{
	(void)arg;
	sem_post(&cancel_ready);
	sleep(100);
	return 0;
}

static void unlock_and_note(void *arg)
{
	pthread_mutex_unlock(arg);
	cleaned_up = 1;
}

static void *block_in_cond_wait(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&cancel_lock);
	pthread_cleanup_push(unlock_and_note, &cancel_lock);
	sem_post(&cancel_ready);
	for (;;) pthread_cond_wait(&cancel_never, &cancel_lock);
	pthread_cleanup_pop(1);
	return 0;
}

static void *cancel_later(void *arg)
{
	(void)arg;
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, 0);
	sem_post(&cancel_ready);
	usleep(50000); /* cancelled meanwhile; may end early, with EINTR */
	survived = 1;
	pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, 0);
	pthread_testcancel();
	return 0;
}

static void *spin_until_cancelled(void *arg)
{
	(void)arg;
	sem_post(&cancel_ready);
	for (;;) pthread_testcancel();
	return 0;
}

/* Start `fn`, cancel it once it says it's ready (plus a moment, to let it
 * block), and join it: whether it ended cancelled, in under a second. */
static int cancelled(void *(*fn)(void *))
{
	pthread_t t;
	void *ret = 0;
	if (pthread_create(&t, 0, fn, 0)) return 0;
	sem_wait(&cancel_ready);
	usleep(20000);
	long t0 = ms_now(CLOCK_MONOTONIC);
	pthread_cancel(t);
	pthread_join(t, &ret);
	return ret == PTHREAD_CANCELED && ms_now(CLOCK_MONOTONIC) - t0 < 1000;
}

static void on_usr1(int sig)
{
	(void)sig;
}

static void *signal_later(void *arg)
{
	(void)arg;
	usleep(30000);
	kill(getpid(), SIGUSR1);
	return 0;
}

static void cancellation(void)
{
	sem_init(&cancel_ready, 0, 0);
	pipe(cancel_pipe);
	CHECK("pthread_cancel: a thread blocked in read", cancelled(block_in_read));
	CHECK("pthread_cancel: a thread blocked in sleep", cancelled(block_in_sleep));
	CHECK("pthread_cancel: a thread in pthread_cond_wait runs its cleanup",
	      cancelled(block_in_cond_wait) && cleaned_up && pthread_mutex_trylock(&cancel_lock) == 0);
	pthread_mutex_unlock(&cancel_lock);
	CHECK("pthread_cancel waits while cancellation is disabled", cancelled(cancel_later) && survived);
	CHECK("pthread_cancel: a thread at pthread_testcancel", cancelled(spin_until_cancelled));
	close(cancel_pipe[0]);
	close(cancel_pipe[1]);

	/* A signal cuts nanosleep short, with the time left. */
	struct sigaction sa = {.sa_handler = on_usr1}, old;
	sigaction(SIGUSR1, &sa, &old);
	sigset_t usr1, saved;
	sigemptyset(&usr1);
	sigaddset(&usr1, SIGUSR1);
	pthread_t t;
	pthread_sigmask(SIG_BLOCK, &usr1, &saved);   /* the new thread blocks it... */
	pthread_create(&t, 0, signal_later, 0);
	pthread_sigmask(SIG_SETMASK, &saved, 0);    /* ...so it comes here */
	struct timespec req = {.tv_sec = 2}, rem = {0};
	int r = nanosleep(&req, &rem);
	int e = errno;
	pthread_join(t, 0);
	sigaction(SIGUSR1, &old, 0);
	CHECK("a signal cuts nanosleep short, with the time left",
	      r == -1 && e == EINTR && rem.tv_sec >= 1 && rem.tv_sec < 2);
}

/* ------------------------------------------------------------ processes */

/* Read what's left in `fd` into buf (NUL-terminated). */
static void read_all(int fd, char *buf, size_t size)
{
	size_t got = 0;
	ssize_t n;
	while (got + 1 < size && (n = read(fd, buf + got, size - 1 - got)) > 0) got += n;
	buf[got] = 0;
}

static int spawned_status(pid_t pid)
{
	int status = -1;
	return waitpid(pid, &status, 0) == pid ? status : -1;
}

static void spawning(void)
{
	pid_t pid = 0;
	int r = posix_spawn(&pid, "/bin/ctest", 0, 0, (char *[]){"ctest", "exit", "7", 0}, 0);
	int status = r ? -1 : spawned_status(pid);
	CHECK("posix_spawn and waitpid", r == 0 && pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 7);

	r = posix_spawn(&pid, "/bin/no-such-program", 0, 0, (char *[]){"x", 0}, 0);
	CHECK("posix_spawn of a missing program is ENOENT", r == ENOENT);

	/* stdout into a pipe (made close-on-exec, as popen does) */
	int p[2];
	char out[256] = "";
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	r = pipe2(p, O_CLOEXEC);
	posix_spawn_file_actions_adddup2(&fa, p[1], 1);
	r = r ? r : posix_spawnp(&pid, "echo", &fa, 0, (char *[]){"echo", "through", "a", "pipe", 0}, 0);
	close(p[1]);
	if (!r) read_all(p[0], out, sizeof out);
	close(p[0]);
	status = r ? -1 : spawned_status(pid);
	CHECK("posix_spawnp with stdout on a pipe", r == 0 && status == 0 && !strcmp(out, "through a pipe\n"));
	posix_spawn_file_actions_destroy(&fa);

	/* open and chdir actions; the child prints its working directory */
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 1, "/tmp/spawned.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
	posix_spawn_file_actions_addchdir_np(&fa, "/bin");
	r = posix_spawn(&pid, "/bin/ctest", &fa, 0, (char *[]){"ctest", "cwd", 0}, 0);
	status = r ? -1 : spawned_status(pid);
	posix_spawn_file_actions_destroy(&fa);
	int fd = open("/tmp/spawned.txt", O_RDONLY);
	out[0] = 0;
	if (fd >= 0) read_all(fd, out, sizeof out), close(fd);
	unlink("/tmp/spawned.txt");
	char cwd[64] = "";
	CHECK("file actions open a file and change directory",
	      r == 0 && status == 0 && !strcmp(out, "/bin\n") && getcwd(cwd, sizeof cwd) && !strcmp(cwd, "/"));

	/* closed descriptors stay closed in the child */
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addclose(&fa, 1);
	r = posix_spawnp(&pid, "echo", &fa, 0, (char *[]){"echo", "lost", 0}, 0);
	status = r ? -1 : spawned_status(pid);
	posix_spawn_file_actions_destroy(&fa);
	CHECK("a close action leaves stdout closed", r == 0 && WIFEXITED(status));

	r = posix_spawn(&pid, "/bin/ctest", 0, 0, (char *[]){"ctest", "sleep", "100", 0}, 0);
	int early = r ? -2 : waitpid(pid, &status, WNOHANG);
	pid_t any = r ? -1 : wait(&status);
	CHECK("waitpid with WNOHANG, then wait for any child", r == 0 && early == 0 && any == pid && WIFEXITED(status));
	errno = 0;
	CHECK("wait without children is ECHILD", wait(&status) < 0 && errno == ECHILD);

	status = system("ctest exit 3");
	CHECK("system() runs a command through sh", WIFEXITED(status) && WEXITSTATUS(status) == 3);
	status = system("no-such-command");
	CHECK("system() of a missing command is 127", WIFEXITED(status) && WEXITSTATUS(status) == 127);

	FILE *f = popen("echo popen | wc -w", "r");
	char line[64] = "";
	if (f) fgets(line, sizeof line, f);
	CHECK("popen reads a pipeline's output", f && strstr(line, "1") && pclose(f) == 0);
}

/* -------------------------------------------- environment and inheritance */

extern char **environ;

/* Run ctest with `argv` and `envp`, its stdout into `out`; the wait status. */
static int capture(char *const argv[], char *const envp[], const posix_spawnattr_t *attr, char *out, size_t size)
{
	int p[2];
	pid_t pid;
	posix_spawn_file_actions_t fa;
	out[0] = 0;
	if (pipe2(p, O_CLOEXEC)) return -1;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, p[1], 1);
	int r = posix_spawn(&pid, "/bin/ctest", &fa, attr, argv, envp);
	posix_spawn_file_actions_destroy(&fa);
	close(p[1]);
	if (!r) read_all(p[0], out, size);
	close(p[0]);
	return r ? -1 : spawned_status(pid);
}

static int run_ctest(char *const argv[], const posix_spawnattr_t *attr)
{
	pid_t pid;
	return posix_spawn(&pid, "/bin/ctest", 0, attr, argv, environ) ? -1 : spawned_status(pid);
}

static void environment(void)
{
	char out[256];
	CHECK("setenv and getenv", setenv("KERN_VAR", "inherited", 1) == 0 && !strcmp(getenv("KERN_VAR"), "inherited"));
	int status = capture((char *[]){"ctest", "env", "KERN_VAR", 0}, environ, 0, out, sizeof out);
	CHECK("posix_spawn passes the environment", status == 0 && !strcmp(out, "inherited\n"));
	status = capture((char *[]){"ctest", "env", "KERN_VAR", 0}, (char *[]){"A=1", 0}, 0, out, sizeof out);
	CHECK("a spawned child gets the environment it is given", status == 0 && !strcmp(out, "(unset)\n"));
	status = capture((char *[]){"ctest", "execenv", 0}, environ, 0, out, sizeof out);
	CHECK("execve passes the environment", status == 0 && !strcmp(out, "from-exec\n"));
	unsetenv("KERN_VAR");
}

static void inheritance(void)
{
	char *raise_usr1[] = {"ctest", "raise", "10", 0};
	posix_spawnattr_t attr;
	sigset_t set;

	signal(SIGUSR1, SIG_IGN);
	int status = run_ctest(raise_usr1, 0);
	CHECK("a spawned child keeps ignoring what its parent ignores", status == 0);
	posix_spawnattr_init(&attr);
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	posix_spawnattr_setsigdefault(&attr, &set);
	posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF);
	status = run_ctest(raise_usr1, &attr);
	CHECK("POSIX_SPAWN_SETSIGDEF resets it", WIFSIGNALED(status) && WTERMSIG(status) == SIGUSR1);
	posix_spawnattr_destroy(&attr);
	signal(SIGUSR1, on_signal);
	status = run_ctest(raise_usr1, 0);
	CHECK("a handled signal starts at the default", WIFSIGNALED(status) && WTERMSIG(status) == SIGUSR1);
	signal(SIGUSR1, SIG_DFL);

	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	sigprocmask(SIG_BLOCK, &set, 0);
	status = run_ctest((char *[]){"ctest", "mask", 0}, 0);
	posix_spawnattr_init(&attr);
	sigemptyset(&set);
	posix_spawnattr_setsigmask(&attr, &set);
	posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK);
	int unmasked = run_ctest((char *[]){"ctest", "mask", 0}, &attr);
	posix_spawnattr_destroy(&attr);
	sigaddset(&set, SIGUSR2);
	sigprocmask(SIG_UNBLOCK, &set, 0);
	CHECK("the signal mask is inherited, or set", WIFEXITED(status) && WEXITSTATUS(status) == 1 && unmasked == 0);
}

static void group_waits(void)
{
	posix_spawnattr_t attr;
	pid_t first = 0, second = 0, third = 0;
	posix_spawnattr_init(&attr);
	posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
	posix_spawnattr_setpgroup(&attr, 0);
	posix_spawn(&first, "/bin/ctest", 0, &attr, (char *[]){"ctest", "exit", "1", 0}, environ);
	posix_spawnattr_setpgroup(&attr, first);
	posix_spawn(&second, "/bin/ctest", 0, &attr, (char *[]){"ctest", "sleep", "30", 0}, environ);
	posix_spawnattr_destroy(&attr);
	posix_spawn(&third, "/bin/ctest", 0, 0, (char *[]){"ctest", "exit", "3", 0}, environ);
	int status;
	pid_t a = waitpid(-first, &status, 0), b = waitpid(-first, &status, 0);
	errno = 0;
	pid_t none = waitpid(-first, &status, 0);
	int none_errno = errno;
	pid_t mine = waitpid(0, &status, 0);
	CHECK("waitpid on a process group",
	      first > 0 && second > 0 && a + b == first + second && a != b && none < 0 && none_errno == ECHILD);
	CHECK("waitpid(0) waits for our own group", third > 0 && mine == third && WEXITSTATUS(status) == 3);
}

/* ------------------------------------------------------------- siginfo */

static volatile int info_pid, info_code, info_status;
static void *volatile info_addr;
static sigjmp_buf after_fault;

static void on_info(int sig, siginfo_t *si, void *ctx)
{
	(void)sig, (void)ctx;
	info_pid = si->si_pid;
	info_code = si->si_code;
	info_status = si->si_status;
}

static void on_fault(int sig, siginfo_t *si, void *ctx)
{
	(void)sig, (void)ctx;
	info_addr = si->si_addr;
	info_code = si->si_code;
	siglongjmp(after_fault, 1);
}

static void siginfo(void)
{
	struct sigaction sa = { .sa_sigaction = on_info, .sa_flags = SA_SIGINFO };
	sigaction(SIGUSR1, &sa, 0);
	kill(getpid(), SIGUSR1);
	CHECK("siginfo says who sent a signal", info_pid == getpid() && info_code == SI_USER);
	signal(SIGUSR1, SIG_DFL);

	sigaction(SIGCHLD, &sa, 0);
	pid_t pid = 0;
	int status = -1;
	posix_spawn(&pid, "/bin/ctest", 0, 0, (char *[]){"ctest", "exit", "5", 0}, environ);
	if (pid > 0) waitpid(pid, &status, 0);
	CHECK("SIGCHLD's siginfo has the child and its status", pid > 0 && info_pid == pid && info_code == CLD_EXITED && info_status == 5);
	signal(SIGCHLD, SIG_DFL);

	struct sigaction segv = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO };
	sigaction(SIGSEGV, &segv, 0);
	info_addr = 0;
	if (!sigsetjmp(after_fault, 1)) *(volatile int *)0x1234 = 1;
	CHECK("SIGSEGV's siginfo has the faulting address", info_addr == (void *)0x1234 && info_code == SEGV_MAPERR);
	signal(SIGSEGV, SIG_DFL);
}

/* ------------------------------------------------------- poll and select */

static int poll_fd;
static void *write_later(void *arg)
{
	(void)arg;
	usleep(20000);
	write(poll_fd, "x", 1);
	return 0;
}

static void polling(void)
{
	int p[2];
	if (pipe(p)) {
		CHECK("pipe for poll", 0);
		return;
	}
	struct pollfd fds[2] = {{.fd = p[0], .events = POLLIN}, {.fd = p[1], .events = POLLOUT}};
	CHECK("poll: an empty pipe is writable, not readable", poll(fds, 2, 0) == 1 && fds[0].revents == 0 && fds[1].revents == POLLOUT);

	long t0 = ms_now(CLOCK_MONOTONIC);
	int r = poll(fds, 1, 30);
	long waited = ms_now(CLOCK_MONOTONIC) - t0;
	CHECK("poll times out", r == 0 && waited >= 30 && waited < 500);

	pthread_t writer;
	poll_fd = p[1];
	t0 = ms_now(CLOCK_MONOTONIC);
	int made = pthread_create(&writer, 0, write_later, 0) == 0;
	r = poll(fds, 1, 5000);
	waited = ms_now(CLOCK_MONOTONIC) - t0;
	if (made) pthread_join(writer, 0);
	CHECK("poll wakes when data arrives", made && r == 1 && fds[0].revents & POLLIN && waited < 2000);

	fd_set rd;
	FD_ZERO(&rd);
	FD_SET(p[0], &rd);
	struct timeval now = {0, 0};
	CHECK("select sees a readable pipe", select(p[0] + 1, &rd, 0, 0, &now) == 1 && FD_ISSET(p[0], &rd));
	char c;
	read(p[0], &c, 1);
	FD_SET(p[0], &rd);
	struct timeval short_wait = {0, 20000};
	CHECK("select times out on an empty pipe", select(p[0] + 1, &rd, 0, 0, &short_wait) == 0 && !FD_ISSET(p[0], &rd));

	close(p[1]);
	CHECK("poll reports a closed write end", poll(fds, 1, 0) == 1 && fds[0].revents & POLLHUP);
	close(p[0]);
	struct pollfd bad = {.fd = 50, .events = POLLIN};
	CHECK("poll on a closed descriptor is POLLNVAL", poll(&bad, 1, 0) == 1 && bad.revents == POLLNVAL);
}

/* ---------------------------------------------------------- the terminal */

static void terminal(void)
{
	struct termios t, raw, now;
	int con = open("/dev/console", O_RDWR), null = open("/dev/null", O_RDWR);
	CHECK("the console is a terminal, /dev/null isn't", isatty(con) && !isatty(null) && errno == ENOTTY);
	CHECK("tcgetattr: canonical, with echo", !tcgetattr(con, &t) && (t.c_lflag & (ICANON | ECHO)) == (ICANON | ECHO)
	      && t.c_cc[VEOF] == 4);
	raw = t;
	cfmakeraw(&raw);
	CHECK("tcsetattr to raw mode", !tcsetattr(con, TCSANOW, &raw) && !tcgetattr(con, &now) && !(now.c_lflag & (ICANON | ECHO)));
	CHECK("tcsetattr back", !tcsetattr(con, TCSANOW, &t) && !tcgetattr(con, &now) && (now.c_lflag & ICANON));
	close(con);
	close(null);
}

int main(int argc, char **argv)
{
	if (argc >= 3 && !strcmp(argv[1], "exec")) {
		execv(argv[2], argv + 2);
		return 100 + errno;
	}
	if (argc == 3 && !strcmp(argv[1], "exit")) return atoi(argv[2]);
	if (argc == 3 && !strcmp(argv[1], "sleep")) return usleep(atoi(argv[2]) * 1000);
	if (argc == 3 && !strcmp(argv[1], "env")) {
		const char *v = getenv(argv[2]);
		puts(v ? v : "(unset)");
		return 0;
	}
	if (argc == 2 && !strcmp(argv[1], "execenv")) {
		execve("/bin/ctest", (char *[]){"ctest", "env", "KERN_X", 0}, (char *[]){"KERN_X=from-exec", 0});
		return 100;
	}
	if (argc == 3 && !strcmp(argv[1], "raise")) return raise(atoi(argv[2])) ? 2 : 0;
	if (argc == 2 && !strcmp(argv[1], "mask")) {
		sigset_t set;
		sigprocmask(SIG_BLOCK, 0, &set);
		return sigismember(&set, SIGUSR2);
	}
	if (argc == 2 && !strcmp(argv[1], "cwd")) {
		char cwd[256];
		puts(getcwd(cwd, sizeof cwd) ? cwd : "?");
		return 0;
	}
	formatting();
	memory();
	files();
	process();
	timing();
	tls();
	threads();
	cancellation();
	spawning();
	environment();
	inheritance();
	group_waits();
	siginfo();
	polling();
	terminal();
	printf("  c: %d checks, %d failed\n", run, failed);
	return failed;
}
