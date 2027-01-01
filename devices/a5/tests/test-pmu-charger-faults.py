#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Actual upstream charger functions with fake I/O; no device access.

CASCADIA_PMU_CHARGER_SOURCE can select a pinned historical negative control.
These tests establish software error handling, not electrical shutdown.
"""
import os
from pathlib import Path
import re
import resource
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCE = Path(os.environ.get('CASCADIA_PMU_CHARGER_SOURCE',
    ROOT / 'patches/files/drivers/power/supply/apple-pmu-charger.c'))


def function(text, name):
    m = re.search(r'^static [^\n]*\b' + name + r'\(', text, re.M)
    assert m, name
    start = text.index('{', m.start())
    end, depth = start + 1, 1
    while depth:
        depth += (text[end] == '{') - (text[end] == '}')
        end += 1
    return text[m.start():end]


class Faults(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
        src = SOURCE.read_text()
        fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
typedef uint8_t u8;
#define BIT(n) (1U << (n))
#define READ_ONCE(x) (x)
#define min(a,b) ((a)<(b)?(a):(b))
#define min_t(t,a,b) min((t)(a),(t)(b))
#define max_t(t,a,b) ((t)(a)>(t)(b)?(t)(a):(t)(b))
#define clamp(x,lo,hi) ((x)<(lo)?(lo):((x)>(hi)?(hi):(x)))
#define container_of(p,t,m) ((t *)((char *)(p)-offsetof(t,m)))
#define dev_warn(dev,...) ((void)(dev),(void)fprintf(stderr,__VA_ARGS__))
#define dev_info(dev,...) dev_warn(dev,__VA_ARGS__)
#define dev_err(dev,...) dev_warn(dev,__VA_ARGS__)
struct device {int unused;}; struct regmap {int unused;};
struct power_supply {int unused;};
struct work_struct {int unused;};
struct delayed_work {struct work_struct work;};
struct mutex {int held;};
union power_supply_propval {int intval;};
#define POWER_SUPPLY_PROP_TEMP 1
static struct delayed_work *to_delayed_work(struct work_struct *w) {return container_of(w,struct delayed_work,work);}
static void mutex_lock(struct mutex *m) {assert(!m->held);m->held=1;}
static void mutex_unlock(struct mutex *m) {assert(m->held);m->held=0;}
static int writes, reads, inhibit_writes, inhibit_reads, fail_write, fail_read, missing, temp_error;
static int fail_read_reg=-1, fail_write_reg=-1;
static int temperature=250, put_count, scheduled;
static u8 regs[256];
static struct power_supply battery;
static int regmap_write(struct regmap *m,unsigned int r,unsigned int v) {
 (void)m;assert(r==0x3d||r==0x1b||r==0x1c);writes++;
 if(r!=0x3d)inhibit_writes++;
 if(fail_write||(int)r==fail_write_reg)return -EIO;
 regs[r]=v;return 0;
}
static int regmap_read(struct regmap *m,unsigned int r,unsigned int *v) {
 (void)m;assert(r==0x3d||r==0x0a||r==0x1b||r==0x1c);reads++;
 if(r!=0x3d&&r!=0x0a)inhibit_reads++;
 if(fail_read||(int)r==fail_read_reg)return -EIO;
 *v=regs[r];return 0;
}
static struct power_supply *power_supply_get_by_name(const char *name) {(void)name;return missing?NULL:&battery;}
static int power_supply_get_property(struct power_supply *p,int prop,union power_supply_propval *v) {
 assert(p==&battery && prop==POWER_SUPPLY_PROP_TEMP);if(temp_error)return -EIO;v->intval=temperature;return 0;
}
static void power_supply_put(struct power_supply *p) {assert(p==&battery);put_count++;}
static void power_supply_changed(struct power_supply *p) {(void)p;}
static void msleep(unsigned int ms) {assert(ms==10);}
static unsigned int msecs_to_jiffies(unsigned int ms) {return ms;}
static void schedule_delayed_work(struct delayed_work *w,unsigned int delay) {(void)w;assert(delay==1000);scheduled++;}
static bool armed;
static int max_input_ma=1000;
'''
        fixture += '\n'.join(re.findall(r'^#define .*$', src, re.M)) + '\n'
        fixture += re.search(r'struct pmu_chg \{.*?\n\};', src, re.S).group() + '\n'
        for name in ['pmu_chg_ma_to_code', 'pmu_chg_code_to_ma', 'pmu_chg_write',
                     'pmu_chg_read', 'pmu_chg_clear_inhibit_bit', 'pmu_chg_clear_inhibit',
                     'pmu_chg_sagged', 'pmu_chg_ramp',
                     'pmu_chg_battery_hot', 'pmu_chg_target', 'pmu_chg_work']:
            fixture += function(src, name) + '\n'
        fixture += r'''
int main(int argc,char **argv) {
 assert(argc==2);int which=atoi(argv[1]);
 struct pmu_chg c={.req_ma=500,.ceiling=0xff,.probe_code=2};
 regs[0x0a]=0x40;regs[0x3d]=2;
 switch(which) {
 case 0: /* Disarmed must never ramp. */
  pmu_chg_work(&c.work.work);assert(writes==0);break;
 case 1: /* Qualified synthetic temperature: unchanged nominal 500mA encoding. */
  armed=true;pmu_chg_work(&c.work.work);assert(regs[0x3d]==0x22 && writes==4);break;
 case 2: /* A missing battery cannot permit raising the input limit. */
  armed=true;missing=1;pmu_chg_work(&c.work.work);assert(writes==0 && regs[0x3d]==2);break;
 case 3: /* Temperature read error withdraws a previously raised target. */
  armed=true;temp_error=1;regs[0x3d]=0x22;pmu_chg_work(&c.work.work);
  assert(writes==1 && regs[0x3d]==2 && put_count==1);break;
 case 4: /* A failed restore is not acknowledged as completed. */
  c.was_armed=true;c.last_written=0x22;c.logged_code=0x22;regs[0x3d]=0x22;fail_write=1;
  pmu_chg_work(&c.work.work);assert(writes==1 && c.was_armed && c.last_written==0x22 && c.logged_code==0x22);
  fail_write=0;pmu_chg_work(&c.work.work);assert(writes==2 && !c.was_armed && c.last_written==0 && regs[0x3d]==2);break;
 case 5: /* Restore does not depend on status/limit reads succeeding. */
  c.was_armed=true;regs[0x3d]=0x22;fail_read=1;
  pmu_chg_work(&c.work.work);assert(writes==1 && reads==0 && !c.was_armed && regs[0x3d]==2);break;
 case 6: /* Missing/failed temperature latches derating through the hysteresis band. */
  missing=1;assert(pmu_chg_target(&c)==2 && c.hot);
  missing=0;temperature=420;assert(pmu_chg_target(&c)==2 && c.hot);
  temperature=390;assert(pmu_chg_target(&c)==0x22 && !c.hot);break;
 case 7: /* Untethered-boot inhibit clears 0x1b bit 2 once when armed/cool; leaves 0x1c (if clear) and 0x3f untouched. */
  c.startup_inhibit_pending=true;
  regs[0x1b]=0x04;regs[0x1c]=0x10;regs[0x3f]=0xbf;regs[0x3d]=0;
  pmu_chg_work(&c.work.work); /* disarmed: untouched */
  assert(writes==0 && c.startup_inhibit_pending && regs[0x1b]==0x04 && regs[0x1c]==0x10 && regs[0x3f]==0xbf);
  armed=true;temperature=460;pmu_chg_work(&c.work.work); /* hot: untouched */
  assert(inhibit_writes==0 && c.startup_inhibit_pending && regs[0x1b]==0x04 && regs[0x3f]==0xbf);
  temperature=250;pmu_chg_work(&c.work.work); /* cool: only 0x1b written; 0x1c already clear, 0x3f never touched */
  assert(!c.startup_inhibit_pending && inhibit_writes==1 && regs[0x1b]==0x00 && regs[0x1c]==0x10 && regs[0x3f]==0xbf && regs[0x3d]==0x22);
  break;
 case 8: /* Untethered-boot inhibit also clears 0x1c bit 7 if set, still leaving 0x3f untouched. */
  armed=true;c.startup_inhibit_pending=true;
  regs[0x1b]=0x04;regs[0x1c]=0x90;regs[0x3f]=0xbf;regs[0x3d]=0;
  pmu_chg_work(&c.work.work);
  assert(!c.startup_inhibit_pending && inhibit_writes==2 && regs[0x1b]==0x00 && regs[0x1c]==0x10 && regs[0x3f]==0xbf && regs[0x3d]==0x22);
  break;
 case 9: /* Inhibit appearing later in a charging session is not overridden. */
  armed=true;c.online=true;c.startup_inhibit_pending=false;regs[0x3d]=0x22;
  regs[0x1b]=0x04;regs[0x1c]=0x90;regs[0x3f]=0xbf;
  pmu_chg_work(&c.work.work);
  assert(inhibit_writes==0 && inhibit_reads==0 && regs[0x1b]==0x04 && regs[0x1c]==0x90 && regs[0x3f]==0xbf);
  break;
 case 10: /* Powered start followed by disconnect and reconnect never touches inhibit regs. */
  armed=true;c.online=true;c.startup_inhibit_pending=false;
  pmu_chg_work(&c.work.work);assert(regs[0x3d]==0x22 && inhibit_writes==0 && inhibit_reads==0);
  regs[0x0a]=0x03;regs[0x3d]=2; /* cable out; PMU resets 0x3d */
  pmu_chg_work(&c.work.work);assert(!c.online && inhibit_writes==0 && inhibit_reads==0);
  regs[0x0a]=0x40; /* cable back in */
  pmu_chg_work(&c.work.work);assert(c.online && regs[0x3d]==0x22 && inhibit_writes==0 && inhibit_reads==0);
  break;
 case 11: /* Partial failure: 0x1b clears, 0x1c read fails -> consumed once, no retry, no 0x3d increase. */
  armed=true;c.startup_inhibit_pending=true;
  regs[0x1b]=0x04;regs[0x1c]=0x90;regs[0x3f]=0xbf;regs[0x3d]=2;
  fail_read_reg=0x1c;
  pmu_chg_work(&c.work.work);
  assert(!c.startup_inhibit_pending && c.startup_inhibit_failed);
  assert(regs[0x1b]==0x00 && regs[0x1c]==0x90 && regs[0x3f]==0xbf && regs[0x3d]==2);
  assert(inhibit_reads==2 && inhibit_writes==1 && writes==1);
  /* Fresh inhibit appears on 0x1b before next poll: must not be cleared, and 0x3d must stay at 2. */
  fail_read_reg=-1;regs[0x1b]=0x04;
  pmu_chg_work(&c.work.work);
  assert(regs[0x1b]==0x04 && regs[0x3d]==2 && inhibit_reads==2 && inhibit_writes==1 && writes==1);
  break;
 case 12: /* First-register read failure stops immediately before 0x1c and blocks 0x3d increases. */
  armed=true;c.startup_inhibit_pending=true;
  regs[0x1b]=0x04;regs[0x1c]=0x90;regs[0x3d]=2;
  fail_read_reg=0x1b;
  pmu_chg_work(&c.work.work);
  assert(!c.startup_inhibit_pending && c.startup_inhibit_failed);
  assert(inhibit_reads==1 && inhibit_writes==0 && writes==0 && regs[0x3d]==2);
  fail_read_reg=-1;
  pmu_chg_work(&c.work.work);
  assert(inhibit_reads==1 && inhibit_writes==0 && writes==0 && regs[0x3d]==2);
  break;
 case 13: /* First-register write failure stops immediately before 0x1c and blocks 0x3d increases. */
  armed=true;c.startup_inhibit_pending=true;
  regs[0x1b]=0x04;regs[0x1c]=0x90;regs[0x3d]=2;
  fail_write_reg=0x1b;
  pmu_chg_work(&c.work.work);
  assert(!c.startup_inhibit_pending && c.startup_inhibit_failed);
  assert(inhibit_reads==1 && inhibit_writes==1 && writes==1 && regs[0x1b]==0x04 && regs[0x3d]==2);
  fail_write_reg=-1;
  pmu_chg_work(&c.work.work);
  assert(inhibit_reads==1 && inhibit_writes==1 && writes==1 && regs[0x1b]==0x04 && regs[0x3d]==2);
  break;
 case 14: /* Second-register write failure consumes attempt and blocks subsequent 0x3d increases. */
  armed=true;c.startup_inhibit_pending=true;
  regs[0x1b]=0x04;regs[0x1c]=0x90;regs[0x3d]=2;
  fail_write_reg=0x1c;
  pmu_chg_work(&c.work.work);
  assert(!c.startup_inhibit_pending && c.startup_inhibit_failed);
  assert(inhibit_reads==2 && inhibit_writes==2 && writes==2 && regs[0x1b]==0x00 && regs[0x1c]==0x90 && regs[0x3d]==2);
  fail_write_reg=-1;regs[0x1b]=0x04;
  pmu_chg_work(&c.work.work);
  assert(inhibit_reads==2 && inhibit_writes==2 && writes==2 && regs[0x1b]==0x04 && regs[0x3d]==2);
  break;
 case 15: /* After startup inhibit failure, derating and disarm still work while increases stay blocked. */
  armed=true;c.startup_inhibit_pending=true;
  regs[0x1b]=0x04;regs[0x1c]=0x90;regs[0x3d]=0x22;
  fail_read_reg=0x1c;
  pmu_chg_work(&c.work.work);
  assert(!c.startup_inhibit_pending && c.startup_inhibit_failed && regs[0x3d]==0x22);
  /* Raising target must not increase 0x3d. */
  fail_read_reg=-1;c.req_ma=1000;
  pmu_chg_work(&c.work.work);
  assert(regs[0x3d]==0x22);
  /* Hot battery must still derate 0x3d down to ILIM_MIN_CODE. */
  temperature=460;
  pmu_chg_work(&c.work.work);
  assert(c.hot && regs[0x3d]==2);
  /* Cooling back down must not increase 0x3d back up. */
  temperature=250;
  pmu_chg_work(&c.work.work);
  assert(!c.hot && regs[0x3d]==2);
  /* Disarm restore still works. */
  regs[0x3d]=0x22;armed=false;
  pmu_chg_work(&c.work.work);
  assert(!c.was_armed && regs[0x3d]==2);
  break;
 default:assert(0);
 }
 assert(!c.lock.held);puts("PASS synthetic I/O; no physical cutoff claim");return 0;
}
'''
        cls.tmp = tempfile.TemporaryDirectory()
        path = Path(cls.tmp.name)
        (path / 'fixture.c').write_text(fixture)
        cls.exe = path / 'fixture'
        subprocess.run(['gcc', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=undefined', '-fno-sanitize-recover=all',
                        str(path / 'fixture.c'), '-o', str(cls.exe)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def case(self, n):
        r = subprocess.run([str(self.exe), str(n)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_disarmed(self): self.case(0)
    def test_normal_ramp(self): self.case(1)
    def test_missing_battery(self): self.case(2)
    def test_temperature_error(self): self.case(3)
    def test_failed_disarm_restore(self): self.case(4)
    def test_disarm_without_status_reads(self): self.case(5)
    def test_error_hysteresis(self): self.case(6)
    def test_untethered_inhibit_clear(self): self.case(7)
    def test_untethered_inhibit_clear_pair(self): self.case(8)
    def test_mid_session_inhibit_preserved(self): self.case(9)
    def test_powered_start_reconnect(self): self.case(10)
    def test_partial_inhibit_failure_no_retry(self): self.case(11)
    def test_first_inhibit_read_failure_stops(self): self.case(12)
    def test_first_inhibit_write_failure_stops(self): self.case(13)
    def test_second_inhibit_write_failure_blocks_ramp(self): self.case(14)
    def test_failed_inhibit_allows_derating_and_disarm(self): self.case(15)


if __name__ == '__main__':
    unittest.main()
