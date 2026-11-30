/*
 * Milestone 4: act as iBoot for xnu.
 *
 * mkpayload.py already resolved the kernel's chained fixups and built the
 * ADT, so this only has to: take the payload the PC staged over USB
 * (rtwo: `fastboot stage` + `fastboot oem boot`), copy the segments to
 * phys_base + (vmaddr - virt_base), place the ADT and boot_args behind the
 * kernel, and jump to the entry point with the MMU and caches off,
 * x0 = boot_args (physical).
 */
#include <stdint.h>
#include "console.h"
#include "loader.h"

#define BOOT_LINE_LENGTH	608
#define PAGE_16K		0x4000UL

struct payload_seg {
	uint64_t vmaddr, vmsize, file_off, file_size;
};

struct payload {
	char magic[8];
	uint32_t version, nsegs;
	uint64_t virt_base, entry_va, adt_off, adt_size, kernel_end;
	uint64_t phys_base, mem_size;
	char cmdline[BOOT_LINE_LENGTH];
	struct payload_seg segs[];
};

/* pexpert/pexpert/arm64/boot.h, Revision/Version 2 */
struct boot_video {
	uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth;
};

struct boot_args {
	uint16_t Revision, Version;
	uint64_t virtBase, physBase, memSize, topOfKernelData;
	struct boot_video Video;
	uint32_t machineType;
	uint64_t deviceTreeP;
	uint32_t deviceTreeLength;
	char CommandLine[BOOT_LINE_LENGTH];
	uint64_t bootFlags, memSizeActual;
};

_Static_assert(__builtin_offsetof(struct payload, segs) == 0x2a8, "payload header layout");
_Static_assert(__builtin_offsetof(struct boot_args, Video) == 40, "boot_args layout");
_Static_assert(__builtin_offsetof(struct boot_args, CommandLine) == 108, "boot_args layout");
_Static_assert(sizeof(struct boot_args) == 736, "boot_args layout");

/*
 * MMU off: everything is Device memory, so only aligned 8-byte registers;
 * ldp/stp move 32 bytes a round (a RAM disk is GBs). Copies forwards, so it
 * is also correct for overlapping ranges with dst <= src.
 */
static void copy64(uintptr_t dst, uintptr_t src, uint64_t n)
{
	for (n = (n + 7) & ~7UL; n >= 32; n -= 32, src += 32, dst += 32) {
		uint64_t a, b, c, d;
		__asm__ volatile("ldp %0, %1, [%4]\n\tldp %2, %3, [%4, #16]"
				 : "=&r"(a), "=&r"(b), "=&r"(c), "=&r"(d) : "r"(src) : "memory");
		__asm__ volatile("stp %0, %1, [%4]\n\tstp %2, %3, [%4, #16]"
				 :: "r"(a), "r"(b), "r"(c), "r"(d), "r"(dst) : "memory");
	}
	for (; n; n -= 8, src += 8, dst += 8)
		*(volatile uint64_t *)dst = *(volatile const uint64_t *)src;
}

#define COPY_STEP	(512UL << 20)	/* progress line for big segments */

/* Header + segment table and ADT, kept aside: the segment copy may overwrite the payload. */
static uint64_t hdr_copy[(0x2a8 + 64 * 32) / 8];
static uint64_t adt_copy[0x10000 / 8];	/* rtwo.adt is ~10 KB */

static void zero64(uintptr_t dst, uint64_t n)
{
	volatile uint64_t *d = (volatile uint64_t *)dst;
	for (uint64_t i = 0; i < n / 8; i++)
		d[i] = 0;
}

static int magic_ok(const char *m)
{
	static const char want[] = "SWEETXNU";
	for (int i = 0; i < 8; i++)
		if (m[i] != want[i])
			return 0;
	return 1;
}

typedef void (*xnu_entry_t)(uint64_t boot_args_pa);

const char *loader_boot_payload(uintptr_t payload, uint64_t len)
{
	const struct payload *p = (const struct payload *)payload;

	con_hex2("PAYLOAD", "at=", payload, "len=", len);
	/* It came over USB: check every offset before trusting it. */
	if (len < sizeof(*p) || !magic_ok(p->magic))
		return "no SWEETXNU payload";
	if (p->version != 1 || (p->adt_off & 7) || (payload & 7) ||
	    p->nsegs > 64 || sizeof(*p) + p->nsegs * sizeof(p->segs[0]) > len ||
	    p->adt_off > len || p->adt_size > len - p->adt_off)
		return "bad payload header";
	for (uint32_t i = 0; i < p->nsegs; i++)
		if (p->segs[i].file_off > len || p->segs[i].file_size > len - p->segs[i].file_off ||
		    p->segs[i].file_size > p->segs[i].vmsize)
			return "bad payload segment";

	uint64_t pa_of_va_base = p->phys_base - p->virt_base;	/* pa = va + this */
	con_hex2("PHYS", "base=", p->phys_base >> 12, "size=", p->mem_size >> 12);	/* 4K units: 32-bit field */
	con_hex("VIRT", p->virt_base);
	con_hex("ENTRY", p->entry_va);

	/* What this writes: kernel (+ any ramdisk segment), then ADT and boot_args. */
	uint64_t dst_end = p->kernel_end + pa_of_va_base + p->adt_size + 2 * PAGE_16K;
	if (dst_end > p->phys_base + p->mem_size)
		return "kernel does not fit its RAM";
	/*
	 * The payload sits above, possibly overlapping a big RAM disk's target.
	 * Forward copies are safe if every segment moves down (dst <= src) and
	 * none reaches the source of the next one.
	 */
	for (uint32_t i = 0; i < p->nsegs; i++) {
		const struct payload_seg *s = &p->segs[i];
		uint64_t dst = s->vmaddr + pa_of_va_base;
		if (dst < p->phys_base || dst > payload + s->file_off || dst + s->vmsize > dst_end)
			return "segment does not move down into kernel memory";
		if (i + 1 < p->nsegs && (s[1].file_off < s->file_off + s->file_size ||
					 dst + s->vmsize > payload + s[1].file_off))
			return "segment would overwrite the next one";
	}
	if (p->adt_size > sizeof(adt_copy))
		return "ADT too large";
	copy64((uintptr_t)hdr_copy, payload, sizeof(*p) + p->nsegs * sizeof(p->segs[0]));
	copy64((uintptr_t)adt_copy, payload + p->adt_off, p->adt_size);
	p = (const struct payload *)hdr_copy;	/* the payload may be overwritten from here */

	for (uint32_t i = 0; i < p->nsegs; i++) {
		const struct payload_seg *s = &p->segs[i];
		uintptr_t dst = s->vmaddr + pa_of_va_base, src = payload + s->file_off;
		for (uint64_t done = 0; done < s->file_size; done += COPY_STEP) {
			uint64_t left = s->file_size - done;
			if (s->file_size > COPY_STEP)	/* a RAM disk: uncached, takes a while */
				con_hex2("COPY", "MiB=", done >> 20, "of=", s->file_size >> 20);
			copy64(dst + done, src + done, left < COPY_STEP ? left : COPY_STEP);
		}
		if (s->vmsize > s->file_size)
			zero64(dst + ((s->file_size + 7) & ~7UL), s->vmsize - ((s->file_size + 7) & ~7UL));
	}
	con_hex2("SEGS", "n=", p->nsegs, "end=", p->kernel_end + pa_of_va_base);

	/* ADT, then boot_args, behind the kernel; everything below topOfKernelData is ours. */
	uintptr_t adt_pa = p->kernel_end + pa_of_va_base;
	copy64(adt_pa, (uintptr_t)adt_copy, p->adt_size);
	uintptr_t ba_pa = (adt_pa + p->adt_size + PAGE_16K - 1) & ~(PAGE_16K - 1);
	uintptr_t top = ba_pa + PAGE_16K;

	zero64(ba_pa, PAGE_16K);
	volatile struct boot_args *ba = (volatile struct boot_args *)ba_pa;
	ba->Revision = 2;
	ba->Version = 2;
	ba->virtBase = p->virt_base;
	ba->physBase = p->phys_base;
	ba->memSize = p->mem_size;
	ba->topOfKernelData = top;
	ba->Video.v_baseAddr = FB_BASE;
	ba->Video.v_display = 1;
	ba->Video.v_rowBytes = FB_STRIDE;
	ba->Video.v_width = FB_W;
	ba->Video.v_height = FB_H;
	ba->Video.v_depth = 32;
	ba->deviceTreeP = adt_pa - pa_of_va_base;	/* xnu reads it with the MMU on: a VA */
	ba->deviceTreeLength = (uint32_t)p->adt_size;
	for (int i = 0; i < BOOT_LINE_LENGTH; i++)
		ba->CommandLine[i] = p->cmdline[i];
	ba->memSizeActual = p->mem_size;
	con_hex2("BOOTARG", "pa=", ba_pa, "top=", top);

	uintptr_t entry_pa = p->entry_va + pa_of_va_base;
	con_hex("JUMP", entry_pa);
	con_str("XNU", "jumping (fbcon clears screen)");

	/* Everything was written with the MMU and caches off; drop any stale I-cache lines too. */
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
	((xnu_entry_t)entry_pa)(ba_pa);
	return "xnu returned";
}
