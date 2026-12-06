/* gmem -- read or write the GPU's address space through apple-sgx/mem with
 * 64-bit offsets (busybox dd cannot seek past 2 GB: GPU addresses 0x80000000
 * and up fail with "File too large").
 *   gmem w VA FILE      write FILE at GPU address VA
 *   gmem r VA LEN FILE  read LEN bytes at VA into FILE ("-" = stdout) */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MEM "/sys/kernel/debug/apple-sgx/mem"

int main(int argc, char **argv)
{
	static char buf[1 << 16];
	unsigned long long va;
	int fd, out, w;
	long long n, left;

	if (argc < 4 || (strcmp(argv[1], "w") && strcmp(argv[1], "r")) ||
	    (argv[1][0] == 'r' && argc < 5)) {
		fprintf(stderr, "usage: gmem w VA FILE | gmem r VA LEN FILE\n");
		return 2;
	}
	w = argv[1][0] == 'w';
	va = strtoull(argv[2], NULL, 0);
	fd = open(MEM, w ? O_WRONLY : O_RDONLY);
	if (fd < 0) {
		perror(MEM);
		return 1;
	}
	if (w) {
		int in = open(argv[3], O_RDONLY);

		if (in < 0) {
			perror(argv[3]);
			return 1;
		}
		while ((n = read(in, buf, sizeof(buf))) > 0) {
			if (pwrite(fd, buf, n, va) != n) {
				perror("pwrite");
				return 1;
			}
			va += n;
		}
		return 0;
	}
	left = strtoll(argv[3], NULL, 0);
	out = strcmp(argv[4], "-") ? open(argv[4], O_WRONLY | O_CREAT | O_TRUNC, 0644) : 1;
	while (left > 0) {
		n = pread(fd, buf, left < (long long)sizeof(buf) ? left : sizeof(buf), va);
		if (n <= 0) {
			perror("pread");
			return 1;
		}
		if (write(out, buf, n) != n)
			return 1;
		va += n;
		left -= n;
	}
	return 0;
}
