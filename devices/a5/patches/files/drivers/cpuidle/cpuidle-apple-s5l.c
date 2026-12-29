// SPDX-License-Identifier: GPL-2.0-only
/*
 * CPU idle for 32-bit Apple S5L SoCs (A5 / A5X / A6), which have no PSCI.
 *
 * Without a cpuidle driver the idle loop never reaches the s2idle path, so
 * suspend-to-idle keeps the tick running and does not suspend timekeeping:
 * CLOCK_MONOTONIC counts the sleep, and service watchdogs armed before a
 * long sleep expire on wake. The core only enters a state above index 0 for
 * s2idle, and only one with a non-zero exit latency, hence the second state.
 *
 * Delegates to arch_cpu_idle() so secondary cores continue to enter the
 * PMGR power-down path (apple_s5l_idle -> cpu_suspend) instead of plain WFI,
 * which loses CPU1's L1 state on S5L894x/S5L895x.
 *
 * Ported from OrchardLinux/linux#161.
 */

#include <linux/cpu.h>
#include <linux/cpuidle.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/of.h>

static __cpuidle int apple_s5l_cpuidle_enter(struct cpuidle_device *dev,
					     struct cpuidle_driver *drv,
					     int index)
{
	arch_cpu_idle();
	return index;
}

static struct cpuidle_driver apple_s5l_cpuidle_driver = {
	.name = "apple_s5l_cpuidle",
	.owner = THIS_MODULE,
	.states = {
		{
			.enter = apple_s5l_cpuidle_enter,
			.exit_latency = 1,
			.target_residency = 1,
			.name = "WFI",
			.desc = "Apple S5L idle",
		},
		{
			.enter = apple_s5l_cpuidle_enter,
			.enter_s2idle = apple_s5l_cpuidle_enter,
			.exit_latency = 1,
			.target_residency = 1000,
			.name = "WFI-S2IDLE",
			.desc = "Apple S5L idle (s2idle)",
		},
	},
	.state_count = 2,
};

static const char *const apple_s5l_cpuidle_socs[] = {
	"apple,s5l8940x",
	"apple,s5l8942x",
	"apple,s5l8945x",
	"apple,s5l8950x",
	"apple,s5l8955x",
	NULL
};

static int __init apple_s5l_cpuidle_init(void)
{
	if (!of_machine_compatible_match(apple_s5l_cpuidle_socs))
		return -ENODEV;

	return cpuidle_register(&apple_s5l_cpuidle_driver, NULL);
}
module_init(apple_s5l_cpuidle_init);

static void __exit apple_s5l_cpuidle_exit(void)
{
	cpuidle_unregister(&apple_s5l_cpuidle_driver);
}
module_exit(apple_s5l_cpuidle_exit);

MODULE_DESCRIPTION("CPU idle for 32-bit Apple S5L SoCs");
MODULE_LICENSE("GPL");
