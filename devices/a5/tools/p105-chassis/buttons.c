/* p105-chassis: Home, the volume keys' backlight steps, the side switch */
#include "chassis.h"

#include <fcntl.h>
#include <linux/uinput.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#define STEP 64		/* of 0..2047; 64 is about 1 nit, the bottom */

#define HOME_TAPS 3		/* presses of Home that open task-killer's window */
#define HOME_TAP_GAP_MS 800	/* each within this of the one before */
#define TASK_KILLER "/usr/local/bin/task-killer"

/*
 * The side switch's state (SW_MUTE_DEVICE) in which the volume buttons set
 * the backlight; in the other they set the speakers.  1 is the switch's
 * pin pulled low: the position iOS calls "mute", orange showing.
 */
#define SWITCH_BACKLIGHT 1

int open_uinput_home(void)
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

/* a volume key with the side switch at the backlight */
void backlight_step(struct chassis *c, int up)
{
	if (c->off || c->max <= 0)
		return;
	c->level = rd_int(BL "brightness");	/* someone else may have set it */
	c->level += up ? STEP : -STEP;
	c->level = c->level < STEP ? STEP : c->level > c->max ? c->max : c->level;
	wr_int(BL "brightness", c->level);
	fprintf(stderr, "backlight %s: %d\n", up ? "up" : "down", c->level);
}

void side_switch(struct chassis *c, int value)
{
	c->backlight_mode = value == SWITCH_BACKLIGHT;
	fprintf(stderr, "side switch %d: the buttons set the %s\n", value,
		c->backlight_mode ? "backlight" : "volume");
}

/* Home held long enough: the rotation lock */
void home_held(struct chassis *c, int64_t now)
{
	if (c->home && now >= c->home + HOME_HOLD_MS) {
		rotation_lock(c->off, c->max);
		c->home = 0;
	}
}

/* Home down (1) or up (0) */
void home_key(struct chassis *c, int value)
{
	int64_t t = now_ms();
	int ns = rd_int(SOC_SLEEPS);

	/*
	 * Suspend to RAM: the pins' set-up put back after the sleep reads as a
	 * Home press and release, which acted on Home after every
	 * wake.  Home is not heard for 2 s after a wake (or a sleep no other
	 * button saw).
	 */
	/* (its own count: the power key's wake press must still see the
	 * sleep, whichever comes first) */
	if (ns > c->home_sleeps && c->home_sleeps >= 0)
		c->woke_ms = t;
	if (ns >= 0)
		c->home_sleeps = ns;
	if (c->woke_ms && t - c->woke_ms < 2000) {
		fprintf(stderr, "home: %s right after the wake, not heard\n",
			value ? "press" : "release");
		c->home = 0;
		c->taps = 0;
		return;
	}

	if (!value) {
		if (c->home && !c->off) {
			c->home = 0;
			emit_home_key(c->uhome);
			fprintf(stderr, "home: tap -> main screen\n");
		}
		c->home = 0;
		return;
	}
	c->home = 0;
	c->taps = c->taps && t - c->last_tap < HOME_TAP_GAP_MS ? c->taps + 1 : 1;
	c->last_tap = t;
	if (c->taps == HOME_TAPS) {
		/* (and this press is not a hold: no rotation lock) */
		c->taps = 0;
		if (!c->off)
			task_killer();
		return;
	}
	c->home = t;
}
