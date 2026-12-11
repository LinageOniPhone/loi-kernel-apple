// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Init data for the Apple A11 GPU firmware (version 0), as the x-droid lab
 * builds it (scripts/host/gpu-lab.py layout_g10p; every field is explained
 * in docs/GPU.md and there). Ported 1:1; tools/gfx-layout-test checks the
 * result against the lab's golden image.
 */
#include "xdroid-gfx-layout.h"

#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

static void put32(u8 *buf, u32 off, u32 val)
{
	buf[off + 0] = val;
	buf[off + 1] = val >> 8;
	buf[off + 2] = val >> 16;
	buf[off + 3] = val >> 24;
}

static void put64(u8 *buf, u32 off, u64 val)
{
	put32(buf, off, (u32)val);
	put32(buf, off + 4, (u32)(val >> 32));
}

/*
 * The GPU page-table geometry iOS puts at init page +0x24 (AGXGartG10):
 * page size, shift, levels, then per level {entry size, low bits, OA shift,
 * VA shift, entries, page size, valid bit, OA mask, VA mask}.
 */
static const struct {
	u8 esize, low, oa, va;
	u16 count;
	u64 oamask, vamask;
} gart_levels[3] = {
	{ 4, 4, 12, 30, 4096, 0xfffffff0ULL, 0xffc0000000ULL },
	{ 8, 10, 10, 21, 2048, 0xfffffffc00ULL, 0x3fe00000ULL },
	{ 8, 12, 12, 14, 512, 0xfffffff000ULL, 0x1fc000ULL },
};

static void gart_config(u8 *cfg)
{
	int n;

	cfg[0] = 0x00;
	cfg[1] = 0x40;		/* u16 page size 0x4000 */
	cfg[2] = 14;		/* page shift */
	cfg[3] = 3;		/* levels */
	for (n = 0; n < 3; n++) {
		u8 *l = cfg + 4 + 0x20 * n;

		l[0] = gart_levels[n].esize;
		l[1] = gart_levels[n].low;
		l[2] = gart_levels[n].oa;
		l[3] = gart_levels[n].va;
		l[4] = gart_levels[n].count;
		l[5] = gart_levels[n].count >> 8;
		l[6] = 0x00;
		l[7] = 0x40;	/* u16 page size 0x4000 */
		put64(l, 8, 1);	/* valid bit */
		put64(l, 16, gart_levels[n].oamask);
		put64(l, 24, gart_levels[n].vamask);
	}
}

u64 gfx_layout_init(u8 *win, u8 *heap, u64 win_pa, u64 heap_pa)
{
	u32 page = GFX_HEAP_PAGES;	/* next zeroed 4 KiB heap page */
	u32 idx, big, roots, gens, acked, off;
	u8 cfg[0x68];
	int k;

#define NEXT_PAGE() (page += 0x1000, page - 0x1000)

	/* init page: header, sequence PA, X, T, ring control, descriptor page */
	put64(win, GFX_WIN_INIT + 0x00, 0x00980600c1006ab0ULL);
	put64(win, GFX_WIN_INIT + 0x08, heap_pa + GFX_HEAP_SEQ);
	put32(win, GFX_WIN_INIT + 0x18, gfx_fw_va(GFX_HEAP_X));
	put32(win, GFX_WIN_INIT + 0x1c, gfx_fw_va(GFX_HEAP_T));
	put32(win, GFX_WIN_INIT + 0x20, gfx_fw_va(GFX_HEAP_RING));
	put64(win, GFX_WIN_INIT + 0x8c, win_pa + GFX_WIN_DESC);
	put32(win, GFX_WIN_INIT + 0x94, 1);
	memset(cfg, 0, sizeof(cfg));
	gart_config(cfg);
	memcpy(win + GFX_WIN_INIT + 0x24, cfg, sizeof(cfg));

	/* descriptor 0: {fw va, pfn, 0, u16 pages, u16 flags}, 4 KiB pages */
	put32(win, GFX_WIN_DESC + 0x0, GFX_FW_VA_HEAP);
	put32(win, GFX_WIN_DESC + 0x4, (u32)(heap_pa >> 12));
	put32(win, GFX_WIN_DESC + 0x8, 0);
	put32(win, GFX_WIN_DESC + 0xc, GFX_HEAP_MAPPED >> 12);

	/* X -> P; X+0xf4/+0xf8 (trace control and records on the A10) */
	put32(heap, GFX_HEAP_X + 0xfc, gfx_fw_va(GFX_HEAP_P));
	put32(heap, GFX_HEAP_X + 0xf4, gfx_fw_va(NEXT_PAGE()));
	put32(heap, GFX_HEAP_X + 0xf8, gfx_fw_va(NEXT_PAGE()));

	/* 13 work rings at X+0x00..+0x60: index block, entries; rings 0-2 get 8 KiB */
	idx = NEXT_PAGE();
	for (k = 0; k < 13; k++) {
		u32 ent = NEXT_PAGE();

		if (k == 0)
			ent = GFX_RING0_ENT;
		else if (k == 1)
			ent = GFX_RING1_ENT;
		else if (k == 2)
			ent = GFX_RING2_ENT;
		put32(heap, GFX_HEAP_X + 8 * k, gfx_fw_va(idx + 0x40 * k));
		put32(heap, GFX_HEAP_X + 8 * k + 4, gfx_fw_va(ent));
	}
	/* X+0x68/+0x6c: event ring towards the host */
	put32(heap, GFX_HEAP_X + 0x68, gfx_fw_va(idx + 0x40 * 13));
	put32(heap, GFX_HEAP_X + 0x6c, gfx_fw_va(GFX_HEAP_EVENTS));
	/* X+0x70..+0x84: three more firmware -> host rings (fault reports at +0x80) */
	for (k = 0; k < 3; k++) {
		put32(heap, GFX_HEAP_X + 0x70 + 8 * k, gfx_fw_va(idx + 0x40 * (14 + k)));
		put32(heap, GFX_HEAP_X + 0x74 + 8 * k, gfx_fw_va(GFX_HEAP_FWRINGS + 0x1000 * k));
	}

	/* X+0xec: a large firmware state object (5 pages); +0xe0/e4/e8/f0 */
	big = NEXT_PAGE();
	for (k = 0; k < 4; k++)
		NEXT_PAGE();
	put32(heap, GFX_HEAP_X + 0xec, gfx_fw_va(big));
	put32(heap, GFX_HEAP_X + 0xe0, gfx_fw_va(NEXT_PAGE()));
	put32(heap, GFX_HEAP_X + 0xe4, gfx_fw_va(NEXT_PAGE()));
	put32(heap, GFX_HEAP_X + 0xe8, gfx_fw_va(NEXT_PAGE()));
	put32(heap, GFX_HEAP_X + 0xf0, gfx_fw_va(NEXT_PAGE()));

	/* mapping-update ring: index block, 256 entries of 16 bytes */
	put32(heap, GFX_HEAP_RING + 0x0, gfx_fw_va(NEXT_PAGE()));
	put32(heap, GFX_HEAP_RING + 0x4, gfx_fw_va(NEXT_PAGE()));

	/* GPU MMU roots: every context gets context 0's tables */
	roots = NEXT_PAGE();
	put32(heap, GFX_HEAP_T + 0x914c, gfx_fw_va(roots));
	for (k = 0; k < GFX_CONTEXTS; k++)
		put64(heap, roots + 8 * k, heap_pa + GFX_HEAP_GPU_ROOT);
	put32(heap, GFX_HEAP_T + 0x9150, 0xffffffff);

	/* MMU generations: per context, forcing a full invalidation; acked copies */
	gens = NEXT_PAGE();
	acked = NEXT_PAGE();
	put32(heap, GFX_HEAP_T + 0x9148, gfx_fw_va(gens));
	for (k = 0; k < GFX_CONTEXTS; k++)
		put32(heap, gens + 4 * k, 0x400000);
	put32(heap, GFX_HEAP_X + 0x100, gfx_fw_va(acked));

	/* host request: (re)initialise the scheduler (installs the engine handlers) */
	put32(heap, GFX_HEAP_T + 0xb1bc, 1);

	/* iOS's firmware-init words: P+0x04..0x27 (shader base), T+0x44, T+0x9170 */
	put32(heap, GFX_HEAP_P + 0x04, 0x14);
	put64(heap, GFX_HEAP_P + 0x08, 0xffc00000ULL);
	put64(heap, GFX_HEAP_P + 0x10, GFX_USC_BASE);
	put64(heap, GFX_HEAP_P + 0x18, GFX_USC_BASE);
	put64(heap, GFX_HEAP_P + 0x20, 0x18ffff8000ULL);
	put32(heap, GFX_HEAP_T + 0x44, 0x78);
	put32(heap, GFX_HEAP_T + 0x9170, 1);

	/* hardware channel unit masks: all units available */
	put32(heap, GFX_HEAP_P + 0x1600, 0xffffffff);
	put32(heap, GFX_HEAP_P + 0x1604, 0xffffffff);
	put32(heap, GFX_HEAP_P + 0x1608, 0xffffffff);
	/* P fields iOS's init builder sets */
	put32(heap, GFX_HEAP_P + 0x1644, 1);
	put32(heap, GFX_HEAP_P + 0x1650, 1);
	put32(heap, GFX_HEAP_P + 0x1654, 1);
	for (off = 0x165c; off < 0x168c; off += 4)
		put32(heap, GFX_HEAP_P + off, 0xffffffff);

	/* P: I/O table {u64 PA, u32 size at +0xc, u32 1 at +0x14} */
	for (k = 0; k < GFX_IO_ENTRIES; k++) {
		u64 pa = heap_pa + GFX_HEAP_IO_RAM + 0x20000ULL * k;
		u32 size = 0x20000;
		u32 e = GFX_HEAP_P + GFX_P_IO_TABLE + 0x18 * k;

		if (k == GFX_IO_FENDER) {
			pa = GFX_FENDER_PA;
			size = GFX_FENDER_SIZE;
		} else if (k == GFX_IO_RGX) {
			pa = GFX_RGX_PA;
			size = GFX_RGX_SIZE;
		}
		put64(heap, e + 0x0, pa);
		put32(heap, e + 0xc, size);
		put32(heap, e + 0x14, 1);
	}
#undef NEXT_PAGE

	return GFX_MSG_INIT | (win_pa + GFX_WIN_INIT);
}

void gfx_layout_set_gpu_root(u8 *heap, u64 root_pa)
{
	/* T+0x914c: firmware VA of the roots, one u64 physical address per context */
	u32 roots = (heap[GFX_HEAP_T + 0x914c] | heap[GFX_HEAP_T + 0x914d] << 8 |
		     heap[GFX_HEAP_T + 0x914e] << 16 | (u32)heap[GFX_HEAP_T + 0x914f] << 24) -
		    GFX_FW_VA_HEAP;
	int k;

	for (k = 0; k < GFX_CONTEXTS; k++)
		put64(heap, roots + 8 * k, root_pa);
}
