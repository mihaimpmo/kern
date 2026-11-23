/* ctest: checks the C library (musl on Kern's system calls). selftest runs
 * it; the exit code is the number of failed checks. Other modes:
 *
 *   ctest exec PROGRAM ARGS...   execv() PROGRAM (it should not return)
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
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

int main(int argc, char **argv)
{
	if (argc >= 3 && !strcmp(argv[1], "exec")) {
		execv(argv[2], argv + 2);
		return 100 + errno;
	}
	formatting();
	memory();
	files();
	process();
	timing();
	tls();
	printf("  c: %d checks, %d failed\n", run, failed);
	return failed;
}
