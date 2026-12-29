// SPDX-License-Identifier: GPL-2.0-only
/*
 * vxd-dt -- add the video decoder's device-tree nodes to a running kernel.
 *
 * Module development only, as tools/audio/dtmod does for the speakers: the
 * nodes are the ones dts/p105ap.dts carries, added with an of_changeset so
 * the clock and decoder devices probe through their DT paths.
 *
 *   insmod vxd-dt.ko; insmod apple-vxd.ko
 *
 * Power: HPERF-NRT (PMGR power state 0x2c) with its two bridges, whose
 * settings iBoot's bridge-settings list 1 gives and iOS replays every time
 * the state comes on, then VDEC (0x30) under it.  The gate driver names a
 * clock after its node, so clock-output-names must be the node name for the
 * parent link to resolve; the decoder lists both states anyway, in order.
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>

static struct of_changeset ocs;

static struct device_node *node(struct device_node *parent, const char *full, u32 ph)
{
	struct device_node *np = of_changeset_create_node(&ocs, parent, full);

	if (!np)
		return NULL;
	np->name = kstrndup(full, strcspn(full, "@"), GFP_KERNEL);
	np->phandle = ph;
	of_node_set_flag(np, OF_OVERLAY);
	return np;
}

#define PH_NRT_PS	0x7fe0
#define PH_VDEC_PS	0x7fe1

/* base index (1: 0x38e00000, 2: 0x38f00000), offset, value */
static const u32 nrt_post_up[] = {
	1, 0x10, 0x1010, 1, 0x14, 0x808, 1, 0x28, 0x1010, 1, 0x2c, 0x808,
	1, 0x00, 0x3f3f, 1, 0x04, 0xf0f,
	2, 0x408, 0, 2, 0x408, 0x01000001, 2, 0x408, 0x02000002, 2, 0x408, 0x03000003,
	2, 0x40c, 0, 2, 0x40c, 0x01000001, 2, 0x40c, 0x02000002, 2, 0x40c, 0x03000003,
	1, 0x48, 0, 1, 0x18, 3, 1, 0x30, 3,
};

static int __init vxd_dt_init(void)
{
	struct device_node *soc, *ref, *np;
	u32 nrt_reg[] = { 0xf10102c, 4, 0x8e00000, 0x1000, 0x8f00000, 0x1000 };
	u32 vdec_reg[] = { 0xf101030, 4 };
	u32 vxd_reg[] = { 0x8100000, 0x8000 };
	u32 vxd_clocks[] = { PH_NRT_PS, PH_VDEC_PS };
	int ret = -ENODEV;

	soc = of_find_node_by_path("/soc@30000000");
	ref = of_find_node_by_path("/refclk24mhz");
	if (!soc || !ref || !ref->phandle)
		goto out;
	np = of_find_compatible_node(NULL, NULL, "apple,s5l8940x-vxd");
	if (np) {
		of_node_put(np);
		ret = -EEXIST;
		goto out;
	}

	of_changeset_init(&ocs);
	np = node(soc, "nrt-ps@f10102c", PH_NRT_PS);
	of_changeset_add_prop_string(&ocs, np, "compatible", "apple,s5l8940x-pmgr-clk-gate");
	of_changeset_add_prop_u32_array(&ocs, np, "reg", nrt_reg, ARRAY_SIZE(nrt_reg));
	of_changeset_add_prop_u32(&ocs, np, "#clock-cells", 0);
	of_changeset_add_prop_u32(&ocs, np, "clocks", ref->phandle);
	of_changeset_add_prop_string(&ocs, np, "clock-output-names", "nrt-ps");
	of_changeset_add_prop_u32_array(&ocs, np, "post-up", nrt_post_up, ARRAY_SIZE(nrt_post_up));
	of_changeset_add_prop_u32(&ocs, np, "phandle", PH_NRT_PS);

	np = node(soc, "vdec-ps@f101030", PH_VDEC_PS);
	of_changeset_add_prop_string(&ocs, np, "compatible", "apple,s5l8940x-pmgr-clk-gate");
	of_changeset_add_prop_u32_array(&ocs, np, "reg", vdec_reg, ARRAY_SIZE(vdec_reg));
	of_changeset_add_prop_u32(&ocs, np, "#clock-cells", 0);
	of_changeset_add_prop_u32(&ocs, np, "clocks", PH_NRT_PS);
	of_changeset_add_prop_string(&ocs, np, "clock-output-names", "vdec-ps");
	of_changeset_add_prop_u32(&ocs, np, "phandle", PH_VDEC_PS);

	np = node(soc, "video-decoder@8100000", 0);
	of_changeset_add_prop_string(&ocs, np, "compatible", "apple,s5l8940x-vxd");
	of_changeset_add_prop_u32_array(&ocs, np, "reg", vxd_reg, ARRAY_SIZE(vxd_reg));
	of_changeset_add_prop_u32(&ocs, np, "interrupts", 50);
	of_changeset_add_prop_u32_array(&ocs, np, "clocks", vxd_clocks, 2);

	ret = of_changeset_apply(&ocs);
	if (ret)
		of_changeset_destroy(&ocs);
	else
		pr_info("vxd-dt: video decoder nodes added\n");
out:
	of_node_put(soc);
	of_node_put(ref);
	return ret;
}

static void __exit vxd_dt_exit(void)
{
	of_changeset_revert(&ocs);
	of_changeset_destroy(&ocs);
}

module_init(vxd_dt_init);
module_exit(vxd_dt_exit);
MODULE_DESCRIPTION("iPad mini 1 video decoder device-tree nodes, for module development");
MODULE_LICENSE("GPL");
