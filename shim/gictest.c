/*
 * Do interrupts reach EL1 on rtwo? XNU (2026-11-28/29) stops printing right
 * after its drivers register, where it would wait up to 30 s for an RTC;
 * a timeout that never fires points at the timer interrupt. Same method as
 * sweet's milestone-2 shim test (git 45263be shim.c test_gic): configure the
 * boot CPU's redistributor the way XNU's pe_fiq.c does, run the virtual timer
 * (what XNU uses, INTID 27 here) and self-SGIs for 300 ms each, and report
 * what arrived. SM8550 runs HLOS under Qualcomm's Gunyah hypervisor.
 */
#include <stdint.h>
#include "console.h"
#include "gictest.h"

#define GICD_BASE		0x17100000UL	/* live FDT interrupt-controller@17100000 */
#define GICR_BASE		0x17180000UL
#define GICR_SIZE		0x200000UL	/* 8 cores x 0x40000: GICv4 frames */
#define GICD_TYPER		0x04
#define GICD_IIDR		0x08
#define GICR_TYPER		0x08
#define GICR_WAKER		0x14
#define GICR_SGI		0x10000
#define GICR_IGROUPR0		(GICR_SGI + 0x080)
#define GICR_ISENABLER0		(GICR_SGI + 0x100)
#define GICR_ICENABLER0		(GICR_SGI + 0x180)
#define GICR_ISPENDR0		(GICR_SGI + 0x200)
#define GICR_ISACTIVER0		(GICR_SGI + 0x300)
#define GICR_IPRIORITYR		(GICR_SGI + 0x400)
#define VTIMER_INTID		27	/* FDT arch timer <1 11>: PPI 11 */
#define SGI_INTID		1

#define rsr(r) ({ uint64_t _v; __asm__ volatile("mrs %0, " r : "=r"(_v)); _v; })
#define wsr(r, v) __asm__ volatile("msr " r ", %0" : : "r"((uint64_t)(v)))
#define isb() __asm__ volatile("isb" ::: "memory")

/*
 * Gunyah traps and emulates the GIC and can decode only a single load or
 * store of one register without writeback; anything else (gcc merged two
 * reads into `ldr w22, [x0], #4` here) comes back as a synchronous external
 * abort, ESR 0x96000010 at FAR 0x17100000 (boot 2026-11-29 13:42; UniXNU
 * ArmCpu.cpp documents the same). So every GIC access is one asm instruction.
 */
static inline uint32_t rd32(uintptr_t a)
{
	uint32_t v;
	__asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
	return v;
}

static inline uint64_t rd64(uintptr_t a)
{
	uint64_t v;
	__asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(a) : "memory");
	return v;
}

static inline void wr32(uintptr_t a, uint32_t v)
{
	__asm__ volatile("str %w0, [%1]" : : "r"(v), "r"(a) : "memory");
}

static inline void wr8(uintptr_t a, uint8_t v)
{
	__asm__ volatile("strb %w0, [%1]" : : "r"(v), "r"(a) : "memory");
}

static volatile uint32_t irq_count, irq_other, irq_last;
static volatile int irq_src;

static uint64_t now(void)
{
	isb();
	return rsr("cntpct_el0");
}

/* ICC_SGI1R_EL1 value targeting the calling core only. */
static uint64_t sgi_self(unsigned id)
{
	uint64_t m = rsr("mpidr_el1");
	return ((m >> 16) & 0xff) << 32 |	/* Aff2 */
	       ((m >> 8) & 0xff) << 16 |	/* Aff1 */
	       (uint64_t)id << 24 |
	       (1U << (m & 0xf));		/* target list: Aff0 */
}

void gic_irq(void)
{
	uint64_t iar = rsr("icc_iar1_el1");
	uint32_t id = iar & 0xffffff;

	if (id >= 1020 && id <= 1023)
		return;	/* spurious */
	irq_last = id;
	if (id == (uint32_t)irq_src)
		irq_count++;
	else
		irq_other++;
	if (id == VTIMER_INTID)
		wsr("cntv_tval_el0", rsr("cntfrq_el0") / 100);	/* 10 ms */
	wsr("icc_eoir1_el1", iar);
	isb();
}

/* GICv3 frames are 0x20000 apart, GICv4 (TYPER.VLPIS) adds two VLPI frames. */
static uintptr_t find_gicr(uint64_t *typer_out)
{
	uint64_t aff = rsr("mpidr_el1");
	uint32_t want = (aff & 0xffffff) | ((aff >> 8) & 0xff000000);

	for (uintptr_t off = 0; off < GICR_SIZE;) {
		uint64_t typer = rd64(GICR_BASE + off + GICR_TYPER);
		if ((uint32_t)(typer >> 32) == want) {
			*typer_out = typer;
			return GICR_BASE + off;
		}
		if (typer & (1 << 4))	/* Last */
			break;
		off += (typer & (1 << 1)) ? 0x40000 : 0x20000;
	}
	return 0;
}

/* Run one interrupt source for ~300 ms and report what the GIC saw. */
static void irq_window(const char *label, uintptr_t r, int src)
{
	uint64_t f = rsr("cntfrq_el0");

	irq_count = irq_other = 0;
	irq_last = 0x3ff;
	irq_src = src;
	if (src == VTIMER_INTID) {
		wsr("cntv_tval_el0", f / 100);
		wsr("cntv_ctl_el0", 1);
	}
	isb();
	uint64_t t = now() + f / 50;	/* first period passes with IRQs masked */
	while (now() < t)
		;
	if (src == SGI_INTID)
		wsr("icc_sgi1r_el1", sgi_self(SGI_INTID));
	isb();
	uint32_t tctl = rsr("cntv_ctl_el0"), pend = rd32(r + GICR_ISPENDR0);
	uint32_t isr = rsr("isr_el1"), hppi = rsr("icc_hppir1_el1");

	__asm__ volatile("msr daifclr, #2" ::: "memory");
	t = now() + f * 3 / 10;
	uint64_t next = now() + f / 100;
	for (int sent = 1; now() < t;)	/* SGI: 10 in total, 10 ms apart */
		if (src == SGI_INTID && sent < 10 && now() >= next) {
			wsr("icc_sgi1r_el1", sgi_self(SGI_INTID));
			isb();
			sent++;
			next += f / 100;
		}
	__asm__ volatile("msr daifset, #2" ::: "memory");
	wsr("cntv_ctl_el0", 0);
	isb();

	con_hex2(label, "irqs=", irq_count, "other=", irq_other);
	con_hex2(" pre", "pend=", pend, "tctl=", tctl);
	con_hex2(" pre", "isr=", isr, "hppi=", hppi);
}

void gic_test(void)
{
	uint64_t sre = rsr("icc_sre_el1");
	if (!(sre & 1)) {
		wsr("icc_sre_el1", sre | 1);
		isb();
	}
	con_hex2("GIC", "sre=", rsr("icc_sre_el1"), "frq=", rsr("cntfrq_el0"));
	if (!(rsr("icc_sre_el1") & 1)) {
		con_str("GIC", "no sysreg iface");
		return;
	}
	uint32_t dctlr = rd32(GICD_BASE);
	con_hex2("GICD", "typer=", rd32(GICD_BASE + GICD_TYPER), "iidr=", rd32(GICD_BASE + GICD_IIDR));
	wr32(GICD_BASE, dctlr | 0x13);	/* EnableGrp1(NS/A), ARE_NS, as Linux */
	for (int i = 0; i < 1000000 && (rd32(GICD_BASE) & (1U << 31)); i++)
		;
	con_hex2("GICD", "was=", dctlr, "now=", rd32(GICD_BASE));

	uint64_t typer = 0;
	uintptr_t r = find_gicr(&typer);
	if (!r) {
		con_str("GICR", "not found");
		return;
	}
	uint32_t waker = rd32(r + GICR_WAKER);
	if (waker & 2) {
		wr32(r + GICR_WAKER, waker & ~2U);
		for (int i = 0; i < 100000 && (rd32(r + GICR_WAKER) & 4); i++)
			;
	}
	con_hex2("GICR", "at=", r, "typer=", (uint32_t)typer);
	con_hex2("GICR", "waker=", rd32(r + GICR_WAKER), "grp0=", rd32(r + GICR_IGROUPR0));

	wr32(r + GICR_IGROUPR0, 0xffffffff);
	for (int id = 0; id < 32; id++)
		wr8(r + GICR_IPRIORITYR + id, 0xa0);
	wr32(r + GICR_ISENABLER0, (1U << VTIMER_INTID) | (1U << SGI_INTID));
	con_hex2("GICR", "grp=", rd32(r + GICR_IGROUPR0), "en=", rd32(r + GICR_ISENABLER0));

	uint64_t ctlr = rsr("icc_ctlr_el1");
	wsr("icc_ctlr_el1", ctlr & ~2ULL);	/* EOImode 0 */
	wsr("icc_pmr_el1", 0xf0);
	wsr("icc_bpr1_el1", 0);
	wsr("icc_igrpen1_el1", 1);
	isb();
	con_hex2("ICC", "ctlr=", ctlr, "grpen1=", rsr("icc_igrpen1_el1"));

	irq_window("VTIMER", r, VTIMER_INTID);
	irq_window("SGI1", r, SGI_INTID);

	/* Leave nothing armed for XNU: it programs the GIC itself. */
	wr32(r + GICR_ICENABLER0, 0xffffffff);
	wsr("icc_igrpen1_el1", 0);
	isb();
}
