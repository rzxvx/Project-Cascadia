/* p105-chassis: the touchscreen -- a swipe up from the bottom edge shows the
 * on-screen keyboard; grabbed while the screen is off */
#include "chassis.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#define SWIPE_EDGE_Y 900	/* bottom 10% of screen (0..1000) */
#define SWIPE_DIST_Y 65		/* >= 6.5% upward travel triggers OSK */
#define SWIPE_MAX_MS 600

static int is_touch(int fd)
{
	unsigned long abs[BITS(ABS_CNT)] = { 0 };

	ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs);
	return has_bit(abs, ABS_MT_POSITION_X);
}

int open_touch_nonblock(struct input_absinfo *ax, struct input_absinfo *ay)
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

/* the screen off: the touchscreen grabbed, so a finger on the dark glass
 * types nothing (opened first if it was not there yet); on: let go */
void touch_grab(struct chassis *c, int grab)
{
	if (grab) {
		if (c->touch < 0)
			c->touch = open_touch_nonblock(&c->tsx, &c->tsy);
		if (c->touch >= 0) {
			ts_reset(&c->tswipe);
			ioctl(c->touch, EVIOCGRAB, 1);
		}
	} else if (c->touch >= 0) {
		ioctl(c->touch, EVIOCGRAB, 0);
	}
}

void ts_reset(struct ts_swipe *sw)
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

void ts_feed(struct ts_swipe *sw, const struct input_event *e,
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
