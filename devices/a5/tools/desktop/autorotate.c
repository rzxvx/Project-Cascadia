/*
 * autorotate.c -- low-overhead accelerometer auto-rotation daemon for Cascadia.
 *
 * Replaces the shell polling loop (which forked sleep 4x/sec continuously even
 * with the screen blanked). Zero forks while idle; pauses polling when the
 * backlight is blanked (bl_power != 0) or rotation lock (/run/rotation-lock)
 * is active; wakes immediately on SIGUSR1 (sent by rotation-lock / p105-keys).
 */
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOCK_PATH "/run/rotation-lock"
#define BL_POWER_PATH "/sys/class/backlight/apple-pmu-wled/bl_power"
#define ROTATE_BIN "/usr/local/bin/rotate"

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_wake = 0;

static void on_stop(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void on_wake(int sig)
{
	(void)sig;
	g_wake = 1;
}

static int read_file_str(const char *path, char *buf, size_t sz)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = read(fd, buf, sz - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	return (int)n;
}

static int read_file_int(const char *path, int *out)
{
	char buf[64];
	char *end = NULL;
	long v;

	if (read_file_str(path, buf, sizeof(buf)) < 0)
		return -1;
	errno = 0;
	v = strtol(buf, &end, 10);
	if (errno || end == buf)
		return -1;
	*out = (int)v;
	return 0;
}

static int write_file_str(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t n;
	size_t len = strlen(s);

	if (fd < 0)
		return -1;
	n = write(fd, s, len);
	close(fd);
	return (n == (ssize_t)len) ? 0 : -1;
}

static int find_accel_dev(char *out, size_t sz)
{
	DIR *d = opendir("/sys/bus/iio/devices");
	struct dirent *e;
	char probe[300];

	if (!d)
		return -1;
	while ((e = readdir(d)) != NULL) {
		if (strncmp(e->d_name, "iio:device", 10) != 0)
			continue;
		snprintf(probe, sizeof(probe), "/sys/bus/iio/devices/%s/in_accel_x_raw", e->d_name);
		if (access(probe, R_OK) == 0) {
			if (snprintf(out, sz, "/sys/bus/iio/devices/%.200s", e->d_name) >= (int)sz) {
				closedir(d);
				return -1;
			}
			closedir(d);
			return 0;
		}
	}
	closedir(d);
	return -1;
}

static void read_mount_matrix(const char *dev, int m[9])
{
	static const int ident[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	const char *names[2] = { "in_accel_mount_matrix", "mount_matrix" };
	char path[300], buf[256];
	int tmp[9];

	memcpy(m, ident, sizeof(ident));
	for (int i = 0; i < 2; i++) {
		snprintf(path, sizeof(path), "%s/%s", dev, names[i]);
		if (read_file_str(path, buf, sizeof(buf)) < 0)
			continue;
		char *p = buf;
		int count = 0;
		while (*p && count < 9) {
			while (*p && (isspace((unsigned char)*p) || *p == ',' || *p == ';'))
				p++;
			if (!*p)
				break;
			char *end = NULL;
			long v = strtol(p, &end, 10);
			if (end == p || (v != -1 && v != 0 && v != 1)) {
				count = -1;
				break;
			}
			tmp[count++] = (int)v;
			p = end;
		}
		if (count == 9) {
			memcpy(m, tmp, sizeof(tmp));
			return;
		}
		fprintf(stderr, "autorotate: mount matrix invalid; using identity\n");
		return;
	}
}

static int get_compositor_pid(void)
{
	const char *env = getenv("LABWC_PID");
	if (env && *env) {
		int pid = atoi(env);
		if (pid > 0)
			return pid;
	}
	const char *disp = getenv("DISPLAY");
	if (!disp || !*disp)
		disp = ":0";
	const char *colon = strchr(disp, ':');
	if (!colon)
		return -1;
	int dnum = atoi(colon + 1);
	char lockfile[64];
	int pid = -1;
	snprintf(lockfile, sizeof(lockfile), "/tmp/.X%d-lock", dnum);
	if (read_file_int(lockfile, &pid) == 0 && pid > 0)
		return pid;
	return -1;
}

static void sleep_ms(int ms)
{
	struct timespec req;
	req.tv_sec = ms / 1000;
	req.tv_nsec = (ms % 1000) * 1000000L;
	nanosleep(&req, NULL);
}

static int get_current_rotation(char *out, size_t sz)
{
	FILE *fp = popen(ROTATE_BIN, "r");
	if (!fp)
		return -1;
	if (!fgets(out, (int)sz, fp)) {
		pclose(fp);
		return -1;
	}
	if (pclose(fp) != 0)
		return -1;
	size_t n = strlen(out);
	while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r'))
		out[--n] = '\0';
	return n ? 0 : -1;
}

static int screen_blanked(void)
{
	int power;
	return read_file_int(BL_POWER_PATH, &power) == 0 && power != 0;
}

static int apply_rotation(const char *orient)
{
	char cur[32];
	int st;
	pid_t pid;

	if (get_current_rotation(cur, sizeof(cur)) != 0)
		return -1;
	if (strcmp(cur, orient) == 0)
		return 0;
	/* The lock or screen state may have changed during the query. */
	if (g_stop || g_wake || access(LOCK_PATH, F_OK) == 0 || screen_blanked())
		return -1;
	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		execl(ROTATE_BIN, "rotate", orient, (char *)NULL);
		_exit(127);
	}
	while (waitpid(pid, &st, 0) < 0) {
		if (errno != EINTR)
			return -1;
	}
	return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}

int main(void)
{
	char dev[256], path_x[300], path_y[300], path_z[300], path_freq[300], pidf[64];
	int m[9];
	int xpid, oldpid = 0;

	if (find_accel_dev(dev, sizeof(dev)) < 0) {
		fprintf(stderr, "autorotate: no accelerometer (no IIO device with in_accel_x_raw)\n");
		return 1;
	}
	xpid = get_compositor_pid();
	if (xpid <= 0) {
		fprintf(stderr, "autorotate: no labwc (LABWC_PID) or X server\n");
		return 1;
	}

	snprintf(pidf, sizeof(pidf), "/run/autorotate-%d.pid", xpid);
	if (read_file_int(pidf, &oldpid) == 0 && oldpid > 0 && oldpid != (int)getpid() &&
	    kill(oldpid, 0) == 0) {
		fprintf(stderr, "autorotate: running already (%d)\n", oldpid);
		return 0;
	}
	{
		char mypid[32];
		snprintf(mypid, sizeof(mypid), "%d\n", (int)getpid());
		int fd = open(pidf, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
		if (fd >= 0) {
			ssize_t wr = write(fd, mypid, strlen(mypid));
			(void)wr;
			close(fd);
		}
	}

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_stop;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	sa.sa_handler = on_wake;
	sigaction(SIGUSR1, &sa, NULL);

	snprintf(path_freq, sizeof(path_freq), "%s/sampling_frequency", dev);
	if (write_file_str(path_freq, "100\n") < 0)
		fprintf(stderr, "autorotate: cannot set %s; reads may be slow\n", path_freq);

	read_mount_matrix(dev, m);
	snprintf(path_x, sizeof(path_x), "%s/in_accel_x_raw", dev);
	snprintf(path_y, sizeof(path_y), "%s/in_accel_y_raw", dev);
	snprintf(path_z, sizeof(path_z), "%s/in_accel_z_raw", dev);

	const char *seen = "";
	const char *last = "";
	enum { RETRY_MIN = 3, RETRY_MAX = 16 * RETRY_MIN };
	int retry = 0, delay = RETRY_MIN;

	while (!g_stop && kill(xpid, 0) == 0) {
		if (g_wake) {
			g_wake = 0;
			seen = last = "";
		}

		/* Require two fresh samples after blanking or rotation lock. */
		if (screen_blanked()) {
			seen = last = "";
			sleep_ms(2000);
			continue;
		}
		if (access(LOCK_PATH, F_OK) == 0) {
			seen = last = "";
			sleep_ms(1000);
			continue;
		}

		int rx, ry, rz;
		if (read_file_int(path_x, &rx) < 0 ||
		    read_file_int(path_y, &ry) < 0 ||
		    read_file_int(path_z, &rz) < 0) {
			last = "";
			sleep_ms(1000);
			continue;
		}

		long long X = ((long long)m[0] * rx + (long long)m[1] * ry + (long long)m[2] * rz) / 16;
		long long Y = ((long long)m[3] * rx + (long long)m[4] * ry + (long long)m[5] * rz) / 16;
		long long Z = ((long long)m[6] * rx + (long long)m[7] * ry + (long long)m[8] * rz) / 16;
		long long ax = X < 0 ? -X : X;
		long long ay = Y < 0 ? -Y : Y;
		const char *o = "";

		if (4 * (X * X + Y * Y) >= (X * X + Y * Y + Z * Z)) {
			if (3 * ax < 2 * ay)
				o = (Y > 0) ? "normal" : "inverted";
			else if (3 * ay < 2 * ax)
				o = (X < 0) ? "left" : "right";
		}

		if (strcmp(o, last) != 0) {
			retry = 0;
			delay = RETRY_MIN;
		} else if (retry > 0) {
			retry--;
		} else if (o[0] && strcmp(o, seen) != 0) {
			if (apply_rotation(o) == 0) {
				seen = o;
			} else {
				/* At 3 Hz retry after 1, 2, 4, 8, then 16 seconds.
				 * A different pose starts a fresh two-sample check. */
				seen = "";
				retry = delay - 1;
				if (delay < RETRY_MAX)
					delay *= 2;
			}
		}
		last = o;
		sleep_ms(333);
	}

	unlink(pidf);
	return 0;
}
