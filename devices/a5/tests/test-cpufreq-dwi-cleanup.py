#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host check of apple-s5l8940x-cpufreq DWI Buck 0 handoff and error cleanup.

Compiles apple-s5l8940x-cpufreq.c against minimal kernel header stubs and
verifies that cpufreq_register_driver() failure and driver remove() restore
the original D1946_DWI_BUCK0_EN bit (both 0 and 1, preserving other bits)
before releasing the PMU device reference, and that the panic/restart
notifiers raise VDD_CPU to the max-OPP code only while DWI owns Buck 0.
Also checks the per-SoC fuse base voltages, and that a compatible without
them probes frequency-only instead of dereferencing NULL match data.
Tests voltage policy retries after timeouts before and after a DWI send.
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
    "linux/delay.h": "extern void udelay(unsigned int us);\n",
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
/* Model the kernel setter's assignment for the inputs used below. */
static inline int param_set_bool(const char *val, const struct kernel_param *kp)
{
    if (!val || !strcmp(val, "Y"))
        *(bool *)kp->arg = true;
    else if (!strcmp(val, "N"))
        *(bool *)kp->arg = false;
    else
        return -EINVAL;
    return 0;
}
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
    "linux/notifier.h": """
#define NOTIFY_DONE 0x0000
struct notifier_block {
    int (*notifier_call)(struct notifier_block *nb, unsigned long action, void *data);
    struct notifier_block *next;
    int priority;
};
struct atomic_notifier_head { struct notifier_block *head; };
extern int atomic_notifier_chain_register(struct atomic_notifier_head *nh, struct notifier_block *nb);
extern int atomic_notifier_chain_unregister(struct atomic_notifier_head *nh, struct notifier_block *nb);
""",
    "linux/panic_notifier.h": """
extern struct atomic_notifier_head panic_notifier_list;
""",
    "linux/reboot.h": """
extern int register_restart_handler(struct notifier_block *nb);
extern int unregister_restart_handler(struct notifier_block *nb);
""",
    "linux/of.h": """
struct device_node { int dummy; };
struct of_device_id { const char *compatible; const void *data; };
extern int of_property_count_u32_elems(const struct device_node *np, const char *prop);
extern int of_property_read_u32_array(const struct device_node *np, const char *prop, u32 *out, size_t sz);
extern int of_property_read_u32(const struct device_node *np, const char *prop, u32 *out);
extern struct device_node *of_parse_phandle(const struct device_node *np, const char *prop, int idx);
extern void of_node_put(struct device_node *np);
extern struct i2c_client *of_find_i2c_device_by_node(struct device_node *np);
""",
    "linux/property.h": """
struct device;
extern const void *device_get_match_data(const struct device *dev);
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
static int dwi_busy_before_send;
static int dwi_busy_after_send;
static int dwi_send_count;
static int udelay_count;
static u8 hw_rail_code;
static bool hw_late_complete;
static u8 hw_clock_rail_mismatch;

void udelay(unsigned int us)
{
    if (us >= CPU_SLEW_DELAY_US)
        udelay_count++;
}

u32 readl(const volatile void *addr) { return *(const u32 *)addr; }
void writel(u32 val, volatile void *addr)
{
    u32 *p = (u32 *)addr;
    if (p == &mmio_dwi[DWI_CTL / 4]) {
        if (val == DWI_CTL_SEND) {
            dwi_send_count++;
            if (dwi_busy_after_send > 0) {
                dwi_busy_after_send--;
                *p = val | DWI_CTL_BUSY;
                if (hw_late_complete)
                    hw_rail_code = (u8)(mmio_dwi[DWI_DATA / 4] & 0xffU);
                return;
            }
            hw_rail_code = (u8)(mmio_dwi[DWI_DATA / 4] & 0xffU);
        }
        *p = val & ~DWI_CTL_BUSY;
    } else if (p == &mmio_pmgr) {
        /* Raising to high clock (0x80000001) while hardware rail is below high code is an undervolt */
        if (val == 0x80000001 && hw_rail_code < g_cpufreq->opps[g_cpufreq->max_idx].pmu_code)
            hw_clock_rail_mismatch++;
        *p = val;
    } else {
        *p = val;
    }
}
struct atomic_notifier_head panic_notifier_list;
static struct notifier_block *panic_nb_reg;
static struct notifier_block *restart_nb_reg;

int atomic_notifier_chain_register(struct atomic_notifier_head *nh, struct notifier_block *nb)
{
    assert(nh == &panic_notifier_list);
    assert(panic_nb_reg == NULL);
    panic_nb_reg = nb;
    return 0;
}
int atomic_notifier_chain_unregister(struct atomic_notifier_head *nh, struct notifier_block *nb)
{
    assert(nh == &panic_notifier_list);
    assert(panic_nb_reg == nb);
    panic_nb_reg = NULL;
    return 0;
}
int register_restart_handler(struct notifier_block *nb)
{
    assert(restart_nb_reg == NULL);
    restart_nb_reg = nb;
    return 0;
}
int unregister_restart_handler(struct notifier_block *nb)
{
    assert(restart_nb_reg == nb);
    restart_nb_reg = NULL;
    return 0;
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
/* Look the node's compatible up in the driver's own match table, as
 * of_device_get_match_data() does; NULL if it isn't listed (driver_override). */
static const char *mock_compatible = "apple,s5l8942x-cpufreq";
const void *device_get_match_data(const struct device *dev)
{
    const struct of_device_id *id;

    for (id = apple_s5l8940x_cpufreq_of_match; id->compatible; id++)
        if (strcmp(id->compatible, mock_compatible) == 0)
            return id->data;
    return NULL;
}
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

    mmio_pmgr = 0x80000001;
    memset(mmio_dwi, 0, sizeof(mmio_dwi));
    if (gated)
        mmio_dwi[DWI_CTL / 4] = DWI_GATED_SENTINEL;
    mock_regmap.regs[D1946_BUCK0_VSEL] = 0x90;
    mock_regmap.regs[D1946_DWI_BUCK_CTRL] = init_ctrl;
    dwi_voltage = dwi_v;
    mock_reg_ret = reg_ret;
    put_seen_ctrl = -1;
    regmap_updates = 0;
    dwi_busy_before_send = 0;
    dwi_busy_after_send = 0;
    dwi_send_count = 0;
    udelay_count = 0;
    hw_rail_code = 0x90;
    hw_late_complete = false;
    hw_clock_rail_mismatch = 0;
    panic_nb_reg = NULL;
    restart_nb_reg = NULL;

    int ret = apple_s5l8940x_cpufreq_probe(&pdev);
    assert(ret == reg_ret);

    if (reg_ret != 0) {
        assert(panic_nb_reg == NULL && restart_nb_reg == NULL);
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
        if (g_cpufreq->dwi_ready) {
            assert(panic_nb_reg == &g_cpufreq->panic_nb && panic_nb_reg->priority == 255);
            assert(restart_nb_reg == &g_cpufreq->restart_nb && restart_nb_reg->priority == 255);
        } else {
            assert(panic_nb_reg == NULL && restart_nb_reg == NULL);
        }
        apple_s5l8940x_cpufreq_remove(&pdev);
        assert(panic_nb_reg == NULL && restart_nb_reg == NULL);
        assert(g_cpufreq == NULL);
        assert(mock_client.dev.refs == 0);
        assert(mock_regmap.regs[D1946_DWI_BUCK_CTRL] == init_ctrl);
        assert(put_seen_ctrl == (int)init_ctrl);
    }
    free(pdev.drvdata);
}

static void run_timeout_cases(void)
{
    struct platform_device pdev = { 0 };
    struct cpufreq_policy pol = { 0 };
    u8 low_code, high_code;

    panic_nb_reg = NULL;
    restart_nb_reg = NULL;

    /* Case 8: pre-send busy timeout is retryable and never marks rail unknown */
    mmio_pmgr = 0x80000001;
    memset(mmio_dwi, 0, sizeof(mmio_dwi));
    mock_regmap.regs[D1946_BUCK0_VSEL] = 0x90;
    mock_regmap.regs[D1946_DWI_BUCK_CTRL] = 0x04;
    dwi_voltage = true;
    mock_reg_ret = 0;
    dwi_busy_after_send = 0;
    hw_late_complete = false;
    hw_clock_rail_mismatch = 0;
    assert(apple_s5l8940x_cpufreq_probe(&pdev) == 0);
    low_code = g_cpufreq->opps[0].pmu_code;
    high_code = g_cpufreq->opps[1].pmu_code;
    assert(low_code < high_code);

    mmio_dwi[DWI_CTL / 4] = DWI_CTL_BUSY; /* busy before send */
    assert(apple_s5l8940x_target_index(&pol, 0) == -ETIMEDOUT);
    assert(!g_cpufreq->dwi_code_unknown);
    assert(g_cpufreq->cur_code == high_code);
    /* Clear busy and retry -> succeeds */
    mmio_dwi[DWI_CTL / 4] = 0;
    assert(apple_s5l8940x_target_index(&pol, 0) == 0);
    assert(g_cpufreq->cur_code == low_code);
    assert(apple_s5l8940x_target_index(&pol, 1) == 0);
    assert(g_cpufreq->cur_code == high_code);
    assert(hw_clock_rail_mismatch == 0);
    apple_s5l8940x_cpufreq_remove(&pdev);
    free(pdev.drvdata);

    /* Case 9: post-send timeout on lower + late completion -> holds runtime,
     * and restore_boot() forces high_code + 200 us delay before raising clock */
    mmio_pmgr = 0x80000001;
    memset(mmio_dwi, 0, sizeof(mmio_dwi));
    mock_regmap.regs[D1946_BUCK0_VSEL] = 0x90;
    mock_regmap.regs[D1946_DWI_BUCK_CTRL] = 0x04;
    dwi_voltage = true;
    mock_reg_ret = 0;
    dwi_busy_after_send = 0;
    hw_late_complete = true;
    hw_clock_rail_mismatch = 0;
    assert(apple_s5l8940x_cpufreq_probe(&pdev) == 0);

    dwi_busy_after_send = 1;
    assert(apple_s5l8940x_target_index(&pol, 0) == -ETIMEDOUT);
    assert(mmio_pmgr == 0x80000002); /* clock lowered */
    assert(hw_rail_code == low_code); /* late completion landed on rail */
    assert(g_cpufreq->dwi_code_unknown);

    /* Runtime raise must be held (-EIO), never raising clock on ambiguous rail */
    assert(apple_s5l8940x_target_index(&pol, 1) == -EIO);
    assert(mmio_pmgr == 0x80000002);
    assert(hw_clock_rail_mismatch == 0);

    /* Now DWI recovers; restore_boot() must force raise + 200 us delay before raising clock */
    mmio_dwi[DWI_CTL / 4] = 0;
    dwi_send_count = 0;
    udelay_count = 0;
    apple_s5l8940x_cpufreq_remove(&pdev);
    assert(dwi_send_count == 1);
    assert(udelay_count >= 1);
    assert(hw_rail_code == high_code);
    assert(mmio_pmgr == 0x80000001);
    assert(hw_clock_rail_mismatch == 0);
    assert(mock_regmap.regs[D1946_DWI_BUCK_CTRL] == 0x04);
    free(pdev.drvdata);

    /* Case 10: post-send timeout + DWI stays stuck during shutdown/restore_boot
     * (orig bit=0): clock must NOT be raised, Buck 0 safely returns to I2C */
    mmio_pmgr = 0x80000001;
    memset(mmio_dwi, 0, sizeof(mmio_dwi));
    mock_regmap.regs[D1946_BUCK0_VSEL] = 0x90;
    mock_regmap.regs[D1946_DWI_BUCK_CTRL] = 0x04;
    dwi_voltage = true;
    hw_late_complete = true;
    hw_clock_rail_mismatch = 0;
    assert(apple_s5l8940x_cpufreq_probe(&pdev) == 0);

    dwi_busy_after_send = 1;
    assert(apple_s5l8940x_target_index(&pol, 0) == -ETIMEDOUT);
    assert(mmio_pmgr == 0x80000002);

    /* Keep DWI busy through shutdown: clock stays low, Buck 0 returns to I2C */
    udelay_count = 0;
    apple_s5l8940x_cpufreq_shutdown(&pdev);
    assert(mmio_pmgr == 0x80000002); /* never raised clock */
    assert(hw_clock_rail_mismatch == 0);
    assert(mock_regmap.regs[D1946_DWI_BUCK_CTRL] == 0x04);
    assert(udelay_count >= 1);
    /* After .shutdown the notifiers stay registered but must not touch DWI */
    dwi_send_count = 0;
    assert(restart_nb_reg != NULL);
    assert(restart_nb_reg->notifier_call(restart_nb_reg, 0, NULL) == NOTIFY_DONE);
    assert(panic_nb_reg->notifier_call(panic_nb_reg, 0, NULL) == NOTIFY_DONE);
    assert(dwi_send_count == 0);
    assert(mmio_pmgr == 0x80000002);
    panic_nb_reg = NULL;
    restart_nb_reg = NULL;
    g_cpufreq = NULL;
    free(pdev.drvdata);

    /* Case 11: post-send timeout + DWI stays stuck during shutdown (orig bit=1):
     * clock must NOT be raised, Buck 0 control stays enabled */
    mmio_pmgr = 0x80000001;
    memset(mmio_dwi, 0, sizeof(mmio_dwi));
    mock_regmap.regs[D1946_BUCK0_VSEL] = 0x90;
    mock_regmap.regs[D1946_DWI_BUCK_CTRL] = 0x05;
    dwi_voltage = true;
    hw_late_complete = true;
    hw_clock_rail_mismatch = 0;
    assert(apple_s5l8940x_cpufreq_probe(&pdev) == 0);

    dwi_busy_after_send = 1;
    assert(apple_s5l8940x_target_index(&pol, 0) == -ETIMEDOUT);
    apple_s5l8940x_cpufreq_shutdown(&pdev);
    assert(mmio_pmgr == 0x80000002);
    assert(hw_clock_rail_mismatch == 0);
    assert(mock_regmap.regs[D1946_DWI_BUCK_CTRL] == 0x05);
    panic_nb_reg = NULL;
    restart_nb_reg = NULL;
    g_cpufreq = NULL;
    free(pdev.drvdata);
}

static void notifier_probe(struct platform_device *pdev, bool dwi_v)
{
    mmio_pmgr = 0x80000001;
    memset(mmio_dwi, 0, sizeof(mmio_dwi));
    mock_regmap.regs[D1946_BUCK0_VSEL] = 0x90;
    mock_regmap.regs[D1946_DWI_BUCK_CTRL] = 0x04;
    dwi_voltage = dwi_v;
    mock_reg_ret = 0;
    dwi_busy_after_send = 0;
    hw_late_complete = false;
    hw_rail_code = 0x90;
    hw_clock_rail_mismatch = 0;
    panic_nb_reg = NULL;
    restart_nb_reg = NULL;
    assert(apple_s5l8940x_cpufreq_probe(pdev) == 0);
}

static void run_notifier_cases(void)
{
    struct platform_device pdev = { 0 };
    struct cpufreq_policy pol = { 0 };
    u8 low_code, high_code;

    /* Case 12: panic at the low OPP raises VDD_CPU to the max-OPP code (+ slew delay),
     * without touching the clock or Buck 0 ownership */
    notifier_probe(&pdev, true);
    low_code = g_cpufreq->opps[0].pmu_code;
    high_code = g_cpufreq->opps[g_cpufreq->max_idx].pmu_code;
    assert(apple_s5l8940x_target_index(&pol, 0) == 0);
    assert(hw_rail_code == low_code && mmio_pmgr == 0x80000002);
    assert(panic_nb_reg != NULL && restart_nb_reg != NULL);
    dwi_send_count = 0;
    udelay_count = 0;
    assert(panic_nb_reg->notifier_call(panic_nb_reg, 0, NULL) == NOTIFY_DONE);
    assert(dwi_send_count == 1 && udelay_count == 1);
    assert(hw_rail_code == high_code && g_cpufreq->cur_code == high_code);
    assert(mmio_pmgr == 0x80000002);
    assert((mock_regmap.regs[D1946_DWI_BUCK_CTRL] & D1946_DWI_BUCK0_EN) == D1946_DWI_BUCK0_EN);

    /* Case 13: the restart handler (panic -> emergency_restart) does the same, idempotently */
    assert(apple_s5l8940x_target_index(&pol, 0) == 0);
    assert(hw_rail_code == low_code);
    dwi_send_count = 0;
    assert(restart_nb_reg->notifier_call(restart_nb_reg, 0, NULL) == NOTIFY_DONE);
    assert(dwi_send_count == 1 && hw_rail_code == high_code);
    assert(restart_nb_reg->notifier_call(restart_nb_reg, 0, NULL) == NOTIFY_DONE);
    assert(dwi_send_count == 2 && hw_rail_code == high_code);

    /* Case 14: DWI wedged at panic time: bounded, no send, no slew delay, still NOTIFY_DONE */
    assert(apple_s5l8940x_target_index(&pol, 0) == 0);
    mmio_dwi[DWI_CTL / 4] = DWI_CTL_BUSY;
    dwi_send_count = 0;
    udelay_count = 0;
    assert(panic_nb_reg->notifier_call(panic_nb_reg, 0, NULL) == NOTIFY_DONE);
    assert(dwi_send_count == 0 && udelay_count == 0);
    assert(hw_rail_code == low_code);
    mmio_dwi[DWI_CTL / 4] = 0;

    /* remove() unregisters both; a late call with no driver bound is a no-op */
    apple_s5l8940x_cpufreq_remove(&pdev);
    assert(panic_nb_reg == NULL && restart_nb_reg == NULL && g_cpufreq == NULL);
    dwi_send_count = 0;
    assert(apple_s5l8940x_cpufreq_emergency_voltage(NULL, 0, NULL) == NOTIFY_DONE);
    assert(dwi_send_count == 0);
    free(pdev.drvdata);

    /* Case 15: dwi_voltage=N keeps DWI in standby at max: notifiers registered, rail stays max */
    notifier_probe(&pdev, false);
    high_code = g_cpufreq->opps[g_cpufreq->max_idx].pmu_code;
    assert(g_cpufreq->dwi_ready);
    assert(apple_s5l8940x_target_index(&pol, 0) == 0);
    assert(hw_rail_code == high_code);
    assert(panic_nb_reg->notifier_call(panic_nb_reg, 0, NULL) == NOTIFY_DONE);
    assert(hw_rail_code == high_code);
    apple_s5l8940x_cpufreq_remove(&pdev);
    assert(panic_nb_reg == NULL && restart_nb_reg == NULL);
    free(pdev.drvdata);

    /* Case 16: clean .shutdown hands Buck 0 back; the still-registered notifiers are no-ops */
    notifier_probe(&pdev, true);
    assert(apple_s5l8940x_target_index(&pol, 0) == 0);
    apple_s5l8940x_cpufreq_shutdown(&pdev);
    assert(!g_cpufreq->dwi_ready);
    assert(mock_regmap.regs[D1946_DWI_BUCK_CTRL] == 0x04);
    dwi_send_count = 0;
    assert(panic_nb_reg->notifier_call(panic_nb_reg, 0, NULL) == NOTIFY_DONE);
    assert(restart_nb_reg->notifier_call(restart_nb_reg, 0, NULL) == NOTIFY_DONE);
    assert(dwi_send_count == 0);
    panic_nb_reg = NULL;
    restart_nb_reg = NULL;
    g_cpufreq = NULL;
    free(pdev.drvdata);
}

/* Fuse fields low = 2, mid = 0, high = 4, as read on an S5L8940X (K93). */
static void run_fuse_bases_case(const struct apple_cpu_fuse_bases *bases,
                                unsigned int low, unsigned int mid, unsigned int high)
{
    struct apple_s5l8940x_cpufreq priv = { 0 };
    u32 fuse[2] = { 0x40000000, 0x00000008 };
    unsigned int mv_low, mv_mid, mv_high;

    priv.fuse = (void *)fuse;
    assert(apple_decode_cpu_fuses(&priv, bases, &mv_low, &mv_mid, &mv_high));
    assert(mv_low == low && mv_mid == mid && mv_high == high);
}

static void run_match_data_cases(void)
{
    struct platform_device pdev = { 0 };
    struct cpufreq_policy pol = { 0 };
    const u32 saved_fuse[2] = { mmio_fuse[0], mmio_fuse[1] };

    /* Case 19: probe takes the bases from the compatible's match data:
     * apple,s5l8940x-cpufreq with the K93 fuses gives 925/1175 mV */
    mmio_fuse[0] = 0x40000000;
    mmio_fuse[1] = 0x00000008;
    mock_compatible = "apple,s5l8940x-cpufreq";
    notifier_probe(&pdev, true);
    assert(g_cpufreq->dwi_ready);
    assert(g_cpufreq->opps[0].mv == 925);
    assert(g_cpufreq->opps[g_cpufreq->max_idx].mv == 1175);
    assert(g_cpufreq->opps[0].pmu_code == d1946_mv_to_code(925));
    apple_s5l8940x_cpufreq_remove(&pdev);
    assert(g_cpufreq == NULL && mock_client.dev.refs == 0);
    free(pdev.drvdata);

    /* Case 20: no match data (a compatible outside the table, bound through
     * driver_override, or a new table entry without .data) probes
     * frequency-only: no fuse decode, no PMU reference, no DWI, Buck 0
     * untouched, no notifiers */
    mock_compatible = "apple,s5l8945x-cpufreq";
    regmap_updates = 0;
    dwi_send_count = 0;
    notifier_probe(&pdev, true);
    assert(!g_cpufreq->dwi_ready && g_cpufreq->pmu_client == NULL);
    assert(g_cpufreq->opps[0].pmu_code == 0);
    assert(g_cpufreq->opps[g_cpufreq->max_idx].pmu_code == 0);
    assert(panic_nb_reg == NULL && restart_nb_reg == NULL);
    assert(apple_s5l8940x_target_index(&pol, 0) == 0);
    assert(mmio_pmgr == 0x80000002);
    assert(dwi_send_count == 0 && regmap_updates == 0);
    assert(mock_regmap.regs[D1946_DWI_BUCK_CTRL] == 0x04);
    apple_s5l8940x_cpufreq_remove(&pdev);
    assert(g_cpufreq == NULL && mock_client.dev.refs == 0);
    assert(mmio_pmgr == 0x80000001);
    free(pdev.drvdata);
    mock_compatible = "apple,s5l8942x-cpufreq";

    mmio_fuse[0] = saved_fuse[0];
    mmio_fuse[1] = saved_fuse[1];
}

/* Cases 21-24: either direction at the low OPP needs a Buck 0 write. */
static void run_voltage_param_case(bool enable, bool after_send)
{
    struct kernel_param kp = { .arg = &dwi_voltage };
    struct platform_device pdev = { 0 };
    struct cpufreq_policy pol = { 0 };
    const char *request = enable ? "Y" : "N";
    u8 target;

    notifier_probe(&pdev, !enable);
    assert(apple_s5l8940x_target_index(&pol, 0) == 0);
    target = g_cpufreq->opps[enable ? 0 : g_cpufreq->max_idx].pmu_code;
    assert(hw_rail_code != target);

    dwi_send_count = 0;
    if (after_send)
        dwi_busy_after_send = 1;
    else
        mmio_dwi[DWI_CTL / 4] = DWI_CTL_BUSY;
    assert(param_set_dwi_voltage(request, &kp) == -ETIMEDOUT);
    assert(dwi_voltage == !enable);
    assert(g_cpufreq->dwi_code_unknown == after_send);
    assert(dwi_send_count == (int)after_send);

    mmio_dwi[DWI_CTL / 4] = 0;
    dwi_send_count = 0;
    if (after_send) {
        /* The rail is still unknown even though the bus is idle again. */
        assert(param_set_dwi_voltage(request, &kp) == -EIO);
        assert(dwi_voltage == !enable && dwi_send_count == 0);
    } else {
        assert(param_set_dwi_voltage(request, &kp) == 0);
        assert(dwi_voltage == enable && dwi_send_count == 1);
        assert(hw_rail_code == target);
        assert(param_set_dwi_voltage(request, &kp) == 0);
        assert(param_set_dwi_voltage("?", &kp) == -EINVAL);
        assert(dwi_voltage == enable && dwi_send_count == 1);
    }
    apple_s5l8940x_cpufreq_remove(&pdev);
    assert(hw_clock_rail_mismatch == 0);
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
    run_timeout_cases();
    run_notifier_cases();
    run_fuse_bases_case(&s5l8940x_fuse_bases, 925, 975, 1175);
    run_fuse_bases_case(&s5l8942x_fuse_bases, 850, 875, 1075);
    run_match_data_cases();
    run_voltage_param_case(false, false);
    run_voltage_param_case(false, true);
    run_voltage_param_case(true, false);
    run_voltage_param_case(true, true);
    puts("apple-s5l8940x-cpufreq DWI cleanup, timeout safety, panic/restart notifiers, fuse bases and policy retries (24 cases) passed");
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
