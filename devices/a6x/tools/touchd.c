// SPDX-License-Identifier: GPL-2.0
/* Adapted from danrogit's iPad 4 fork for the A6X RAM image. */
/*
 * touchd: two things the touchscreen is used for besides pointing, from one reader of /dev/input/eventN.
 *
 *  - Idle dim: no touch for IDLE seconds (default 30) -> the backlight goes to DIM (default 4, the lowest
 *    level that is still lit: 1..256 draw the same ~20 mA over "off", 1686 draws ~460 mA).  The first touch
 *    puts the saved level back.  The touch itself is not consumed (this only reads).  A screen that is
 *    already off (brightness 0) is left alone, and so is one whose brightness somebody else changed while
 *    it was dimmed (the buttons).
 *  - Three fingers held still for HOLD ms toggle the on-screen keyboard: svkbd in X (kbd-toggle in the
 *    /newroot chroot, with the DISPLAY and the auth file taken from the running Xorg), fbkeyboard on the
 *    text console.  Fires once per touch; all fingers have to lift before it can fire again.
 *
 * Usage: touchd [-i idle_s] [-l dim_level] [-H hold_ms] [-m move] [-d event_device] [-v]
 * Static build: arm-linux-gnueabihf-gcc -static -Os -Wall -o touchd touchd.c
 */
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define TOUCH_NAME "S5L8940X Capacitive TouchScreen"
#define MAX_SLOTS 16

static int verbose;

static void logf_(const char *fmt, ...)
{
    va_list ap;

    if (!verbose)
        return;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fflush(stderr);
}

static long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int read_int(const char *path, int *v)
{
    FILE *f = fopen(path, "r");
    int r;

    if (!f)
        return -1;
    r = fscanf(f, "%d", v) == 1 ? 0 : -1;
    fclose(f);
    return r;
}

static int write_int(const char *path, int v)
{
    FILE *f = fopen(path, "w");
    int r;

    if (!f)
        return -1;
    r = fprintf(f, "%d\n", v) > 0 ? 0 : -1;
    return fclose(f) ? -1 : r;
}

/* ---- backlight ---------------------------------------------------------- */

static char bl_path[320];

static int find_backlight(void)
{
    DIR *d = opendir("/sys/class/backlight");
    struct dirent *e;

    if (!d)
        return -1;
    while ((e = readdir(d)))
        if (e->d_name[0] != '.') {
            snprintf(bl_path, sizeof(bl_path), "/sys/class/backlight/%s/brightness", e->d_name);
            closedir(d);
            return 0;
        }
    closedir(d);
    return -1;
}

/* ---- the touchscreen ---------------------------------------------------- */

static int open_touch(const char *forced)
{
    char path[64], name[128];

    if (forced)
        return open(forced, O_RDONLY | O_CLOEXEC);
    for (int i = 0; i < 32; i++) {
        int fd;

        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) > 0 && !strcmp(name, TOUCH_NAME))
            return fd;
        close(fd);
    }
    return -1;
}

/* ---- keyboard toggle ---------------------------------------------------- */

static int find_pid(const char *comm)
{
    DIR *d = opendir("/proc");
    struct dirent *e;
    int found = 0;

    if (!d)
        return 0;
    while (!found && (e = readdir(d))) {
        char p[300], buf[64];
        FILE *f;

        if (e->d_name[0] < '1' || e->d_name[0] > '9')
            continue;
        snprintf(p, sizeof(p), "/proc/%s/comm", e->d_name);
        f = fopen(p, "r");
        if (!f)
            continue;
        if (fgets(buf, sizeof(buf), f)) {
            buf[strcspn(buf, "\n")] = 0;
            if (!strcmp(buf, comm))
                found = atoi(e->d_name);
        }
        fclose(f);
    }
    closedir(d);
    return found;
}

/* "-auth FILE" from the running Xorg's command line (a path inside the chroot Xorg runs in) */
static int xorg_auth(int pid, char *out, size_t n)
{
    char p[300], buf[2048];
    ssize_t len;
    int fd;

    snprintf(p, sizeof(p), "/proc/%d/cmdline", pid);
    fd = open(p, O_RDONLY);
    if (fd < 0)
        return -1;
    len = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (len <= 0)
        return -1;
    buf[len] = 0;
    for (char *a = buf; a < buf + len; a += strlen(a) + 1)
        if (!strcmp(a, "-auth") && a + 6 < buf + len) {
            snprintf(out, n, "%s", a + 6);
            return 0;
        }
    return -1;
}

static void run_sh(const char *cmd)
{
    pid_t pid = fork();

    if (pid == 0) {
        setsid();
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
}

static void toggle_keyboard(void)
{
    int xpid = find_pid("Xorg");
    char cmd[1024];

    if (xpid) {
        char auth[256] = "";
        const char *chroot_dir = access("/newroot/usr/local/bin/kbd-toggle", X_OK) == 0 ? "/newroot" : NULL;

        xorg_auth(xpid, auth, sizeof(auth));
        logf_("touchd: toggle svkbd (Xorg %d, auth '%s', chroot %s)\n", xpid, auth, chroot_dir ? chroot_dir : "-");
        snprintf(cmd, sizeof(cmd),
                 "export HOME=/root DISPLAY=:0 PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin%s%s%s; "
                 "%s kbd-toggle >/tmp/touchd-kbd.log 2>&1",
                 auth[0] ? " XAUTHORITY='" : "", auth, auth[0] ? "'" : "",
                 chroot_dir ? "exec chroot /newroot" : "exec");
        run_sh(cmd);
        return;
    }
    int kpid = find_pid("fbkeyboard");

    if (kpid) {
        logf_("touchd: hide fbkeyboard (%d)\n", kpid);
        kill(kpid, SIGTERM);
        /* fbkeyboard leaves its pixels; a console switch makes fbcon repaint the whole screen */
        run_sh("sleep 1; chvt 2 2>/dev/null; chvt 1 2>/dev/null");
    } else if (access("/run/fbkeyboard.args", R_OK) == 0) {
        logf_("touchd: show fbkeyboard\n");
        run_sh("exec fbkeyboard $(cat /run/fbkeyboard.args) >/tmp/fbkeyboard.log 2>&1 </dev/null");
    }
}

/* ---- main --------------------------------------------------------------- */

int main(int argc, char **argv)
{
    int idle_s = 30, dim = 4, hold_ms = 800, move = 900, opt, fd = -1;
    const char *dev = NULL;
    int tid[MAX_SLOTS], sx[MAX_SLOTS], sy[MAX_SLOTS], x0[MAX_SLOTS], y0[MAX_SLOTS], slot = 0;
    int dimmed = 0, saved = 0, we_set = 0, armed = 0, fired = 0;
    long last = 0, t_down = 0;

    while ((opt = getopt(argc, argv, "i:l:H:m:d:v")) != -1) {
        switch (opt) {
        case 'i': idle_s = atoi(optarg); break;
        case 'l': dim = atoi(optarg); break;
        case 'H': hold_ms = atoi(optarg); break;
        case 'm': move = atoi(optarg); break;
        case 'd': dev = optarg; break;
        case 'v': verbose = 1; break;
        default:
            fprintf(stderr, "usage: touchd [-i idle_s] [-l dim_level] [-H hold_ms] [-m move] [-d event_device] [-v]\n");
            return 2;
        }
    }
    signal(SIGCHLD, SIG_IGN);
    for (int i = 0; i < MAX_SLOTS; i++)
        tid[i] = -1, sx[i] = sy[i] = x0[i] = y0[i] = 0;

    /* z2-boot brings the digitizer up some seconds after stage 2 starts */
    for (int i = 0; i < 120 && fd < 0; i++) {
        fd = open_touch(dev);
        if (fd < 0)
            sleep(1);
    }
    if (fd < 0 || find_backlight()) {
        fprintf(stderr, "touchd: no touchscreen (%s) or no backlight\n", fd < 0 ? "event device" : "ok");
        return 1;
    }
    logf_("touchd: idle %d s -> level %d, hold %d ms, move %d, backlight %s\n", idle_s, dim, hold_ms, move, bl_path);
    last = now_ms();

    for (;;) {
        long t = now_ms(), wait = -1;
        struct pollfd p = { .fd = fd, .events = POLLIN };

        if (!dimmed && idle_s > 0) {
            wait = last + idle_s * 1000L - t;
            if (wait < 0)
                wait = 0;
        }
        if (armed && !fired) {
            long w = t_down + hold_ms - t;

            if (w < 0)
                w = 0;
            if (wait < 0 || w < wait)
                wait = w;
        }
        int r = poll(&p, 1, wait > 0x7fffffff ? -1 : (int)wait);

        t = now_ms();
        if (r > 0 && (p.revents & POLLIN)) {
            struct input_event ev[32];
            ssize_t n = read(fd, ev, sizeof(ev));
            int syn = 0;

            if (n < 0)
                continue;
            for (size_t i = 0; i < (size_t)n / sizeof(ev[0]); i++) {
                if (ev[i].type == EV_ABS) {
                    switch (ev[i].code) {
                    case ABS_MT_SLOT:
                        slot = ev[i].value >= 0 && ev[i].value < MAX_SLOTS ? ev[i].value : 0;
                        break;
                    case ABS_MT_TRACKING_ID:
                        tid[slot] = ev[i].value;
                        break;
                    case ABS_MT_POSITION_X:
                        sx[slot] = ev[i].value;
                        break;
                    case ABS_MT_POSITION_Y:
                        sy[slot] = ev[i].value;
                        break;
                    }
                } else if (ev[i].type == EV_SYN && ev[i].code == SYN_REPORT) {
                    syn = 1;
                }
            }
            /* any event is activity */
            last = t;
            if (dimmed) {
                int cur = 0;

                /* only put the level back if it is still the one we set; otherwise somebody chose another */
                if (read_int(bl_path, &cur) == 0 && cur == we_set)
                    write_int(bl_path, saved);
                dimmed = 0;
                logf_("touchd: wake -> %d\n", saved);
            }
            if (syn) {
                int cnt = 0;

                for (int i = 0; i < MAX_SLOTS; i++)
                    cnt += tid[i] >= 0;
                if (cnt == 0) {
                    armed = fired = 0;
                } else if (cnt == 3 && !armed && !fired) {
                    armed = 1;
                    t_down = t;
                    for (int i = 0; i < MAX_SLOTS; i++)
                        x0[i] = sx[i], y0[i] = sy[i];
                    logf_("touchd: three fingers down\n");
                } else if (cnt != 3 && armed) {
                    armed = 0;
                    fired = 1;      /* a touch that had more or fewer fingers is not a gesture */
                    logf_("touchd: gesture cancelled (%d fingers)\n", cnt);
                } else if (armed) {
                    for (int i = 0; i < MAX_SLOTS; i++)
                        if (tid[i] >= 0 && (abs(sx[i] - x0[i]) > move || abs(sy[i] - y0[i]) > move)) {
                            armed = 0;
                            fired = 1;
                            logf_("touchd: gesture cancelled (moved)\n");
                            break;
                        }
                }
            }
        }
        if (armed && !fired && t >= t_down + hold_ms) {
            fired = 1;
            armed = 0;
            logf_("touchd: three-finger hold\n");
            toggle_keyboard();
        }
        if (!dimmed && idle_s > 0 && t >= last + idle_s * 1000L) {
            int cur = 0;

            if (read_int(bl_path, &cur) == 0 && cur > dim) {
                saved = cur;
                we_set = dim;
                if (write_int(bl_path, dim) == 0) {
                    dimmed = 1;
                    logf_("touchd: idle -> %d (was %d)\n", dim, saved);
                }
            }
            last = t;   /* if there was nothing to dim, look again after another idle period */
        }
    }
}
