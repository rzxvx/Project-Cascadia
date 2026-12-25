// SPDX-License-Identifier: GPL-2.0-only
/*
 * Swift (A6/A6X) bring-up probe: dump the CP15 ID registers and try the PMU.
 * Every access runs under an undef hook, so a register Swift does not have
 * prints UNDEF instead of killing the idle task.  Remove once the PMU is sorted.
 */
#define pr_fmt(fmt) "swift-probe: " fmt

#include <linux/delay.h>
#include <linux/gfp.h>
#include <linux/highmem.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/mm.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/moduleparam.h>
#include <linux/smp.h>
#include <asm/barrier.h>
#include <asm/cputype.h>
#include <asm/traps.h>

static int probe_fault;

static int probe_undef(struct pt_regs *regs, unsigned int instr)
{
	probe_fault = 1;
	regs->ARM_pc += 4;
	return 0;
}

static struct undef_hook probe_hook = {
	.instr_mask = 0x0f000e10,	/* mrc/mcr to cp14 or cp15 */
	.instr_val  = 0x0e000e10,
	.fn = probe_undef,
};

#define RD(name, cp, op1, crn, crm, op2) do {				\
	u32 v = 0xdeadbeef;						\
	probe_fault = 0;						\
	asm volatile("mrc " #cp ", " #op1 ", %0, " #crn ", " #crm ", " #op2 : "+r"(v)); \
	pr_err("%-11s %08x%s\n", name, v, probe_fault ? " UNDEF" : "");	\
} while (0)

#define WR(name, val, cp, op1, crn, crm, op2) do {			\
	u32 v = (val);							\
	probe_fault = 0;						\
	asm volatile("mcr " #cp ", " #op1 ", %0, " #crn ", " #crm ", " #op2 :: "r"(v)); \
	if (probe_fault)						\
		pr_err("write %-6s UNDEF\n", name);			\
} while (0)

static u32 rd_pmccntr(void)
{
	u32 v = 0xdeadbeef;

	asm volatile("mrc p15, 0, %0, c9, c13, 0" : "+r"(v));
	return v;
}

static int __init swift_probe(void)
{
	u32 a, b, c;

	if (read_cpuid_implementor() != 0x61)
		return 0;
	register_undef_hook(&probe_hook);

	RD("MIDR", p15, 0, c0, c0, 0);
	RD("CTR", p15, 0, c0, c0, 1);
	RD("MPIDR", p15, 0, c0, c0, 5);
	RD("REVIDR", p15, 0, c0, c0, 6);
	RD("ID_PFR0", p15, 0, c0, c1, 0);
	RD("ID_PFR1", p15, 0, c0, c1, 1);
	RD("ID_DFR0", p15, 0, c0, c1, 2);
	RD("ID_MMFR0", p15, 0, c0, c1, 4);
	RD("ID_MMFR1", p15, 0, c0, c1, 5);
	RD("ID_MMFR2", p15, 0, c0, c1, 6);
	RD("ID_MMFR3", p15, 0, c0, c1, 7);
	RD("ID_ISAR0", p15, 0, c0, c2, 0);
	RD("ID_ISAR1", p15, 0, c0, c2, 1);
	RD("ID_ISAR2", p15, 0, c0, c2, 2);
	RD("ID_ISAR3", p15, 0, c0, c2, 3);
	RD("ID_ISAR4", p15, 0, c0, c2, 4);
	RD("ID_ISAR5", p15, 0, c0, c2, 5);
	RD("CLIDR", p15, 1, c0, c0, 1);
	RD("AIDR", p15, 1, c0, c0, 7);
	RD("SCTLR", p15, 0, c1, c0, 0);
	RD("ACTLR", p15, 0, c1, c0, 1);
	RD("CPACR", p15, 0, c1, c0, 2);
	RD("SCR", p15, 0, c1, c1, 0);
	RD("NSACR", p15, 0, c1, c1, 2);
	RD("CBAR", p15, 4, c15, c0, 0);
	RD("L2CTLR", p15, 1, c9, c0, 2);
	RD("L2ECTLR", p15, 1, c9, c0, 3);
	RD("DBGDIDR", p14, 0, c0, c0, 0);
	RD("PMUSERENR", p15, 0, c9, c14, 0);
	RD("PMINTENSET", p15, 0, c9, c14, 1);
	RD("PMCR", p15, 0, c9, c12, 0);
	RD("PMCNTENSET", p15, 0, c9, c12, 1);
	RD("PMOVSR", p15, 0, c9, c12, 3);
	RD("PMSELR", p15, 0, c9, c12, 5);
	RD("PMCEID0", p15, 0, c9, c12, 6);
	RD("PMCEID1", p15, 0, c9, c12, 7);

	a = rd_pmccntr();
	udelay(1000);
	b = rd_pmccntr();
	pr_err("PMCCNTR idle: %08x -> %08x\n", a, b);

	/* PMCR: E | C(reset cycle counter), then enable the cycle counter */
	WR("PMCR", 0x5, p15, 0, c9, c12, 0);
	WR("PMCNTENSET", 0x80000000, p15, 0, c9, c12, 1);
	RD("PMCR(rb)", p15, 0, c9, c12, 0);
	RD("PMCNTEN(rb)", p15, 0, c9, c12, 1);
	a = rd_pmccntr();
	udelay(1000);
	b = rd_pmccntr();
	c = rd_pmccntr();
	pr_err("PMCCNTR after E|C: %08x -> %08x -> %08x (1ms apart, 2nd read immediate)\n", a, b, c);

	/* event counter 0 counting CPU cycles (event 0x11) */
	WR("PMSELR", 0, p15, 0, c9, c12, 5);
	WR("PMXEVTYPER", 0x11, p15, 0, c9, c13, 1);
	WR("PMCNTENSET", 0x80000001, p15, 0, c9, c12, 1);
	RD("PMXEVCNTR", p15, 0, c9, c13, 2);
	udelay(1000);
	RD("PMXEVCNTR", p15, 0, c9, c13, 2);
	a = rd_pmccntr();
	udelay(1000);
	b = rd_pmccntr();
	pr_err("PMCCNTR after evt0: %08x -> %08x\n", a, b);

	unregister_undef_hook(&probe_hook);
	return 0;
}
late_initcall(swift_probe);

/*
 * The Swift tuning registers iOS's kernel sets at every core's start (xnu start code at 0x800b3370 in
 * the 12H321 kernelcache, the path for MIDR variant.revision >= 3.0): implementation-defined cp15 c15
 * bits that iBoot does not set.  A latency test (tools/p102/lat) shows no L2 cache effect under Linux
 * (180 ns beyond 32 KB), so this applies them one step at a time to see which one matters.
 *
 *   echo MASK > /sys/module/apple_probe/parameters/tune     bit n = step n, on every online CPU
 *                                                           bit 8 = only log the registers
 */
#define SW_RMW(step, mask, op1, crn, crm, op2, orbits) do {						\
	if ((mask) & BIT(step)) {									\
		u32 o = 0xdeadbeef, n = 0xdeadbeef, v;							\
		probe_fault = 0;									\
		asm volatile("mrc p15, " #op1 ", %0, " #crn ", " #crm ", " #op2 : "+r"(o));		\
		if (probe_fault) {									\
			pr_err("cpu%d step %d: c15 %s,%s,%s,%s UNDEF\n", smp_processor_id(), step,	\
			       #op1, #crn, #crm, #op2);							\
		} else {										\
			v = o | (orbits);								\
			asm volatile("mcr p15, " #op1 ", %0, " #crn ", " #crm ", " #op2 :: "r"(v));	\
			isb();										\
			asm volatile("mrc p15, " #op1 ", %0, " #crn ", " #crm ", " #op2 : "+r"(n));	\
			pr_info("cpu%d step %d: p15,%s,%s,%s,%s %08x -> %08x (or %08x)\n",		\
				smp_processor_id(), step, #op1, #crn, #crm, #op2, o, n,		\
				(u32)(orbits));								\
		}											\
	}												\
} while (0)

static void swift_tune_cpu(void *info)
{
	u32 mask = *(u32 *)info;

	if (mask & BIT(8)) {
		RD("c15,3,c0,3", p15, 3, c15, c0, 3);
		RD("c15,1,c0,2", p15, 1, c15, c0, 2);
		RD("c15,1,c0,1", p15, 1, c15, c0, 1);
		RD("c15,1,c2,2", p15, 1, c15, c2, 2);
		RD("c15,1,c2,0", p15, 1, c15, c2, 0);
		RD("c15,1,c3,6", p15, 1, c15, c3, 6);
		RD("c15,1,c0,3", p15, 1, c15, c0, 3);
		return;
	}
	if (mask & BIT(9)) {		/* back to iBoot's value: L2 off again, for A/B tests */
		u32 v = 0xff0f0002;

		asm volatile("mcr p15, 1, %0, c15, c2, 0" :: "r"(v));
		isb();
		pr_info("cpu%d: p15,1,c15,c2,0 = %08x (iBoot's)\n", smp_processor_id(), v);
		return;
	}
	SW_RMW(0, mask, 3, c15, c0, 3, 0x08000000);
	SW_RMW(1, mask, 1, c15, c0, 2, 0x00000800);
	SW_RMW(2, mask, 1, c15, c0, 1, 0x00000001);
	SW_RMW(3, mask, 1, c15, c2, 2, 0x0000e000);
	if (mask & BIT(4)) {
		u32 v = 0xff00ff01;

		probe_fault = 0;
		asm volatile("mcr p15, 1, %0, c15, c2, 0" :: "r"(v));
		isb();
		pr_info("cpu%d step 4: p15,1,c15,c2,0 = %08x%s\n", smp_processor_id(), v,
			probe_fault ? " UNDEF" : "");
	}
	SW_RMW(5, mask, 1, c15, c0, 1, 0x01000000);
	SW_RMW(6, mask, 1, c15, c3, 6, 0x00000004);
	SW_RMW(7, mask, 1, c15, c0, 3, 0x81880000);
}

static u32 tune_val;

static int tune_set(const char *val, const struct kernel_param *kp)
{
	u32 mask;
	int ret = kstrtou32(val, 0, &mask);
	int cpu;

	if (ret)
		return ret;
	if (read_cpuid_implementor() != 0x61)
		return -ENODEV;
	register_undef_hook(&probe_hook);
	for_each_online_cpu(cpu)
		smp_call_function_single(cpu, swift_tune_cpu, &mask, 1);
	unregister_undef_hook(&probe_hook);
	tune_val = mask;
	return 0;
}

static const struct kernel_param_ops tune_ops = {
	.set = tune_set,
	.get = param_get_uint,
};
module_param_cb(tune, &tune_ops, &tune_val, 0644);

/*
 * kbench: where does the kernel's copy speed go?  tools/p102/kbench.c mmaps a 4 MB user buffer, touches it and writes
 * its address to /sys/module/apple_probe/parameters/kbench; the results go to dmesg.  4 MB of lowmem pages and 4 MB of
 * GFP_HIGHUSER pages (highmem when there is any left) are copied 4 KB at a time:
 *   mem  = memcpy page->page (raw kernel memcpy, lowmem only)
 *   cpg  = copy_page
 *   hmem = highmem page -> lowmem page through kmap_local_page + memcpy
 *   ulow / uhigh = copy_to_user of 4 KB from a low / high (kmap_local) page
 *   ubig = one copy_to_user of 4 MB from a vmalloc buffer
 */
#define KB_PAGES 1024
static struct page *kb_pages[2][KB_PAGES];

static u64 kb_run(int what, void __user *ub, int reps, void *vbuf)
{
	u64 best = ~0ULL;
	int r, i;

	for (r = 0; r < reps; r++) {
		u64 t0 = ktime_get_ns(), t;

		switch (what) {
		case 0:
			for (i = 0; i < KB_PAGES; i++)
				memcpy(page_address(kb_pages[0][(i + 1) % KB_PAGES]), page_address(kb_pages[0][i]), PAGE_SIZE);
			break;
		case 1:
			for (i = 0; i < KB_PAGES; i++)
				copy_page(page_address(kb_pages[0][(i + 1) % KB_PAGES]), page_address(kb_pages[0][i]));
			break;
		case 2:
			for (i = 0; i < KB_PAGES; i++) {
				void *s = kmap_local_page(kb_pages[1][i]);

				memcpy(page_address(kb_pages[0][i]), s, PAGE_SIZE);
				kunmap_local(s);
			}
			break;
		case 3:
			for (i = 0; i < KB_PAGES; i++)
				if (copy_to_user(ub + (size_t) i * PAGE_SIZE, page_address(kb_pages[0][i]), PAGE_SIZE))
					return 0;
			break;
		case 4:
			for (i = 0; i < KB_PAGES; i++) {
				void *s = kmap_local_page(kb_pages[1][i]);
				int bad = copy_to_user(ub + (size_t) i * PAGE_SIZE, s, PAGE_SIZE);

				kunmap_local(s);
				if (bad)
					return 0;
			}
			break;
		case 5:
			if (copy_to_user(ub, vbuf, (size_t) KB_PAGES * PAGE_SIZE))
				return 0;
			break;
		}
		t = ktime_get_ns() - t0;
		if (t < best)
			best = t;
	}
	return best;
}

static void kb_nop(void *info) { }

static int kbench_set(const char *val, const struct kernel_param *kp)
{
	static const char *const nm[] = { "mem  (memcpy lowmem)", "cpg  (copy_page lowmem)", "hmem (kmap highmem->low)",
					  "ulow (copy_to_user 4K, low)", "uhigh(copy_to_user 4K, kmap high)",
					  "ubig (copy_to_user 4 MB, vmalloc)" };
	unsigned long uaddr;
	void *vbuf;
	int i, high = 0, ret;

	if (!strncmp(val, "time", 4)) {
		/* cost of reading the clock: ktime_get_ns() (clocksource MMIO read inside) and a bare readl of the 24 MHz counter */
		void __iomem *c = ioremap(0x3f103020, 4);
		u64 t0, t1, t2, acc = 0;
		u32 x = 0;

		if (!c)
			return -ENOMEM;
		preempt_disable();
		t0 = ktime_get_ns();
		for (i = 0; i < 100000; i++)
			acc += ktime_get_ns();
		t1 = ktime_get_ns();
		for (i = 0; i < 100000; i++)
			x += readl(c);
		t2 = ktime_get_ns();
		preempt_enable();
		pr_info("kbench: ktime_get_ns %llu ns/call, readl(24MHz counter) %llu ns/call (%llx %x)\n",
			div_u64(t1 - t0, 100000), div_u64(t2 - t1, 100000), acc, x);
		iounmap(c);
		return 0;
	}
	if (!strncmp(val, "ipi", 3)) {
		/* IPI round trip to the other CPU: smp_call_function_single(wait=1), avg and min over 2000 */
		u64 sum = 0, min = ~0ULL;
		int cpu = get_cpu(), tgt = cpu ^ 1;

		for (i = 0; i < 2000; i++) {
			u64 t0 = ktime_get_ns(), t;

			smp_call_function_single(tgt, kb_nop, NULL, 1);
			t = ktime_get_ns() - t0;
			sum += t;
			if (t < min)
				min = t;
			udelay(200);	/* let the target go idle again between calls */
		}
		put_cpu();
		pr_info("kbench: ipi round trip cpu%d -> cpu%d: avg %llu ns, min %llu ns\n", cpu, tgt, div_u64(sum, 2000), min);
		return 0;
	}
	ret = kstrtoul(val, 0, &uaddr);
	if (ret)
		return ret;
	vbuf = vzalloc((size_t) KB_PAGES * PAGE_SIZE);
	if (!vbuf)
		return -ENOMEM;
	memset(kb_pages, 0, sizeof kb_pages);
	for (i = 0; i < KB_PAGES; i++) {
		kb_pages[0][i] = alloc_page(GFP_KERNEL);
		kb_pages[1][i] = alloc_page(GFP_HIGHUSER);
		if (!kb_pages[0][i] || !kb_pages[1][i]) {
			ret = -ENOMEM;
			goto out;
		}
		if (PageHighMem(kb_pages[1][i]))
			high++;
		memset(page_address(kb_pages[0][i]), i, PAGE_SIZE);
		clear_highpage(kb_pages[1][i]);
	}
	pr_info("kbench: %d of %d 'high' pages are really highmem\n", high, KB_PAGES);
	for (i = 0; i < 6; i++) {
		u64 ns = kb_run(i, (void __user *) uaddr, 8, vbuf);

		pr_info("kbench: %-34s %6llu us / 4 MB = %5llu MB/s\n", nm[i], div_u64(ns, 1000),
			ns ? div64_u64(4194304000ULL, ns) : 0);
	}
out:
	for (i = 0; i < KB_PAGES; i++) {
		if (kb_pages[0][i])
			__free_page(kb_pages[0][i]);
		if (kb_pages[1][i])
			__free_page(kb_pages[1][i]);
	}
	vfree(vbuf);
	return ret;
}

static const struct kernel_param_ops kbench_ops = { .set = kbench_set };
static u32 kbench_dummy;
module_param_cb(kbench, &kbench_ops, &kbench_dummy, 0200);
