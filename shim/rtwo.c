/*
 * rtwo shim (Motorola Edge 40 Pro, SM8550). Nothing here touches storage.
 *   1. fill ABL's splash region (from the live FDT) and find the exact
 *      buffer the display pipe scans out (milestone 1)
 *   2. print EL, CPU, 16K-granule support and the addresses found
 *   3. phase 2: take over the USB controller ABL leaves powered and act
 *      as a fastboot device (usb.c): getvar, download, upload, oem fdt
 * If USB cannot start, count RUN_SECONDS on screen, then reset.
 */
#include <stdint.h>
#include "console.h"
#include "fdt.h"
#include "usb.h"
#include "loader.h"
#include "gictest.h"

#define IMEM_RESTART_REASON	0x146aa65cUL	/* kalama.dtsi msm-imem@146aa000, restart_reason@65c */
#define RESTART_BOOTLOADER	0x77665500U	/* newer ABLs may read PMIC SDAM instead and boot Android */
#define PSCI_CPU_OFF		0x84000002UL
#define PSCI_SYSTEM_RESET	0x84000009UL

#define SPLASH_BASE		0xb8000000UL	/* SM8550 cont_splash_region (UniXNU sheng.dts) */
#define SPLASH_SIZE		0x02b00000UL

/* SDE source pipes. Offsets are ios-flame's (SM8150 sde.c), unverified on SM8550. */
#define MDP			0x0ae00000UL
#define SSPP_VIG(n)		(MDP + 0x5000 + 0x2000 * (n))
#define SSPP_DMA(n)		(MDP + 0x25000 + 0x2000 * (n))
#define SSPP_SRC_SIZE		0x00
#define SSPP_SRC0_ADDR		0x14
#define SSPP_YSTRIDE0		0x24
#define SSPP_FORMAT		0x30

/* USB: GCC offsets from Linux gcc-sm8550.c, addresses from Moto kalama-usb.dtsi. */
#define GCC			0x00100000UL
#define GCC_USB30_PRIM_GDSCR	(GCC + 0x39004)	/* bit 31: power on */
#define GCC_USB30_MASTER_CBCR	(GCC + 0x39018)	/* CBCR bit 31: clock off */
#define GCC_CFG_NOC_USB3_CBCR	(GCC + 0x39088)
#define BIT31			(1U << 31)

#define BG			0xff006000U	/* dark green: not the blue panic screen */
#define RUN_SECONDS		300	/* time for the user to read the chat and photograph the screen */

#define rsr(r) ({ uint64_t _v; __asm__ volatile("mrs %0, " r : "=r"(_v)); _v; })

static inline uint32_t rd32(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline void wr32(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }

extern char _head[];
static const char *stage;	/* set at runtime: no absolute pointers in data */

static uint64_t smc(uint64_t fn)
{
	register uint64_t x0 __asm__("x0") = fn;
	__asm__ volatile("smc #0"
			 : "+r"(x0)
			 :
			 : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10",
			   "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

static uint64_t now(void)
{
	__asm__ volatile("isb" ::: "memory");
	return rsr("cntpct_el0");
}

static void delay_ms(unsigned ms)
{
	uint64_t end = now() + rsr("cntfrq_el0") / 1000 * ms;
	while (now() < end)
		;
}

static void __attribute__((noreturn)) reboot_bootloader(void)
{
	wr32(IMEM_RESTART_REASON, RESTART_BOOTLOADER);
	__asm__ volatile("dsb sy" ::: "memory");
	smc(PSCI_SYSTEM_RESET);
	for (;;)
		__asm__ volatile("wfe");
}

/* Unsigned decimal, for numbers the user reads off the screen. */
static const char *dec(char *buf, uint32_t v)
{
	char *p = buf + 11;
	*p = 0;
	do
		*--p = '0' + v % 10;
	while (v /= 10);
	return p;
}

void exc_handler(uint64_t slot, uint64_t *regs)
{
	if (slot == 5) {	/* IRQ from current EL, SPx: only gic_test() unmasks them */
		gic_irq();
		return;
	}
	con_clear(BLUE);
	con_hex2("PANIC", "slot=", slot, "el=", rsr("CurrentEL") >> 2);
	con_str("STAGE", stage);
	con_hex("ESR", rsr("esr_el1"));
	con_hex("ELR", rsr("elr_el1"));
	con_hex("FAR", rsr("far_el1"));
	con_hex("X0", regs[0]);
	delay_ms(40000);
	reboot_bootloader();
}

/* start.S's PSCI CPU_ON target; milestone 1 starts no other cores. */
void secondary_main(uint64_t idx)
{
	(void)idx;
	smc(PSCI_CPU_OFF);
}

static void fill(uintptr_t base, uint64_t size, uint32_t c)
{
	for (uint64_t off = 0; off < size; off += 4)
		wr32(base + off, c);
}

/* The first pipe ABL left enabled: its buffer is what the panel shows. */
static uintptr_t find_pipe(void)
{
	for (int i = 0; i < 10; i++) {	/* VIG0-3, DMA0-5 */
		uintptr_t b = i < 4 ? SSPP_VIG(i) : SSPP_DMA(i - 4);
		if (rd32(b + SSPP_SRC_SIZE))
			return b;
	}
	return 0;
}

/*
 * Is the controller ABL used for fastboot still powered and clocked? Boots
 * 2b-2d: yes, and DWC3 reads are safe then (EXP 1-4; boot 2a's
 * hardware_reset had another cause).
 */
static int usb_powered(void)
{
	uint32_t gdsc = rd32(GCC_USB30_PRIM_GDSCR);
	uint32_t master = rd32(GCC_USB30_MASTER_CBCR), noc = rd32(GCC_CFG_NOC_USB3_CBCR);

	con_hex2("USB", "gdsc=", gdsc, "master=", master);
	return (gdsc & BIT31) && !(master & BIT31) && !(noc & BIT31);
}

static void print_info(uint64_t dtb, int from_fdt, uint64_t fb, uint64_t fb_size)
{
	uint64_t mmfr0 = rsr("id_aa64mmfr0_el1");

	con_clear(BG);
	con_str("SHIM", "rtwo phase 2: usb fastboot");
	con_skip();
	con_hex2("EL", "cur=", rsr("CurrentEL") >> 2, 0, 0);
	con_hex("MIDR", rsr("midr_el1"));
	con_hex("MPIDR", rsr("mpidr_el1"));
	con_hex2("MMFR0", "tg16=", (mmfr0 >> 20) & 0xf, "pa=", mmfr0 & 0xf);
	con_hex("DTB", dtb);
	con_hex2("SPLASH", "fdt=", from_fdt, "size=", fb_size);
	con_hex("FB", fb);
	con_hex("IMAGE", (uintptr_t)_head);
	con_skip();
}

void shim_main(uint64_t dtb)
{
	uint64_t fb = SPLASH_BASE, fb_size = SPLASH_SIZE;

	stage = "splash";
	int from_fdt = fdt_reserved_reg(dtb, "splash", &fb, &fb_size) ||
		       fdt_reserved_reg(dtb, "framebuffer", &fb, &fb_size);
	/* Whole region: ABL may scan out from an offset inside it. */
	fill(fb, fb_size, BG);
	con_init(fb, FB_STRIDE);
	print_info(dtb, from_fdt, fb, fb_size);

	stage = "sde pipes";
	con_str("SDE", "reading pipes");	/* a hang here: wrong SM8550 offsets */
	uintptr_t pipe = find_pipe();
	if (pipe) {
		uint32_t addr = rd32(pipe + SSPP_SRC0_ADDR);
		uint32_t stride = rd32(pipe + SSPP_YSTRIDE0) & 0xffff;
		uint32_t size = rd32(pipe + SSPP_SRC_SIZE);
		uint32_t fmt = rd32(pipe + SSPP_FORMAT);
		/* Only a buffer inside the splash region: an IOVA would not be. */
		if (addr >= fb && stride >= FB_W * 4 && addr + (uint64_t)stride * FB_H <= fb + fb_size) {
			con_init(addr, stride);
			print_info(dtb, from_fdt, fb, fb_size);
		}
		con_hex2("PIPE", "at=", pipe, "size=", size);
		con_hex2("PIPE", "addr=", addr, "stride=", stride);
		con_hex2("PIPE", "fmt=", fmt, 0, 0);
	} else {
		con_str("PIPE", "none found");
	}
	con_skip();

	stage = "gic test";
	gic_test();
	con_skip();

	stage = "usb";
	if (usb_powered()) {
		uint64_t addr, len;
		int r = usb_fastboot(dtb, &addr, &len);
		if (r == USB_REBOOT)
			reboot_bootloader();
		if (r == USB_BOOT) {
			stage = "xnu loader";
			con_str("LOADER", loader_boot_payload(addr, len));	/* returns only on error */
		}
	} else {
		con_str("USB", "off: no fastboot");
	}
	con_skip();

	stage = "countdown";
	char buf[12];
	for (int s = 10; s <= RUN_SECONDS; s += 10) {
		delay_ms(10000);
		con_str("ALIVE", dec(buf, s));
	}
	con_str("RESET", "now");
	delay_ms(1000);
	reboot_bootloader();
}
