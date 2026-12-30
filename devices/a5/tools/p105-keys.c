/*
 * p105-keys -- what the iPad's buttons do.
 *
 *   side switch        what the volume buttons set: the speakers' volume, or,
 *                      switched the other way, the backlight
 *   volume up / down   one step louder / quieter, 16 steps of 4 dB, set
 *                      through the ALSA control device's ioctls: on the
 *                      iPad mini both amps ("Left/Right Speaker Volume" on
 *                      the iPadMini card), -48 dB to +12 dB and below the
 *                      first, off; on the iPad 2 the CS42L63's master
 *                      ("Master Playback Volume" on the iPad2 card, iOS's
 *                      0-62 in dB below full), -60 dB to 0 dB and below the
 *                      first, -62 dB.  Or the backlight brighter / dimmer
 *                      in 32 steps (the PMU's current DAC is exponential
 *                      already, so equal steps look equal).  Held: keeps going
 *   hold               screen off / on; while it is off the touchscreen is
 *                      grabbed, so a finger on the dark glass types nothing.
 *                      The volume still works with the screen off.  The
 *                      press that woke the iPad from suspend to RAM (the
 *                      count in SOC_SLEEPS went up) only ever turns it on
 *   home, held 0.8 s   the rotation lock on / off (/run/rotation-lock, the
 *                      file tools/desktop/autorotate.sh obeys): the
 *                      backlight dips once for on, twice for off
 *   home, 3 presses    task-killer's window (a way out of a program that
 *                      holds the screen): each press within 0.8 s of the one
 *                      before; task-killer gets SIGUSR1, or is started with
 *                      its window open if it is not running
 *
 * It takes the buttons (gpio-keys) for itself with EVIOCGRAB, so nothing else
 * acts on them -- a desktop session would otherwise offer to shut down on Hold.
 * Started by stage 2; the backlight is /sys/class/backlight/apple-pmu-wled.
 *
 * Built static by ./cascadia a5 build (like z2-boot): one C file, no libraries.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <stdint.h>
#include <sound/asound.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BL "/sys/class/backlight/apple-pmu-wled/"
/* arch/arm/mach-apple/pm.c: how many times the SoC really slept */
#define SOC_SLEEPS "/sys/module/apple_pm/parameters/soc_sleeps"
#define BITS(n) (((n) + 8 * sizeof(long) - 1) / (8 * sizeof(long)))

static int rd_int(const char *f)
{
	char b[16] = "";
	int fd = open(f, O_RDONLY), n;

	if (fd < 0)
		return -1;
	n = read(fd, b, sizeof(b) - 1);
	close(fd);
	return n > 0 ? atoi(b) : -1;
}

static void wr_int(const char *f, int v)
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

static int has_bit(const unsigned long *b, int n)
{
	return (b[n / (8 * sizeof(long))] >> (n % (8 * sizeof(long)))) & 1;
}

/* the first event device that answers PRED */
static int find(int (*pred)(int fd), char *path, size_t len)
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

static int is_buttons(int fd)
{
	char name[64] = "";

	ioctl(fd, EVIOCGNAME(sizeof(name)), name);
	return !strcmp(name, "gpio-keys");
}

static int is_touch(int fd)
{
	unsigned long abs[BITS(ABS_CNT)] = { 0 };

	ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs);
	return has_bit(abs, ABS_MT_POSITION_X);
}

#define STEP 64		/* of 0..2047; 64 is about 1 nit, the bottom */

#define LOCK "/run/rotation-lock"
#define HOME_HOLD_MS 800
#define HOME_TAPS 3		/* presses of Home that open task-killer's window */
#define HOME_TAP_GAP_MS 800	/* each within this of the one before */
#define TASK_KILLER "/usr/local/bin/task-killer"

/* Send sig to every process whose /proc/<pid>/comm matches target; returns count. */
static int signal_comm(const char *target, int sig)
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

static int open_uinput_home(void)
{
	struct uinput_setup usetup;
	int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0)
		return -1;
	if (ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 ||
	    ioctl(fd, UI_SET_KEYBIT, KEY_HOMEPAGE) < 0) {
		close(fd);
		return -1;
	}
	/* Advertise basic keyboard keys so udev/libinput sets ID_INPUT_KEYBOARD=1 */
	for (int k = KEY_ESC; k <= KEY_Z; k++)
		ioctl(fd, UI_SET_KEYBIT, k);
	memset(&usetup, 0, sizeof(usetup));
	usetup.id.bustype = BUS_VIRTUAL;
	snprintf(usetup.name, sizeof(usetup.name), "p105-home-key");
	if (ioctl(fd, UI_DEV_SETUP, &usetup) < 0 ||
	    ioctl(fd, UI_DEV_CREATE) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void emit_home_key(int ufd)
{
	struct input_event ev[2];

	/* Dismiss launcher menu & hide on-screen keyboard if open */
	signal_comm("fuzzel", SIGTERM);
	signal_comm("wvkbd-mobintl", SIGUSR1);
	if (ufd < 0)
		return;
	memset(ev, 0, sizeof(ev));
	ev[0].type = EV_KEY;
	ev[0].code = KEY_HOMEPAGE;
	ev[0].value = 1;
	ev[1].type = EV_SYN;
	ev[1].code = SYN_REPORT;
	ev[1].value = 0;
	if (write(ufd, ev, sizeof(ev)) < 0)
		return;
	ev[0].value = 0;
	if (write(ufd, ev, sizeof(ev)) < 0)
		return;
}

static int open_touch_nonblock(struct input_absinfo *ax, struct input_absinfo *ay)
{
	char tpath[300];
	int fd = find(is_touch, tpath, sizeof(tpath));

	if (fd >= 0) {
		int fl = fcntl(fd, F_GETFL, 0);
		if (fl >= 0)
			fcntl(fd, F_SETFL, fl | O_NONBLOCK);
		memset(ax, 0, sizeof(*ax));
		memset(ay, 0, sizeof(*ay));
		if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), ax) < 0 || ax->maximum <= ax->minimum) {
			ax->minimum = 0;
			ax->maximum = 4096;
		}
		if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), ay) < 0 || ay->maximum <= ay->minimum) {
			ay->minimum = 0;
			ay->maximum = 4096;
		}
	}
	return fd;
}

#define ROT_FILE "/run/cascadia-rotation"
#define TS_NSLOTS 10
#define SWIPE_EDGE_Y 900	/* bottom 10% of screen (0..1000) */
#define SWIPE_DIST_Y 65		/* >= 6.5% upward travel triggers OSK */
#define SWIPE_MAX_MS 600

struct ts_slot {
	int id;
	int x, y;
	int down;
};

struct ts_swipe {
	struct ts_slot slots[TS_NSLOTS];
	int cur_slot;
	int track_slot;
	int rot;
	int start_x, start_y;
	int64_t start_ms;
	int fired;
};

static int read_rotation(void)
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

static void ts_reset(struct ts_swipe *sw)
{
	for (int i = 0; i < TS_NSLOTS; i++) {
		sw->slots[i].id = -1;
		sw->slots[i].down = 0;
	}
	sw->cur_slot = 0;
	sw->track_slot = -1;
	sw->fired = 0;
}

static void ts_to_screen(const struct ts_slot *s, const struct input_absinfo *ax,
			 const struct input_absinfo *ay, int rot, int *ox, int *oy)
{
	int u = (int)(((int64_t)(s->x - ax->minimum) * 1000LL) / (ax->maximum - ax->minimum));
	int v = (int)(((int64_t)(s->y - ay->minimum) * 1000LL) / (ay->maximum - ay->minimum));

	if (u < 0) u = 0;
	if (u > 1000) u = 1000;
	if (v < 0) v = 0;
	if (v > 1000) v = 1000;
	switch (rot) {
	case 90:  *ox = 1000 - v; *oy = u;        break;
	case 180: *ox = 1000 - u; *oy = 1000 - v; break;
	case 270: *ox = v;        *oy = 1000 - u; break;
	default:  *ox = u;        *oy = v;        break;
	}
}

/*
 * Suspend to RAM's settings: /etc/cascadia/sleep.conf, which the build makes
 * from this iPad's own device tree (scripts/sleep-conf.py), one module
 * parameter a line ("apple_pm.spin_ms=60000" is /sys/module/apple_pm/
 * parameters/spin_ms).  Applied once at start; the last line makes LLB's
 * sleep token.  With every line taken, Hold on a lit screen suspends to RAM;
 * without the file (another board, an old build) it only puts the screen
 * out, as before.
 */
#define SLEEP_CONF "/etc/cascadia/sleep.conf"

static int sleep_conf_apply(void)
{
	FILE *f = fopen(SLEEP_CONF, "r");
	char line[1024], path[1200];
	int n = 0, bad = 0;

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		char *eq, *dot, *v;
		int fd;

		line[strcspn(line, "\r\n")] = 0;
		if (!line[0] || line[0] == '#')
			continue;
		eq = strchr(line, '=');
		dot = strchr(line, '.');
		if (!eq || !dot || dot > eq) {
			fprintf(stderr, "sleep: %s: what is \"%s\"?\n", SLEEP_CONF, line);
			bad++;
			continue;
		}
		*eq = 0;
		*dot = 0;
		v = eq + 1;
		snprintf(path, sizeof(path), "/sys/module/%s/parameters/%s", line, dot + 1);
		fd = open(path, O_WRONLY);
		if (fd < 0 || write(fd, v, strlen(v)) != (ssize_t)strlen(v)) {
			fprintf(stderr, "sleep: %s.%s=%s: %m\n", line, dot + 1, v);
			bad++;
		} else {
			n++;
		}
		if (fd >= 0)
			close(fd);
	}
	fclose(f);
	fprintf(stderr, "sleep: %d settings from %s%s\n", n, SLEEP_CONF,
		bad ? ", some refused: Hold only puts the screen out" : "; Hold suspends to RAM");
	return n > 0 && !bad;
}

/* in a child: the write returns only after the wake, and this loop must
 * be there to hear the wake press */
static void suspend_to_ram(void)
{
	pid_t c = fork();

	if (c == 0) {
		if (fork() == 0) {
			int fd = open("/sys/power/state", O_WRONLY);

			if (fd < 0 || write(fd, "mem", 3) != 3)
				fprintf(stderr, "sleep: suspend to RAM refused: %m\n");
			_exit(0);
		}
		_exit(0);
	}
	if (c > 0)
		waitpid(c, NULL, 0);
}

/* After suspend to RAM the desktop (labwc) has its output back unturned:
 * the display went away under it for the sleep.  The turn it had is in
 * ROT_FILE; it is put back at once, and checked every half second for
 * 10 s (labwc may turn it again as the output comes back). */
static void rotation_again(void)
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
			      "{ /usr/local/bin/rotate \"$r\" && echo \"p105-keys: the screen turned $r again\" >&2; }; "
			      "sleep 0.5; done",
			      (char *)NULL);
			_exit(127);
		}
		_exit(0);
	}
	if (c > 0)
		waitpid(c, NULL, 0);
}

static void show_osk(void)
{
	if (signal_comm("wvkbd-mobintl", SIGUSR2) > 0)
		return;
	if (access("/usr/local/bin/kbd-toggle", X_OK) == 0) {
		pid_t c = fork();

		if (c == 0) {
			if (fork() == 0) {
				setsid();
				setenv("XDG_RUNTIME_DIR", "/tmp/xdg-0", 0);
				setenv("WAYLAND_DISPLAY", "wayland-0", 0);
				execl("/usr/local/bin/kbd-toggle", "kbd-toggle", (char *)NULL);
			}
			_exit(0);
		}
		if (c > 0)
			waitpid(c, NULL, 0);
	}
}

static void ts_frame(struct ts_swipe *sw, const struct input_absinfo *ax,
		     const struct input_absinfo *ay, int64_t now)
{
	int active_cnt = 0;

	for (int i = 0; i < TS_NSLOTS; i++) {
		if (sw->slots[i].id >= 0)
			active_cnt++;
	}

	if (active_cnt > 1) {
		sw->track_slot = -1;
	} else if (active_cnt == 1) {
		for (int i = 0; i < TS_NSLOTS; i++) {
			struct ts_slot *s = &sw->slots[i];

			if (s->id < 0)
				continue;
			if (!s->down) {
				int sx, sy;

				sw->rot = read_rotation();
				ts_to_screen(s, ax, ay, sw->rot, &sx, &sy);
				if (sy >= SWIPE_EDGE_Y) {
					sw->track_slot = i;
					sw->start_x = sx;
					sw->start_y = sy;
					sw->start_ms = now;
					sw->fired = 0;
				} else {
					sw->track_slot = -1;
				}
			} else if (sw->track_slot == i && !sw->fired) {
				int sx, sy, dy, dx;

				if (now - sw->start_ms > SWIPE_MAX_MS) {
					sw->track_slot = -1;
				} else {
					ts_to_screen(s, ax, ay, sw->rot, &sx, &sy);
					dy = sw->start_y - sy;
					dx = sx > sw->start_x ? sx - sw->start_x : sw->start_x - sx;
					if (dy >= SWIPE_DIST_Y && dy * 2 > dx * 3) {
						sw->fired = 1;
						show_osk();
						fprintf(stderr, "touch: bottom swipe up -> show keyboard\n");
					}
				}
			}
		}
	} else {
		sw->track_slot = -1;
		sw->fired = 0;
	}

	for (int i = 0; i < TS_NSLOTS; i++)
		sw->slots[i].down = (sw->slots[i].id >= 0);
}

static void ts_feed(struct ts_swipe *sw, const struct input_event *e,
		    const struct input_absinfo *ax, const struct input_absinfo *ay,
		    int64_t now, int off)
{
	if (off) {
		if (sw->track_slot >= 0)
			ts_reset(sw);
		return;
	}
	if (e->type == EV_SYN) {
		if (e->code == SYN_REPORT)
			ts_frame(sw, ax, ay, now);
		else if (e->code == SYN_DROPPED)
			ts_reset(sw);
	} else if (e->type == EV_ABS) {
		struct ts_slot *s = &sw->slots[sw->cur_slot];

		switch (e->code) {
		case ABS_MT_SLOT:
			sw->cur_slot = (e->value >= 0 && e->value < TS_NSLOTS) ? e->value : 0;
			break;
		case ABS_MT_TRACKING_ID:
			s->id = e->value;
			break;
		case ABS_MT_POSITION_X:
			s->x = e->value;
			break;
		case ABS_MT_POSITION_Y:
			s->y = e->value;
			break;
		}
	}
}

/* task-killer's window: SIGUSR1 to the running one, or one started with it
 * open */
static void task_killer(void)
{
	int sent = signal_comm("task-killer", SIGUSR1);
	if (!sent && !access(TASK_KILLER, X_OK)) {
		pid_t c = fork();

		if (c == 0) {
			if (fork() == 0) {
				setsid();
				execl(TASK_KILLER, "task-killer", "--show", (char *)NULL);
			}
			_exit(0);
		}
		if (c > 0)
			waitpid(c, NULL, 0);
	}
	fprintf(stderr, "home x%d: task-killer %s\n", HOME_TAPS, sent ? "signalled" : "started");
}

static int64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/*
 * The rotation lock turned over.  autorotate shows it on the panel, but
 * Home is held without looking there: the backlight dips once for on,
 * twice for off (not with the screen off).
 */
static void rotation_lock(int off, int max)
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

/*
 * The side switch's state (SW_MUTE_DEVICE) in which the volume buttons set
 * the backlight; in the other they set the speakers.  1 is the switch's
 * pin pulled low: the position iOS calls "mute", orange showing.
 */
#define SWITCH_BACKLIGHT 1

#define VOL_STEPS 16	/* both iPads: 16 steps of 4 dB, as iOS's buttons */

/*
 * Each iPad's speakers, as its card's controls take them: step 1 is base,
 * each next step `unit` louder, and below step 1 the control's 0.
 *   iPad mini 1: both amps, 0.5 dB a unit, 204 = 0 dB, 228 = +12 dB, 0 = -102 dB
 *                (two CS35L19, sound/soc/codecs/cs35l19.c, on the iPadMini card)
 *   iPad 2:      the CS42L63's master, iOS's units: 62 = 0 dB, 1 dB a unit,
 *                0 = -62 dB (sound/soc/codecs/cs42l63.c on the iPad2 card)
 */
static const struct speakers {
	const char *card;
	const char *ctls[2];
	long base, unit;
} SPEAKERS[] = {
	{ "iPadMini", { "Left Speaker Volume", "Right Speaker Volume" }, 204 - 96, 8 },
	{ "iPad2", { "Master Playback Volume", NULL }, 62 - 60, 4 },
};

/* the control device of a card in SPEAKERS, or -1 */
static int sound_ctl(const struct speakers **sp)
{
	char path[32];

	for (int i = 0; i < 8; i++) {
		struct snd_ctl_card_info info = { 0 };
		int fd;

		snprintf(path, sizeof(path), "/dev/snd/controlC%d", i);
		fd = open(path, O_RDWR);
		if (fd < 0)
			continue;
		if (!ioctl(fd, SNDRV_CTL_IOCTL_CARD_INFO, &info))
			for (unsigned k = 0; k < sizeof(SPEAKERS) / sizeof(*SPEAKERS); k++)
				if (!strcmp((char *)info.id, SPEAKERS[k].card)) {
					*sp = &SPEAKERS[k];
					return fd;
				}
		close(fd);
	}
	return -1;
}

static int vol_get(int fd, const char *name, long *v)
{
	struct snd_ctl_elem_value e = { 0 };

	e.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	strncpy((char *)e.id.name, name, sizeof(e.id.name) - 1);
	if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &e))
		return -1;
	*v = e.value.integer.value[0];
	return 0;
}

static void vol_set(int fd, const char *name, long v)
{
	struct snd_ctl_elem_value e = { 0 };

	e.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	strncpy((char *)e.id.name, name, sizeof(e.id.name) - 1);
	e.value.integer.value[0] = v;
	if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &e))
		perror(name);
}

/*
 * The speakers' level across reboots: the codec comes up at its driver's
 * default (180 of 228 on the iPad mini, -12 dB -- loud), so the level the
 * buttons last set is kept in VOL_FILE and put back when p105-keys starts
 * (once the card is there: it may come after us).
 */
#define VOL_FILE "/etc/cascadia-volume"

static void vol_save(long v)
{
	FILE *f = fopen(VOL_FILE ".new", "w");

	if (!f)
		return;
	fprintf(f, "%ld\n", v);
	if (fclose(f) == 0)
		rename(VOL_FILE ".new", VOL_FILE);
}

/* 1: done (put back, or nothing saved); 0: no card yet */
static int vol_restore(void)
{
	const struct speakers *sp = NULL;
	FILE *f = fopen(VOL_FILE, "r");
	long v;
	int fd;

	if (!f)
		return 1;
	if (fscanf(f, "%ld", &v) != 1 || v < 0) {
		fclose(f);
		return 1;
	}
	fclose(f);
	fd = sound_ctl(&sp);
	if (fd < 0)
		return 0;
	for (unsigned i = 0; i < sizeof(sp->ctls) / sizeof(*sp->ctls) && sp->ctls[i]; i++)
		vol_set(fd, sp->ctls[i], v);
	close(fd);
	fprintf(stderr, "volume: %ld again (%s)\n", v, VOL_FILE);
	return 1;
}

/*
 * One step up or down on the 0..VOL_STEPS scale (0 = the control's bottom,
 * 1 = its base, each next 4 dB louder), from the first control's level; a
 * level between two steps (set by amixer, say) goes to the nearer one in the
 * button's direction.
 */
static void vol_step(int up)
{
	const struct speakers *sp = NULL;
	int fd = sound_ctl(&sp), k;
	long v;

	if (fd < 0) {
		fprintf(stderr, "volume %s: no speakers card (", up ? "up" : "down");
		for (unsigned i = 0; i < sizeof(SPEAKERS) / sizeof(*SPEAKERS); i++)
			fprintf(stderr, "%s%s", i ? ", " : "", SPEAKERS[i].card);
		fprintf(stderr, ")\n");
		return;
	}
	if (!vol_get(fd, sp->ctls[0], &v)) {
		if (v < sp->base)
			k = up ? 1 : 0;
		else {
			k = (v - sp->base) / sp->unit + 1;	/* the step at or below */
			if (up)
				k++;
			else if ((v - sp->base) % sp->unit == 0)
				k--;
		}
		k = k < 0 ? 0 : k > VOL_STEPS ? VOL_STEPS : k;
		v = k ? sp->base + sp->unit * (k - 1) : 0;
		for (unsigned i = 0; i < sizeof(sp->ctls) / sizeof(*sp->ctls) && sp->ctls[i]; i++)
			vol_set(fd, sp->ctls[i], v);
		fprintf(stderr, "volume %s: step %d of %d (%s %ld)\n", up ? "up" : "down",
			k, VOL_STEPS, sp->card, v);
		vol_save(v);
	} else {
		fprintf(stderr, "volume %s: %s has no \"%s\"\n", up ? "up" : "down", sp->card, sp->ctls[0]);
	}
	close(fd);
}

int main(void)
{
	char path[300];
	struct input_event ev;
	struct input_absinfo tsx = { 0 }, tsy = { 0 };
	struct ts_swipe tswipe;
	unsigned long sw[BITS(SW_CNT)] = { 0 };
	int keys, touch = -1, uhome = -1, max, level, off = 0, backlight_mode;
	int sleeps = rd_int(SOC_SLEEPS), n;	/* -1 without suspend to RAM */
	int vol_tries = 30;	/* every 2 s for a minute, until the card is there */
	int64_t home = 0;	/* when Home went down, while it is held and has not acted */
	int64_t last_tap = 0;	/* when Home last went down */
	int64_t woke_ms = 0;	/* when the iPad last woke from suspend to RAM */
	int home_sleeps = sleeps;	/* the sleep count Home last saw */
	int taps = 0;		/* presses of it in a row, each within HOME_TAP_GAP_MS */
	int can_sleep = sleep_conf_apply();

	ts_reset(&tswipe);
	uhome = open_uinput_home();
	if (uhome < 0)
		fprintf(stderr, "p105-keys: uinput unavailable (short Home tap will not notify compositor): %m\n");

	for (int tries = 0; (keys = find(is_buttons, path, sizeof(path))) < 0; tries++) {
		if (tries == 30) {
			fprintf(stderr, "p105-keys: no gpio-keys device\n");
			return 1;
		}
		sleep(1);
	}
	if (ioctl(keys, EVIOCGRAB, 1))
		/* another p105-keys has them: this one would see nothing */
		fprintf(stderr, "p105-keys: the buttons are taken (another p105-keys?): %m\n");
	ioctl(keys, EVIOCGSW(sizeof(sw)), sw);
	backlight_mode = has_bit(sw, SW_MUTE_DEVICE) == SWITCH_BACKLIGHT;
	fprintf(stderr, "side switch %d: the buttons set the %s\n",
		has_bit(sw, SW_MUTE_DEVICE), backlight_mode ? "backlight" : "volume");
	max = rd_int(BL "max_brightness");
	level = rd_int(BL "brightness");
	if (max <= 0 || level < 0)
		fprintf(stderr, "p105-keys: no backlight at " BL "\n");

	touch = open_touch_nonblock(&tsx, &tsy);
	for (;;) {
		struct pollfd pfds[2];
		int nfds = 1, timeout = -1, r;
		int64_t now = now_ms();

		pfds[0].fd = keys;
		pfds[0].events = POLLIN;
		if (touch >= 0) {
			pfds[1].fd = touch;
			pfds[1].events = POLLIN;
			nfds = 2;
		} else {
			timeout = 5000;
		}
		if (vol_tries > 0) {
			if (vol_restore())
				vol_tries = 0;
			else if (--vol_tries > 0 && (timeout < 0 || timeout > 2000))
				timeout = 2000;
		}
		if (home) {
			int64_t left = home + HOME_HOLD_MS - now;
			if (left < 0) left = 0;
			if (timeout < 0 || left < timeout) timeout = (int)left;
		}
		r = poll(pfds, nfds, timeout);
		if (r < 0)
			continue;
		now = now_ms();
		if (touch < 0) {
			touch = open_touch_nonblock(&tsx, &tsy);
			if (touch >= 0) {
				ts_reset(&tswipe);
				if (off)
					ioctl(touch, EVIOCGRAB, 1);
			}
		}
		if (home && now >= home + HOME_HOLD_MS) {
			rotation_lock(off, max);
			home = 0;
		}
		if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLERR | POLLHUP))) {
			struct input_event tev[32];
			ssize_t n;

			while ((n = read(touch, tev, sizeof(tev))) > 0) {
				int cnt = (int)(n / (ssize_t)sizeof(tev[0]));
				for (int i = 0; i < cnt; i++)
					ts_feed(&tswipe, &tev[i], &tsx, &tsy, now, off);
			}
			if (n < 0 && errno != EAGAIN && errno != EINTR) {
				close(touch);
				touch = -1;
				ts_reset(&tswipe);
			}
		}
		if (!(pfds[0].revents & POLLIN))
			continue;
		if (read(keys, &ev, sizeof(ev)) != sizeof(ev))
			break;
		if (ev.type == EV_KEY && ev.value && (ev.code == KEY_VOLUMEUP || ev.code == KEY_VOLUMEDOWN) &&
		    !backlight_mode) {
			vol_step(ev.code == KEY_VOLUMEUP);
		} else if (ev.type == EV_KEY && ev.value && (ev.code == KEY_VOLUMEUP || ev.code == KEY_VOLUMEDOWN)) {
			if (off || max <= 0)
				continue;
			level = rd_int(BL "brightness");	/* someone else may have set it */
			level += ev.code == KEY_VOLUMEUP ? STEP : -STEP;
			level = level < STEP ? STEP : level > max ? max : level;
			wr_int(BL "brightness", level);
			fprintf(stderr, "backlight %s: %d\n",
				ev.code == KEY_VOLUMEUP ? "up" : "down", level);
		} else if (ev.type == EV_KEY && ev.value == 1 && ev.code == KEY_POWER) {
			/* from the screen as it is: another program may have
			 * darkened it, and one press must then wake it */
			off = rd_int(BL "bl_power") == 0;
			/* The press that woke the SoC arrives here too, after the
			 * resume: the screen reads on, so it would toggle everything
			 * off again.  A wake press is a wake. */
			n = rd_int(SOC_SLEEPS);
			if (n > sleeps && sleeps >= 0) {
				fprintf(stderr, "power: the press that woke the iPad (sleep %d): on\n", n);
				off = 0;
				woke_ms = now_ms();
				rotation_again();
			}
			if (n >= 0)
				sleeps = n;
			/* a lit screen, and the SoC can sleep: it does */
			if (off && can_sleep) {
				fprintf(stderr, "power: suspend to RAM\n");
				suspend_to_ram();
				continue;
			}
			wr_int(BL "bl_power", off ? 4 : 0);	/* FB_BLANK_POWERDOWN / UNBLANK */
			if (off) {
				if (touch < 0)
					touch = open_touch_nonblock(&tsx, &tsy);
				if (touch >= 0) {
					ts_reset(&tswipe);
					ioctl(touch, EVIOCGRAB, 1);
				}
			} else {
				if (touch >= 0)
					ioctl(touch, EVIOCGRAB, 0);
				signal_comm("autorotate", SIGUSR1);
			}
		} else if (ev.type == EV_SW && ev.code == SW_MUTE_DEVICE) {
			backlight_mode = ev.value == SWITCH_BACKLIGHT;
			fprintf(stderr, "side switch %d: the buttons set the %s\n", ev.value,
				backlight_mode ? "backlight" : "volume");
		} else if (ev.type == EV_KEY && ev.code == KEY_HOMEPAGE && ev.value != 2) {
			int64_t t = now_ms();
			int ns = rd_int(SOC_SLEEPS);

			/*
			 * Suspend to RAM: the pins' set-up put back after the sleep
			 * reads as a Home press and release, which acted on Home
			 * after every wake.  Home is not heard for 2 s
			 * after a wake (or a sleep no other button saw).
			 */
			/* (its own count: the power key's wake press must still
			 * see the sleep, whichever comes first) */
			if (ns > home_sleeps && home_sleeps >= 0)
				woke_ms = t;
			if (ns >= 0)
				home_sleeps = ns;
			if (woke_ms && t - woke_ms < 2000) {
				fprintf(stderr, "home: %s right after the wake, not heard\n",
					ev.value ? "press" : "release");
				home = 0;
				taps = 0;
				continue;
			}

			if (!ev.value) {
				if (home && !off) {
					home = 0;
					emit_home_key(uhome);
					fprintf(stderr, "home: tap -> main screen\n");
				}
				home = 0;
				continue;
			}
			home = 0;
			taps = taps && t - last_tap < HOME_TAP_GAP_MS ? taps + 1 : 1;
			last_tap = t;
			if (taps == HOME_TAPS) {
				/* (and this press is not a hold: no rotation lock) */
				taps = 0;
				if (!off)
					task_killer();
				continue;
			}
			home = t;
		}
	}
	perror("p105-keys: read");
	return 1;
}
