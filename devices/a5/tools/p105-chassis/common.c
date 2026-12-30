/* p105-chassis: what the parts share (chassis.h) */
#include "chassis.h"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

int rd_int(const char *f)
{
	char b[16] = "";
	int fd = open(f, O_RDONLY), n;

	if (fd < 0)
		return -1;
	n = read(fd, b, sizeof(b) - 1);
	close(fd);
	return n > 0 ? atoi(b) : -1;
}

void wr_int(const char *f, int v)
{
	char b[16];
	int fd = open(f, O_WRONLY);

	if (fd < 0)
		return;
	snprintf(b, sizeof(b), "%d\n", v);
	if (write(fd, b, strlen(b)) < 0)
		perror(f);
	close(fd);
}

int has_bit(const unsigned long *b, int n)
{
	return (b[n / (8 * sizeof(long))] >> (n % (8 * sizeof(long)))) & 1;
}

/* the first event device that answers PRED */
int find(int (*pred)(int fd), char *path, size_t len)
{
	DIR *d = opendir("/dev/input");
	struct dirent *e;
	int fd = -1;

	while (d && (e = readdir(d))) {
		if (strncmp(e->d_name, "event", 5))
			continue;
		snprintf(path, len, "/dev/input/%s", e->d_name);
		fd = open(path, O_RDONLY);
		if (fd >= 0 && pred(fd))
			break;
		if (fd >= 0)
			close(fd);
		fd = -1;
	}
	if (d)
		closedir(d);
	return fd;
}

int is_buttons(int fd)
{
	char name[64] = "";

	ioctl(fd, EVIOCGNAME(sizeof(name)), name);
	return !strcmp(name, "gpio-keys");
}

/* Send sig to every process whose /proc/<pid>/comm matches target; returns count. */
int signal_comm(const char *target, int sig)
{
	DIR *d = opendir("/proc");
	struct dirent *e;
	int sent = 0;

	while (d && (e = readdir(d))) {
		char path[300], comm[32] = "";
		int fd, n;

		if (e->d_name[0] < '0' || e->d_name[0] > '9')
			continue;
		snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		n = read(fd, comm, sizeof(comm) - 1);
		close(fd);
		if (n > 0 && comm[n - 1] == '\n')
			comm[n - 1] = 0;
		if (!strcmp(comm, target) && !kill(atoi(e->d_name), sig))
			sent++;
	}
	if (d)
		closedir(d);
	return sent;
}

int64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}
