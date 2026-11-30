/*
 * Minimal USB device + fastboot protocol for the rtwo shim (phase 2).
 *
 * ABL leaves the DWC_usb31 at 0x0a600000 powered, clocked, in device mode
 * and halted (DCTL.RUN_STOP=0) with its PHYs running (boot 2d / EXP 4
 * photos). As sweet's XNU patch 0073 does on its phone, only the device
 * controller is restarted: soft reset, our event buffer, ep0, run; then one
 * bulk pair for fastboot. The MMU and caches are off, so DMA buffers need
 * no cache maintenance. Events are polled. High speed only (DCFG.DEVSPD=0),
 * so no SuperSpeed descriptors. Register layout and the ep0 state machine
 * follow Linux drivers/usb/dwc3 (gadget.c, ep0.c) via sweet 0073.
 */
#include <stdint.h>
#include "console.h"
#include "usb.h"

#define DWC3		0x0a600000UL
#define GEVNTADRLO	0xc400
#define GEVNTADRHI	0xc404
#define GEVNTSIZ	0xc408
#define GEVNTCOUNT	0xc40c
#define DCFG		0xc700
#define DCTL		0xc704
#define DEVTEN		0xc708
#define DSTS		0xc70c
#define DALEPENA	0xc720
#define DEPCMDPAR2(n)	(0xc800 + 0x10 * (n))
#define DEPCMDPAR1(n)	(0xc804 + 0x10 * (n))
#define DEPCMDPAR0(n)	(0xc808 + 0x10 * (n))
#define DEPCMD(n)	(0xc80c + 0x10 * (n))

/*
 * Qualcomm wrapper ("QSCRATCH"). The controller only connects while it sees
 * a VBUS session; Linux dwc3-qcom forces one in software
 * (dwc3_qcom_vbus_override_enable), as sweet 0074 had to.
 */
#define QSCRATCH		0x0a6f8800UL
#define QS_HS_PHY_CTRL		0x10
#define UTMI_OTG_VBUS_VALID	(1U << 20)
#define SW_SESSVLD_SEL		(1U << 28)
#define QS_SS_PHY_CTRL		0x30
#define LANE0_PWR_PRESENT	(1U << 24)

#define DCTL_RUN_STOP	(1U << 31)
#define DCTL_CSFTRST	(1U << 30)
#define DSTS_DEVCTRLHLT	(1U << 22)

#define DEPCMD_SETEPCONFIG	1
#define DEPCMD_SETTRANSFRESOURCE 2
#define DEPCMD_SETSTALL		4
#define DEPCMD_STARTTRANSFER	6
#define DEPCMD_ENDTRANSFER	8
#define DEPCMD_DEPSTARTCFG	9
#define DEPCMD_CMDACT		(1U << 10)
#define DEPCMD_HIPRI_FORCERM	(1U << 11)

#define TRB_HWO		(1U << 0)
#define TRB_LST		(1U << 1)
#define TRB_ISP_IMI	(1U << 10)
#define TRB_IOC		(1U << 11)
#define TRBCTL_NORMAL	(1U << 4)
#define TRBCTL_SETUP	(2U << 4)
#define TRBCTL_STATUS2	(3U << 4)
#define TRBCTL_STATUS3	(4U << 4)
#define TRBCTL_DATA	(5U << 4)
#define TRB_MAX		0x00fff000U	/* TRB size field is 24 bits; keep a multiple of 512 */

#define EP_BULK_OUT	2		/* physical endpoint = (USB endpoint << 1) | IN */
#define EP_BULK_IN	3
#define BULK_MPS	512
#define EVT_SIZE	0x1000

enum { EP0_SETUP, EP0_DATA, EP0_WAIT_STATUS2, EP0_WAIT_STATUS3, EP0_STATUS };

static volatile uint32_t evt[EVT_SIZE / 4] __attribute__((aligned(4096)));
static volatile uint32_t trb[4][4] __attribute__((aligned(64)));	/* one TRB per physical ep */
static volatile uint8_t setup_buf[8] __attribute__((aligned(64)));
static volatile uint8_t ep0_buf[512] __attribute__((aligned(64)));
static volatile uint8_t cmd_buf[BULK_MPS] __attribute__((aligned(64)));
static volatile uint8_t resp_buf[64] __attribute__((aligned(64)));
/*
 * Download area: the 9 GiB of RAM from 0x8_c0000000 has no reserved-memory
 * in the live FDT (2026-11-28). A download ends at the top of that run; the
 * loader copies it down towards 0x8_c0000000, forwards, which is safe even
 * when the two overlap (it checks dst <= src). Fastboot sizes are 32-bit, so
 * an image over 4 GiB comes as `oem reserve <hex size>` + several downloads
 * that are appended (each but the last a multiple of 512 bytes).
 * shortcut: fixed for this phone; read /memory and /reserved-memory at
 * runtime before running on another device or firmware.
 */
#define DL_END		0xb00000000UL
#define DL_MAX		0xffff0000U	/* fastboot sizes are 32-bit hex */
#define RESERVE_MAX	0x200000000UL	/* 8 GiB: leaves the kernel room below */
#define DL_ADDR(len)	((DL_END - (len)) & ~0xffffUL)

static struct {
	uint32_t evt_pos;
	int ep0_state, ep0_in;
	int configured, reset;
	int done[4], active[4];
	uint32_t rsc[4];
	uint64_t staged, dtb;
	uint64_t staged_len;
	int staged_dl;		/* staged = a download, not the FDT */
	uint64_t rsv_len, rsv_got;	/* oem reserve in progress if rsv_len */
	uint64_t idle_until;	/* no command by then: give up and reboot */
} u;

#define IDLE_SECONDS	300	/* lets the PC side redeploy without anyone pressing keys */

static inline uint32_t rd(uint32_t off)
{
	return *(volatile uint32_t *)(DWC3 + off);
}

static inline void wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(DWC3 + off) = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t ticks(void)
{
	uint64_t t;
	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(t) :: "memory");
	return t;
}

static uint64_t ticks_per_s(void)
{
	uint64_t f;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	return f;
}

static void udelay(unsigned us)
{
	uint64_t end = ticks() + ticks_per_s() / 1000000 * us;
	while (ticks() < end)
		;
}

/* 0 = done, else the command status (or -1: never completed). */
static int epcmd(unsigned ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2)
{
	wr(DEPCMDPAR0(ep), p0);
	wr(DEPCMDPAR1(ep), p1);
	wr(DEPCMDPAR2(ep), p2);
	wr(DEPCMD(ep), cmd | DEPCMD_CMDACT);
	for (int i = 0; i < 100000; i++) {
		uint32_t v = rd(DEPCMD(ep));
		if (!(v & DEPCMD_CMDACT))
			return (v >> 12) & 0xf;
		udelay(1);
	}
	return -1;
}

static void start(unsigned ep, uint64_t buf, uint32_t len, uint32_t ctl)
{
	volatile uint32_t *t = trb[ep];
	uint64_t ta = (uintptr_t)t;

	t[0] = (uint32_t)buf;
	t[1] = (uint32_t)(buf >> 32);
	t[2] = len;
	t[3] = ctl | TRB_HWO | TRB_LST | TRB_ISP_IMI | TRB_IOC;
	u.done[ep] = 0;
	int err = epcmd(ep, DEPCMD_STARTTRANSFER, (uint32_t)(ta >> 32), (uint32_t)ta, 0);
	if (err == 0) {
		u.active[ep] = 1;
		u.rsc[ep] = (rd(DEPCMD(ep)) >> 16) & 0x7f;	/* XferRscIdx, for EndTransfer */
	} else {
		con_hex2("USB", "start failed ep=", ep, "err=", (uint32_t)err);
	}
}

static void end_xfer(unsigned ep)
{
	if (u.active[ep]) {
		epcmd(ep, DEPCMD_ENDTRANSFER | DEPCMD_HIPRI_FORCERM | (u.rsc[ep] << 16), 0, 0, 0);
		u.active[ep] = 0;
	}
}

/* A host reset leaves bulk transfers armed; end them before reconfiguring. */
static void end_bulk(void)
{
	end_xfer(EP_BULK_OUT);
	end_xfer(EP_BULK_IN);
}

static void ep0_setup_start(void)
{
	u.ep0_state = EP0_SETUP;
	start(0, (uintptr_t)setup_buf, 8, TRBCTL_SETUP);
}

static void ep0_stall(void)
{
	epcmd(0, DEPCMD_SETSTALL, 0, 0, 0);
	ep0_setup_start();
}

/*
 * shortcut: Motorola's own fastboot IDs (22b8:2e81), so Windows binds the
 * WinUSB driver it already uses for this phone's bootloader. Use own IDs
 * plus MS OS 2.0 descriptors if this loader is ever published.
 */
static const uint8_t dev_desc[18] = {
	18, 1, 0x00, 0x02, 0x00, 0x00, 0x00, 64,
	0xb8, 0x22, 0x81, 0x2e, 0x00, 0x01, 1, 2, 3, 1,
};
static const uint8_t qual_desc[10] = { 10, 6, 0x00, 0x02, 0x00, 0x00, 0x00, 64, 1, 0 };
static const uint8_t cfg_desc[32] = {
	9, 2, 32, 0, 1, 1, 0, 0x80, 250,	/* 1 interface, 500 mA */
	9, 4, 0, 0, 2, 0xff, 0x42, 0x03, 0,	/* fastboot: ff/42/03 */
	7, 5, 0x81, 2, 0x00, 0x02, 0,		/* bulk IN, 512 */
	7, 5, 0x01, 2, 0x00, 0x02, 0,		/* bulk OUT, 512 */
};

static uint32_t copy_desc(const uint8_t *d, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++)
		ep0_buf[i] = d[i];
	return n;
}

static uint32_t string_desc(unsigned idx)
{
	const char *s;

	switch (idx) {
	case 0:
		ep0_buf[0] = 4; ep0_buf[1] = 3; ep0_buf[2] = 0x09; ep0_buf[3] = 0x04;	/* en-US */
		return 4;
	case 1: s = "rtwo"; break;
	case 2: s = "rtwo iOS loader"; break;
	case 3: s = "rtwo-shim"; break;
	default: return 0;
	}
	uint32_t n = 2;
	for (; *s; s++) {
		ep0_buf[n++] = (uint8_t)*s;
		ep0_buf[n++] = 0;
	}
	ep0_buf[0] = (uint8_t)n;
	ep0_buf[1] = 3;
	return n;
}

static int bulk_config(void)
{
	return epcmd(EP_BULK_OUT, DEPCMD_SETEPCONFIG, (2U << 1) | (BULK_MPS << 3),
		     (1U << 8) | ((uint32_t)EP_BULK_OUT << 25), 0) ||
	       epcmd(EP_BULK_IN, DEPCMD_SETEPCONFIG, (2U << 1) | (BULK_MPS << 3) | (1U << 22),
		     (1U << 8) | ((uint32_t)EP_BULK_IN << 25), 0);
}

static void ep0_request(void)
{
	uint8_t type = setup_buf[0], req = setup_buf[1];
	uint16_t value = (uint16_t)(setup_buf[2] | setup_buf[3] << 8);
	uint16_t length = (uint16_t)(setup_buf[6] | setup_buf[7] << 8);
	uint32_t n = 0;
	int ok = 1;

	/*
	 * A new SETUP ends whatever the host abandoned (Linux dwc3 does the same):
	 * a data stage left armed on ep 1 made every later StartTransfer there
	 * fail, so no descriptor reached the host again after the first miss.
	 */
	end_xfer(1);
	u.ep0_in = (type & 0x80) != 0;
	if (type & 0x60) {			/* class/vendor: none */
		ok = 0;
	} else if (req == 6) {			/* GET_DESCRIPTOR */
		switch (value >> 8) {
		case 1: n = copy_desc(dev_desc, sizeof(dev_desc)); break;
		case 2: n = copy_desc(cfg_desc, sizeof(cfg_desc)); break;
		case 3: n = string_desc(value & 0xff); ok = n != 0; break;
		case 6: n = copy_desc(qual_desc, sizeof(qual_desc)); break;
		default: ok = 0; break;
		}
	} else if (req == 5) {			/* SET_ADDRESS: DWC3 applies it after status */
		wr(DCFG, (rd(DCFG) & ~(0x7fU << 3)) | ((uint32_t)(value & 0x7f) << 3));
	} else if (req == 9) {			/* SET_CONFIGURATION */
		end_bulk();
		if (value == 1) {
			ok = bulk_config() == 0;
			if (ok)
				wr(DALEPENA, rd(DALEPENA) | (1U << EP_BULK_OUT) | (1U << EP_BULK_IN));
		}
		u.configured = ok && value == 1;
	} else if (req == 8) {			/* GET_CONFIGURATION */
		ep0_buf[0] = (uint8_t)u.configured;
		n = 1;
	} else if (req == 0) {			/* GET_STATUS */
		ep0_buf[0] = 0;
		ep0_buf[1] = 0;
		n = 2;
	} else if (req == 1 || req == 3 || req == 11) {	/* CLEAR/SET_FEATURE, SET_INTERFACE */
	} else {
		ok = 0;
	}
	if (!ok) {
		ep0_stall();
	} else if (length == 0) {
		u.ep0_state = EP0_WAIT_STATUS2;	/* status stage on XferNotReady */
	} else {
		u.ep0_state = EP0_DATA;
		if (u.ep0_in)
			start(1, (uintptr_t)ep0_buf, n < length ? n : length, TRBCTL_DATA);
		else
			start(0, (uintptr_t)ep0_buf, 64, TRBCTL_DATA);	/* OUT data is not used */
	}
	/*
	 * Debug: what the host asks once enumerated. Only after the data stage is
	 * armed: drawing (a full-screen clear on wrap, uncached) delayed it, and
	 * Windows fastboot's serial-number read then failed after 5 s on every
	 * command ("????????????", 2026-11-29 photo 23:12).
	 */
	if (u.configured || !ok)
		con_hex2(ok ? "SETUP" : "STALL", "rq=", (uint32_t)type << 8 | req,
			 "v=", (uint32_t)value << 16 | length);
}

static void handle_event(uint32_t ev)
{
	if (ev & 1) {				/* device event */
		uint32_t type = (ev >> 8) & 0xf;
		if (type == 0 || type == 1) {	/* disconnect, USB reset */
			wr(DCFG, rd(DCFG) & ~(0x7fU << 3));
			end_bulk();
			u.configured = 0;
			u.reset = 1;
		} else if (type == 2) {		/* connect done: ep0 max packet 64 at high speed */
			epcmd(0, DEPCMD_SETEPCONFIG, (64U << 3) | (2U << 30), (1U << 8) | (1U << 10), 0);
			epcmd(1, DEPCMD_SETEPCONFIG, (64U << 3) | (2U << 30),
			      (1U << 8) | (1U << 10) | (1U << 25), 0);
			con_hex2("USB", "connect spd=", rd(DSTS) & 7, 0, 0);
		} else if (type == 4 || type == 6) {	/* wakeup, suspend: link state in 19:16 */
			con_hex2(type == 4 ? "WAKEUP" : "SUSPEND", "link=", (ev >> 16) & 0xf, 0, 0);
		}
		return;
	}
	unsigned ep = (ev >> 1) & 0x1f, type = (ev >> 6) & 0xf, status = (ev >> 12) & 0xf;
	if (ep >= 4)
		return;
	if (type == 1)				/* XferComplete */
		u.active[ep] = 0;
	if (ep >= 2) {
		if (type == 1)
			u.done[ep] = 1;
		return;
	}
	/*
	 * Control transfers (Linux dwc3 ep0.c): SETUP completes -> request
	 * handled and any data stage started; the status stage starts when the
	 * controller reports XferNotReady (control status); its completion
	 * re-arms SETUP.
	 */
	if (type == 1) {
		if (u.ep0_state == EP0_SETUP)
			ep0_request();
		else if (u.ep0_state == EP0_DATA)
			u.ep0_state = EP0_WAIT_STATUS3;
		else if (u.ep0_state == EP0_STATUS)
			ep0_setup_start();
	} else if (type == 3 && status == 2 &&
		   (u.ep0_state == EP0_WAIT_STATUS2 || u.ep0_state == EP0_WAIT_STATUS3)) {
		uint32_t ctl = u.ep0_state == EP0_WAIT_STATUS3 ? TRBCTL_STATUS3 : TRBCTL_STATUS2;
		u.ep0_state = EP0_STATUS;
		start(ep, (uintptr_t)ep0_buf, 0, ctl);
	}
}

static void pump(void)
{
	uint32_t count = rd(GEVNTCOUNT) & 0xffff;

	__asm__ volatile("dsb sy" ::: "memory");	/* events are in memory before we read them */
	for (uint32_t i = 0; i < count; i += 4) {
		uint32_t ev = evt[u.evt_pos / 4];
		u.evt_pos = (u.evt_pos + 4) % EVT_SIZE;
		handle_event(ev);
	}
	if (count)
		wr(GEVNTCOUNT, count);
}

/*
 * Wait for a bulk transfer; 0 if the host reset or unplugged us meanwhile,
 * or (limit_ms != 0) the host stopped reading: a fastboot client killed
 * between command and response would otherwise leave the shim waiting on
 * that response forever (2026-11-29).
 */
static int wait_done(unsigned ep, unsigned limit_ms)
{
	uint64_t give_up = limit_ms ? ticks() + ticks_per_s() / 1000 * limit_ms : ~0ULL;

	u.reset = 0;
	while (!u.done[ep]) {
		pump();
		if (u.reset || ticks() > u.idle_until)
			return 0;
		if (ticks() > give_up) {
			end_xfer(ep);
			con_str("USB", "host stopped reading");
			return 0;
		}
	}
	/* Any finished transfer is activity: a 3.75 GiB upload takes ~5 min. */
	u.idle_until = ticks() + IDLE_SECONDS * ticks_per_s();
	return 1;
}

static int bulk_send(uint64_t buf, uint32_t len, unsigned limit_ms)
{
	start(EP_BULK_IN, buf, len, TRBCTL_NORMAL);
	return wait_done(EP_BULK_IN, limit_ms);
}

/* Receive up to len bytes (a short packet ends it early); -1 on reset. */
static int64_t bulk_recv(uint64_t buf, uint32_t len)
{
	uint32_t size = (len + BULK_MPS - 1) & ~(BULK_MPS - 1U);	/* OUT TRBs are whole packets */

	start(EP_BULK_OUT, buf, size, TRBCTL_NORMAL);
	if (!wait_done(EP_BULK_OUT, 0))
		return -1;
	return size - (trb[EP_BULK_OUT][2] & 0xffffff);
}

static int reply(const char *status, const char *arg)
{
	uint32_t n = 0;

	while (*status && n < sizeof(resp_buf))
		resp_buf[n++] = (uint8_t)*status++;
	while (arg && *arg && n < sizeof(resp_buf))
		resp_buf[n++] = (uint8_t)*arg++;
	/*
	 * Clients read the reply at once; the limit only frees the shim from a
	 * killed client. 2 s was too short on a busy PC: Windows fastboot missed
	 * it twice while staging 1 GiB parts (2026-11-29 22:39 and 22:59).
	 */
	return bulk_send((uintptr_t)resp_buf, n, 10000);
}

static void hex32(char *out, uint32_t v)	/* 8 digits + NUL */
{
	for (int i = 7; i >= 0; i--, v >>= 4)
		out[i] = "0123456789abcdef"[v & 0xf];
	out[8] = 0;
}

static void hex64(char *out, uint64_t v)	/* 16 digits + NUL */
{
	for (int i = 15; i >= 0; i--, v >>= 4)
		out[i] = "0123456789abcdef"[v & 0xf];
	out[16] = 0;
}

static uint64_t parse_hex(const char *s)
{
	uint64_t v = 0;

	for (; *s; s++) {
		char c = *s;
		uint32_t d = c >= '0' && c <= '9' ? (uint32_t)(c - '0') :
			     c >= 'a' && c <= 'f' ? (uint32_t)(c - 'a' + 10) :
			     c >= 'A' && c <= 'F' ? (uint32_t)(c - 'A' + 10) : 16;
		if (d == 16)
			break;
		v = v << 4 | d;
	}
	return v;
}

static const char *after(const char *s, const char *prefix)
{
	while (*prefix)
		if (*s++ != *prefix++)
			return 0;
	return s;
}

static int eq(const char *a, const char *b)
{
	const char *rest = after(a, b);
	return rest && !*rest;
}

static uint32_t be32(uint64_t a)
{
	return __builtin_bswap32(*(volatile uint32_t *)a);
}

/* Move len bytes between the host and RAM at addr, one TRB at a time. */
static int transfer(int in, uint64_t addr, uint32_t len)
{
	while (len) {
		uint32_t chunk = len < TRB_MAX ? len : TRB_MAX;
		if (in) {
			if (!bulk_send(addr, chunk, 0))
				return 0;
		} else {
			int64_t got = bulk_recv(addr, chunk);
			if (got <= 0)
				return 0;
			chunk = (uint32_t)got < chunk ? (uint32_t)got : chunk;
		}
		addr += chunk;
		len -= chunk;
	}
	return 1;
}

/* One fastboot command. Returns USB_REBOOT / USB_BOOT to leave the loop. */
static int fastboot_cmd(const char *c)
{
	const char *arg;
	char hex[9];

	if ((arg = after(c, "getvar:"))) {
		if (eq(arg, "version"))
			reply("OKAY", "0.4");
		else if (eq(arg, "product"))
			reply("OKAY", "rtwo-shim");
		else if (eq(arg, "max-download-size")) {
			hex32(hex, DL_MAX);
			reply("OKAY0x", hex);
		} else if (eq(arg, "reserve")) {	/* "<got>/<total>": where a resent part must start */
			char r[34];
			hex64(r, u.rsv_len ? u.rsv_got : u.staged_dl ? u.staged_len : 0);
			r[16] = '/';
			hex64(r + 17, u.rsv_len ? u.rsv_len : u.staged_dl ? u.staged_len : 0);
			reply("OKAY", r);
		} else
			reply("FAIL", "unknown variable");
	} else if ((arg = after(c, "download:"))) {
		uint64_t len = parse_hex(arg);
		if (len > DL_MAX) {
			reply("FAIL", "too large");
			return 0;
		}
		if (u.rsv_len && ((u.rsv_got & 0x1ff) || len > u.rsv_len - u.rsv_got)) {
			reply("FAIL", "part does not fit the reservation");
			return 0;
		}
		uint64_t at = u.rsv_len ? u.staged + u.rsv_got : DL_ADDR(len);
		hex32(hex, (uint32_t)len);
		u.staged_dl = 0;	/* a failed transfer leaves nothing bootable */
		if (!reply("DATA", hex) || !transfer(0, at, (uint32_t)len))
			return 0;
		if (u.rsv_len) {
			u.rsv_got += len;
			con_hex2("PART", "got MiB=", (uint32_t)(u.rsv_got >> 20), "of=", (uint32_t)(u.rsv_len >> 20));
			if (u.rsv_got == u.rsv_len) {
				u.staged_len = u.rsv_len;
				u.staged_dl = 1;
				u.rsv_len = 0;
			}
		} else {
			u.staged = at;
			u.staged_len = len;
			u.staged_dl = 1;
			con_hex2("STAGED", "len=", (uint32_t)len, 0, 0);
		}
		reply("OKAY", "");
	} else if ((arg = after(c, "oem reserve "))) {
		uint64_t total = parse_hex(arg);
		if (!total || total > RESERVE_MAX) {
			reply("FAIL", "bad size");
			return 0;
		}
		u.rsv_len = total;
		u.rsv_got = 0;
		u.staged = DL_ADDR(total);
		u.staged_len = 0;
		u.staged_dl = 0;
		con_hex2("RESERVE", "at>>12=", (uint32_t)(u.staged >> 12), "MiB=", (uint32_t)(total >> 20));
		reply("OKAY", "");
	} else if (eq(c, "upload")) {
		if (u.staged_len > DL_MAX) {
			reply("FAIL", "too large to upload");
			return 0;
		}
		hex32(hex, (uint32_t)u.staged_len);
		if (reply("DATA", hex) && transfer(1, u.staged, (uint32_t)u.staged_len))
			reply("OKAY", "");
	} else if (eq(c, "oem fdt")) {
		u.staged = u.dtb;
		u.staged_dl = 0;
		u.rsv_len = 0;
		u.staged_len = be32(u.dtb + 4);		/* FDT header totalsize */
		con_hex2("FDT", "len=", u.staged_len, 0, 0);
		reply("OKAY", "");
	} else if (eq(c, "reboot") || eq(c, "reboot-bootloader")) {
		reply("OKAY", "");	/* this ABL ignores the bootloader reason: Android boots */
		return USB_REBOOT;
	} else if (eq(c, "oem boot")) {
		if (!u.staged_dl || !u.staged_len) {
			reply("FAIL", "stage a payload first");
			return 0;
		}
		reply("OKAY", "");
		return USB_BOOT;
	} else {
		reply("FAIL", "unknown command");
	}
	return 0;
}

/* Soft-disconnect and halt, so the controller is idle when XNU takes over. */
static void usb_stop(void)
{
	wr(DCTL, rd(DCTL) & ~DCTL_RUN_STOP);
	for (int i = 0; i < 500 && !(rd(DSTS) & DSTS_DEVCTRLHLT); i++)
		udelay(1000);
}

int usb_fastboot(uint64_t dtb, uint64_t *addr, uint64_t *len)
{
	int i;

	u.dtb = dtb;
	/* Device controller soft reset; PHYs and global setup stay as ABL left them. */
	wr(DCTL, DCTL_CSFTRST);
	for (i = 0; i < 500 && (rd(DCTL) & DCTL_CSFTRST); i++)
		udelay(1000);
	if (rd(DCTL) & DCTL_CSFTRST) {
		con_str("USB", "soft reset stuck");
		return 0;
	}
	wr(GEVNTADRLO, (uint32_t)(uintptr_t)evt);
	wr(GEVNTADRHI, (uint32_t)((uint64_t)(uintptr_t)evt >> 32));
	wr(GEVNTSIZ, (1U << 31) | EVT_SIZE);	/* interrupt masked: polled */
	wr(GEVNTCOUNT, rd(GEVNTCOUNT) & 0xffff);
	wr(DCFG, rd(DCFG) & ~(7U | (0x7fU << 3)));	/* high speed, address 0 */
	wr(DEVTEN, 0x57);		/* disconnect, reset, connect done, wakeup, suspend */

	int err = epcmd(0, DEPCMD_DEPSTARTCFG, 0, 0, 0);
	err = err ? err : epcmd(0, DEPCMD_SETEPCONFIG, 512U << 3, (1U << 8) | (1U << 10), 0);
	err = err ? err : epcmd(1, DEPCMD_SETEPCONFIG, 512U << 3, (1U << 8) | (1U << 10) | (1U << 25), 0);
	for (unsigned ep = 0; ep < 4 && !err; ep++)
		err = epcmd(ep, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0);
	if (err) {
		con_hex2("USB", "ep cmd err=", (uint32_t)err, 0, 0);
		return 0;
	}
	wr(DALEPENA, 0x3);
	ep0_setup_start();

	volatile uint32_t *hs = (volatile uint32_t *)(QSCRATCH + QS_HS_PHY_CTRL);
	volatile uint32_t *ss = (volatile uint32_t *)(QSCRATCH + QS_SS_PHY_CTRL);
	con_hex2("QSCR", "hs=", *hs, "ss=", *ss);
	*hs |= UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL;
	*ss |= LANE0_PWR_PRESENT;
	__asm__ volatile("dsb sy" ::: "memory");
	con_hex2("QSCR", "hs=", *hs, "ss=", *ss);

	wr(DCTL, rd(DCTL) | DCTL_RUN_STOP);
	for (i = 0; i < 500 && (rd(DSTS) & DSTS_DEVCTRLHLT); i++)
		udelay(1000);
	con_hex2("USB", "run dsts=", rd(DSTS), "ms=", (uint32_t)i);

	u.idle_until = ticks() + IDLE_SECONDS * ticks_per_s();
	for (;;) {
		while (!u.configured) {
			pump();
			if (ticks() > u.idle_until) {
				con_str("USB", "idle: reboot");
				return 1;
			}
		}
		con_str("USB", "configured");
		while (u.configured) {
			int64_t n = bulk_recv((uintptr_t)cmd_buf, BULK_MPS);
			if (ticks() > u.idle_until) {
				con_str("USB", "idle: reboot");
				return 1;
			}
			if (n < 0)
				break;
			u.idle_until = ticks() + IDLE_SECONDS * ticks_per_s();
			char cmd[65];	/* fastboot commands are at most 64 bytes */
			if (n > 64)
				n = 64;
			for (int k = 0; k < n; k++)
				cmd[k] = (char)cmd_buf[k];
			cmd[n] = 0;
			con_str("CMD", cmd);
			int r = fastboot_cmd(cmd);
			if (r == USB_BOOT) {
				*addr = u.staged;
				*len = u.staged_len;
				usb_stop();
			}
			if (r)
				return r;
		}
		con_str("USB", "reset");
	}
}
