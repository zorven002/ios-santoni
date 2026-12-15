/*
 * Milestone 4: act as iBoot for xnu on Cortex-A53 (MSM8937 / santoni).
 *
 * mkpayload.py already resolved the kernel's chained fixups and built the
 * ADT, so this only has to: find the payload in the ABL ramdisk (or embedded),
 * copy the segments to phys_base + (vmaddr - virt_base), place the ADT and
 * boot_args behind the kernel with 4 KiB page alignment, and jump to the entry
 * point with the MMU and caches off, x0 = boot_args (physical).
 */
#include <stdint.h>
#include "console.h"
#include "fdt.h"
#include "loader.h"
#include "wdt.h"

#define BOOT_LINE_LENGTH	608
#define PAGE_4K			0x1000UL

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

/* MMU off: everything is Device memory, so copy in aligned 8-byte words. */
static void copy64(uintptr_t dst, uintptr_t src, uint64_t n)
{
	volatile uint64_t *d = (volatile uint64_t *)dst;
	volatile const uint64_t *s = (volatile const uint64_t *)src;
	for (uint64_t i = 0; i < (n + 7) / 8; i++)
		d[i] = s[i];
}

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

/* build.sh appends the payload to the Image at the first 4K boundary after _end */
extern char _end[];

/*
 * Traverse Apple Device Tree buffer at base, finding every "device_type" == "cpu"
 * node. If its "reg" property matches boot_phys, mark "state" = "running".
 * Otherwise mark "state" = "stopped". Both strings are 8 bytes ('running\0' / 'stopped\0').
 */
struct adt_chosen_mem {
	volatile uint32_t *dram_base;
	volatile uint32_t *dram_size;
	volatile uint32_t *low_base;
	volatile uint32_t *low_size;
	volatile char     *fdt_map;
	uint32_t           fdt_map_len;
};

/*
 * ADT property headers are 36 bytes (4 mod 8), so 64-bit properties are only
 * 4-byte aligned. loader_boot() executes before mmu_enable() with all memory
 * as Device-nGnRnE, so 64-bit ADT fields must use two 32-bit accesses.
 */
static inline uint64_t adt_rd64(volatile const uint32_t *p)
{
	return (uint64_t)p[0] | ((uint64_t)p[1] << 32);
}

static inline void adt_wr64(volatile uint32_t *p, uint64_t v)
{
	p[0] = (uint32_t)v;
	p[1] = (uint32_t)(v >> 32);
}

static uintptr_t adt_walk_fix_cpus(uintptr_t base, uintptr_t off, uintptr_t total_size,
    uint32_t boot_phys, struct adt_chosen_mem *cmem)
{
	if (off + 8 > total_size)
		return total_size;

	volatile const uint32_t *hdr = (volatile const uint32_t *)(base + off);
	uint32_t nprops = hdr[0];
	uint32_t nchildren = hdr[1];
	off += 8;

	if (nprops > 256 || nchildren > 256)
		return total_size;

	uintptr_t state_val_off = 0;
	int is_cpu = 0;
	int is_chosen = 0;
	uint32_t reg_val = 0xffffffff;
	struct adt_chosen_mem local_cmem = {0};

	for (uint32_t i = 0; i < nprops; i++) {
		if (off + 36 > total_size)
			return total_size;

		volatile const char *pname = (volatile const char *)(base + off);
		volatile const uint32_t *psize = (volatile const uint32_t *)(base + off + 32);
		uint32_t ln = *psize & 0x7fffffff;
		uintptr_t val_off = off + 36;
		uint32_t padded_ln = (ln + 3) & ~3;

		if (val_off + padded_ln > total_size)
			return total_size;

		if (pname[0] == 'n' && pname[1] == 'a' && pname[2] == 'm' && pname[3] == 'e' && pname[4] == '\0') {
			volatile const char *v = (volatile const char *)(base + val_off);
			if (ln == 7 && v[0] == 'c' && v[1] == 'h' && v[2] == 'o' && v[3] == 's' &&
			    v[4] == 'e' && v[5] == 'n' && v[6] == '\0')
				is_chosen = 1;
		} else if (pname[0] == 'd' && pname[1] == 'e' && pname[6] == 't') { /* "device_type" */
			volatile const char *v = (volatile const char *)(base + val_off);
			if (ln >= 4 && v[0] == 'c' && v[1] == 'p' && v[2] == 'u' && v[3] == '\0')
				is_cpu = 1;
		} else if (pname[0] == 'r' && pname[1] == 'e' && pname[2] == 'g' && pname[3] == '\0') {
			if (ln >= 4)
				reg_val = *(volatile const uint32_t *)(base + val_off);
		} else if (pname[0] == 's' && pname[1] == 't' && pname[2] == 'a' && pname[3] == 't' && pname[4] == 'e' && pname[5] == '\0') {
			if (ln >= 8)
				state_val_off = val_off;
		} else if (cmem) {
			if (ln == 8 && pname[0] == 'd' && pname[1] == 'r' && pname[2] == 'a' && pname[3] == 'm' && pname[4] == '-') {
				if (pname[5] == 'b' && pname[6] == 'a' && pname[7] == 's' && pname[8] == 'e' && pname[9] == '\0')
					local_cmem.dram_base = (volatile uint32_t *)(base + val_off);
				else if (pname[5] == 's' && pname[6] == 'i' && pname[7] == 'z' && pname[8] == 'e' && pname[9] == '\0')
					local_cmem.dram_size = (volatile uint32_t *)(base + val_off);
				else if (pname[5] == 'l' && pname[6] == 'o' && pname[7] == 'w' && pname[8] == '-') {
					if (pname[9] == 'b' && pname[10] == 'a' && pname[11] == 's' && pname[12] == 'e' && pname[13] == '\0')
						local_cmem.low_base = (volatile uint32_t *)(base + val_off);
					else if (pname[9] == 's' && pname[10] == 'i' && pname[11] == 'z' && pname[12] == 'e' && pname[13] == '\0')
						local_cmem.low_size = (volatile uint32_t *)(base + val_off);
				}
			} else if (pname[0] == 'u' && pname[1] == 'g' && pname[2] == 'g' && pname[3] == '-' &&
			    pname[4] == 'f' && pname[5] == 'd' && pname[6] == 't' && pname[7] == '-' &&
			    pname[8] == 'm' && pname[9] == 'a' && pname[10] == 'p' && pname[11] == '\0' && ln >= 16) {
				local_cmem.fdt_map = (volatile char *)(base + val_off);
				local_cmem.fdt_map_len = ln;
			}
		}

		off += 36 + padded_ln;
	}

	if (is_chosen && cmem) {
		if (local_cmem.dram_base) cmem->dram_base = local_cmem.dram_base;
		if (local_cmem.dram_size) cmem->dram_size = local_cmem.dram_size;
		if (local_cmem.low_base)  cmem->low_base  = local_cmem.low_base;
		if (local_cmem.low_size)  cmem->low_size  = local_cmem.low_size;
		if (local_cmem.fdt_map) {
			cmem->fdt_map = local_cmem.fdt_map;
			cmem->fdt_map_len = local_cmem.fdt_map_len;
		}
	}

	if (is_cpu && state_val_off) {
		volatile char *s = (volatile char *)(base + state_val_off);
		if (reg_val == boot_phys) {
			s[0] = 'r'; s[1] = 'u'; s[2] = 'n'; s[3] = 'n'; s[4] = 'i'; s[5] = 'n'; s[6] = 'g'; s[7] = '\0';
		} else {
			s[0] = 's'; s[1] = 't'; s[2] = 'o'; s[3] = 'p'; s[4] = 'p'; s[5] = 'e'; s[6] = 'd'; s[7] = '\0';
		}
	}

	for (uint32_t i = 0; i < nchildren; i++) {
		off = adt_walk_fix_cpus(base, off, total_size, boot_phys, cmem);
	}
	return off;
}

static volatile char *buf_putc(volatile char *p, volatile char *end, char ch)
{
	if (p < end) *p++ = ch;
	return p;
}

static volatile char *buf_puts(volatile char *p, volatile char *end, const char *s)
{
	while (*s && p < end) *p++ = *s++;
	return p;
}

static volatile char *buf_hex64(volatile char *p, volatile char *end, uint64_t v)
{
	static const char hex[] = "0123456789abcdef";
	int started = 0;
	for (int s = 60; s >= 0; s -= 4) {
		unsigned d = (unsigned)((v >> s) & 0xfu);
		if (d || started || s == 0) {
			started = 1;
			p = buf_putc(p, end, hex[d]);
		}
	}
	return p;
}

static void shim_filter_dual_bank(uintptr_t dtb, struct adt_chosen_mem *cmem, uint64_t *mem_size_inout)
{
	struct fdt_mem_range banks[16], resv[32];
	int nb = 0, nr = 0;
	if (!dtb || !cmem) return;
	if (!fdt_memory_ranges(dtb, banks, 16, &nb, resv, 32, &nr) || nb <= 0) return;

	if (cmem->fdt_map && cmem->fdt_map_len > 1) {
		volatile char *p = cmem->fdt_map;
		volatile char *end = cmem->fdt_map + cmem->fdt_map_len - 1;
		p = buf_puts(p, end, "B:");
		for (int i = 0; i < nb; i++) {
			if (i) p = buf_putc(p, end, ',');
			p = buf_hex64(p, end, banks[i].base);
			p = buf_putc(p, end, '+');
			p = buf_hex64(p, end, banks[i].size);
		}
		p = buf_puts(p, end, ";R:");
		for (int i = 0; i < nr; i++) {
			if (i) p = buf_putc(p, end, ',');
			p = buf_hex64(p, end, resv[i].base);
			p = buf_putc(p, end, '+');
			p = buf_hex64(p, end, resv[i].size);
		}
		*p = '\0';
	}

	uint64_t ubase = cmem->dram_base ? adt_rd64(cmem->dram_base) : 0;
	uint64_t usize = cmem->dram_size ? adt_rd64(cmem->dram_size) : 0;
	if (ubase && usize) {
		uint64_t best_uend = 0;
		for (int i = 0; i < nb; i++) {
			uint64_t b0 = banks[i].base, b1 = b0 + banks[i].size;
			if (ubase >= b0 && ubase < b1) {
				uint64_t uend = ubase + usize;
				if (uend > b1) uend = b1;
				/* Do not truncate the upper bank [0x98000000..0xf0000000) at
				 * Linux/Android software /reserved-memory CMA/pstore nodes
				 * (e.g. 0xb0000000): hardware TZ/modem/ADSP carveouts sit
				 * below 0x98000000, and cutting at 0xb0000000 leaves XNU
				 * with only 384 MiB (instant OOM when backboardd opens GPU). */
				uend &= ~((2ULL << 20) - 1ULL);
				if (uend > ubase && uend - ubase > best_uend)
					best_uend = uend - ubase;
			}
		}
		if (best_uend > 0 && best_uend < usize) {
			adt_wr64(cmem->dram_size, best_uend);
			*mem_size_inout = best_uend;
		}
	}

	if (cmem->low_base && cmem->low_size && adt_rd64(cmem->low_size) > 0) {
		uint64_t req_b = adt_rd64(cmem->low_base);
		uint64_t req_e = req_b + adt_rd64(cmem->low_size);
		uint64_t ceil_xpu = 0x84a00000ULL;
		if (req_e > ceil_xpu) req_e = ceil_xpu;
		struct fdt_mem_range cand[64];
		int nc = 0;
		for (int i = 0; i < nb && nc < 64; i++) {
			uint64_t b0 = banks[i].base, b1 = b0 + banks[i].size;
			if (b0 < req_b) b0 = req_b;
			if (b1 > req_e) b1 = req_e;
			if (b1 > b0) {
				cand[nc].base = b0;
				cand[nc].size = b1 - b0;
				nc++;
			}
		}
		for (int j = 0; j < nr; j++) {
			uint64_t r0 = resv[j].base, r1 = r0 + resv[j].size;
			int cur_nc = nc;
			for (int k = 0; k < cur_nc; k++) {
				uint64_t c0 = cand[k].base, c1 = c0 + cand[k].size;
				if (cand[k].size == 0 || r1 <= c0 || r0 >= c1)
					continue;
				if (r0 > c0 && r1 < c1 && nc < 64) {
					cand[nc].base = r1;
					cand[nc].size = c1 - r1;
					nc++;
					cand[k].size = r0 - c0;
				} else if (r0 <= c0 && r1 >= c1) {
					cand[k].size = 0;
				} else if (r0 > c0) {
					cand[k].size = r0 - c0;
				} else {
					cand[k].base = r1;
					cand[k].size = c1 - r1;
				}
			}
		}
		uint64_t best_b = 0, best_sz = 0;
		const uint64_t align = 2ULL << 20;
		for (int k = 0; k < nc; k++) {
			if (cand[k].size == 0) continue;
			uint64_t c0 = (cand[k].base + align - 1ULL) & ~(align - 1ULL);
			uint64_t c1 = (cand[k].base + cand[k].size) & ~(align - 1ULL);
			if (c1 > c0 && (c1 - c0) > best_sz) {
				best_b = c0;
				best_sz = c1 - c0;
			}
		}
		adt_wr64(cmem->low_base, best_b);
		adt_wr64(cmem->low_size, best_sz);
		con_hex2("LOW_BANK", "base=", best_b, "size=", best_sz);
	}
}

const char *loader_boot(uintptr_t dtb)
{
	uint64_t rd_start, rd_end;
	uintptr_t emb = ((uintptr_t)_end + 0xfff) & ~0xfffUL;

	/*
	 * Payload can ride either behind the shim in the kernel Image (embedded),
	 * or inside the ABL-passed initrd via /chosen.
	 */
	if (magic_ok((const char *)emb)) {
		rd_start = emb;
		rd_end = emb + 0x8000000;
		con_hex("EMBED", emb);
	} else {
		if (!fdt_chosen_u64(dtb, "linux,initrd-start", &rd_start) ||
		    !fdt_chosen_u64(dtb, "linux,initrd-end", &rd_end))
			return "no initrd in /chosen";
		con_hex2("INITRD", "lo=", rd_start, "hi=", rd_end);
	}

	uintptr_t hit = 0;
	for (uintptr_t a = rd_start; a + 8 <= rd_end; a++)
		if (magic_ok((const char *)a)) {
			hit = a;
			break;
		}
	if (!hit)
		return "no SWEETXNU payload";
	if (hit != rd_start) {
		uintptr_t dst = (rd_start + 7) & ~7UL;
		volatile uint8_t *d = (volatile uint8_t *)dst;
		volatile const uint8_t *src = (volatile const uint8_t *)hit;

		con_hex2("PAYLOAD", "at=", hit, "to=", dst);
		for (uint64_t i = 0; i < rd_end - hit; i++)
			d[i] = src[i];
		rd_end = dst + (rd_end - hit);
		rd_start = dst;
	}
	const struct payload *p = (const struct payload *)rd_start;
	if (p->version != 1 || (p->adt_off & 7) || (rd_start & 7))
		return "bad payload header";
	if (p->nsegs > 32)
		return "too many segments";

	uint64_t pa_of_va_base = p->phys_base - p->virt_base;	/* pa = va + this */
	con_hex2("PHYS", "base=", p->phys_base, "size=", p->mem_size);
	con_hex("VIRT", p->virt_base);
	con_hex("ENTRY", p->entry_va);

	/* The payload must not overlap where the kernel goes. */
	if (rd_end > p->phys_base && rd_start < p->phys_base + p->mem_size)
		return "ramdisk overlaps kernel memory";

	for (uint32_t i = 0; i < p->nsegs; i++) {
		const struct payload_seg *s = &p->segs[i];
		uintptr_t dst = s->vmaddr + pa_of_va_base;
		if (dst < p->phys_base || dst + s->vmsize > p->phys_base + p->mem_size)
			return "segment outside physical memory";
		copy64(dst, rd_start + s->file_off, s->file_size);
		if (s->vmsize > s->file_size)
			zero64(dst + ((s->file_size + 7) & ~7UL), s->vmsize - ((s->file_size + 7) & ~7UL));
	}
	con_hex2("SEGS", "n=", p->nsegs, "end=", p->kernel_end + pa_of_va_base);

	/* ADT, then boot_args, behind the kernel; 4 KiB page aligned for Cortex-A53 */
	uintptr_t adt_pa = p->kernel_end + pa_of_va_base;
	copy64(adt_pa, rd_start + p->adt_off, p->adt_size);

#if !__STDC_HOSTED__
	uint64_t mpidr;
	__asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
	uint32_t boot_phys = (uint32_t)(mpidr & 0xffff);
#else
	uint32_t boot_phys = 0x100;
#endif
	struct adt_chosen_mem cmem;
	cmem.dram_base = 0;
	cmem.dram_size = 0;
	cmem.low_base = 0;
	cmem.low_size = 0;
	cmem.fdt_map = 0;
	cmem.fdt_map_len = 0;
	adt_walk_fix_cpus(adt_pa, 0, p->adt_size, boot_phys, &cmem);
	uint64_t eff_mem_size = p->mem_size;
	shim_filter_dual_bank(dtb, &cmem, &eff_mem_size);
	con_hex2("BOOT_CPU", "mpidr=", boot_phys, "adt=", adt_pa);
	uintptr_t ba_pa = (adt_pa + p->adt_size + PAGE_4K - 1) & ~(PAGE_4K - 1);
	uintptr_t top = ba_pa + PAGE_4K;
	if (top > p->phys_base + p->mem_size)
		return "kernel data exceeds physical memory";

	zero64(ba_pa, PAGE_4K);
	volatile struct boot_args *ba = (volatile struct boot_args *)ba_pa;
	ba->Revision = 2;
	ba->Version = 2;
	ba->virtBase = p->virt_base;
	ba->physBase = p->phys_base;
	ba->memSize = eff_mem_size;
	ba->topOfKernelData = top;
	ba->Video.v_baseAddr = FB_BASE;
	ba->Video.v_display = 1;
	ba->Video.v_rowBytes = FB_STRIDE;
	ba->Video.v_width = FB_W;
	ba->Video.v_height = FB_H;
	ba->Video.v_depth = 24;
	ba->deviceTreeP = adt_pa - pa_of_va_base;	/* xnu reads it with the MMU on: a VA */
	ba->deviceTreeLength = (uint32_t)p->adt_size;
	for (int i = 0; i < BOOT_LINE_LENGTH; i++)
		ba->CommandLine[i] = p->cmdline[i];
	ba->memSizeActual = eff_mem_size;
	con_hex2("BOOTARG", "pa=", ba_pa, "top=", top);

	uintptr_t entry_pa = p->entry_va + pa_of_va_base;
	con_hex("JUMP", entry_pa);
	con_str("XNU", "jumping (fbcon clears screen)");

#if !__STDC_HOSTED__
	/*
	 * MSM8937/MSM8940 (ugg/santoni) 8-core clock boost:
	 * 1. Park Cluster 0 (0x0b111050, cpu4..7) on GPLL0 800 MHz (cfg=0x401)
	 *    immediately so it is never stuck on 19.2 MHz XO (42x slower).
	 * 2. Bring up Cluster 1 SR2 PLL (0x0b016000) -> L=57 (1094.4 MHz) and
	 *    Cluster 0 SR2 PLL (0x0b116000) -> L=52 (998.4 MHz) using SBL's
	 *    existing USER_CTL/CONFIG_CTL from apcs_pll1, polling PLL_STATUS
	 *    LOCK_DET (bit 16). Only switch each RCG to primary PLL (0x501)
	 *    after lock succeeds; otherwise stay safely on GPLL0 800 MHz.
	 */
	{
		volatile uint32_t *c1_cmd = (volatile uint32_t *)0x0b011050UL;
		volatile uint32_t *c1_cfg = (volatile uint32_t *)0x0b011054UL;
		volatile uint32_t *c0_cmd = (volatile uint32_t *)0x0b111050UL;
		volatile uint32_t *c0_cfg = (volatile uint32_t *)0x0b111054UL;
		volatile uint32_t *p1     = (volatile uint32_t *)0x0b016000UL;
		volatile uint32_t *p0     = (volatile uint32_t *)0x0b116000UL;

		uint32_t c1 = *c1_cfg;
		uint32_t old_c0 = *c0_cfg;
		if ((c1 & 0x700u) == 0x400u && old_c0 == 0u) {
			*c0_cfg = 0x401u;
			__asm__ volatile("dsb sy" ::: "memory");
			*c0_cmd = *c0_cmd | 1u;
			__asm__ volatile("dsb sy" ::: "memory");
			for (uint32_t t = 0; t < 100000u && (*c0_cmd & 1u); t++)
				;
		}
		con_hex2("C0_CLK", "old=", old_c0, "new=", *c0_cfg);

		/* Only attempt PLL boost when both clusters are safely on GPLL0 (0x401). */
		if ((*c1_cfg & 0x700u) == 0x400u && (*c0_cfg & 0x700u) == 0x400u) {
			uint32_t sbl_uctl = p1[4]; /* +0x10 PLL_USER_CTL */
			uint32_t sbl_cctl = p1[5]; /* +0x14 PLL_CONFIG_CTL */
			if (sbl_uctl == 0u)
				sbl_uctl = 0x00100001u; /* LV_MAIN enabled */
			else
				sbl_uctl |= 1u;
			if (sbl_cctl == 0u)
				sbl_cctl = 0x4c015765u; /* MSM8937/8940 A53 SR2 default */

			volatile uint32_t *plls[2] = { p1, p0 };
			volatile uint32_t *cmds[2] = { c1_cmd, c0_cmd };
			volatile uint32_t *cfgs[2] = { c1_cfg, c0_cfg };
#ifndef UGG_PLL1_L
#define UGG_PLL1_L 57u /* 1094.4 MHz */
#endif
#ifndef UGG_PLL0_L
#define UGG_PLL0_L 52u /* 998.4 MHz */
#endif
			const uint32_t lvals[2]    = { UGG_PLL1_L, UGG_PLL0_L };
			uint32_t locked[2]         = { 0u, 0u };

			for (int k = 0; k < 2; k++) {
				volatile uint32_t *pl = plls[k];
				uint64_t t0, now;
				pl[0] = 0u; /* MODE: disable */
				__asm__ volatile("dsb sy" ::: "memory");
				pl[1] = lvals[k]; /* L_VAL */
				pl[2] = 0u;       /* M_VAL */
				pl[3] = 1u;       /* N_VAL */
				pl[4] = sbl_uctl; /* USER_CTL */
				pl[5] = sbl_cctl; /* CONFIG_CTL */
				__asm__ volatile("dsb sy" ::: "memory");

				pl[0] = 2u; /* BYPASSNL */
				__asm__ volatile("dsb sy" ::: "memory");
				__asm__ volatile("mrs %0, cntpct_el0" : "=r"(t0));
				do { __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now)); } while (now - t0 < 200u);

				pl[0] = 6u; /* BYPASSNL | RESET_N */
				__asm__ volatile("dsb sy" ::: "memory");
				__asm__ volatile("mrs %0, cntpct_el0" : "=r"(t0));
				do {
					if (pl[7] & (1u << 16)) { /* +0x1c PLL_STATUS LOCK_DET */
						locked[k] = 1u;
						break;
					}
					__asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
				} while (now - t0 < 20000u); /* ~1 ms timeout */

				if (locked[k]) {
					pl[0] = 7u; /* OUTCTRL | BYPASSNL | RESET_N */
					__asm__ volatile("dsb sy" ::: "memory");
					__asm__ volatile("mrs %0, cntpct_el0" : "=r"(t0));
					do { __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now)); } while (now - t0 < 200u);

					*cfgs[k] = 0x501u; /* src=5 (APCS PLL), div=1 */
					__asm__ volatile("dsb sy" ::: "memory");
					*cmds[k] = *cmds[k] | 1u;
					__asm__ volatile("dsb sy" ::: "memory");
					for (uint32_t t = 0; t < 100000u && (*cmds[k] & 1u); t++)
						;
				} else {
					pl[0] = 0u;
					__asm__ volatile("dsb sy" ::: "memory");
				}
			}
			con_hex2("PLL1", "cfg=", *c1_cfg, "sts=", p1[7]);
			con_hex2("PLL0", "cfg=", *c0_cfg, "sts=", p0[7]);
		}
	}

	/*
	 * Last chance to touch the APPS watchdog: the copy above can take a
	 * while and XNU has no Qualcomm watchdog driver yet, so pet it once
	 * and leave it disabled (LK leaves whatever it inherited untouched).
	 */
	wdt_pet();
	wdt_disable();

	/* Clean loaded segments and ADT from cache to PoC before jump */
	uint64_t ctr;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	uintptr_t line = 4UL << ((ctr >> 16) & 0xf);
	for (uintptr_t paddr = p->phys_base; paddr < top; paddr += line)
		__asm__ volatile("dc cvac, %0" : : "r"(paddr) : "memory");

	/* Invalidate I-cache, barrier, and jump with x0 = boot_args PA */
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
	((xnu_entry_t)entry_pa)(ba_pa);
	return "xnu returned";
#else
	(void)entry_pa;
	return "ok";
#endif
}
