/* p105-chassis: Hold -- the screen off / on, and suspend to RAM */
#include "chassis.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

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

int sleep_conf_apply(void)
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

/* in a child: the write returns only after the wake, and the loop must
 * be there to hear the wake press.  It says so on the wake pipe, which
 * power_woke reads: a wake no button made (the cover, USB power) is seen
 * there. */
static void suspend_to_ram(struct chassis *ch)
{
	int wfd = ch->wake_pipe >= 0 ? ch->wake_w : -1;
	pid_t c = fork();

	if (c == 0) {
		if (fork() == 0) {
			int fd = open("/sys/power/state", O_WRONLY);

			int ok = fd >= 0 && write(fd, "mem", 3) == 3;

			if (!ok)
				fprintf(stderr, "sleep: suspend to RAM refused: %m\n");
			if (wfd >= 0 && write(wfd, ok ? "w" : "r", 1) != 1)
				fprintf(stderr, "sleep: wake pipe: %m\n");
			_exit(0);
		}
		_exit(0);
	}
	if (c > 0)
		waitpid(c, NULL, 0);
}

/* suspend to RAM from any state */
void go_suspend(struct chassis *c, const char *why)
{
	fprintf(stderr, "power: suspend to RAM (%s)\n", why);
	c->charge_until = 0;
	c->suspend_pending = 1;
	/* dark before it goes: the resume puts the backlight back as it was,
	 * and a wake that is going back to sleep must not light the screen.
	 * A wake that stays up turns it on (power_key, power_woke). */
	wr_int(BL "bl_power", 4);
	suspend_to_ram(c);
}

/* the screen on or off */
static void screen(struct chassis *c, int on)
{
	c->off = !on;
	wr_int(BL "bl_power", on ? 0 : 4);	/* FB_BLANK_UNBLANK / POWERDOWN */
	touch_grab(c, !on);
	if (on)
		signal_comm("autorotate", SIGUSR1);
}

/*
 * The Smart Cover, the PMU's wake events and USB power (the kernel's
 * apple-pmu-i2c.c): the switch "Smart Cover" (SW_LID, 1 closed), the events
 * in WAKE_EVENTS after each wake, USB power in USB_ONLINE.
 */
#define WAKE_EVENTS "/sys/module/apple_pmu_i2c/parameters/wake_events"
#define USB_ONLINE "/sys/class/power_supply/apple-pmu-usb/online"
#define EV_HOLD(e)  ((e)[0] & 0x03)	/* 0x02 a press; 0x01 seen after a long or double press */
#define EV_USB(e)   (((e)[0] & 0x68) || (e)[4] || (e)[8])
#define EV_COVER(e) ((e)[3] & 0x30)
#define CHARGE_SHOW_MS 30000	/* plugged in while suspended: up this long */

static int is_cover(int fd)
{
	char name[64] = "";

	ioctl(fd, EVIOCGNAME(sizeof(name)), name);
	return !strcmp(name, "Smart Cover");
}

/* 1 closed, 0 open, -1 no switch */
static int cover_closed(const struct chassis *c)
{
	unsigned long sw[BITS(SW_CNT)] = { 0 };

	if (c->cover < 0 || ioctl(c->cover, EVIOCGSW(sizeof(sw)), sw) < 0)
		return -1;
	return has_bit(sw, SW_LID);
}

void power_init(struct chassis *c)
{
	char path[300];
	int p[2];

	c->cover = find(is_cover, path, sizeof(path));
	if (c->cover >= 0) {
		/* the cover is this program's: nothing else acts on a lid */
		ioctl(c->cover, EVIOCGRAB, 1);
		fcntl(c->cover, F_SETFL, O_NONBLOCK);
		fprintf(stderr, "cover: %s\n", cover_closed(c) == 1 ? "closed" : "open");
	}
	c->wake_pipe = c->wake_w = -1;
	if (pipe(p) == 0) {
		fcntl(p[0], F_SETFL, O_NONBLOCK);
		fcntl(p[0], F_SETFD, FD_CLOEXEC);
		fcntl(p[1], F_SETFD, FD_CLOEXEC);
		c->wake_pipe = p[0];
		c->wake_w = p[1];
	}
}

/* the events of the last wake, 0 if none to read */
static int wake_events(unsigned char e[9])
{
	FILE *f = fopen(WAKE_EVENTS, "r");
	unsigned int n, v[9];
	int ok;

	memset(e, 0, 9);
	if (!f)
		return 0;
	ok = fscanf(f, "%u %x %x %x %x %x %x %x %x %x", &n, &v[0], &v[1], &v[2], &v[3],
		    &v[4], &v[5], &v[6], &v[7], &v[8]) == 10;
	fclose(f);
	for (int i = 0; ok && i < 9; i++)
		e[i] = (unsigned char)v[i];
	return ok;
}

/*
 * Suspend to RAM returned.  A wake Hold made is power_key's (its press comes
 * after); one the cover or USB power made is decided here:
 *   the cover, now closed           Suspend again
 *   USB power gone (unplugged)      Suspend again
 *   USB power come (plugged in)     up CHARGE_SHOW_MS to show it charging,
 *                                   then Suspend unless a button or the
 *                                   screen was touched
 *   the cover opened, or anything else: up
 */
void power_woke(struct chassis *c)
{
	unsigned char e[9];
	char b[16];
	int closed, usb, n, got, woke = 0;

	while ((got = read(c->wake_pipe, b, sizeof(b))) > 0)
		woke |= memchr(b, 'w', got) != NULL;
	c->suspend_pending = 0;
	if (!woke)
		return;		/* refused: nothing slept */
	battery_woke(c);
	if (!wake_events(e)) {
		fprintf(stderr, "power: woke (no wake events to read)\n");
		return;
	}
	fprintf(stderr, "power: woke, events %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
		e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7], e[8]);
	if (EV_HOLD(e))
		return;		/* power_key: the press that woke it */
	/* no press is coming to say so: this wake is counted here, so the
	 * next Hold is a Hold and not taken for the wake press */
	n = rd_int(SOC_SLEEPS);
	if (n >= 0)
		c->sleeps = n;
	c->woke_ms = now_ms();
	c->fake_hold_until = c->woke_ms + 2000;
	closed = cover_closed(c);
	usb = rd_int(USB_ONLINE);
	if (EV_COVER(e) && closed == 1) {
		go_suspend(c, "woke by the cover, which is closed");
		return;
	}
	if (EV_USB(e) && !EV_COVER(e)) {
		if (usb == 0) {
			go_suspend(c, "woke by USB power going");
			return;
		}
		if (closed == 1) {
			go_suspend(c, "woke by USB power coming, the cover closed");
			return;
		}
		/* the screen lit, nothing else: the touches are this
		 * program's.  Home or a touch wakes it all, Hold or the time
		 * suspends it again. */
		c->charge_until = now_ms() + CHARGE_SHOW_MS;
		c->off = 1;
		touch_grab(c, 1);
		wr_int(BL "bl_power", 0);
		fprintf(stderr, "power: woke by USB power coming: the screen %d s; Home or a touch wakes it\n",
			CHARGE_SHOW_MS / 1000);
		rotation_again();
		return;
	} else {
		fprintf(stderr, "power: woke by %s: up\n", EV_COVER(e) ? "the cover opening" : "something else");
	}
	/* the screen as Hold would leave it (suspend put it out) */
	if (rd_int(BL "bl_power") != 0)
		screen(c, 1);
	rotation_again();
}

/* the Smart Cover moved, the iPad awake: closed suspends to RAM (or, where
 * it cannot, puts the screen out); opened puts a dark screen on */
void cover_switch(struct chassis *c, int closed)
{
	fprintf(stderr, "cover: %s\n", closed ? "closed" : "open");
	/* a suspend already asked for (by the cover, or Hold): this is its
	 * own cover, seen again after the wake -- power_woke decides */
	if (closed && c->suspend_pending)
		return;
	if (closed) {
		if (c->can_sleep)
			go_suspend(c, "the cover closed");
		else if (rd_int(BL "bl_power") == 0)
			screen(c, 0);
	} else if (rd_int(BL "bl_power") != 0) {
		screen(c, 1);
	}
}

/* the charging look: Home or a touch wakes it all */
int power_charging(const struct chassis *c)
{
	return c->charge_until != 0;
}

void power_wake_all(struct chassis *c, const char *why)
{
	c->charge_until = 0;
	c->woke_ms = now_ms();		/* the rest of this press: not Home's */
	fprintf(stderr, "power: %s: awake\n", why);
	screen(c, 1);
}

void power_timer(struct chassis *c, int64_t now)
{
	if (c->charge_until && now >= c->charge_until) {
		c->charge_until = 0;
		if (c->can_sleep)
			go_suspend(c, "shown charging, nothing touched");
	}
}

int power_timeout(const struct chassis *c, int64_t now)
{
	if (!c->charge_until)
		return -1;
	return c->charge_until > now ? (int)(c->charge_until - now) : 0;
}

/* Hold pressed */
void power_key(struct chassis *c)
{
	int n;

	/* the press the driver reports after a wake the cover or USB power
	 * made (seen 2026-12-29): power_woke has decided that wake */
	if (c->fake_hold_until && now_ms() < c->fake_hold_until) {
		c->fake_hold_until = 0;
		n = rd_int(SOC_SLEEPS);
		if (n >= 0)
			c->sleeps = n;
		fprintf(stderr, "power: Hold right after a wake it did not make, not heard\n");
		return;
	}
	c->fake_hold_until = 0;
	/* the same press, arrived before the wake pipe: a wake not yet counted,
	 * and not Hold's -- power_woke decides it, the screen stays dark */
	n = rd_int(SOC_SLEEPS);
	if (n > c->sleeps && c->sleeps >= 0) {
		unsigned char e[9];

		if (wake_events(e) && !EV_HOLD(e)) {
			fprintf(stderr, "power: Hold after a wake it did not make, not heard\n");
			return;
		}
	}
	/* from the screen as it is: another program may have darkened it,
	 * and one press must then wake it */
	c->off = rd_int(BL "bl_power") == 0;
	/* The press that woke the SoC arrives here too, after the resume: the
	 * screen reads on, so it would toggle everything off again.  A wake
	 * press is a wake. */
	n = rd_int(SOC_SLEEPS);
	if (n > c->sleeps && c->sleeps >= 0) {
		fprintf(stderr, "power: the press that woke the iPad (sleep %d): on\n", n);
		c->off = 0;
		c->woke_ms = now_ms();
		rotation_again();
	}
	if (n >= 0)
		c->sleeps = n;
	/* a lit screen, and the SoC can sleep: it does */
	if (c->off && c->can_sleep) {
		go_suspend(c, "power button");
		return;
	}
	screen(c, !c->off);
}
