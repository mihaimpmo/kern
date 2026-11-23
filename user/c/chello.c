/* chello: a C program on Kern, through musl. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	printf("Hello from C on Kern! (pid %d)\n", getpid());
	for (int i = 1; i < argc; i++)
		printf("  argv[%d] = \"%s\"\n", i, argv[i]);
	char *copy = strdup("malloc works too");
	puts(copy);
	free(copy);
	return 0;
}
