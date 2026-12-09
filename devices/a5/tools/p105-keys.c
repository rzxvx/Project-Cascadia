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
#define DIM_LEVEL 640	/* just above iOS 5-nit floor (~590): readable, still saves ~130 mA */
#define DEFAULT_DIM_SEC 120
#define DEFAULT_BLANK_SEC 300
#define IDLE_CFG "/etc/cascadia/idle-timeout"
#define DIM_STATE "/run/p105-dim-saved"

static volatile sig_atomic_t g_wake_req = 0;

static void on_wake_sig(int sig)
{
	(void)sig;
	g_wake_req = 1;
}

static void run_standby(const char *action)
{
	const char *bin = access("/usr/bin/p105-standby", X_OK) == 0
			  ? "/usr/bin/p105-standby" : "/usr/local/bin/p105-standby";
	pid_t c;

	if (access(bin, X_OK) != 0)
		return;
	c = fork();
	if (c == 0) {
		if (fork() == 0) {
			setsid();
			execl(bin, "p105-standby", action, (char *)NULL);
		}
		_exit(0);
	}
	if (c > 0)
		waitpid(c, NULL, 0);
}

/* Read optional /etc/cascadia/idle-timeout: "dim_sec blank_sec" or "blank_sec" (0 = off). */
static void load_idle_cfg(int64_t *dim_ms, int64_t *blank_ms)
{
	FILE *f;
	long a = -1, b = -1;
	int n;

	*dim_ms = DEFAULT_DIM_SEC * 1000LL;
	*blank_ms = DEFAULT_BLANK_SEC * 1000LL;
	f = fopen(IDLE_CFG, "r");
	if (!f)
		return;
	n = fscanf(f, "%ld %ld", &a, &b);
	fclose(f);
	if (n == 1) {
		if (a <= 0) {
			*dim_ms = 0;
			*blank_ms = 0;
		} else {
			*blank_ms = a * 1000LL;
			*dim_ms = (a / 2) * 1000LL;
		}
	} else if (n == 2) {
		*dim_ms = a > 0 ? a * 1000LL : 0;
		*blank_ms = b > 0 ? b * 1000LL : 0;
	}
}

static int open_touch_nonblock(void)
{
	char tpath[300];
	int fd = find(is_touch, tpath, sizeof(tpath));

	if (fd >= 0) {
		int fl = fcntl(fd, F_GETFL, 0);
		if (fl >= 0)
			fcntl(fd, F_SETFL, fl | O_NONBLOCK);
	}
	return fd;
}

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

static void wr_file_int(const char *f, int v)
{
	char b[16];
	int fd = open(f, O_WRONLY | O_CREAT | O_TRUNC, 0644);

	if (fd < 0)
		return;
	snprintf(b, sizeof(b), "%d\n", v);
	if (write(fd, b, strlen(b)) < 0)
		perror(f);
	close(fd);
}

static void restore_dim_brightness(int *dimmed, int *saved_level)
{
	int lvl = *saved_level;

	if (lvl <= 0)
		lvl = rd_int(DIM_STATE);
	if (lvl > 0)
		wr_int(BL "brightness", lvl);
	unlink(DIM_STATE);
	*dimmed = 0;
	if (lvl > 0)
		*saved_level = lvl;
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
	unsigned long sw[BITS(SW_CNT)] = { 0 };
	int keys, touch = -1, max, level, saved_level = -1, off = 0, dimmed = 0, backlight_mode;
	int64_t home = 0;	/* when Home went down, while it is held and has not acted */
	int64_t last_tap = 0;	/* when Home last went down */
	int taps = 0;		/* presses of it in a row, each within HOME_TAP_GAP_MS */
	int64_t dim_ms = 0, blank_ms = 0, last_act = 0;

	setvbuf(stderr, NULL, _IOLBF, 0);
	signal(SIGUSR2, on_wake_sig);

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
	load_idle_cfg(&dim_ms, &blank_ms);
	fprintf(stderr, "idle timeout: dim %lld s, blank %lld s (%s)\n",
		(long long)(dim_ms / 1000LL), (long long)(blank_ms / 1000LL), IDLE_CFG);

	/* Recover pre-dim brightness if a prior instance was restarted while dimmed */
	if (access(DIM_STATE, F_OK) == 0) {
		saved_level = rd_int(DIM_STATE);
		if (saved_level > 0)
			dimmed = 1;
	}

	touch = open_touch_nonblock();
	off = (rd_int(BL "bl_power") > 0) ? 1 : 0;
	if (off && touch >= 0)
		ioctl(touch, EVIOCGRAB, 1);
	if (off && dimmed)
		restore_dim_brightness(&dimmed, &saved_level);
	last_act = now_ms();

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
			/* z2-boot may not have created event0 yet; retry every 5 s */
			timeout = 5000;
		}

		if (home) {
			int64_t left = home + HOME_HOLD_MS - now;
			if (left < 0)
				left = 0;
			if (timeout < 0 || left < timeout)
				timeout = (int)left;
		}
		if (!off && max > 0) {
			if (dim_ms > 0 && !dimmed) {
				int64_t left = last_act + dim_ms - now;
				if (left < 0)
					left = 0;
				if (timeout < 0 || left < timeout)
					timeout = (int)left;
			}
			if (blank_ms > 0) {
				int64_t left = last_act + blank_ms - now;
				if (left < 0)
					left = 0;
				if (timeout < 0 || left < timeout)
					timeout = (int)left;
			}
		}

		r = poll(pfds, nfds, timeout);
		if (r < 0) {
			if (errno != EINTR)
				break;
			pfds[0].revents = 0;
			pfds[1].revents = 0;
			r = 0;
		}

		now = now_ms();

		/* Fallback wake signal from p105-standby after s2idle exit */
		if (g_wake_req) {
			g_wake_req = 0;
			if (off) {
				off = 0;
				taps = 0;
				wr_int(BL "bl_power", 0);
				if (dimmed || access(DIM_STATE, F_OK) == 0)
					restore_dim_brightness(&dimmed, &saved_level);
				if (touch >= 0)
					ioctl(touch, EVIOCGRAB, 0);
				last_act = now;
				signal_comm("autorotate", SIGUSR1);
				fprintf(stderr, "s2idle: screen on -> awake\n");
			}
		}

		if (touch < 0) {
			touch = open_touch_nonblock();
			if (touch >= 0 && off)
				ioctl(touch, EVIOCGRAB, 1);
		}

		/* Home long-press check */
		if (home && now >= home + HOME_HOLD_MS) {
			rotation_lock(off, max);
			home = 0;
		}

		/* Passive touch activity (when awake: reset idle & undim; when off: drain) */
		if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLERR | POLLHUP))) {
			struct input_event tev[16];
			ssize_t n;
			int got = 0;

			while ((n = read(touch, tev, sizeof(tev))) > 0)
				got = 1;
			if (n < 0 && errno != EAGAIN && errno != EINTR) {
				close(touch);
				touch = -1;
			} else if (got && !off) {
				last_act = now;
				if (dimmed) {
					restore_dim_brightness(&dimmed, &saved_level);
					fprintf(stderr, "idle: undimmed on touch (%d)\n", saved_level);
				}
			}
		}

		/* Idle auto-dim / auto-blank check */
		if (!off && max > 0) {
			if (blank_ms > 0 && now - last_act >= blank_ms) {
				off = 1;
				wr_int(BL "bl_power", 4);
				/* Restore pre-dim brightness while bl_power=4 keeps WLED off,
				 * so any wake path (Hold, Home, or p105-standby wake) comes
				 * back at full brightness. */
				if (dimmed)
					restore_dim_brightness(&dimmed, &saved_level);
				if (touch < 0)
					touch = open_touch_nonblock();
				if (touch >= 0)
					ioctl(touch, EVIOCGRAB, 1);
				run_standby("enter-auto");
				fprintf(stderr, "idle: blanked after %lld s -> standby\n",
					(long long)(blank_ms / 1000LL));
			} else if (dim_ms > 0 && !dimmed && now - last_act >= dim_ms) {
				int cur = rd_int(BL "brightness");
				if (cur > DIM_LEVEL) {
					saved_level = cur;
					wr_file_int(DIM_STATE, cur);
					wr_int(BL "brightness", DIM_LEVEL);
					dimmed = 1;
					fprintf(stderr, "idle: dimmed %d -> %d after %lld s\n",
						cur, DIM_LEVEL, (long long)(dim_ms / 1000LL));
				} else {
					dimmed = 1;
					saved_level = cur;
				}
			}
		}

		if (!(pfds[0].revents & POLLIN))
			continue;
		if (read(keys, &ev, sizeof(ev)) != sizeof(ev))
			break;

		/* Any real button press refreshes activity when awake */
		if (!off && ev.type == EV_KEY && ev.value) {
			last_act = now;
			if (dimmed)
				restore_dim_brightness(&dimmed, &saved_level);
		}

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
			saved_level = level;
			fprintf(stderr, "backlight %s: %d\n",
				ev.code == KEY_VOLUMEUP ? "up" : "down", level);
		} else if (ev.type == EV_KEY && ev.value == 1 && ev.code == KEY_POWER) {
			int cur_bl = rd_int(BL "bl_power");
			if (cur_bl >= 0)
				off = (cur_bl > 0) ? 1 : 0;
			off = !off;
			if (off) {
				wr_int(BL "bl_power", 4);	/* FB_BLANK_POWERDOWN */
				if (dimmed)
					restore_dim_brightness(&dimmed, &saved_level);
				if (touch < 0)
					touch = open_touch_nonblock();
				if (touch >= 0)
					ioctl(touch, EVIOCGRAB, 1);
				run_standby("enter-auto");
				fprintf(stderr, "hold: screen off -> standby\n");
			} else {
				run_standby("exit");
				wr_int(BL "bl_power", 0);	/* UNBLANK */
				if (dimmed || access(DIM_STATE, F_OK) == 0)
					restore_dim_brightness(&dimmed, &saved_level);
				if (touch >= 0)
					ioctl(touch, EVIOCGRAB, 0);
				last_act = now;
				signal_comm("autorotate", SIGUSR1);
				fprintf(stderr, "hold: screen on -> awake\n");
			}
		} else if (ev.type == EV_SW && ev.code == SW_MUTE_DEVICE) {
			backlight_mode = ev.value == SWITCH_BACKLIGHT;
			fprintf(stderr, "side switch %d: the buttons set the %s\n", ev.value,
				backlight_mode ? "backlight" : "volume");
		} else if (ev.type == EV_KEY && ev.code == KEY_HOMEPAGE && ev.value != 2) {
			int64_t t = now_ms();

			home = 0;
			if (!ev.value)
				continue;
			/* Pressing Home while screen is off wakes it cleanly */
			if (off) {
				off = 0;
				taps = 0;
				run_standby("exit");
				wr_int(BL "bl_power", 0);
				if (dimmed || access(DIM_STATE, F_OK) == 0)
					restore_dim_brightness(&dimmed, &saved_level);
				if (touch >= 0)
					ioctl(touch, EVIOCGRAB, 0);
				last_act = t;
				signal_comm("autorotate", SIGUSR1);
				fprintf(stderr, "home: screen on -> awake\n");
				continue;
			}
			taps = taps && t - last_tap < HOME_TAP_GAP_MS ? taps + 1 : 1;
			last_tap = t;
			if (taps == HOME_TAPS) {
				/* (and this press is not a hold: no rotation lock) */
				taps = 0;
				task_killer();
				continue;
			}
			home = t;
		}
	}
	perror("p105-keys: read");
	return 1;
}
