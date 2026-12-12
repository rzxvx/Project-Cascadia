#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host check of apple-s5l8940x-cpufreq DWI Buck 0 handoff and error cleanup.

Compiles apple-s5l8940x-cpufreq.c against minimal kernel header stubs and
verifies that cpufreq_register_driver() failure and driver remove() restore
the original D1946_DWI_BUCK0_EN bit (both 0 and 1, preserving other bits)
before releasing the PMU device reference.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "patches/files/drivers/cpufreq/apple-s5l8940x-cpufreq.c"

STUBS = {
    "linux/apple-pmu-i2c.h": "struct regmap; struct apple_pmu_i2c { struct regmap *regmap; };\n",
    "linux/cpufreq.h": """
#define CPUFREQ_TABLE_END ~0U
#define CPUFREQ_NEED_INITIAL_FREQ_CHECK (1U << 0)
struct cpufreq_frequency_table { unsigned int driver_data; unsigned int frequency; };
struct cpumask { unsigned long bits; };
struct cpufreq_cpuinfo { unsigned int transition_latency; };
struct cpufreq_policy {
    struct cpumask *cpus;
    struct cpufreq_frequency_table *freq_table;
    struct cpufreq_cpuinfo cpuinfo;
};
struct cpufreq_driver {
    const char *name;
    unsigned int flags;
    int (*verify)(struct cpufreq_policy *);
    int (*target_index)(struct cpufreq_policy *, unsigned int);
    unsigned int (*get)(unsigned int);
    int (*init)(struct cpufreq_policy *);
    void *attr;
};
static inline void cpumask_setall(struct cpumask *m) { m->bits = 3; }
static inline int cpufreq_generic_frequency_table_verify(struct cpufreq_policy *p) { return 0; }
#define cpufreq_generic_attr NULL
extern int cpufreq_register_driver(struct cpufreq_driver *d);
extern void cpufreq_unregister_driver(struct cpufreq_driver *d);
""",
    "linux/delay.h": "static inline void udelay(unsigned int us) { (void)us; }\n",
    "linux/i2c.h": """
struct device { int refs; struct device_node *of_node; };
struct i2c_client { struct device dev; void *data; };
static inline void *i2c_get_clientdata(struct i2c_client *c) { return c->data; }
extern void put_device(struct device *dev);
""",
    "linux/io.h": """
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
typedef uint32_t u32;
typedef uint8_t u8;
#define __iomem
#define BIT(n) (1U << (n))
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define clamp_t(t, v, lo, hi) ((t)(v) < (t)(lo) ? (t)(lo) : ((t)(v) > (t)(hi) ? (t)(hi) : (t)(v)))
#define GFP_KERNEL 0
extern u32 readl(const volatile void *addr);
extern void writel(u32 val, volatile void *addr);
""",
    "linux/iopoll.h": """
#define readl_poll_timeout_atomic(addr, val, cond, delay, timeout) ({ (val) = readl(addr); (cond) ? 0 : -ETIMEDOUT; })
""",
    "linux/module.h": """
struct kernel_param { void *arg; };
struct kernel_param_ops {
    int (*set)(const char *, const struct kernel_param *);
    int (*get)(char *, const struct kernel_param *);
};
static inline int param_set_bool(const char *val, const struct kernel_param *kp) { return 0; }
static inline int param_get_bool(char *buf, const struct kernel_param *kp) { return 0; }
#define module_param_cb(name, ops, arg, perm)
#define MODULE_PARM_DESC(name, desc)
#define MODULE_DEVICE_TABLE(t, name)
#define MODULE_DESCRIPTION(s)
#define MODULE_LICENSE(s)
""",
    "linux/mutex.h": """
struct mutex { int locked; };
static inline void mutex_init(struct mutex *m) { m->locked = 0; }
static inline void mutex_lock(struct mutex *m) { m->locked++; }
static inline void mutex_unlock(struct mutex *m) { m->locked--; }
""",
    "linux/of.h": """
struct device_node { int dummy; };
struct of_device_id { const char *compatible; };
extern int of_property_count_u32_elems(const struct device_node *np, const char *prop);
extern int of_property_read_u32_array(const struct device_node *np, const char *prop, u32 *out, size_t sz);
extern int of_property_read_u32(const struct device_node *np, const char *prop, u32 *out);
extern struct device_node *of_parse_phandle(const struct device_node *np, const char *prop, int idx);
extern void of_node_put(struct device_node *np);
extern struct i2c_client *of_find_i2c_device_by_node(struct device_node *np);
""",
    "linux/platform_device.h": """
#define IORESOURCE_MEM 0x200
#define EPROBE_DEFER 517
struct resource { uintptr_t start; uintptr_t end; };
static inline size_t resource_size(const struct resource *r) { return (size_t)(r->end - r->start + 1); }
struct platform_device { struct device dev; void *drvdata; };
struct device_driver { const char *name; const struct of_device_id *of_match_table; };
struct platform_driver {
    int (*probe)(struct platform_device *);
    void (*remove)(struct platform_device *);
    void (*shutdown)(struct platform_device *);
    struct device_driver driver;
};
static inline void platform_set_drvdata(struct platform_device *p, void *d) { p->drvdata = d; }
static inline void *platform_get_drvdata(struct platform_device *p) { return p->drvdata; }
#define module_platform_driver(d)
#define dev_err(dev, fmt, ...) ((void)(dev))
#define dev_warn(dev, fmt, ...) ((void)(dev))
#define dev_info(dev, fmt, ...) ((void)(dev))
#define dev_err_probe(dev, err, fmt, ...) (err)
extern void *devm_kzalloc(struct device *dev, size_t sz, int gfp);
extern void *devm_ioremap(struct device *dev, uintptr_t start, size_t sz);
extern struct resource *platform_get_resource_byname(struct platform_device *pdev, unsigned int type, const char *name);
""",
    "linux/regmap.h": """
struct regmap { unsigned int regs[256]; };
extern int regmap_read(struct regmap *m, unsigned int reg, unsigned int *val);
extern int regmap_update_bits(struct regmap *m, unsigned int reg, unsigned int mask, unsigned int val);
""",
}

HARNESS = r"""
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include DRIVER_PATH

static u32 mmio_pmgr = 0x80000001;
static u32 mmio_dwi[32];
static u32 mmio_fuse[2] = { 0x30000000, 0x00000005 };
static struct regmap mock_regmap;
static struct apple_pmu_i2c mock_pmu = { .regmap = &mock_regmap };
static struct i2c_client mock_client;
static struct device_node mock_pmu_np;
static int mock_reg_ret;
static int put_seen_ctrl;
static int regmap_updates;

u32 readl(const volatile void *addr) { return *(const u32 *)addr; }
void writel(u32 val, volatile void *addr)
{
    u32 *p = (u32 *)addr;
    *p = (p == &mmio_dwi[DWI_CTL / 4]) ? (val & ~DWI_CTL_BUSY) : val;
}
int cpufreq_register_driver(struct cpufreq_driver *d) { return mock_reg_ret; }
void cpufreq_unregister_driver(struct cpufreq_driver *d) {}
void put_device(struct device *dev)
{
    dev->refs--;
    put_seen_ctrl = (int)mock_regmap.regs[D1946_DWI_BUCK_CTRL];
}
int of_property_count_u32_elems(const struct device_node *np, const char *prop) { return 2; }
int of_property_read_u32_array(const struct device_node *np, const char *prop, u32 *out, size_t sz)
{
    assert(sz == 2);
    if (strcmp(prop, "apple,cpu-clk-cfgs") == 0) {
        out[0] = 0x80000002;
        out[1] = 0x80000001;
    } else {
        out[0] = 500000;
        out[1] = 1000000;
    }
    return 0;
}
int of_property_read_u32(const struct device_node *np, const char *prop, u32 *out) { return -EINVAL; }
struct device_node *of_parse_phandle(const struct device_node *np, const char *prop, int idx) { return &mock_pmu_np; }
void of_node_put(struct device_node *np) {}
struct i2c_client *of_find_i2c_device_by_node(struct device_node *np)
{
    mock_client.dev.refs = 1;
    mock_client.data = &mock_pmu;
    return &mock_client;
}
void *devm_kzalloc(struct device *dev, size_t sz, int gfp) { return calloc(1, sz); }
void *devm_ioremap(struct device *dev, uintptr_t start, size_t sz) { return (void *)start; }
struct resource *platform_get_resource_byname(struct platform_device *pdev, unsigned int type, const char *name)
{
    static struct resource r_pmgr, r_dwi, r_fuse;
    if (strcmp(name, "pmgr-cpu") == 0) {
        r_pmgr.start = (uintptr_t)&mmio_pmgr;
        r_pmgr.end = r_pmgr.start + 3;
        return &r_pmgr;
    }
    if (strcmp(name, "dwi") == 0) {
        r_dwi.start = (uintptr_t)mmio_dwi;
        r_dwi.end = r_dwi.start + sizeof(mmio_dwi) - 1;
        return &r_dwi;
    }
    if (strcmp(name, "fuse") == 0) {
        r_fuse.start = (uintptr_t)mmio_fuse;
        r_fuse.end = r_fuse.start + sizeof(mmio_fuse) - 1;
        return &r_fuse;
    }
    return NULL;
}
int regmap_read(struct regmap *m, unsigned int reg, unsigned int *val)
{
    *val = m->regs[reg];
    return 0;
}
int regmap_update_bits(struct regmap *m, unsigned int reg, unsigned int mask, unsigned int val)
{
    regmap_updates++;
    m->regs[reg] = (m->regs[reg] & ~mask) | (val & mask);
    return 0;
}

static void run_case(unsigned int init_ctrl, bool dwi_v, int reg_ret, bool gated)
{
    struct platform_device pdev = { 0 };

    memset(mmio_dwi, 0, sizeof(mmio_dwi));
    if (gated)
        mmio_dwi[DWI_CTL / 4] = DWI_GATED_SENTINEL;
    mock_regmap.regs[D1946_BUCK0_VSEL] = 0x90;
    mock_regmap.regs[D1946_DWI_BUCK_CTRL] = init_ctrl;
    dwi_voltage = dwi_v;
    mock_reg_ret = reg_ret;
    put_seen_ctrl = -1;
    regmap_updates = 0;

    int ret = apple_s5l8940x_cpufreq_probe(&pdev);
    assert(ret == reg_ret);

    if (reg_ret != 0) {
        assert(g_cpufreq == NULL);
        assert(mock_client.dev.refs == 0);
        assert(mock_regmap.regs[D1946_DWI_BUCK_CTRL] == init_ctrl);
        assert(put_seen_ctrl == (int)init_ctrl);
        if (gated)
            assert(regmap_updates == 0);
    } else {
        assert(g_cpufreq != NULL);
        if (!gated)
            assert((mock_regmap.regs[D1946_DWI_BUCK_CTRL] & D1946_DWI_BUCK0_EN) == D1946_DWI_BUCK0_EN);
        apple_s5l8940x_cpufreq_remove(&pdev);
        assert(g_cpufreq == NULL);
        assert(mock_client.dev.refs == 0);
        assert(mock_regmap.regs[D1946_DWI_BUCK_CTRL] == init_ctrl);
        assert(put_seen_ctrl == (int)init_ctrl);
    }
    free(pdev.drvdata);
}

int main(void)
{
    run_case(0x04, true,  -EBUSY, false); /* bit=0, reg fails, dwi_voltage=Y */
    run_case(0x05, true,  -EBUSY, false); /* bit=1, reg fails, dwi_voltage=Y */
    run_case(0x04, false, -EBUSY, false); /* bit=0, reg fails, dwi_voltage=N */
    run_case(0x05, false, -EBUSY, false); /* bit=1, reg fails, dwi_voltage=N */
    run_case(0x04, true,  -EBUSY, true);  /* gated DWI, reg fails -> untouched */
    run_case(0x04, true,  0,      false); /* probe ok + remove -> bit=0 restored */
    run_case(0x05, true,  0,      false); /* probe ok + remove -> bit=1 restored */
    puts("apple-s5l8940x-cpufreq DWI probe/remove cleanup (7 cases) passed");
    return 0;
}
"""


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="cpufreq-dwi-test-") as tmp:
        td = Path(tmp)
        (td / "linux").mkdir()
        for rel, content in STUBS.items():
            (td / rel).write_text(content)
        test_c = td / "test.c"
        test_bin = td / "test"
        test_c.write_text(HARNESS)
        subprocess.run(
            [
                "cc",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-Wno-unused-function",
                "-Wno-unused-parameter",
                "-Wno-unused-variable",
                f'-DDRIVER_PATH="{DRIVER}"',
                "-I",
                str(td),
                str(test_c),
                "-o",
                str(test_bin),
            ],
            check=True,
        )
        subprocess.run([str(test_bin)], check=True)


if __name__ == "__main__":
    main()
