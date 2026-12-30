/*
 * p105-chassis: the battery running low.
 *
 * The gauge (apple-hdq-battery: /sys/class/power_supply/battery) is only read
 * when asked, and nothing else watches it: an iPad left running drains to the
 * gauge's own cut-off.  So, while it discharges:
 *
 *   10 % or less   a warning, and the backlight at half (it is most of the
 *                  awake draw: 85 of 479 mA).  The clock and CPU 1 stay as
 *                  they are -- 125 MHz saves 19 mA and makes video
 *                  unusable, CPU 1 offline saved 5 (measured 2026-12-26/27).
 *   3 % or less    a warning with a countdown, then suspend to RAM; a wake
 *                  still that low counts down again.
 *
 * "Discharging" is the gauge's status: on a charger that keeps up (Charging,
 * Full, Not charging) nothing is dimmed or suspended, however slowly the
 * battery fills.  A weak charger the level still falls on counts as battery.
 * Back on a charger the backlight is put back; the warnings are armed again
 * once the level is over BAT_REARM.
 *
 * For a program on the screen to show the warning: BAT_FILE holds "low <pct>
 * 0" or "critical <pct> <unix time of the suspend>", and goes when it is
 * over.
 */
#include "chassis.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BAT "/sys/class/power_supply/battery/"
#define BAT_FILE "/run/p105-battery"
#define BAT_LOW 10
#define BAT_CRIT 3
#define BAT_REARM 15
#define BAT_CRIT_S 15
#define BAT_CHECK_MS 60000
#define BAT_CHECK_LOW_MS 15000	/* under BAT_LOW + 2 */

/* the gauge, or for a test P105_BATTERY=<dir> with capacity and status in it */
static char bat_dir[200] = BAT;

static int bat_read(const char *name, char *buf, int len)
{
	char p[260];
	FILE *f;

	snprintf(p, sizeof(p), "%s%s", bat_dir, name);
	f = fopen(p, "r");
	if (!f)
		return -1;
	if (!fgets(buf, len, f))
		buf[0] = 0;
	fclose(f);
	return 0;
}

static void bat_file(const char *what, int pct, long when)
{
	FILE *f;

	if (!what) {
		unlink(BAT_FILE);
		return;
	}
	f = fopen(BAT_FILE ".new", "w");
	if (!f)
		return;
	fprintf(f, "%s %d %ld\n", what, pct, when);
	fclose(f);
	rename(BAT_FILE ".new", BAT_FILE);
}

static int discharging(void)
{
	char s[32] = "";

	if (bat_read("status", s, sizeof(s)) < 0)
		return 0;
	return !strncmp(s, "Discharging", 11);
}

static void undim(struct chassis *c)
{
	if (c->bat_dim_from > 0) {
		wr_int(BL "brightness", c->bat_dim_from);
		c->level = c->bat_dim_from;
		fprintf(stderr, "battery: the backlight back to %d\n", c->bat_dim_from);
	}
	c->bat_dim_from = 0;
}

void battery_init(struct chassis *c)
{
	const char *t = getenv("P105_BATTERY");

	if (t && *t) {
		snprintf(bat_dir, sizeof(bat_dir), "%s/", t);
		fprintf(stderr, "battery: a test, from %s\n", bat_dir);
	}
	c->bat_next = 0;
	c->bat_warned = 0;
	c->bat_dim_from = 0;
	c->bat_crit_at = 0;
	bat_file(NULL, 0, 0);
}

/* a wake: look again now (a wake at 2 % goes back to sleep) */
void battery_woke(struct chassis *c)
{
	c->bat_next = 0;
}

void battery_check(struct chassis *c, int64_t now)
{
	int pct, dis;

	if (c->bat_crit_at && now >= c->bat_crit_at) {
		c->bat_crit_at = 0;
		c->bat_next = now + BAT_CHECK_LOW_MS;
		/* (the countdown stays on the screen into the sleep: the wake
		 * that follows writes it again or takes it away) */
		if (discharging()) {
			if (c->can_sleep)
				go_suspend(c, "the battery is nearly empty");
			return;
		}
	}
	if (now < c->bat_next)
		return;
	{
		char v[16];

		pct = bat_read("capacity", v, sizeof(v)) < 0 ? -1 : atoi(v);
	}
	dis = discharging();
	c->bat_next = now + (pct >= 0 && pct < BAT_LOW + 2 ? BAT_CHECK_LOW_MS : BAT_CHECK_MS);
	if (pct < 0)
		return;
	if (!dis) {
		/* a charger that keeps up: nothing held back */
		if (c->bat_dim_from || c->bat_crit_at || c->bat_warned)
			fprintf(stderr, "battery: %d %%, charging\n", pct);
		undim(c);
		if (c->bat_crit_at || c->bat_warned)
			bat_file(NULL, 0, 0);
		c->bat_crit_at = 0;
		if (pct >= BAT_REARM)
			c->bat_warned = 0;
		else if (c->bat_warned)
			c->bat_warned = 1;	/* until then, no 10 % warning again */
		return;
	}
	if (pct <= BAT_CRIT) {
		if (!c->bat_crit_at) {
			c->bat_crit_at = now + BAT_CRIT_S * 1000;
			c->bat_warned = 2;
			fprintf(stderr, "battery: %d %%: suspend to RAM in %d s\n", pct, BAT_CRIT_S);
			bat_file("critical", pct, (long)time(NULL) + BAT_CRIT_S);
		}
		return;
	}
	if (pct <= BAT_LOW && !c->bat_warned) {
		int b = rd_int(BL "brightness");

		c->bat_warned = 1;
		fprintf(stderr, "battery: %d %%: low, the backlight at half\n", pct);
		bat_file("low", pct, 0);
		if (b > 1) {
			c->bat_dim_from = b;
			c->level = b / 2;
			wr_int(BL "brightness", b / 2);
		}
	}
}

int battery_timeout(const struct chassis *c, int64_t now)
{
	int64_t t = c->bat_next;

	if (c->bat_crit_at && c->bat_crit_at < t)
		t = c->bat_crit_at;
	return t > now ? (int)(t - now) : 0;
}
