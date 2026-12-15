/*
 * Host unit test for Mach-O 64-bit segment unroller and boot_args builder.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>
#include "console.h"
#include "fdt.h"
#include "loader.h"

char _end[4096] __attribute__((aligned(4096)));
volatile uint8_t *con_fb = NULL;

void con_clear(uint32_t bg) { (void)bg; }
void con_skip(void) {}
void con_rewind(int n) { (void)n; }
void con_str(const char *label, const char *s) { (void)label; (void)s; }
void con_hex(const char *label, uint64_t v) { (void)label; (void)v; }
void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb)
{
	(void)label; (void)a; (void)va; (void)b; (void)vb;
}

static uintptr_t mock_rd_start;
static uintptr_t mock_rd_end;

int fdt_chosen_u64(uintptr_t fdt, const char *prop, uint64_t *out)
{
	(void)fdt;
	if (strcmp(prop, "linux,initrd-start") == 0) {
		*out = mock_rd_start;
		return 1;
	}
	if (strcmp(prop, "linux,initrd-end") == 0) {
		*out = mock_rd_end;
		return 1;
	}
	return 0;
}

static struct fdt_mem_range mock_banks[8], mock_resv[8];
static int mock_nb, mock_nr, mock_fdt_ok;

int fdt_memory_ranges(uintptr_t fdt, struct fdt_mem_range *banks, int max_banks,
    int *n_banks, struct fdt_mem_range *resv, int max_resv, int *n_resv)
{
	(void)fdt;
	if (!mock_fdt_ok) {
		if (n_banks) *n_banks = 0;
		if (n_resv) *n_resv = 0;
		return 0;
	}
	int nb = mock_nb < max_banks ? mock_nb : max_banks;
	int nr = mock_nr < max_resv ? mock_nr : max_resv;
	for (int i = 0; i < nb; i++) banks[i] = mock_banks[i];
	for (int i = 0; i < nr; i++) resv[i] = mock_resv[i];
	if (n_banks) *n_banks = nb;
	if (n_resv) *n_resv = nr;
	return 1;
}

static size_t append_adt_prop(uint8_t *buf, size_t off, const char *name, const void *val, uint32_t sz)
{
	memset(buf + off, 0, 36);
	strncpy((char *)(buf + off), name, 31);
	memcpy(buf + off + 32, &sz, 4);
	memcpy(buf + off + 36, val, sz);
	uint32_t pad = (sz + 3u) & ~3u;
	if (pad > sz) memset(buf + off + 36 + sz, 0, pad - sz);
	return off + 36 + pad;
}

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
	struct payload_seg segs[1];
};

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

static uint8_t fake_ram[0x20000] __attribute__((aligned(4096)));
static uint8_t fake_payload[0x10000] __attribute__((aligned(4096)));

int main(void)
{
	memset(fake_ram, 0x55, sizeof(fake_ram));
	memset(fake_payload, 0, sizeof(fake_payload));

	struct payload *p = (struct payload *)fake_payload;
	memcpy(p->magic, "SWEETXNU", 8);
	p->version = 1;
	p->nsegs = 1;
	p->virt_base = 0xfffffff007000000UL;
	p->phys_base = (uintptr_t)fake_ram;
	p->mem_size = sizeof(fake_ram);
	p->entry_va = 0xfffffff007000000UL;
	p->kernel_end = p->virt_base + 0x2000UL;
	p->adt_off = 0x500;
	p->adt_size = 0x80;
	snprintf(p->cmdline, sizeof(p->cmdline), "console=null santoni");

	p->segs[0].vmaddr = 0xfffffff007000000UL;
	p->segs[0].vmsize = 0x2000UL;
	p->segs[0].file_off = 0x800;
	p->segs[0].file_size = 0x1000UL;

	memset(fake_payload + 0x800, 0xaa, 0x1000);
	memset(fake_payload + 0x500, 0xbb, 0x80);

	mock_rd_start = (uintptr_t)fake_payload;
	mock_rd_end = (uintptr_t)fake_payload + sizeof(fake_payload);

	const char *res = loader_boot(0x1234);
	assert(res != NULL);
	assert(strcmp(res, "ok") == 0);

	/* Check segment data copied */
	for (size_t i = 0; i < 0x1000; i++) {
		assert(fake_ram[i] == 0xaa);
	}
	/* Check zero-fill */
	for (size_t i = 0x1000; i < 0x2000; i++) {
		assert(fake_ram[i] == 0x00);
	}

	/* Check ADT */
	for (size_t i = 0; i < 0x80; i++) {
		assert(fake_ram[0x2000 + i] == 0xbb);
	}

	/* Check boot_args */
	uintptr_t adt_pa = (uintptr_t)fake_ram + 0x2000;
	uintptr_t ba_pa = (adt_pa + 0x80 + PAGE_4K - 1) & ~(PAGE_4K - 1);
	assert((ba_pa & 0xfff) == 0);

	struct boot_args *ba = (struct boot_args *)ba_pa;
	assert(ba->Video.v_depth == 24);
	assert(ba->Video.v_rowBytes == 2160);
	assert(ba->Video.v_width == 720);
	assert(ba->Video.v_height == 1280);
	assert(ba->Video.v_baseAddr == 0x90001000UL);
	assert((ba_pa & 0xfff) == 0);
	assert(ba->Revision == 2 && ba->Version == 2);
	assert(strcmp(ba->CommandLine, "console=null santoni") == 0);

	/* Test bounds validation (T-03-07) */
	p->nsegs = 33;
	assert(strcmp(loader_boot(0x1234), "too many segments") == 0);
	p->nsegs = 1;

	p->segs[0].vmsize = sizeof(fake_ram) + 0x1000;
	assert(strcmp(loader_boot(0x1234), "segment outside physical memory") == 0);
	p->segs[0].vmsize = 0x2000UL;

	/* Test dual-bank ADT filtering + /reserved-memory carving + XPU hole cap */
	uint8_t adt_buf[1024];
	memset(adt_buf, 0, sizeof(adt_buf));
	uint32_t hdr[2] = { 1, 1 }; /* root: 1 prop, 1 child (/chosen) */
	size_t off = 0;
	memcpy(adt_buf + off, hdr, 8); off += 8;
	off = append_adt_prop(adt_buf, off, "name", "device-tree", 12);
	uint32_t chdr[2] = { 7, 0 }; /* /chosen: 7 props, 0 children */
	memcpy(adt_buf + off, chdr, 8); off += 8;
	off = append_adt_prop(adt_buf, off, "name", "chosen", 7);
	uint64_t pad64 = 1;
	off = append_adt_prop(adt_buf, off, "random-pad", &pad64, 8); /* 36+8=44 shifts following 64-bit props to 4 mod 8 */
	uint64_t ubase = 0x98000000ULL, usize = 0x58000000ULL;
	uint64_t lbase = 0x10000000ULL, lsize = 0x74a00000ULL;
	char fmap[128];
	memset(fmap, 0, sizeof(fmap));
	assert(((off + 36) & 7u) == 4u);
	off = append_adt_prop(adt_buf, off, "dram-base", &ubase, 8);
	off = append_adt_prop(adt_buf, off, "dram-size", &usize, 8);
	size_t lb_val_off = off + 36;
	off = append_adt_prop(adt_buf, off, "dram-low-base", &lbase, 8);
	size_t ls_val_off = off + 36;
	off = append_adt_prop(adt_buf, off, "dram-low-size", &lsize, 8);
	size_t fm_val_off = off + 36;
	off = append_adt_prop(adt_buf, off, "ugg-fdt-map", fmap, sizeof(fmap));
	assert(off <= 0x1000);
	memcpy(fake_payload + 0x2000, adt_buf, off);
	p->adt_off = 0x2000;
	p->adt_size = off;

	mock_fdt_ok = 1;
	mock_nb = 2;
	mock_banks[0] = (struct fdt_mem_range){ 0x10000000ULL, 0x74a00000ULL };
	mock_banks[1] = (struct fdt_mem_range){ 0x98000000ULL, 0x58000000ULL };
	mock_nr = 1;
	/* Reserved carveout [0x80000000, 0x84a00000) trims Low Bank from 1866 MiB to 1792 MiB */
	mock_resv[0] = (struct fdt_mem_range){ 0x80000000ULL, 0x04a00000ULL };

	assert(strcmp(loader_boot(0x1234), "ok") == 0);
	uint64_t got_lb = 0, got_ls = 0;
	memcpy(&got_lb, fake_ram + 0x2000 + lb_val_off, 8);
	memcpy(&got_ls, fake_ram + 0x2000 + ls_val_off, 8);
	const char *got_fm = (const char *)(fake_ram + 0x2000 + fm_val_off);
	assert(got_lb == 0x10000000ULL);
	assert(got_ls == 0x70000000ULL);
	assert(strncmp(got_fm, "B:10000000+74a00000", 19) == 0);

	printf("loader_test PASSED\n");
	return 0;
}
