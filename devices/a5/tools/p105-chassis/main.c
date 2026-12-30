/* p105-chassis: the loop -- the buttons and the touchscreen (chassis.h) */
#include "chassis.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

int main(void)
{
	char path[300];
	struct input_event ev;
	unsigned long sw[BITS(SW_CNT)] = { 0 };
	struct chassis cs = { .touch = -1, .uhome = -1, .vol_tries = 30 }, *c = &cs;

	c->sleeps = rd_int(SOC_SLEEPS);
	c->home_sleeps = c->sleeps;
	c->can_sleep = sleep_conf_apply();
	ts_reset(&c->tswipe);
	c->uhome = open_uinput_home();
	if (c->uhome < 0)
		fprintf(stderr, "p105-chassis: uinput unavailable (short Home tap will not notify compositor): %m\n");

	for (int tries = 0; (c->keys = find(is_buttons, path, sizeof(path))) < 0; tries++) {
		if (tries == 30) {
			fprintf(stderr, "p105-chassis: no gpio-keys device\n");
			return 1;
		}
		sleep(1);
	}
	if (ioctl(c->keys, EVIOCGRAB, 1))
		/* another p105-chassis has them: this one would see nothing */
		fprintf(stderr, "p105-chassis: the buttons are taken (another p105-chassis?): %m\n");
	ioctl(c->keys, EVIOCGSW(sizeof(sw)), sw);
	side_switch(c, has_bit(sw, SW_MUTE_DEVICE));
	c->max = rd_int(BL "max_brightness");
	c->level = rd_int(BL "brightness");
	if (c->max <= 0 || c->level < 0)
		fprintf(stderr, "p105-chassis: no backlight at " BL "\n");

	c->touch = open_touch_nonblock(&c->tsx, &c->tsy);
	power_init(c);
	battery_init(c);
	for (;;) {
		struct pollfd pfds[4];
		int nfds = 1, timeout = -1, r, t, ti = -1, ci = -1, wi = -1;
		int64_t now = now_ms();

		pfds[0].fd = c->keys;
		pfds[0].events = POLLIN;
		if (c->touch >= 0) {
			ti = nfds++;
			pfds[ti].fd = c->touch;
			pfds[ti].events = POLLIN;
		} else {
			timeout = 5000;
		}
		if (c->cover >= 0) {
			ci = nfds++;
			pfds[ci].fd = c->cover;
			pfds[ci].events = POLLIN;
		}
		if (c->wake_pipe >= 0) {
			wi = nfds++;
			pfds[wi].fd = c->wake_pipe;
			pfds[wi].events = POLLIN;
		}
		t = power_timeout(c, now);
		if (t >= 0 && (timeout < 0 || t < timeout))
			timeout = t;
		t = battery_timeout(c, now);
		if (timeout < 0 || t < timeout)
			timeout = t;
		if (c->vol_tries > 0) {
			if (vol_restore())
				c->vol_tries = 0;
			else if (--c->vol_tries > 0 && (timeout < 0 || timeout > 2000))
				timeout = 2000;
		}
		if (c->home) {
			int64_t left = c->home + HOME_HOLD_MS - now;
			if (left < 0) left = 0;
			if (timeout < 0 || left < timeout) timeout = (int)left;
		}
		r = poll(pfds, nfds, timeout);
		if (r < 0)
			continue;
		now = now_ms();
		if (c->touch < 0) {
			c->touch = open_touch_nonblock(&c->tsx, &c->tsy);
			if (c->touch >= 0) {
				ts_reset(&c->tswipe);
				if (c->off)
					ioctl(c->touch, EVIOCGRAB, 1);
			}
		}
		home_held(c, now);
		power_timer(c, now);
		battery_check(c, now);
		if (wi >= 0 && (pfds[wi].revents & POLLIN))
			power_woke(c);
		if (ci >= 0 && (pfds[ci].revents & POLLIN)) {
			struct input_event cev;

			while (read(c->cover, &cev, sizeof(cev)) == sizeof(cev))
				if (cev.type == EV_SW && cev.code == SW_LID)
					cover_switch(c, cev.value);
		}
		if (ti >= 0 && (pfds[ti].revents & (POLLIN | POLLERR | POLLHUP))) {
			struct input_event tev[32];
			ssize_t n;

			while ((n = read(c->touch, tev, sizeof(tev))) > 0) {
				int cnt = (int)(n / (ssize_t)sizeof(tev[0]));
				if (power_charging(c)) {
					power_wake_all(c, "a touch on the charging screen");
					continue;
				}
				for (int i = 0; i < cnt; i++)
					ts_feed(&c->tswipe, &tev[i], &c->tsx, &c->tsy, now, c->off);
			}
			if (n < 0 && errno != EAGAIN && errno != EINTR) {
				close(c->touch);
				c->touch = -1;
				ts_reset(&c->tswipe);
			}
		}
		if (!(pfds[0].revents & POLLIN))
			continue;
		if (read(c->keys, &ev, sizeof(ev)) != sizeof(ev))
			break;
		/* Home on the charging screen: everything up (the 2 s after the
		 * wake are the pins' false press, home_key's to drop) */
		if (ev.type == EV_KEY && ev.code == KEY_HOMEPAGE && ev.value == 1 &&
		    power_charging(c) && now_ms() - c->woke_ms >= 2000) {
			power_wake_all(c, "Home on the charging screen");
			continue;
		}
		if (ev.type == EV_KEY && ev.value && (ev.code == KEY_VOLUMEUP || ev.code == KEY_VOLUMEDOWN)) {
			if (c->backlight_mode)
				backlight_step(c, ev.code == KEY_VOLUMEUP);
			else
				vol_step(ev.code == KEY_VOLUMEUP);
		} else if (ev.type == EV_KEY && ev.value == 1 && ev.code == KEY_POWER) {
			power_key(c);
		} else if (ev.type == EV_SW && ev.code == SW_MUTE_DEVICE) {
			side_switch(c, ev.value);
		} else if (ev.type == EV_KEY && ev.code == KEY_HOMEPAGE && ev.value != 2) {
			home_key(c, ev.value);
		}
	}
	perror("p105-chassis: read");
	return 1;
}
