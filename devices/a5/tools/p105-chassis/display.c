/* p105-chassis: the screen's turn -- put back after suspend to RAM, and the
 * rotation lock (Home held) */
#include "chassis.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define LOCK "/run/rotation-lock"

int read_rotation(void)
{
	char buf[32] = "";
	int fd = open(ROT_FILE, O_RDONLY | O_CLOEXEC), n;

	if (fd < 0)
		return 0;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return 0;
	if (!strncmp(buf, "left", 4))
		return 90;
	if (!strncmp(buf, "inverted", 8))
		return 180;
	if (!strncmp(buf, "right", 5))
		return 270;
	return 0;
}

/* After suspend to RAM the desktop (labwc) has its output back unturned:
 * the display went away under it for the sleep.  The turn it had is in
 * ROT_FILE; it is put back at once, and checked every half second for
 * 10 s (labwc may turn it again as the output comes back). */
void rotation_again(void)
{
	pid_t c = fork();

	if (c == 0) {
		if (fork() == 0) {
			setsid();
			setenv("XDG_RUNTIME_DIR", "/tmp/xdg-0", 0);
			setenv("WAYLAND_DISPLAY", "wayland-0", 0);
			execl("/bin/sh", "sh", "-c",
			      "for i in $(seq 20); do r=$(cat " ROT_FILE " 2>/dev/null); "
			      "[ -n \"$r\" ] || exit 0; "
			      "[ \"$(/usr/local/bin/rotate)\" = \"$r\" ] || "
			      "{ /usr/local/bin/rotate \"$r\" && echo \"p105-chassis: the screen turned $r again\" >&2; }; "
			      "sleep 0.5; done",
			      (char *)NULL);
			_exit(127);
		}
		_exit(0);
	}
	if (c > 0)
		waitpid(c, NULL, 0);
}

/*
 * The rotation lock turned over.  autorotate shows it on the panel, but
 * Home is held without looking there: the backlight dips once for on,
 * twice for off (not with the screen off).
 */
void rotation_lock(int off, int max)
{
	int on = access(LOCK, F_OK) != 0, level = rd_int(BL "brightness"), fd;

	if (on) {
		fd = open(LOCK, O_WRONLY | O_CREAT, 0644);
		if (fd >= 0)
			close(fd);
	} else {
		unlink(LOCK);
	}
	fprintf(stderr, "rotation lock %s\n", on ? "on" : "off");
	signal_comm("waybar", SIGRTMIN + 8);
	signal_comm("autorotate", SIGUSR1);
	if (off || max <= 0 || level <= 0)
		return;
	for (int i = 0; i < (on ? 1 : 2); i++) {
		wr_int(BL "brightness", level / 4 > 0 ? level / 4 : 1);
		usleep(120000);
		wr_int(BL "brightness", level);
		usleep(120000);
	}
}
