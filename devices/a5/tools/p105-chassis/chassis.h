/*
 * p105-chassis -- what the iPad's case does: its buttons, the side switch,
 * and (power.c) when it suspends to RAM.  Formerly p105-keys.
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
 *   home, 1 press      the main screen (a Home key), on the release, so a
 *                      hold is not one
 *   home, 3 presses    task-killer's window (a way out of a program that
 *                      holds the screen): each press within 0.8 s of the one
 *                      before; task-killer gets SIGUSR1, or is started with
 *                      its window open if it is not running
 *   touch              a swipe up from the bottom edge shows the on-screen
 *                      keyboard (touch.c)
 *   battery            low: a warning, the backlight at half; nearly empty:
 *                      suspend to RAM (battery.c)
 *   Smart Cover        closed: suspend to RAM; opened: the screen on.  A
 *                      wake from suspend to RAM the cover or USB power made
 *                      goes back to it where nobody wants the iPad up
 *                      (power.c)
 *
 * It takes the buttons (gpio-keys) for itself with EVIOCGRAB, so nothing else
 * acts on them -- a desktop session would otherwise offer to shut down on Hold.
 * Started by stage 2 (log: /tmp/p105-chassis.log); the backlight is
 * /sys/class/backlight/apple-pmu-wled.
 *
 * The files: main.c the loop; buttons.c Home, the volume keys and the side
 * switch; power.c Hold and suspend to RAM; volume.c the speakers; display.c
 * the rotation; touch.c the swipe; common.c what they share.
 *
 * Built static by ./cascadia a5 build (like z2-boot): no libraries.
 */
#ifndef P105_CHASSIS_H
#define P105_CHASSIS_H

#include <linux/input.h>
#include <stddef.h>
#include <stdint.h>

#define BL "/sys/class/backlight/apple-pmu-wled/"
/* arch/arm/mach-apple/pm.c: how many times the SoC really slept */
#define SOC_SLEEPS "/sys/module/apple_pm/parameters/soc_sleeps"
#define BITS(n) (((n) + 8 * sizeof(long) - 1) / (8 * sizeof(long)))

#define TS_NSLOTS 10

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

/* everything the loop and its parts keep between events */
struct chassis {
	int keys;		/* gpio-keys, grabbed */
	int touch;		/* the touchscreen, or -1 */
	int uhome;		/* the uinput Home key, or -1 */
	struct input_absinfo tsx, tsy;
	struct ts_swipe tswipe;
	int max, level;		/* the backlight's */
	int off;		/* the screen is off (Hold) */
	int backlight_mode;	/* the volume keys set the backlight */
	int sleeps;		/* SOC_SLEEPS as Hold last saw it; -1 without suspend to RAM */
	int home_sleeps;	/* as Home last saw it */
	int can_sleep;		/* sleep.conf taken: Hold suspends to RAM */
	int vol_tries;		/* every 2 s for a minute, until the card is there */
	int64_t home;		/* when Home went down, while it is held and has not acted */
	int64_t last_tap;	/* when Home last went down */
	int64_t woke_ms;	/* when the iPad last woke from suspend to RAM */
	int taps;		/* presses of Home in a row, each within HOME_TAP_GAP_MS */
	int cover;		/* the Smart Cover's switch (SW_LID), or -1 */
	int wake_pipe, wake_w;	/* a byte each time suspend to RAM returns ('w' woke,
				 * 'r' refused), or -1 */
	int suspend_pending;	/* asked for, its wake not yet back */
	int64_t fake_hold_until; /* a wake Hold did not make: the button driver
				 * reports a Hold press after every wake, and
				 * until then it is that one */
	int64_t charge_until;	/* woken by USB power coming: Suspend again then */
	int64_t bat_next;	/* the battery read next (battery.c) */
	int64_t bat_crit_at;	/* nearly empty: suspend to RAM then */
	int bat_warned;		/* 1 the low warning given, 2 the critical */
	int bat_dim_from;	/* the brightness before the low battery halved it */
};

/* common.c */
int rd_int(const char *f);
void wr_int(const char *f, int v);
int has_bit(const unsigned long *b, int n);
int find(int (*pred)(int fd), char *path, size_t len);
int is_buttons(int fd);
int signal_comm(const char *target, int sig);
int64_t now_ms(void);

/* touch.c */
int open_touch_nonblock(struct input_absinfo *ax, struct input_absinfo *ay);
void ts_reset(struct ts_swipe *sw);
void ts_feed(struct ts_swipe *sw, const struct input_event *e,
	     const struct input_absinfo *ax, const struct input_absinfo *ay,
	     int64_t now, int off);
void touch_grab(struct chassis *c, int grab);

/* display.c */
#define ROT_FILE "/run/cascadia-rotation"
int read_rotation(void);
void rotation_again(void);
void rotation_lock(int off, int max);

/* volume.c */
void vol_step(int up);
int vol_restore(void);

/* battery.c */
void battery_init(struct chassis *c);
void battery_woke(struct chassis *c);
void battery_check(struct chassis *c, int64_t now);
int battery_timeout(const struct chassis *c, int64_t now);

/* power.c */
int sleep_conf_apply(void);
void go_suspend(struct chassis *c, const char *why);
void power_init(struct chassis *c);
void power_key(struct chassis *c);
void power_woke(struct chassis *c);
void cover_switch(struct chassis *c, int closed);
int power_charging(const struct chassis *c);
void power_wake_all(struct chassis *c, const char *why);
void power_timer(struct chassis *c, int64_t now);
int power_timeout(const struct chassis *c, int64_t now);

/* buttons.c */
int open_uinput_home(void);
void backlight_step(struct chassis *c, int up);
void side_switch(struct chassis *c, int value);
void home_key(struct chassis *c, int value);
void home_held(struct chassis *c, int64_t now);
#define HOME_HOLD_MS 800

#endif
