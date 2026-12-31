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
 *                      The volume still works with the screen off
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

/* One touch reader. Refresh its clock selection on every open. */
static int touch_timed;

static int open_touch_nonblock(struct input_absinfo *ax, struct input_absinfo *ay)
{
	char tpath[300];
	int fd = find(is_touch, tpath, sizeof(tpath));

	if (fd >= 0) {
		int clock_id = CLOCK_MONOTONIC;
		int fl = fcntl(fd, F_GETFL, 0);

		touch_timed = ioctl(fd, EVIOCSCLOCKID, &clock_id) == 0;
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
	int need_sync;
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
	*sw = (struct ts_swipe){ .need_sync = 1, .track_slot = -1 };
}

/* On open, wake or SYN_DROPPED, evdev may omit the current slot and
 * unchanged coordinates. Start from the kernel's state, counting any
 * fingers already on the glass as down before the gesture began. */
static void ts_sync(struct ts_swipe *sw, int fd)
{
	if (!sw->need_sync)
		return;

	struct input_absinfo slot;
	struct pollfd p = { .fd = fd, .events = POLLIN };
	struct { __u32 code; __s32 v[TS_NSLOTS]; }
		id = { .code = ABS_MT_TRACKING_ID },
		x = { .code = ABS_MT_POSITION_X },
		y = { .code = ABS_MT_POSITION_Y };

	for (int i = 0; i < TS_NSLOTS; i++)
		id.v[i] = -1;
	if (ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &slot) < 0 ||
	    slot.value < 0 || slot.value >= TS_NSLOTS ||
	    ioctl(fd, EVIOCGMTSLOTS(sizeof(id)), &id) < 0 ||
	    ioctl(fd, EVIOCGMTSLOTS(sizeof(x)), &x) < 0 ||
	    ioctl(fd, EVIOCGMTSLOTS(sizeof(y)), &y) < 0)
		return;
	/* If more frames arrived, let the read loop discard them and
	 * try again before the next wait. Never replay them over a snapshot. */
	if (poll(&p, 1, 0) != 0)
		return;
	sw->cur_slot = slot.value;
	for (int i = 0; i < TS_NSLOTS; i++) {
		sw->slots[i].id = id.v[i];
		sw->slots[i].down = id.v[i] >= 0;
		sw->slots[i].x = x.v[i];
		sw->slots[i].y = y.v[i];
	}
	sw->need_sync = 0;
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
				if (now >= 0 && sy >= SWIPE_EDGE_Y) {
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

				if (now < sw->start_ms || now - sw->start_ms > SWIPE_MAX_MS) {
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
	if (off || sw->need_sync)
		return;
	if (e->type == EV_SYN) {
		if (e->code == SYN_REPORT) {
			/* One poll can drain several frames. Time the swipe by
			 * their timestamps, falling back to arrival on older kernels. */
			if (touch_timed) {
				uint64_t sec = e->input_event_sec, us = e->input_event_usec;

				now = sec <= (INT64_MAX - 999) / 1000 && us < 1000000
					? (int64_t)(sec * 1000 + us / 1000) : -1;
			}
			ts_frame(sw, ax, ay, now);
		} else if (e->code == SYN_DROPPED)
			ts_reset(sw);
	} else if (e->type == EV_ABS) {
		struct ts_slot *s = &sw->slots[sw->cur_slot];

		switch (e->code) {
		case ABS_MT_SLOT:
			if (e->value < 0 || e->value >= TS_NSLOTS)
				ts_reset(sw);
			else
				sw->cur_slot = e->value;
			break;
		case ABS_MT_TRACKING_ID:
			if (s->id != e->value)
				s->down = 0;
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
	int64_t home = 0;	/* when Home went down, while it is held and has not acted */
	int64_t last_tap = 0;	/* when Home last went down */
	int taps = 0;		/* presses of it in a row, each within HOME_TAP_GAP_MS */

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
			if (!off)
				ts_sync(&tswipe, touch);
			pfds[1].fd = touch;
			pfds[1].events = POLLIN;
			nfds = 2;
		} else {
			timeout = 5000;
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
			off = !off;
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
