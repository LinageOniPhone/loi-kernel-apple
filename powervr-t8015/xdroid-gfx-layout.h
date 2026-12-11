/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Init data for the Apple A11 (T8015, G10) GPU firmware: the layout the
 * x-droid lab proved on the phone (scripts/host/gpu-lab.py layout_g10p,
 * docs/GPU.md), as C. Kernel-agnostic: it only fills two buffers, the
 * firmware window and the heap, given their physical addresses.
 *
 * Verified byte for byte against `gpu-lab.py golden` by
 * tools/gfx-layout-test/run.sh.
 */
#ifndef XDROID_GFX_LAYOUT_H
#define XDROID_GFX_LAYOUT_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int32_t s32;
typedef int64_t s64;
#endif

/* Firmware window (1 MiB at coprocessor address 0) */
#define GFX_WIN_SIZE		0x100000
#define GFX_WIN_INIT		0x98000		/* init page, its PA goes in the init message */
#define GFX_WIN_DESC		0x9c000		/* memory descriptor 0: the heap */
#define GFX_MSG_INIT		(0x81ULL << 48)

/* Heap (seen by the firmware at GFX_FW_VA_HEAP) */
#define GFX_FW_VA_HEAP		0x100000
#define GFX_HEAP_X		0x00000		/* main context */
#define GFX_HEAP_P		0x08000		/* device context (X+0xfc) */
#define GFX_HEAP_T		0x10000		/* MMU context table */
#define GFX_HEAP_RING		0x20000		/* mapping-update ring control */
#define GFX_HEAP_SEQ		0x21000		/* empty sequence program */
#define GFX_HEAP_PAGES		0x30000		/* zeroed 4 KiB pages handed out in order */
#define GFX_HEAP_SCRATCH	0x80000		/* job data */
#define GFX_HEAP_EVENTS		0xd0000		/* firmware -> host event ring entries */
#define GFX_HEAP_FWRINGS	0xd8000		/* entries of the rings at X+0x74/+0x7c/+0x84 */
#define GFX_HEAP_MAPPED		0xe0000		/* firmware mapping of the heap ends here */
#define GFX_HEAP_GPU_ROOT	0x100000	/* GPU page-table root of context 0 (by PA) */
#define GFX_HEAP_IO_RAM		0x300000	/* RAM behind I/O entries not known yet */

/* Work rings 0 (TA), 1 (3D) and 2 (compute): 256 entries of 0x20 bytes each */
#define GFX_RING_ENTRIES	256
#define GFX_RING0_ENT		0x94000
#define GFX_RING1_ENT		0x96000
#define GFX_RING2_ENT		0x98000
#define GFX_RING_IDX(k)		(GFX_HEAP_PAGES + 0x2000 + 0x40 * (k))	/* index blocks */
#define GFX_EVENT_IDX		GFX_RING_IDX(13)	/* fw producer +0x20, host consumer +0 */

/* P's I/O table */
#define GFX_P_IO_TABLE		0x640
#define GFX_IO_ENTRIES		7
#define GFX_IO_FENDER		0
#define GFX_IO_RGX		3
#define GFX_FENDER_PA		0x204d00000ULL
#define GFX_FENDER_SIZE		0x5000
#define GFX_RGX_PA		0x204000000ULL
#define GFX_RGX_SIZE		0x20000

/* GPU virtual memory */
#define GFX_USC_BASE		0x1100000000ULL
#define GFX_CONTEXTS		32

static inline u32 gfx_fw_va(u32 heap_off)
{
	return GFX_FW_VA_HEAP + heap_off;
}

/*
 * Fill the init data into zeroed buffers: win = the firmware window (from
 * offset 0), heap = the heap (at least GFX_HEAP_MAPPED bytes). Returns the
 * init message to send on endpoint 0x20.
 */
u64 gfx_layout_init(u8 *win, u8 *heap, u64 win_pa, u64 heap_pa);

/*
 * After gfx_layout_init: give every GPU context the page-table root at
 * root_pa (a driver's own tables) instead of the heap's at GFX_HEAP_GPU_ROOT.
 */
void gfx_layout_set_gpu_root(u8 *heap, u64 root_pa);

#endif
