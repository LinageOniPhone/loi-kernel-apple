/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * A11 GPU render jobs (TA + 3D) as the x-droid lab proved them
 * (scripts/host/gpu-lab.py job_ta3d with its default settings; docs/GPU.md).
 * Kernel-agnostic: fills the heap buffer; no floating point (float register
 * values are computed with integer arithmetic). Checked word for word
 * against `gpu-lab.py golden --job ta3d` by tools/gfx-layout-test.
 */
#ifndef XDROID_GFX_RENDER_H
#define XDROID_GFX_RENDER_H

#include "xdroid-gfx-layout.h"

/* GPU virtual addresses */
#define GFX_GPU_DATA_VA		0x1500000000ULL	/* data pages (16 KiB each) */
#define GFX_TA_HEAP_VA		0x1600000000ULL	/* tiler / parameter-manager heap */
#define GFX_FB_VA		0x1800000000ULL	/* the scanout buffer */
#define GFX_GPU_PAGE		0x4000

/* heap layout of the render job (offsets into the 64 MiB lab heap) */
#define GFX_HEAP_JOB_SPAN	0x200000	/* every job word lies below this */
#define GFX_TA_HEAP		0x400000	/* PM pages: 48 MiB */
#define GFX_TA_HEAP_SIZE	0x3000000
#define GFX_TA_BIG_HEAP		0x3800000	/* TPC and region headers, 128 KiB each */

/* a linear render target: the scanout buffer */
struct gfx_target {
	u64 fb_pa;		/* physical address of row 0 */
	u32 stride_px;		/* row pitch in pixels (4 bytes each) */
	u32 rows;		/* rows mapped for the GPU */
	u32 width, height;	/* render size in pixels */
	u32 format;		/* GFX_FMT_*: how the pixels are stored */
	u32 load;		/* 1: tiles start as the target's pixels, not the clear */
	u64 depth_va;		/* 0, or a depth buffer (32-bit float, 32x32 tiles) */
	u32 depth_clear;	/* the tiles' depth without a load, IEEE single */
	u32 depth_load, depth_store;	/* 1: the depth buffer is loaded / stored */
	u32 depth16;		/* 1: 16-bit unorm depth (depth_clear an integer) */
	u64 stencil_va;		/* 0, or the stencil plane (one byte per pixel) */
	u32 stencil_clear;	/* the tiles' stencil without a load */
	u32 stencil_load, stencil_store;	/* 1: loaded / stored */
	u32 twiddled;		/* 1: a twiddled texture level (stride_px unused) */
	u64 scissor_va;		/* 0, or the client's scissor table */
	u64 dbias_va;		/* 0, or the client's depth-bias table */
	u64 oclqry_va;		/* 0, or the client's occlusion query results */
	/*
	 * 1: the client's own background and end-of-tile programs (its own
	 * clear/load and store of every colour attachment, at its tile
	 * offsets) and tile parameters; the kernel's clear, load and PBE data
	 * are then unused, and the tile-dependent registers follow samples,
	 * pixel_bytes and tile_h. 0: the kernel's programs, 1 sample, its own
	 * 8-byte tile pixel, 32x32 tiles (the other fields below unused).
	 */
	u32 client_progs;
	u32 eot_prog[2];	/* 0x15378, 0x15380 (end of tile: header word, program) */
	u64 bg_prog[2];		/* 0x15368, 0x15370 (background) */
	u32 samples;		/* 1, 2 or 4 */
	u32 pixel_bytes;	/* the tile pixel: 8..64, a multiple of 8 */
	u32 tile_h;		/* 32, or 16 (tiles of 32x16 pixels) */
};

/*
 * Tiles per macrotile (the region headers' and the TPC's unit, iOS's
 * tiling setup and Asahi's): the tiler works on 32x32 tiles, 4x4
 * macrotiles of mx x my tiles each, mx = 4 * ceil(tiles / 16) per axis.
 */
static inline u32 gfx_mtile_tiles(u32 width, u32 height)
{
	u32 tx = (width + 31) / 32, ty = (height + 31) / 32;

	return ((tx + 3) / 4 + 3) / 4 * 4 * (((ty + 3) / 4 + 3) / 4 * 4);
}

#define GFX_FMT_X2R10G10B10	0	/* B in bits 0-9 (BGR10A2): iBoot's scanout */
#define GFX_FMT_XRGB8888	1	/* bytes B, G, R, X (BGRA8) */
#define GFX_FMT_RGBA8		2	/* bytes R, G, B, A */
/* 16-bit packed, named from the lowest bits up (gallium's names) */
#define GFX_FMT_B5G6R5		3
#define GFX_FMT_A4B4G4R4	4	/* GL's 4444: R in the top bits */
#define GFX_FMT_A1B5G5R5	5	/* GL's 5551: R in the top bits, A in bit 0 */
#define GFX_FMT_B5G5R5A1	6
#define GFX_FMT_R8		7	/* one byte: GL's R8, or A8's alpha */
#define GFX_FMT_COUNT		8

/* bytes per pixel */
static inline u32 gfx_fmt_bpp(u32 format)
{
	return format == GFX_FMT_R8 ? 1 : format >= GFX_FMT_B5G6R5 ? 2 : 4;
}

/* IEEE single-precision bits of num / den (num, den > 0), round to nearest even */
u32 gfx_f32_ratio(u64 num, u64 den);

/*
 * A full-target clear: the TA command on work ring 0 (iOS's clear stream)
 * and the 3D command on ring 1 (background clear to rgba, f32 bits; the end
 * of tile stores through the PBE into the target, x2r10g10b10). Written into
 * the zeroed heap (at least GFX_HEAP_JOB_SPAN bytes). Ring 0's producer index
 * is set; ring 1's (GFX_RING_IDX(1) + 0x20 = 1) must be written only after
 * the TA command has retired (gfx_ta_retired()), then the doorbell rung.
 */
void gfx_job_clear(u8 *heap, u64 heap_pa, const struct gfx_target *t, const u32 rgba[4]);

/*
 * The same with a cube drawn over the clear: six coloured faces transformed
 * by mvp (16 f32 bits, column-major) in the vertex shader, back faces culled.
 */
void gfx_job_cube(u8 *heap, u64 heap_pa, const struct gfx_target *t, const u32 rgba[4],
		  const u32 mvp[16]);

/*
 * A client's job: the same TA + 3D pair, reading the VDM stream at
 * stream_va and storing into the render target at target_va (GPU addresses
 * in the client's VM; target: t->width x t->height, t->stride_px pixels per
 * row, x2r10g10b10; t->fb_pa and t->rows unused). The kernel writes no
 * stream and maps no scanout buffer; its own pages (gfx_job_mappings())
 * must be mapped in the client's VM.
 */
void gfx_job_client(u8 *heap, u64 heap_pa, const struct gfx_target *t, const u32 rgba[4],
		    u64 stream_va, u64 target_va);

/*
 * A client's frame k on the job already in the heap (any gfx_job_*() since
 * the init, its frames done): rewrites the per-render part of the TA and 3D
 * commands for this target, stream and colour, resets the tiler's state and
 * queues the TA command on ring entry k, as gfx_frame_ta(). Then, after the
 * TA's retirement, gfx_frame_3d(heap, k). The kernel's own pages must be
 * mapped in the client's VM (gfx_job_client()'s mappings, without the
 * scanout buffer).
 */
void gfx_client_frame(u8 *heap, u32 k, const struct gfx_target *t, const u32 rgba[4],
		      u64 stream_va, u64 target_va);

/*
 * The cube's draw, relocatable: the VDM stream, its PPP state and the vertex
 * buffer into stream (GFX_DRAW_STREAM_SIZE bytes, at GPU address stream_va),
 * the shaders into usc (GFX_DRAW_USC_SIZE bytes, at USC offset usc_off,
 * a multiple of 64: GPU address GFX_USC_BASE + usc_off), for a target of
 * t->width x t->height. The kernel's cube job uses it on its own pages.
 */
#define GFX_DRAW_STREAM_SIZE	0x1500
#define GFX_DRAW_USC_SIZE	0x900
void gfx_cube_draw(u8 *stream, u64 stream_va, u8 *usc, u32 usc_off, const struct gfx_target *t,
		   const u32 mvp[16]);

/* the cube's matrix for a rotation of deg degrees (about y and x), fixed point */
void gfx_cube_mvp(u32 deg, u32 width, u32 height, u32 mvp[16]);

/*
 * The job's GPU mappings, read back from the page tables it wrote under
 * GFX_HEAP_GPU_ROOT (the lab's tables), for a driver that maps them
 * through its own page tables instead: map() gets every run of 16 KiB pages
 * contiguous in both GPU and physical address with the same flags, in
 * address order (heap_size: the heap bytes the tables may lie in). Returns
 * 0, the first error map() returns, or -EINVAL for a table outside the heap
 * or an entry the lab never writes.
 */
#define GFX_MAP_PM	1	/* parameter-manager page (PTE bit 62) */
int gfx_job_mappings(const u8 *heap, u64 heap_pa, u32 heap_size,
		     int (*map)(void *priv, u64 va, u64 pa, u64 size, u32 flags), void *priv);

/*
 * animation frame k >= 1 after gfx_job_cube (see xdroid-gfx-render.c); also
 * puts any job built in the heap on ring entry k (mvp NULL: no new matrix)
 */
void gfx_frame_ta(u8 *heap, u32 k, const u32 mvp[16]);
void gfx_frame_3d(u8 *heap, u32 k);
u32 gfx_frame_3d_done(u32 k);

/*
 * Compute: a command on work ring 2 (the compute data master, CDM) that runs
 * a client's CDM control stream (launch words, barriers, the terminate
 * 0x80000000) at stream_va in the client's VM: gpu-lab.py job_dispatch's
 * command and microsequence (stamp, op 41 CDM start, wait for compute done,
 * stamp), which ran every g10test kernel on the phone, with iOS's tail
 * (op 42 CDM end, op 0x18 end of program) instead of the lab's op 43
 * finalize, after which no second command ran on the same firmware boot. The
 * client's stream, state programs, shaders, uniforms and buffers are all
 * its own; the command needs no GPU mappings of the kernel's.
 *
 * gfx_compute_init() writes the queue and command at heap offset base
 * (GFX_COMPUTE_SPAN bytes, inside the firmware's mapping of the heap) with
 * work ring 2's entries at ent; gfx_compute_submit() queues run k (k >= 0,
 * one after another: ring slot k mod 256, scheduling entry k mod 128) for
 * the stream; the caller rings the doorbell and waits for
 * heap[GFX_COMPUTE_DONE_OFF(base)] == gfx_compute_done(k), then for the
 * firmware's retirement event. init + submit(0) give the lab's job words.
 */
#define GFX_COMPUTE_BASE	0x9a000		/* the kernel's placement (after ring 2's entries) */
#define GFX_COMPUTE_SPAN	0x10200
#define GFX_COMPUTE_DONE_OFF(base)	((base) + 0xd008)
void gfx_compute_init(u8 *heap, u32 base, u32 ent);
void gfx_compute_submit(u8 *heap, u32 base, u32 ent, u32 k, u64 stream_va);
u32 gfx_compute_done(u32 k);

/* completion: the TA's op 0x18 stamp, the 3D command's retirement record */
#define GFX_TA_DONE_OFF		(GFX_HEAP_SCRATCH + 0xd004)
#define GFX_TA_DONE_VAL		0x22222222
#define GFX_3D_DONE_OFF		(GFX_HEAP_SCRATCH + 0x30000 + 0xd008)
#define GFX_3D_DONE_VAL		0x33000133
#define GFX_DOORBELL		0x83000000000000ULL	/* endpoint 0x21 */

#endif
