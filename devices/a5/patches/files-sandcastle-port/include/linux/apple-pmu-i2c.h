/*
 * Driver for I2C-based PMUs found on mobile devices with S5L8940X (Apple A5) SoCs.
 *
 * Copyright (C) 2020 Corellium LLC
 */

#ifndef _LINUX_INCLUDE_HX_PMU_I2C_H_
#define _LINUX_INCLUDE_HX_PMU_I2C_H_

#include <linux/device.h>
#include <linux/regmap.h>

struct apple_pmu_i2c {
    struct device *dev;
    struct regmap *regmap;
    struct regmap_config config;
};

/* Set by the D1946 driver while the PMU is armed for sleep: the last step
 * (0x1b |= 2), for the platform's sleep code to call at the last moment,
 * with interrupts off, after its wake marker is in DRAM. */
extern int (*apple_pmu_sleep_go)(void);

#endif
