#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise P105 rotation with simulated IIO samples and display commands."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

DESKTOP = Path(__file__).resolve().parents[1] / "tools/desktop"


class Wayland(unittest.TestCase):
    def rotate(self, state, *args, query=0, change=0, previous=None):
        # Use the real script with a private rotation file and fake clients.
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            saved = root / "rotation"
            if previous is not None:
                saved.write_bytes((previous + "\n").encode())
            (root / "state").write_bytes(state.encode())
            client = root / "wlr-randr"
            client.write_text("""#!/bin/sh
if [ "$#" = 0 ]; then
    echo query >>calls
    cat state
    exit "$QUERY"
fi
echo "$*" >>calls
exit "$CHANGE"
""")
            client.chmod(0o700)
            mock = 'pidof() { [ "$1" = labwc ]; }\n'
            script = (DESKTOP / "rotate.sh").read_text().replace("/run/cascadia-rotation", "./rotation")
            p = subprocess.run(["/bin/sh", "-c", mock + script, "rotate", *args],
                               cwd=root, text=True, capture_output=True, timeout=5,
                               env=dict(PATH=".:/usr/bin:/bin", QUERY=str(query), CHANGE=str(change)))
            self.calls = (root / "calls").read_text().splitlines()
            self.rotation = saved.read_text().strip() if saved.exists() else None
            return p.returncode, p.stdout.strip()

    def test_query_first_output_once(self):
        for transform, name in [("normal", "normal"), ("90", "left"),
                                ("180", "inverted"), ("270", "right")]:
            state = f'LCD "panel"\n  Transform: {transform}\nEXT "other"\n  Transform: 180\n'
            self.assertEqual(self.rotate(state), (0, name))
            self.assertEqual(self.calls, ["query"])
            self.assertIsNone(self.rotation)

    def test_stale_overlay_after_labwc_restart(self):
        # If the display already matches the sensor, autorotate only queries.
        for transform, name in [("normal", "normal"), ("90", "left"),
                                ("180", "inverted"), ("270", "right")]:
            with self.subTest(transform=transform):
                state = f'LCD "panel"\n  Transform: {transform}\n'
                old = "left" if name == "normal" else "normal"
                self.assertEqual(self.rotate(state, previous=old), (0, name))
                self.assertEqual(self.calls, ["query"])
                self.assertEqual(self.rotation, name)

    def test_failed_query_keeps_overlay_orientation(self):
        state = 'LCD "panel"\n  Transform: normal\n'
        self.assertEqual(self.rotate(state, previous="left", query=1), (1, ""))
        self.assertEqual(self.rotation, "left")
        self.assertEqual(self.rotate("LCD\n  Transform: unknown\n", previous="left"), (1, ""))
        self.assertEqual(self.rotation, "left")
        self.assertEqual(self.rotate(state, "right", previous="left", change=1), (1, ""))
        self.assertEqual(self.rotation, "left")

    def test_no_false_upright(self):
        for state, status in [("", 0), ("LCD\n  Enabled: no\nEXT\n  Transform: normal\n", 0),
                              ("LCD\n  Transform: unknown\n", 0), ("LCD\n  Transform: normal\n", 1)]:
            self.assertEqual(self.rotate(state, query=status), (1, ""))
            self.assertIsNone(self.rotation)

    def test_change_only_recorded_on_success(self):
        state = 'LCD "panel"\n  Transform: normal\n'
        self.assertEqual(self.rotate(state, "left", query=1), (1, ""))
        self.assertEqual(self.calls, ["query"])
        self.assertIsNone(self.rotation)
        self.assertEqual(self.rotate(state, "left", change=1), (1, ""))
        self.assertIsNone(self.rotation)
        self.assertEqual(self.rotate(state, "left"), (0, ""))
        self.assertEqual(self.calls, ["query", "--output LCD --transform 90"])
        self.assertEqual(self.rotation, "left")


# Run the real polling loop without /sys, child processes or wall-clock sleeps.
# Each character is one tick. n/l/i/r indicate normal, left, inverted, right.
# B and L are blanked and locked, ? is a read error, . and / are flat and diagonal.
STUBS = r"""
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *samples, *fault, *display;
static int tick, g_stop, g_wake, queried, interrupted;
#define LOCK_PATH "lock"
#define BL_POWER_PATH "power"
#define ROTATE_BIN "rotate"
#define F_OK 0
#define kill(pid, sig) (samples[tick] ? 0 : -1)
#define sleep_ms(ms) (tick++)
#define first(s) (tick == 1 && !strcmp(fault, s))
#define access(path, mode) ((samples[tick] == 'L' || (queried && first("lock"))) ? 0 : -1)

static int read_file_int(const char *path, int *out)
{
    char c = samples[tick];
    if (!strcmp(path, BL_POWER_PATH)) {
        *out = c == 'B' || (queried && first("blank"));
        return 0;
    }
    if (c == 'L' || c == 'B') abort();
    if (c == '?') return -1;
    switch (*path) {
    case 'x': *out = c == 'l' ? -16000 : c == 'r' || c == '/' ? 16000 : 0; break;
    case 'y': *out = c == 'i' ? -16000 : c == 'n' || c == '/' ? 16000 : 0; break;
    case 'z': *out = c == '.' ? 16000 : 0; break;
    default: abort();
    }
    return 0;
}

static FILE *query(void)
{
    printf("q%d ", tick);
    queried = 1;
    if (first("stop")) g_stop = 1;
    if (first("wake")) g_wake = 1;
    return first("open") ? NULL : stdin;
}
#undef popen
#undef pclose
#define popen(cmd, mode) query()
static char *reply(char *out, int n)
{
    if (first("empty")) return NULL;
    snprintf(out, n, "%s\n", first("newline") ? "" : display);
    return out;
}
#define fgets(out, n, fp) reply(out, n)
static int finish_query(FILE *fp)
{
    if (fp != stdin) abort();
    return first("partial") ? 1 : 0;
}
#define pclose(fp) finish_query(fp)

#define pid_t int
#define fork() (printf("%s%d ", orient, tick), first("fork") ? -1 : 123)
#define execl(...) abort()
#define _exit(code) abort()
#undef WIFEXITED
#undef WEXITSTATUS
#define WIFEXITED(st) ((st) >= 0)
#define WEXITSTATUS(st) (st)
static int waitpid(int pid, int *status, int flags)
{
    if (pid != 123 || flags) abort();
    if (first("eintr") && !interrupted++) { errno = EINTR; return -1; }
    if (first("wait")) { errno = ECHILD; return -1; }
    *status = first("signal") ? -1 : first("fail") || !strcmp(fault, "offline") ? 1 : 0;
    return pid;
}
"""

START = r"""
int main(int argc, char **argv)
{
    if (argc != 4) return 2;
    samples = argv[1];
    fault = argv[2];
    display = argv[3];
    const char *path_x = "x", *path_y = "y", *path_z = "z";
    int m[9] = {1,0,0, 0,1,0, 0,0,1};
"""


class AutoRotate(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        root = Path(tmp.name)
        src = (DESKTOP / "autorotate.c").read_text()
        helpers = src[src.index("static int get_current_rotation("):src.index("int main(void)")]
        loop = src[src.index("\n", src.index("snprintf(path_z,")):src.index("\tunlink(pidf);")]
        fixture = root / "fixture.c"
        fixture.write_text(STUBS + helpers + START + loop + "return 0;\n}\n")
        cls.exe = root / ("test.exe" if os.name == "nt" else "test")
        cc = shlex.split(os.environ.get("CC", "cc"))
        subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", str(fixture),
                        "-o", str(cls.exe)], check=True)

    def events(self, samples, fault="", display="normal"):
        p = subprocess.run([str(self.exe), samples, fault, display], text=True,
                           capture_output=True, timeout=3, check=True)
        return p.stdout.strip()

    def test_stable_and_idle(self):
        self.assertEqual(self.events("n" * 600), "q1")
        self.assertEqual(self.events("l" * 600), "q1 left1")
        self.assertEqual(self.events("..//rlrlin"), "")
        self.assertEqual(self.events("llrriinn"), "q1 left1 q3 right3 q5 inverted5 q7")

    def test_fresh_samples_after_interruptions(self):
        for gap in ("?", "B", "L", ".", "/"):
            self.assertEqual(self.events("l" + gap + "ll"), "q3 left3")
        self.assertEqual(self.events("llLLll"), "q1 left1 q5 left5")

    def test_failed_turn_retries_in_place(self):
        for problem in ("fail", "signal", "fork", "wait"):
            self.assertEqual(self.events("r" * 100, problem), "q1 right1 q4 right4", problem)
        self.assertEqual(self.events("r" * 10, "eintr"), "q1 right1")

    def test_unavailable_or_partial_query(self):
        for problem in ("open", "empty", "newline", "partial"):
            self.assertEqual(self.events("l" * 20, problem), "q1 q4 left4", problem)
        self.assertEqual(self.events("n" * 20, "partial"), "q1 q4")

    def test_in_flight_lock_blank_and_shutdown(self):
        for problem in ("lock", "blank"):
            self.assertEqual(self.events("l" * 5, problem), "q1 q4 left4")
        self.assertEqual(self.events("llll", "wake"), "q1 q3 left3")
        self.assertEqual(self.events("llll", "stop"), "q1")

    def test_retries_back_off_and_cancel_on_motion(self):
        self.assertEqual(self.events("r" * 143, "offline"),
                         "q1 right1 q4 right4 q10 right10 q22 right22 q46 right46 q94 right94 q142 right142")
        self.assertEqual(self.events("rrlll", "fail"), "q1 right1 q3 left3")


if __name__ == "__main__":
    unittest.main()
