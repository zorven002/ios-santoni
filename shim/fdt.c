/*
 * Just enough flattened-device-tree parsing to find what ABL put in
 * /chosen (initrd location) and /memory + /reserved-memory for dual-bank RAM.
 * Big-endian, 4-byte aligned tokens.
 */
#include "fdt.h"

#define FDT_MAGIC	0xd00dfeed
#define FDT_BEGIN_NODE	1
#define FDT_END_NODE	2
#define FDT_PROP	3
#define FDT_NOP		4
#define FDT_END		9

static uint32_t be32(uintptr_t a)
{
	return __builtin_bswap32(*(volatile uint32_t *)a);
}

static uint64_t be64(uintptr_t a)
{
	return ((uint64_t)be32(a) << 32) | be32(a + 4);
}

static uint64_t fdt_read_cells(uintptr_t a, uint32_t cells)
{
	if (cells == 1)
		return be32(a);
	if (cells == 2)
		return be64(a);
	return 0;
}

static int streq(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return *a == *b;
}

static int starts_with(const char *s, const char *pfx)
{
	while (*pfx && *s == *pfx)
		s++, pfx++;
	return *pfx == '\0';
}

static uintptr_t align4(uintptr_t a)
{
	return (a + 3) & ~3UL;
}

static uintptr_t skip_str(uintptr_t p)
{
	/* byte loads are fine on Device memory as long as they are aligned to 1 */
	while (*(volatile char *)p)
		p++;
	return p + 1;
}

int fdt_chosen_u64(uintptr_t fdt, const char *prop, uint64_t *out)
{
	if (!fdt || be32(fdt) != FDT_MAGIC)
		return 0;
	uintptr_t p = fdt + be32(fdt + 8);		/* off_dt_struct */
	uintptr_t strings = fdt + be32(fdt + 12);	/* off_dt_strings */
	int depth = 0, in_chosen = 0;

	for (;;) {
		uint32_t tok = be32(p);
		p += 4;
		switch (tok) {
		case FDT_BEGIN_NODE: {
			const char *name = (const char *)p;
			depth++;
			in_chosen = depth == 2 && streq(name, "chosen");
			p = align4(skip_str(p));
			break;
		}
		case FDT_END_NODE:
			if (in_chosen)
				return 0;
			depth--;
			break;
		case FDT_PROP: {
			uint32_t len = be32(p), nameoff = be32(p + 4);
			uintptr_t val = p + 8;
			if (in_chosen && streq((const char *)(strings + nameoff), prop)) {
				if (len == 4)
					*out = be32(val);
				else if (len == 8)
					*out = be64(val);
				else
					return 0;
				return 1;
			}
			p = align4(val + len);
			break;
		}
		case FDT_NOP:
			break;
		default:	/* FDT_END or garbage */
			return 0;
		}
	}
}

int fdt_memory_ranges(uintptr_t fdt, struct fdt_mem_range *banks, int max_banks,
    int *n_banks, struct fdt_mem_range *resv, int max_resv, int *n_resv)
{
	int nb = 0, nr = 0;
	if (!fdt || be32(fdt) != FDT_MAGIC)
		return 0;

	uintptr_t rsv = fdt + be32(fdt + 16);		/* off_mem_rsvmap */
	for (int guard = 0; guard < 64; guard++, rsv += 16) {
		uint64_t a = be64(rsv);
		uint64_t s = be64(rsv + 8);
		if (a == 0 && s == 0)
			break;
		if (s > 0 && nr < max_resv) {
			resv[nr].base = a;
			resv[nr].size = s;
			nr++;
		}
	}

	uintptr_t p = fdt + be32(fdt + 8);		/* off_dt_struct */
	uintptr_t strings = fdt + be32(fdt + 12);	/* off_dt_strings */
	uint32_t root_ac = 2, root_sc = 2, resv_ac = 2, resv_sc = 2;
	int depth = 0, in_mem = 0, in_resv_root = 0, in_resv_child = 0;

	for (;;) {
		uint32_t tok = be32(p);
		p += 4;
		switch (tok) {
		case FDT_BEGIN_NODE: {
			const char *name = (const char *)p;
			depth++;
			if (depth == 2) {
				in_mem = streq(name, "memory") || starts_with(name, "memory@");
				in_resv_root = streq(name, "reserved-memory");
				in_resv_child = 0;
				if (in_resv_root) {
					resv_ac = root_ac;
					resv_sc = root_sc;
				}
			} else if (depth == 3 && in_resv_root) {
				in_resv_child = 1;
			}
			p = align4(skip_str(p));
			break;
		}
		case FDT_END_NODE:
			if (depth == 2) {
				in_mem = 0;
				in_resv_root = 0;
			} else if (depth == 3) {
				in_resv_child = 0;
			}
			depth--;
			if (depth <= 0)
				goto done;
			break;
		case FDT_PROP: {
			uint32_t len = be32(p), nameoff = be32(p + 4);
			uintptr_t val = p + 8;
			const char *pname = (const char *)(strings + nameoff);
			if (depth == 1 && len == 4) {
				if (streq(pname, "#address-cells")) root_ac = be32(val);
				else if (streq(pname, "#size-cells")) root_sc = be32(val);
			} else if (in_resv_root && depth == 2 && len == 4) {
				if (streq(pname, "#address-cells")) resv_ac = be32(val);
				else if (streq(pname, "#size-cells")) resv_sc = be32(val);
			} else if (in_mem && depth == 2 && streq(pname, "reg")) {
				uint32_t ac = root_ac ? root_ac : 2, sc = root_sc ? root_sc : 2;
				uint32_t step = (ac + sc) * 4u;
				if (step >= 8u && (ac == 1 || ac == 2) && (sc == 1 || sc == 2)) {
					for (uint32_t off = 0; off + step <= len; off += step) {
						uint64_t base = fdt_read_cells(val + off, ac);
						uint64_t size = fdt_read_cells(val + off + ac * 4u, sc);
						if (size > 0 && nb < max_banks) {
							banks[nb].base = base;
							banks[nb].size = size;
							nb++;
						}
					}
				}
			} else if (in_resv_child && depth == 3 && streq(pname, "reg")) {
				uint32_t ac = resv_ac ? resv_ac : 2, sc = resv_sc ? resv_sc : 2;
				uint32_t step = (ac + sc) * 4u;
				if (step >= 8u && (ac == 1 || ac == 2) && (sc == 1 || sc == 2)) {
					for (uint32_t off = 0; off + step <= len; off += step) {
						uint64_t base = fdt_read_cells(val + off, ac);
						uint64_t size = fdt_read_cells(val + off + ac * 4u, sc);
						if (size > 0 && nr < max_resv) {
							resv[nr].base = base;
							resv[nr].size = size;
							nr++;
						}
					}
				}
			}
			p = align4(val + len);
			break;
		}
		case FDT_NOP:
			break;
		default:
			goto done;
		}
	}
done:
	if (n_banks) *n_banks = nb;
	if (n_resv) *n_resv = nr;
	return nb > 0;
}
