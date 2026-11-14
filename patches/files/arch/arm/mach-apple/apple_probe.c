// SPDX-License-Identifier: GPL-2.0-only
/*
 * Swift (A6/A6X) bring-up probe: dump the CP15 ID registers and try the PMU.
 * Every access runs under an undef hook, so a register Swift does not have
 * prints UNDEF instead of killing the idle task.  Remove once the PMU is sorted.
 */
#define pr_fmt(fmt) "swift-probe: " fmt

#include <linux/delay.h>
#include <linux/init.h>
#include <linux/kernel.h>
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
