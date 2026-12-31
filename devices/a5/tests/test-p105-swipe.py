#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Replay multitouch frames through the keyboard gesture code without a device."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[1] / "tools/p105-keys.c"

# Model the kernel's current slot and its last values, even for events that
# the reader misses. No input devices, processes or keyboard are involved.
STUBS = r"""
#include <linux/input.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>

static int slot, angle, shown, failed, queued, queries, touch_timed;
static int ids[10], xs[10], ys[10];
static int read_rotation(void) { return angle; }
static void show_osk(void) { shown++; }

static int query(int fd, unsigned long request, void *out)
{
    struct { __u32 code; __s32 value[10]; } q;
    if (fd != 42) abort();
    if (request == EVIOCGABS(ABS_MT_SLOT)) {
        queries++;
        ((struct input_absinfo *)out)->value = slot;
        return 0;
    }
    if (request != EVIOCGMTSLOTS(sizeof(q))) abort();
    memcpy(&q, out, sizeof(q));
    switch (q.code) {
    case ABS_MT_TRACKING_ID: memcpy(q.value, ids, sizeof(ids)); break;
    case ABS_MT_POSITION_X: memcpy(q.value, xs, sizeof(xs)); break;
    case ABS_MT_POSITION_Y:
        if (failed) return -1;
        memcpy(q.value, ys, sizeof(ys));
        break;
    default: abort();
    }
    memcpy(out, &q, sizeof(q));
    return 0;
}
#define ioctl(fd, request, arg) query(fd, request, arg)
#define poll(p, n, ms) ((p)->fd == 42 && (n) == 1 && (ms) == 0 ? queued : -1)
"""

DRIVER = r"""
int main(int argc, char **argv)
{
    struct input_absinfo axis = { .maximum = 1000 };
    struct ts_swipe sw = {0};
    int now = 0, off = 0, stamp = 0;

    for (int i = 0; i < 10; i++) ids[i] = -1;
    ts_reset(&sw);
    for (int i = 1; i < argc; i++) {
        struct input_event e = { .type = EV_ABS };
        char *word = argv[i];
        int v;
        if (!strcmp(word, "sync")) { ts_sync(&sw, 42); continue; }
        if (!strcmp(word, "off")) { off = 1; ts_reset(&sw); continue; }
        if (!strcmp(word, "wake")) { off = 0; ts_sync(&sw, 42); continue; }
        if (sscanf(word, "angle%d", &angle) == 1) continue;
        if (sscanf(word, "time%d", &now) == 1) continue;
        if (sscanf(word, "stamp%d", &stamp) == 1) { touch_timed = 1; continue; }
        if (sscanf(word, "fail%d", &failed) == 1) continue;
        if (sscanf(word, "queued%d", &queued) == 1) continue;
        if (!strcmp(word, "frame")) { e.type = EV_SYN; e.code = SYN_REPORT; }
        else if (!strcmp(word, "drop")) { e.type = EV_SYN; e.code = SYN_DROPPED; }
        else if (sscanf(word, "slot%d", &v) == 1) {
            if (v < 0 || v >= 10) abort();
            e.code = ABS_MT_SLOT; e.value = slot = v;
        } else if (sscanf(word, "id%d", &v) == 1) {
            e.code = ABS_MT_TRACKING_ID; e.value = ids[slot] = v;
        } else if (sscanf(word, "x%d", &v) == 1) {
            e.code = ABS_MT_POSITION_X; e.value = xs[slot] = v;
        } else if (sscanf(word, "y%d", &v) == 1) {
            e.code = ABS_MT_POSITION_Y; e.value = ys[slot] = v;
        } else abort();
        e.input_event_sec = stamp / 1000;
        e.input_event_usec = (stamp % 1000) * 1000;
        ts_feed(&sw, &e, &axis, &axis, now, off);
    }
    printf("%d %d\n", shown, queries);
    return 0;
}
"""


class Swipe(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        root = Path(tmp.name)
        src = SOURCE.read_text()
        types = src[src.index("#define TS_NSLOTS"):src.index("static int read_rotation(")]
        helpers = src[src.index("static void ts_reset("):src.index("static void show_osk(")]
        events = src[src.index("static void ts_frame("):src.index("/* task-killer's window:")]
        fixture = root / "swipe.c"
        fixture.write_text(STUBS + types + helpers + events + DRIVER)
        cls.exe = root / "swipe"
        cc = shlex.split(os.environ.get("CC", "cc"))
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", str(fixture),
                        "-o", str(cls.exe)], check=True)

    def replay(self, sequence):
        p = subprocess.run([str(self.exe), *sequence.split()], text=True,
                           capture_output=True, timeout=3, check=True)
        return tuple(map(int, p.stdout.split()))  # keyboard requests, snapshots

    def test_one_request_per_swipe_in_every_orientation(self):
        for angle, motion in [(0, "y950 frame y850 frame y750"), (90, "x950 frame x850 frame x750"),
                              (180, "y50 frame y150 frame y250"), (270, "x50 frame x150 frame x250")]:
            with self.subTest(angle=angle):
                self.assertEqual(self.replay(f"sync angle{angle} id1 x500 y500 {motion} frame sync"), (1, 1))

    def test_wake_with_unchanged_height(self):
        # The first touch after wake can omit Y (or X in landscape).
        for angle, start, move in [(0, "x400 y950", "x500 frame y800"),
                                   (90, "x950 y400", "y500 frame x800")]:
            seq = f"sync angle{angle} off id1 {start} frame id-1 frame wake id2 {move} frame"
            self.assertEqual(self.replay(seq), (1, 2))

    def test_wake_does_not_reuse_an_old_edge(self):
        seq = "sync id1 x500 y950 frame id-1 frame off id2 y500 frame id-1 frame wake id3 x510 frame y490 frame"
        self.assertEqual(self.replay(seq), (0, 2))

    def test_dropped_frame_and_held_finger(self):
        seq = "sync drop id1 x500 y950 frame sync x510 frame y800 frame"
        self.assertEqual(self.replay(seq), (0, 2))
        self.assertEqual(self.replay(seq + " id-1 frame id2 y950 frame y800 frame"), (1, 2))
        self.assertEqual(self.replay("sync drop id1 x500 y950 frame y800 frame sync"), (0, 2))

    def test_held_second_finger_blocks_swipe(self):
        seq = "sync off slot1 id1 x400 y500 frame wake slot0 id2 x500 y950 frame y800 frame"
        self.assertEqual(self.replay(seq), (0, 2))

    def test_lift_after_drop_uses_current_slot(self):
        seq = "sync drop slot2 id1 x500 y500 frame sync id-1 frame slot0 id2 x500 y950 frame y800 frame"
        self.assertEqual(self.replay(seq), (1, 2))

    def test_incomplete_snapshot_retries(self):
        for issue in ("fail", "queued"):
            seq = f"sync drop frame {issue}1 sync id1 x500 y950 frame y800 frame id-1 frame"
            self.assertEqual(self.replay(seq), (0, 2))
            self.assertEqual(self.replay(seq + f" {issue}0 sync id2 y950 frame y800 frame"), (1, 3))

    def test_replaced_contact_starts_over(self):
        seq = "sync id1 x500 y950 frame id-1 id2 y800 frame"
        self.assertEqual(self.replay(seq), (0, 1))
        self.assertEqual(self.replay("sync id1 x500 y500 frame id2 y950 frame y800 frame"), (1, 1))

    def test_queued_frames(self):
        start = "sync id1 x500 y950 time2000 stamp950 frame "
        for stamp, arrival, shown in [(1550, 2900, 1), (1551, 2000, 0), (949, 2000, 0)]:
            with self.subTest(stamp=stamp):
                self.assertEqual(self.replay(
                    start + f"stamp{stamp} time{arrival} y800 frame"), (shown, 1))

    def test_reject_slow_diagonal_and_multitouch(self):
        for end in ("time601 y800", "x700 y850", "slot1 id2 slot0 y800"):
            self.assertEqual(self.replay("sync id1 x500 y950 frame " + end + " frame"), (0, 1))


if __name__ == "__main__":
    unittest.main()
