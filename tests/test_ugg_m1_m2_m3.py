"""Regression tests for M1 (zero-hitch/cleanup), M2 (dual-bank RAM), and M3 (zero-copy GLES/display)."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
DRAFT = ROOT / "tools/santoni-graphics"
UGG_ROOT = ROOT.parent / "ios-ugg"
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from tests.reconstruct_santoni_touch import reconstruct


def _fdt_pad4(data: bytes) -> bytes:
    rem = len(data) & 3
    return data if not rem else data + b"\x00" * (4 - rem)


def build_test_dtb(banks, reserved) -> bytes:
    """Construct a minimal valid FDT blob with /chosen, /memory, and /reserved-memory."""
    strings = bytearray()

    def add_str(s: str) -> int:
        b = s.encode("ascii") + b"\x00"
        idx = strings.find(b)
        if idx >= 0:
            return idx
        idx = len(strings)
        strings.extend(b)
        return idx

    struct_buf = bytearray()

    def begin_node(name: str):
        struct_buf.extend(struct.pack(">I", 1))
        struct_buf.extend(_fdt_pad4(name.encode("ascii") + b"\x00"))

    def end_node():
        struct_buf.extend(struct.pack(">I", 2))

    def prop(name: str, val: bytes):
        noff = add_str(name)
        struct_buf.extend(struct.pack(">III", 3, len(val), noff))
        struct_buf.extend(_fdt_pad4(val))

    begin_node("")
    prop("#address-cells", struct.pack(">I", 2))
    prop("#size-cells", struct.pack(">I", 2))

    begin_node("chosen")
    prop("linux,initrd-start", struct.pack(">Q", 0x90000000))
    prop("linux,initrd-end", struct.pack(">Q", 0x91000000))
    end_node()

    begin_node("memory@10000000")
    prop("device_type", b"memory\x00")
    reg_bytes = b"".join(struct.pack(">QQ", b, sz) for b, sz in banks)
    prop("reg", reg_bytes)
    end_node()

    begin_node("reserved-memory")
    prop("#address-cells", struct.pack(">I", 2))
    prop("#size-cells", struct.pack(">I", 2))
    for i, (rb, rsz) in enumerate(reserved):
        begin_node(f"res@{rb:x}")
        prop("reg", struct.pack(">QQ", rb, rsz))
        end_node()
    end_node()

    end_node()
    struct_buf.extend(struct.pack(">I", 9))

    off_rsvmap = 40
    empty_rsvmap = b"\x00" * 16
    off_struct = off_rsvmap + len(empty_rsvmap)
    off_strings = off_struct + len(struct_buf)
    totalsize = off_strings + len(strings)
    hdr = struct.pack(
        ">10I",
        0xD00DFEED,
        totalsize,
        off_struct,
        off_strings,
        off_rsvmap,
        17,
        16,
        0,
        len(strings),
        len(struct_buf),
    )
    return hdr + empty_rsvmap + bytes(struct_buf) + bytes(strings)


def build_minimal_adt(ubase: int, usize: int, lbase: int, lsize: int) -> bytes:
    def adt_prop(name: str, val: bytes) -> bytes:
        nm = name.encode("ascii")[:31].ljust(32, b"\x00")
        pad = (len(val) + 3) & ~3
        return nm + struct.pack("<I", len(val)) + val.ljust(pad, b"\x00")

    root = bytearray()
    # 1 prop ('name'), 1 child ('chosen')
    root.extend(struct.pack("<II", 1, 1))
    root.extend(adt_prop("name", b"device-tree\x00"))
    root.extend(struct.pack("<II", 6, 0))
    root.extend(adt_prop("name", b"chosen\x00"))
    root.extend(adt_prop("dram-base", struct.pack("<Q", ubase)))
    root.extend(adt_prop("dram-size", struct.pack("<Q", usize)))
    root.extend(adt_prop("dram-low-base", struct.pack("<Q", lbase)))
    root.extend(adt_prop("dram-low-size", struct.pack("<Q", lsize)))
    root.extend(adt_prop("ugg-fdt-map", b"\x00" * 128))
    return bytes(root)


class TestUggMilestones(unittest.TestCase):
    def test_01_reconstructed_kernel_m1_m2_m3(self):
        chk = subprocess.run(
            [sys.executable, str(ROOT / "tools/check_patch.py"), *sorted(str(p) for p in (ROOT / "xnu/patches").glob("*.patch"))],
            capture_output=True, text=True,
        )
        self.assertEqual(chk.returncode, 0, chk.stdout + chk.stderr)

        p253 = (ROOT / "xnu/patches/0253-ugg-m1-zero-hitch-aks-log-cleanup.patch").read_text()
        self.assertIn("fRetireHold", p253)
        self.assertIn("sweet_scanout_pool_init", p253)
        self.assertIn("fZombies->getCount() > 64", p253)
        self.assertIn("case 8:", p253)
        self.assertIn("case 32:", p253)
        self.assertIn("sweetakslog", p253)
        self.assertIn("santoni_spmi_read_sid(1", p253)

        p254 = (ROOT / "xnu/patches/0254-ugg-m2-dual-bank-ram.patch").read_text()
        self.assertIn("dram-low-base", p254)
        self.assertLess(p254.index("dram-low-base"), p254.index("entering arm_vm_init"))
        self.assertIn("arm_vm_physmap_add_bank", p254)
        self.assertIn("PTOV_TABLE_SIZE 12", p254)
        self.assertIn("pmap_free_pages_span()", p254)
        self.assertIn("vm_last_phys - vm_first_phys", p254)
        self.assertIn("pa - vm_first_phys", p254)
        self.assertIn("vm_pages_count = idx + 1;", p254)
        self.assertIn("vmp_error = TRUE", p254)
        self.assertIn("santoni_dump_smem_ram_table", p254)

        p255 = (ROOT / "xnu/patches/0255-ugg-m3-zerocopy-display-eagl.patch").read_text()
        self.assertIn("santoni_gpu_graphics_wait_seq", p255)
        self.assertIn("fMdp5Rgb0", p255)
        self.assertIn("sweet_surface_get_gpu_fence", p255)
        self.assertIn("sweet_surface_set_gpu_fence", p255)
        self.assertIn("sweet_surface_is_gpu_written", p255)
        self.assertIn("SG_GFX_IMPORT_SURFACE", p255)
        self.assertIn("SG_GFX_SURFACE_FENCE", p255)

        targets = (
            "bsd/dev/santoni_gpu_core.h",
            "bsd/dev/santoni_gpu_uapi.h",
            "bsd/dev/santoni_gpu_graphics_uapi.h",
            "bsd/dev/santoni_gpu_graphics.h",
            "bsd/dev/santoni_gpu_graphics.c",
        )
        with tempfile.TemporaryDirectory(prefix="ugg-m123-src-") as td:
            out = Path(td)
            reconstruct(out, targets=targets)
            core_h = (out / "bsd/dev/santoni_gpu_core.h").read_text()
            self.assertIn("SGPU_XPU_HOLE_BASE 0x84a00000ull", core_h)
            gfx_c = (out / "bsd/dev/santoni_gpu_graphics.c").read_text()
            self.assertIn("sgpu_graphics_import", gfx_c)

    def test_02_dual_bank_gpu_and_import_surface_c(self):
        targets = (
            "bsd/dev/santoni_gpu_core.h",
            "bsd/dev/santoni_gpu_core.c",
            "bsd/dev/santoni_gpu_uapi.h",
            "bsd/dev/santoni_gpu_graphics_uapi.h",
            "bsd/dev/santoni_gpu_graphics.h",
            "bsd/dev/santoni_gpu_graphics.c",
        )
        c_src = r"""
#define _POSIX_C_SOURCE 200112L
#include "santoni_gpu_graphics.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t g_ptes[SGPU_GRAPHICS_WIDE_PAGES];
static uint32_t g_releases = 0, g_cleans = 0, g_inv = 0, g_pub = 0, g_fence = 0;

static bool m_ready(void *ctx) { (void)ctx; return true; }
static bool m_alloc(void *ctx, uint32_t bytes, bool priv, struct sgpu_graphics_memory *m) {
    (void)ctx; (void)priv;
    uint32_t pages = bytes / SGPU_PAGE;
    uint8_t *va = NULL;
    assert(posix_memalign((void **)&va, SGPU_PAGE, bytes) == 0);
    memset(va, 0, bytes);
    uint64_t *pa = calloc(pages, sizeof(uint64_t));
    assert(pa);
    for (uint32_t i = 0; i < pages; i++) pa[i] = 0x20000000ull + i * SGPU_PAGE;
    *m = (struct sgpu_graphics_memory){ va, pa, (uintptr_t)va, pages };
    return true;
}
static void m_rel(void *ctx, struct sgpu_graphics_memory *m) {
    (void)ctx;
    g_releases++;
    if (m->cookie == (uintptr_t)m->va) {
        free((void *)m->pa);
        free(m->va);
    }
}
static uint64_t m_pa(void *ctx, const struct sgpu_graphics_memory *m, uint32_t page) {
    (void)ctx; return m->pa[page];
}
static bool m_resv(void *ctx, uint64_t pa) { (void)ctx; return pa == 0x10001000ull; }
static bool m_map(void *ctx, uint32_t va, const uint64_t *pa, uint32_t pages, uint64_t attr, uint32_t guard) {
    (void)ctx; (void)guard;
    uint32_t first = (va - SGPU_GRAPHICS_WIDE_VA) / SGPU_PAGE;
    for (uint32_t i = 0; i < pages; i++) g_ptes[first + i] = pa[i] | attr;
    return true;
}
static bool m_unmap(void *ctx, uint32_t va, uint32_t pages, uint32_t guard) {
    (void)ctx; (void)guard;
    uint32_t first = (va - SGPU_GRAPHICS_WIDE_VA) / SGPU_PAGE;
    for (uint32_t i = 0; i < pages; i++) g_ptes[first + i] = 0;
    return true;
}
static uint64_t m_pte(void *ctx, uint32_t va) {
    (void)ctx; return g_ptes[(va - SGPU_GRAPHICS_WIDE_VA) / SGPU_PAGE];
}
static void m_clean(void *ctx, const void *a, uint32_t b) { (void)ctx; (void)a; (void)b; g_cleans++; }
static void m_inv(void *ctx, const void *a, uint32_t b) { (void)ctx; (void)a; (void)b; g_inv++; }
static bool m_prep(void *ctx, const struct sgpu_graphics_snapshot *s, uint32_t ns,
    const struct sgpu_graphics_command *c, uint32_t nc, const struct sgpu_graphics_range *r, uint32_t nr) {
    (void)ctx;(void)s;(void)ns;(void)c;(void)nc;(void)r;(void)nr; return true;
}
static bool m_val(void *ctx, const struct sgpu_graphics_snapshot *s, uint32_t ns,
    const struct sgpu_graphics_command *c, uint32_t nc, const struct sgpu_graphics_range *r, uint32_t nr) {
    (void)ctx;(void)s;(void)ns;(void)c;(void)nc;(void)r;(void)nr; return true;
}
static bool m_pub(void *ctx, const struct sgpu_graphics_command *c, uint32_t nc, uint32_t seq) {
    (void)ctx;(void)c;(void)nc; g_fence = seq; g_pub++; return true;
}
static void m_invf(void *ctx) { (void)ctx; }
static uint32_t m_fence(void *ctx) { (void)ctx; return g_fence; }
static bool m_fault(void *ctx) { (void)ctx; return false; }
static bool m_idle(void *ctx) { (void)ctx; return true; }
static uint64_t m_now(void *ctx) { (void)ctx; return 1000; }
static void m_wait(void *ctx, uint32_t us) { (void)ctx; (void)us; }

int main(void) {
    /* Verify M2 dual-bank DMA bounds + XPU hole */
    assert(sgpu_dma_pa_allowed(0x10000000ull));
    assert(sgpu_dma_pa_allowed(0x849ff000ull));
    assert(!sgpu_dma_pa_allowed(0x84a00000ull));
    assert(!sgpu_dma_pa_allowed(0x90000000ull));
    assert(!sgpu_dma_pa_allowed(0x97fff000ull));
    assert(sgpu_dma_pa_allowed(0x98000000ull));
    assert(sgpu_dma_pa_allowed(0xf0fff000ull));
    assert(!sgpu_dma_pa_allowed(0x100000000ull));

    static struct sgpu_graphics gfx;
    g_ptes[0] = 0x10001000ull | 0x0060000000000e47ull;
    struct sgpu_graphics_ops ops = {
        .vm_profile = SGPU_GRAPHICS_VM_WIDE,
        .fence_pa = 0x10001000ull,
        .ready = m_ready, .allocate = m_alloc, .release = m_rel, .page_pa = m_pa,
        .reserved_pa = m_resv, .map = m_map, .unmap = m_unmap, .pte = m_pte,
        .clean = m_clean, .invalidate = m_inv, .prepare_ibs = m_prep, .validate_ibs = m_val,
        .publish = m_pub, .invalidate_fence = m_invf, .fence = m_fence, .faulted = m_fault,
        .idle = m_idle, .now_us = m_now, .wait_us = m_wait,
    };
    assert(sgpu_graphics_init(&gfx, 0xdeadbeefULL, &ops));

    uint8_t *imp_va = NULL;
    assert(posix_memalign((void **)&imp_va, SGPU_PAGE, 2 * SGPU_PAGE) == 0);
    uint64_t good_pa[2] = { 0x10008000ull, 0x99004000ull };
    uint64_t hole_pa[2] = { 0x10008000ull, 0x84a00000ull };

    struct sgpu_graphics_memory bad_mem = { imp_va, hole_pa, 0xbeef01ULL, 2 };
    assert(sgpu_graphics_import(&gfx, 0xdeadbeefULL, 2 * SGPU_PAGE, SGPU_GRAPHICS_RW, &bad_mem) == 0);
    assert(gfx.retained_pages == 0);

    struct sgpu_graphics_memory good_mem = { imp_va, good_pa, 0xbeef02ULL, 2 };
    uint32_t h = sgpu_graphics_import(&gfx, 0xdeadbeefULL, 2 * SGPU_PAGE, SGPU_GRAPHICS_RW, &good_mem);
    assert(h != 0);
    assert(gfx.retained_pages == 0);

    struct sgpu_graphics_range info = {0};
    assert(sgpu_graphics_info(&gfx, 0xdeadbeefULL, h, &info));
    assert(info.bytes == 2 * SGPU_PAGE && info.flags == SGPU_GRAPHICS_RW);
    assert(g_ptes[(info.gpu_va - SGPU_GRAPHICS_WIDE_VA) / SGPU_PAGE] == (0x10008000ull | 0x0060000000000e47ull));
    assert(g_ptes[(info.gpu_va - SGPU_GRAPHICS_WIDE_VA) / SGPU_PAGE + 1] == (0x99004000ull | 0x0060000000000e47ull));

    assert(sgpu_graphics_close(&gfx, 0xdeadbeefULL));
    assert(g_releases == 1);
    free(imp_va);
    return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix="ugg-m23-gpu-") as td:
            work = Path(td)
            reconstruct(work / "src", targets=targets)
            (work / "test.c").write_text(c_src)
            bin_path = work / "gpu_test"
            cmd = [
                "clang", "-std=c11", "-O2", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                "-Wall", "-Wextra", "-Werror", "-DARM64_BOARD_CONFIG_SANTONI",
                "-I", str(work / "src/bsd/dev"),
                str(work / "test.c"),
                str(work / "src/bsd/dev/santoni_gpu_graphics.c"),
                "-o", str(bin_path),
            ]
            bld = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(bld.returncode, 0, bld.stderr)
            run = subprocess.run([str(bin_path)], capture_output=True, text=True, timeout=15)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def test_03_userspace_m3_drm_ui_context_and_compile_policy(self):
        drm_h = """
#ifndef TEST_DRM_H
#define TEST_DRM_H
#include <stdint.h>
struct drm_gem_close { uint32_t handle, pad; };
struct drm_gem_open { uint32_t name, handle; uint64_t size; };
#define DRM_IOCTL_GEM_CLOSE 0x40086409UL
#define DRM_IOCTL_GEM_OPEN  0xc010640aUL
#define DRM_CAP_SYNCOBJ 0x13
#define DRM_CAP_SYNCOBJ_TIMELINE 0x14
#define DRM_CAP_PRIME 0x5
#endif
"""
        msm_drm_h = """
#ifndef TEST_MSM_DRM_H
#define TEST_MSM_DRM_H
#include <stdint.h>
#define MSM_PIPE_3D0 1u
#define MSM_PIPE_ID_MASK 0xffu
#define MSM_PIPE_ID(x) ((x) & MSM_PIPE_ID_MASK)
#define MSM_SUBMIT_NO_IMPLICIT 0x80000000u
#define MSM_SUBMIT_BO_READ 0x1u
#define MSM_SUBMIT_BO_WRITE 0x2u
#define MSM_SUBMIT_BO_FLAGS (MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE)
#define MSM_PARAM_GPU_ID 1
#define MSM_PARAM_CHIP_ID 2
#define MSM_PARAM_GMEM_SIZE 3
#define MSM_PARAM_GMEM_BASE 4
#define MSM_PARAM_PRIORITIES 5
#define MSM_PARAM_VA_SIZE 6
#define MSM_BO_CACHE_MASK 0x000f0000u
#define MSM_BO_WC 0x00010000u
#define MSM_BO_CACHED 0x00020000u
#define MSM_BO_GPU_READONLY 0x00000001u
#define MSM_BO_SCANOUT 0x00000002u
#define MSM_INFO_GET_OFFSET 0
#define MSM_INFO_GET_IOVA 1
#define MSM_INFO_SET_NAME 2
#define MSM_PREP_READ 1u
#define MSM_PREP_WRITE 2u
#define MSM_PREP_NOSYNC 4u
#define MSM_MADV_WILLNEED 0
#define MSM_MADV_DONTNEED 1
#define MSM_SUBMIT_CMD_BUF 1
#define MSM_SUBMIT_CMD_IB_TARGET_BUF 2
#define DRM_MSM_GET_PARAM 0
#define DRM_MSM_GEM_NEW 1
#define DRM_MSM_GEM_INFO 2
#define DRM_MSM_GEM_CPU_PREP 3
#define DRM_MSM_GEM_CPU_FINI 4
#define DRM_MSM_GEM_MADVISE 5
#define DRM_MSM_SUBMITQUEUE_NEW 6
#define DRM_MSM_SUBMITQUEUE_CLOSE 7
#define DRM_MSM_WAIT_FENCE 8
#define DRM_MSM_GEM_SUBMIT 9
struct drm_msm_timespec { int64_t tv_sec, tv_nsec; };
struct drm_msm_param { uint32_t pipe, param; uint64_t value; uint32_t len, pad; };
struct drm_msm_gem_new { uint64_t size; uint32_t flags, handle; };
struct drm_msm_gem_info { uint32_t handle, info; uint64_t value; uint32_t len, pad; };
struct drm_msm_gem_cpu_prep { uint32_t handle, op; struct drm_msm_timespec timeout; };
struct drm_msm_gem_cpu_fini { uint32_t handle, pad; };
struct drm_msm_gem_madvise { uint32_t handle, madv, retained; };
struct drm_msm_submitqueue { uint32_t flags, prio, id; };
struct drm_msm_wait_fence { uint32_t fence, pad; struct drm_msm_timespec timeout; uint32_t queueid, flags; };
struct drm_msm_gem_submit_bo { uint32_t flags, handle; uint64_t presumed; };
struct drm_msm_gem_submit_cmd { uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs; uint64_t relocs; };
struct drm_msm_gem_submit { uint32_t flags, fence, nr_bos, nr_cmds; uint64_t bos, cmds; uint32_t queueid, pad; uint64_t in_syncobjs, out_syncobjs; uint32_t nr_in_syncobjs, nr_out_syncobjs, syncobj_stride, pad2; };
#endif
"""
        c_test = r"""
#include "santoni_drm.h"
#include "xf86drm.h"
#include "msm_drm.h"
#include "ui_context.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 1) Mock sgfx_transport for DRM/GEM_OPEN + IMPORT_SURFACE + SURFACE_FENCE tests */
static uint32_t g_imports, g_fences, g_frees, g_unmaps, g_last_sid, g_last_seq;
static bool t_call(void *ctx, uint32_t sel, const uint64_t *in, uint32_t ni,
    uint64_t *out, uint32_t no, const void *wire, size_t sz) {
    (void)ctx; (void)wire; (void)sz;
    if (sel == SG_GFX_INFO) {
        assert(no == 10);
        out[0] = SGPU_GRAPHICS_UAPI_VERSION; out[1] = 4096; out[2] = 0x05000500u; out[3] = 139264;
        out[4] = 0x08000000u; out[5] = 256u * 1024u * 1024u; out[6] = 16u * 1024u * 1024u;
        out[7] = 65536u; out[8] = 0; out[9] = 1;
        return true;
    }
    if (sel == SG_GFX_IMPORT_SURFACE) {
        assert(ni == 2 && no == 4 && in[0] == 777 && in[1] == SGFX_WRITE);
        g_imports++;
        out[0] = 55; out[1] = 0x08010000u; out[2] = 720u * 1280u * 4u; out[3] = 55;
        return true;
    }
    if (sel == SG_GFX_SURFACE_FENCE) {
        assert(ni == 2);
        g_fences++; g_last_sid = (uint32_t)in[0]; g_last_seq = (uint32_t)in[1];
        return true;
    }
    if (sel == SG_GFX_FREE) {
        assert(ni == 1 && in[0] == 55);
        g_frees++;
        return true;
    }
    return false;
}
static bool t_map(void *ctx, uint32_t h, uint8_t **cpu, uint64_t *len) { (void)ctx;(void)h;(void)cpu;(void)len; return false; }
static void t_unmap(void *ctx, uint32_t h, uint8_t *cpu) { (void)ctx;(void)h;(void)cpu; g_unmaps++; }
static void t_close(void *ctx) { (void)ctx; }
bool sgfx_ios_connect(struct sgfx_transport *t) {
    *t = (struct sgfx_transport){ NULL, t_call, t_map, t_unmap, t_close };
    return true;
}
bool sgfx_ios_connect_renderer(struct sgfx_transport *t) { return sgfx_ios_connect(t); }

/* 2) Mock UI backend / surface for zero-copy attach/flush/refresh/fallback tests */
static unsigned u_uploads, u_reads, u_finish, u_zc_binds, u_zc_flushes;
static bool u_fail_next_bind;
struct zc_surf { uint32_t seed; uint8_t px[256 * 4]; };
static struct zc_surf s1 = { 1, {0} }, s2 = { 1, {0} };

static void u_ret(void *s) { (void)s; }
static void u_rel(void *s) { (void)s; }
static bool u_lock(void *opaque, bool w, struct sgfx_ui_surface *out, uint32_t *seed) {
    (void)w; struct zc_surf *s = opaque; *seed = s->seed;
    *out = (struct sgfx_ui_surface){ s->px, sizeof(s->px), 0, 64, 4, 256, SGFX_UI_BGRA, false, false, NULL, 0, 0, 0, 0, 0 };
    return true;
}
static bool u_unlock(void *opaque, bool w, uint32_t *seed) { (void)w; struct zc_surf *s = opaque; *seed = s->seed; return true; }
static uint32_t u_seed(void *opaque) { return ((struct zc_surf *)opaque)->seed; }

static bool u_cur(void *ctx, bool b) { (void)ctx;(void)b; return true; }
static void u_des(void *ctx) { (void)ctx; }
static bool u_sel(void *ctx, uint32_t t, bool r, uint32_t *sv) { (void)ctx;(void)t;(void)r; *sv = 0; return true; }
static bool u_res(void *ctx, uint32_t sv, bool r) { (void)ctx;(void)sv;(void)r; return true; }
static bool u_up(void *ctx, uint32_t w, uint32_t h, const uint8_t *p) { (void)ctx;(void)w;(void)h;(void)p; u_uploads++; return true; }
static bool u_fin(void *ctx) { (void)ctx; u_finish++; return true; }
static bool u_rb(void *ctx, uint32_t w, uint32_t h, uint8_t *p) { (void)ctx;(void)w;(void)h; memset(p, 0, w*h*4); u_reads++; return true; }
static bool u_fnc(void *ctx, uint32_t *sub, uint32_t *cmp) { (void)ctx; *sub = 1; *cmp = 1; return true; }

static void u_noop(void) {}
static bool zc_bind(void *be, uint32_t tex, uint32_t sid, uint32_t w, uint32_t h, uint32_t stride) {
    (void)be; assert(tex > 0 && sid > 0 && w == 64 && h == 4 && stride == 256);
    if (u_fail_next_bind) return false;
    u_zc_binds++;
    return true;
}
static bool zc_flush(void *be, uint32_t sid, uint32_t *seq) {
    (void)be; assert(sid == 777);
    u_zc_flushes++;
    if (seq) *seq = 99;
    return true;
}

int main(void) {
    /* DRM/GEM_OPEN test */
    int fd = sgfx_drm_open();
    assert(fd >= 65536);
    uint32_t name = 0;
    assert(sgfx_drm_import_iosurface(fd, 777, SGFX_WRITE, &name) && name == 55 && g_imports == 1);

    struct drm_gem_open op = { .name = name };
    assert(drmIoctl(fd, DRM_IOCTL_GEM_OPEN, &op) == 0);
    assert(op.handle == 55 && op.size == 720u * 1280u * 4u);

    struct drm_msm_gem_info gi = { .handle = 55, .info = MSM_INFO_GET_IOVA };
    assert(drmCommandWriteRead(fd, DRM_MSM_GEM_INFO, &gi, sizeof(gi)) == 0 && gi.value == 0x08010000ull);
    assert(sgfx_drm_bo_map(fd, (uint64_t)55u << 32, 4096) == NULL);

    assert(sgfx_drm_set_surface_fence(fd, 777, 12) && g_fences == 1 && g_last_sid == 777 && g_last_seq == 12);

    struct drm_gem_close cl = { .handle = 55 };
    assert(drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &cl) == 0 && g_frees == 1 && g_unmaps == 0);
    assert(sgfx_drm_close(fd) == 0);

    /* UI context zero-copy attach/flush/refresh/fallback test */
    static void *dispatch_tbl[SGFX_UI_SLOTS];
    for (unsigned i = 0; i < SGFX_UI_SLOTS; i++) dispatch_tbl[i] = (void *)u_noop;
    struct sgfx_ui_backend be = {
        .context = (void *)0x1234, .current = u_cur, .destroy = u_des,
        .select = u_sel, .restore = u_res,
        .transfer = { .context = (void *)0x1234, .upload_rgba = u_up, .finish = u_fin, .read_rgba = u_rb, .fence_status = u_fnc }
    };
    struct sgfx_ui_surface_ops sops = { u_ret, u_rel, u_lock, u_unlock, u_seed };
    struct sgfx_ui_context *uc = sgfx_ui_context_create((void *)0x5678, 3, &be, &sops, dispatch_tbl);
    assert(uc && sgfx_ui_context_bind(uc));

    assert(sgfx_ui_context_attach_zerocopy(uc, 10, &s1, false, 0, 0, 777, zc_bind, zc_flush));
    assert(u_zc_binds == 1 && u_uploads == 0);

    /* Dirty + Flush MUST use zero-copy flush_fn and zero glFinish/read_rgba */
    assert(sgfx_ui_context_dirty(uc, 10));
    assert(sgfx_ui_context_flush(uc));
    assert(u_zc_flushes == 1 && u_reads == 0 && u_finish == 0);
    struct sgfx_ui_report rpt = {0};
    assert(sgfx_ui_context_report(uc, &rpt) && rpt.frames == 1 && rpt.sequence == 99 && rpt.first_failure == 0);

    /* Seed bump on CPU side must refresh via bind_fn without upload_rgba */
    s1.seed = 2;
    assert(sgfx_ui_context_refresh(uc, 10));
    assert(u_zc_binds == 2 && u_uploads == 0);

    /* Refused zero-copy attach must leave context healthy and allow fallback */
    u_fail_next_bind = true;
    assert(!sgfx_ui_context_attach_zerocopy(uc, 11, &s2, false, 0, 0, 778, zc_bind, zc_flush));
    assert(sgfx_ui_context_report(uc, &rpt) && rpt.first_failure == 0);
    assert(sgfx_ui_context_attach_fmt(uc, 11, &s2, false, 0, 0));
    assert(u_uploads == 1);

    assert(sgfx_ui_context_destroy(uc));
    return 0;
}
"""
        gl_h = """
#ifndef TEST_GL_H
#define TEST_GL_H
#include <stdint.h>
typedef unsigned int GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei;
typedef uint8_t GLboolean, GLubyte;
typedef float GLfloat;
typedef char GLchar, GLcharARB;
typedef unsigned int GLhandleARB;
#define GL_APIENTRY
#define GLAPIENTRY
#define GL_NO_ERROR 0
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_RECTANGLE 0x84F5
#define GL_TEXTURE_BINDING_2D 0x8069
#define GL_RGBA 0x1908
#define GL_RGBA8 0x8058
#define GL_BGRA 0x80E1
#define GL_RGB 0x1907
#define GL_UNSIGNED_BYTE 0x1401
#define GL_FRAMEBUFFER 0x8D40
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_FRAMEBUFFER_BINDING 0x8CA6
#define GL_READ_FRAMEBUFFER_BINDING 0x8CAA
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_PACK_ALIGNMENT 0x0D05
#define GL_UNPACK_ALIGNMENT 0x0CF5
#define GL_PACK_ROW_LENGTH 0x0D02
#define GL_UNPACK_ROW_LENGTH 0x0CF2
#define GL_PACK_SKIP_ROWS 0x0D03
#define GL_UNPACK_SKIP_ROWS 0x0CF3
#define GL_PACK_SKIP_PIXELS 0x0D04
#define GL_UNPACK_SKIP_PIXELS 0x0CF4
#define GL_PIXEL_PACK_BUFFER 0x88EB
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#define GL_PIXEL_PACK_BUFFER_BINDING 0x88ED
#define GL_PIXEL_UNPACK_BUFFER_BINDING 0x88EF
#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_TRIANGLES 0x0004
#define GL_VERTEX_SHADER 0x8B31
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_ARRAY_BUFFER 0x8892
#define GL_STATIC_DRAW 0x88E4
#define GL_FLOAT 0x1406
#define GL_FALSE 0
#define GL_MAJOR_VERSION 0x821B
#define GL_NEAREST 0x2600
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
GLenum glGetError(void);
void glGetIntegerv(GLenum, GLint *);
void glBindTexture(GLenum, GLuint);
void glGenFramebuffers(GLsizei, GLuint *);
void glBindFramebuffer(GLenum, GLuint);
void glFramebufferTexture2D(GLenum, GLenum, GLenum, GLuint, GLint);
GLenum glCheckFramebufferStatus(GLenum);
void glPixelStorei(GLenum, GLint);
void glBindBuffer(GLenum, GLuint);
void glTexImage2D(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
void glFlush(void);
void glFinish(void);
void glReadPixels(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
#endif
"""
        with tempfile.TemporaryDirectory(prefix="ugg-m3-user-") as td:
            work = Path(td)
            reconstruct(work / "src", targets=("bsd/dev/santoni_gpu_graphics_uapi.h",))
            inc = work / "inc"
            (inc / "drm-uapi").mkdir(parents=True)
            (inc / "GLES3").mkdir(parents=True)
            (inc / "GL").mkdir(parents=True)
            (inc / "drm-uapi/drm.h").write_text(drm_h)
            (inc / "drm-uapi/msm_drm.h").write_text(msm_drm_h)
            (inc / "GLES3/gl3.h").write_text(gl_h)
            (inc / "GL/gl.h").write_text(gl_h)
            (inc / "GL/glext.h").write_text("#ifndef TEST_GLEXT_H\n#define TEST_GLEXT_H\n#endif\n")
            for sub in ("GLES/gl.h", "GLES/glext.h", "GLES2/gl2.h", "GLES2/gl2ext.h"):
                (inc / sub).parent.mkdir(parents=True, exist_ok=True)
                (inc / sub).write_text("#pragma once\n")
            (inc / "IOSurface").mkdir(parents=True, exist_ok=True)
            (inc / "IOSurface/IOSurfaceRef.h").write_text(
                (ROOT / "tests/ui_eagl_stubs/IOSurface/IOSurfaceRef.h").read_text()
                + "\nvoid *IOSurfaceGetBaseAddressOfPlane(IOSurfaceRef,size_t);\n"
                + "size_t IOSurfaceGetBytesPerRowOfPlane(IOSurfaceRef,size_t);\n"
                + "size_t IOSurfaceGetBytesPerElementOfPlane(IOSurfaceRef,size_t);\n"
                + "uint32_t IOSurfaceGetSeed(IOSurfaceRef);\n"
            )

            (work / "test_user.c").write_text(c_test)
            bin_path = work / "user_test"
            cmd = [
                "clang", "-std=c11", "-O2", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                "-Wall", "-Wextra", "-Werror", "-pthread",
                "-I", str(work / "src/bsd/dev"),
                "-I", str(inc),
                "-I", str(inc / "drm-uapi"),
                "-I", str(DRAFT / "include"),
                "-I", str(DRAFT),
                str(work / "test_user.c"),
                str(DRAFT / "client.c"),
                str(DRAFT / "commands.c"),
                str(DRAFT / "msm.c"),
                str(DRAFT / "drm.c"),
                str(DRAFT / "ui_context.c"),
                str(DRAFT / "ui_surface.c"),
                str(work / "src/bsd/dev/santoni_gpu_pm4.c"),
            ]
            # Wait: check commands.c doesn't need pm4 if we also include reconstructed pm4!
            reconstruct(work / "pm4", targets=("bsd/dev/santoni_gpu_pm4.c", "bsd/dev/santoni_gpu_pm4.h"))
            cmd[-1] = str(work / "pm4/bsd/dev/santoni_gpu_pm4.c")
            cmd.extend(["-I", str(work / "pm4/bsd/dev"), "-o", str(bin_path)])
            bld = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(bld.returncode, 0, bld.stderr)
            run = subprocess.run([str(bin_path)], capture_output=True, text=True, timeout=15)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

            # Compile-check ui_backend.c and ui_eagl.c with strict warnings
            for target_c in (DRAFT / "ui_backend.c", DRAFT / "ui_eagl.c"):
                cc = subprocess.run(
                    [
                        "clang", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-I", str(inc),
                        "-I", str(ROOT / "tests/ui_eagl_stubs"),
                        "-I", str(work / "src/bsd/dev"),
                        "-I", str(inc / "drm-uapi"),
                        "-I", str(DRAFT / "include"),
                        "-I", str(DRAFT),
                        "-c", str(target_c),
                        "-o", str(work / (target_c.stem + ".o")),
                    ],
                    capture_output=True, text=True,
                )
                self.assertEqual(cc.returncode, 0, target_c.name + ":\n" + cc.stderr)

    def test_04_shim_fdt_dual_bank_and_mkadt(self):
        c_src = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fdt.h"

int main(int argc, char **argv) {
    assert(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    assert(f);
    static uint8_t dtb[8192];
    size_t n = fread(dtb, 1, sizeof(dtb), f);
    fclose(f);
    assert(n > 40);

    uint64_t rd0 = 0, rd1 = 0;
    assert(fdt_chosen_u64((uintptr_t)dtb, "linux,initrd-start", &rd0) == 1 && rd0 == 0x90000000ULL);
    assert(fdt_chosen_u64((uintptr_t)dtb, "linux,initrd-end", &rd1) == 1 && rd1 == 0x91000000ULL);

    struct fdt_mem_range banks[8], resv[8];
    int nb = 0, nr = 0;
    assert(fdt_memory_ranges((uintptr_t)dtb, banks, 8, &nb, resv, 8, &nr) == 1);
    assert(nb == 2);
    assert(banks[0].base == 0x10000000ULL && banks[0].size == 0x74a00000ULL);
    assert(banks[1].base == 0x98000000ULL && banks[1].size == 0x58000000ULL);
    assert(nr == 2);
    assert(resv[0].base == 0x80000000ULL && resv[0].size == 0x04a00000ULL);
    assert(resv[1].base == 0x85000000ULL && resv[1].size == 0x02000000ULL);
    return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix="ugg-m2-fdt-") as td:
            work = Path(td)
            dtb_bytes = build_test_dtb(
                banks=[(0x10000000, 0x74A00000), (0x98000000, 0x58000000)],
                reserved=[(0x80000000, 0x04A00000), (0x85000000, 0x02000000)],
            )
            dtb_path = work / "test.dtb"
            dtb_path.write_bytes(dtb_bytes)
            (work / "fdt_test.c").write_text(c_src)
            bin_path = work / "fdt_test"
            bld = subprocess.run(
                [
                    "clang", "-std=c11", "-O2", "-fsanitize=undefined", "-Wall", "-Wextra", "-Werror",
                    "-I", str(ROOT / "shim"),
                    str(work / "fdt_test.c"),
                    str(ROOT / "shim/fdt.c"),
                    "-o", str(bin_path),
                ],
                capture_output=True, text=True,
            )
            self.assertEqual(bld.returncode, 0, bld.stderr)
            run = subprocess.run([str(bin_path), str(dtb_path)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

            # Test mkadt.py dual-bank patching when base ADT exists
            d22_adt = ROOT / "research/ipsw-x/d22ap.adt"
            if d22_adt.is_file():
                out_adt = work / "out.adt"
                res = subprocess.run(
                    [
                        sys.executable, str(ROOT / "tools/mkadt.py"),
                        str(out_adt), "--native", "--mem-mb", "1408", "--lowdram", "0x10000000:1866",
                    ],
                    capture_output=True, text=True,
                )
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                import tools.adt as adt_mod
                tree, _ = adt_mod.parse(out_adt.read_bytes())
                chosen = next(c for c in tree.children if c.name == "chosen")
                props = {k: v for k, _, v in chosen.props}
                self.assertEqual(struct.unpack("<Q", props["dram-low-base"])[0], 0x10000000)
                self.assertEqual(struct.unpack("<Q", props["dram-low-size"])[0], 1866 << 20)
                self.assertEqual(struct.unpack("<Q", props["dram-size"])[0], 1408 << 20)
            else:
                mkadt_txt = (ROOT / "tools/mkadt.py").read_text()
                self.assertIn("--lowdram", mkadt_txt)
                self.assertIn("dram-low-base", mkadt_txt)
                self.assertIn("dram-low-size", mkadt_txt)
                self.assertIn("ugg-fdt-map", mkadt_txt)

    def test_05_ugg_scripts_syntax_and_profiles(self):
        if not UGG_ROOT.is_dir():
            self.skipTest("ios-ugg repo not adjacent")
        for script in (UGG_ROOT / "scripts/pack_ugg_boot.sh", UGG_ROOT / "scripts/patch_ugg_rootfs.sh"):
            r = subprocess.run(["bash", "-n", str(script)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, script.name + ":\n" + r.stderr)
        pack = (UGG_ROOT / "scripts/pack_ugg_boot.sh").read_text()
        self.assertIn("--low-mb", pack)
        self.assertIn("--mem-mb", pack)
        self.assertIn("LOW_MB=1866", pack)
        self.assertIn("MEM_MB=1408", pack)
        self.assertIn("FB_HZ=60", pack)
        self.assertIn("SERIAL=0", pack)
        self.assertIn("SERIAL=3", pack)
        self.assertIn("serial=${SERIAL}", pack)
        self.assertIn("--lowdram", pack)
        patch_sh = (UGG_ROOT / "scripts/patch_ugg_rootfs.sh").read_text()
        self.assertIn("com.apple.lskdd.plist", patch_sh)
        self.assertIn("com.apple.analyticsd.plist", patch_sh)


if __name__ == "__main__":
    unittest.main()
