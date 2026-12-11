/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Apple A11 (T8015): Rogue-style GPU behind Apple's GFX firmware (pvr_apple.c). */

#ifndef PVR_APPLE_H
#define PVR_APPLE_H

#include <linux/log2.h>
#include <linux/minmax.h>
#include <linux/errno.h>
#include <linux/types.h>

struct pvr_device;
struct pvr_power_sequence_ops;

extern const struct pvr_power_sequence_ops pvr_power_sequence_ops_apple;

/*
 * Userspace heaps on the A11, clear of the kernel's GPU addresses (VA 0,
 * the shader page at 0x11_0000_0000, data pages at 0x15_..., the tiler heap
 * at 0x16_..., the scanout buffer at 0x18_...) and below 2^38 (the A10's
 * limit for data addresses; kept until the A11's is known). Shader code
 * must lie in the 4 GiB from the USC base 0x11_0000_0000 (P+0x10).
 *
 * The A11 has no PDS: the PDS code/data heap is the state data heap
 * instead, at the base of the state programs' indirect uniform loads
 * (0x17_0000_0000, which the firmware writes to GPU+0x11874; a load names
 * a 32-bit word offset from it, docs/GPU.md session 13).
 */
#define PVR_APPLE_GENERAL_HEAP_BASE		0x2000000000ull
#define PVR_APPLE_GENERAL_HEAP_SIZE		0x1000000000ull		/* 64 GiB */
#define PVR_APPLE_USCCODE_HEAP_BASE		0x1180000000ull
#define PVR_APPLE_USCCODE_HEAP_SIZE		0x80000000ull		/* 2 GiB */
#define PVR_APPLE_RGNHDR_HEAP_BASE		0x3100000000ull
#define PVR_APPLE_RGNHDR_HEAP_SIZE		0x10000000ull		/* 256 MiB */
#define PVR_APPLE_VISTEST_HEAP_BASE		0x3110000000ull
#define PVR_APPLE_VISTEST_HEAP_SIZE		0x200000ull		/* 2 MiB */
#define PVR_APPLE_TRANSFER_FRAG_HEAP_BASE	0x3200000000ull
#define PVR_APPLE_TRANSFER_FRAG_HEAP_SIZE	0x400000000ull		/* 16 GiB */
#define PVR_APPLE_PDSCODEDATA_HEAP_BASE		0x1700000000ull	/* state data */
#define PVR_APPLE_PDSCODEDATA_HEAP_SIZE		0x100000000ull		/* 4 GiB */

/*
 * The command stream of an Apple render job (x-droid bring-up, version 1):
 * SUBMIT_JOBS with one job of type DRM_PVR_JOB_TYPE_GEOMETRY, no context,
 * flags, sync operations or HWRT dataset, and this as its command stream.
 * The kernel runs its tiler (TA) and 3D commands around the client's VDM
 * stream and stores into the client's render target, then returns.
 */
#define PVR_APPLE_RENDER_MAGIC	0x31524458	/* "XDR1" */
/*
 * The largest render target: 128 tiles of 32 pixels per axis. iOS's tiling
 * setup sizes the TPC at 128 bytes and the region headers at 80 bytes per
 * tile of a macrotile (mt_x * mt_y, mt = 4 * ceil(tiles / 16) per axis):
 * at 4096 x 4096, mt = 32, 128 KiB and 80 KiB, which the job's 128 KiB
 * areas hold (GFX_TA_BIG_HEAP). GL advertises the same 4096.
 */
#define PVR_APPLE_RENDER_MAX_W	4096
#define PVR_APPLE_RENDER_MAX_H	4096

struct pvr_apple_render {
	__u32 magic;			/* PVR_APPLE_RENDER_MAGIC */
	__u32 vm_context_handle;	/* the VM the addresses below are in */
	__u64 stream_va;		/* the VDM control stream */
	__u64 target_va;		/* the render target, 16-byte aligned */
	__u32 width, height;		/* render size in pixels */
	__u32 stride_px;		/* target row pitch in pixels, a multiple of 4 */
	__u32 format;			/* 0: x2r10g10b10, 1: xrgb8888, 2: rgba8, 3: b5g6r5,
					 * 4: a4b4g4r4, 5: a1b5g5r5, 6: b5g5r5a1, 7: r8 (GFX_FMT_*) */
	__u32 clear_rgba[4];		/* background colour, IEEE single bits */
	__u32 flags;			/* PVR_APPLE_RENDER_* */
	__u32 _reserved;		/* 0 */
	/* from here on optional: a 64-byte command is a command without them */
	__u64 depth_va;			/* depth buffer: 32-bit float, 32x32 tiles */
	__u32 depth_clear;		/* the depth tiles start at, IEEE single bits */
	__u32 stencil_clear;		/* the stencil tiles start at (0-255) */
	/* from here on optional too: a 96-byte command */
	__u64 scissor_va;		/* PVR_APPLE_RENDER_SCISSOR: the scissor table */
	__u64 dbias_va;			/* PVR_APPLE_RENDER_DEPTH_BIAS: the depth-bias table */
	/* from here on optional too: a 104-byte command */
	__u64 oclqry_va;		/* PVR_APPLE_RENDER_OCCLUSION: the query results */
	/* from here on optional too: a 152-byte command */
	__u64 bg_prog[2];		/* PVR_APPLE_RENDER_CLIENT_PROGRAMS: 0x15368, 0x15370 */
	__u32 eot_prog[2];		/* PVR_APPLE_RENDER_CLIENT_PROGRAMS: 0x15378, 0x15380 */
	__u32 samples;			/* PVR_APPLE_RENDER_CLIENT_PROGRAMS: 1, 2 or 4 */
	__u32 pixel_bytes;		/* PVR_APPLE_RENDER_CLIENT_PROGRAMS: 8..64, by 8 */
	__u32 tile_h;			/* PVR_APPLE_RENDER_CLIENT_PROGRAMS: 32 or 16 */
	__u32 _reserved2;		/* 0 */
	__u64 stencil_va;		/* PVR_APPLE_RENDER_STENCIL_SEPARATE: the stencil plane */
};

/* tiles start as the target's pixels instead of the clear colour (every
 * format but x2r10g10b10; not with PVR_APPLE_RENDER_CLIENT_PROGRAMS, where
 * the client's background program decides what a tile starts as) */
#define PVR_APPLE_RENDER_LOAD		(1 << 0)
/* the depth buffer at depth_va: tiles load their depth from it (else
 * depth_clear), and store it back at the end */
#define PVR_APPLE_RENDER_DEPTH_LOAD	(1 << 1)
#define PVR_APPLE_RENDER_DEPTH_STORE	(1 << 2)
/* likewise the stencil plane, which follows the depth plane in the same
 * buffer at the next 16 KiB (as iOS's Depth32Float_Stencil8 textures) */
#define PVR_APPLE_RENDER_STENCIL_LOAD	(1 << 3)
#define PVR_APPLE_RENDER_STENCIL_STORE	(1 << 4)
/* the depth buffer holds 16-bit unorm depth (no stencil plane); depth_clear
 * is then the integer clear value */
#define PVR_APPLE_RENDER_DEPTH_16	(1 << 5)
/* the target is a twiddled texture level (stride_px 0): width x height
 * pixels in the A11's twiddle order over their powers of two */
#define PVR_APPLE_RENDER_TWIDDLED	(1 << 6)
/* the draws' scissor rectangles (ISP_SCISSOR_BASE, Rogue's IPF scissor
 * words: xmin << 16 | xmax, ymin << 16 | ymax, the maxima exclusive; a
 * draw's ISPDBSC word indexes them) and depth biases (ISP_DBIAS_BASE) in
 * tables of PVR_APPLE_RENDER_TABLE_SIZE bytes in the client's VM */
#define PVR_APPLE_RENDER_SCISSOR	(1 << 7)
#define PVR_APPLE_RENDER_DEPTH_BIAS	(1 << 8)
#define PVR_APPLE_RENDER_TABLE_SIZE	8192
/*
 * Occlusion queries (ISP_OCLQRY_BASE, 0x15310: iOS's 3D builder takes it
 * from the command's visibility buffer, docs/G10-GLES3-FACTS.md): a draw
 * whose ISPCTL has vistest (bit 15) counts its passing samples into the
 * 32-bit slot visreg (bits 0-13) of this buffer, or sets it non-zero with
 * visbool (bit 14). The client zeroes the slots; 16384 of them.
 */
#define PVR_APPLE_RENDER_OCCLUSION	(1 << 9)
#define PVR_APPLE_RENDER_OCCLUSION_SIZE	65536
/*
 * The client's own tile programs (docs/G10-CAPTURES-SET4.md): bg_prog and
 * eot_prog are the raw values of the background (0x15368/0x15370) and
 * end-of-tile (0x15378/0x15380) program registers, header word and USC
 * state program, whose programs clear or load and store every colour
 * attachment at its tile offset (several targets, any format, a resolve).
 * format and target_va still name a target the kernel checks (sizes,
 * heap); its own clear colour, load (PVR_APPLE_RENDER_LOAD is refused)
 * and PBE data go unused. samples (1, 2, 4), pixel_bytes (the tile pixel:
 * every attachment at its tile offset, rounded up to 8: 8..64) and tile_h
 * (32 or 16; the width stays 32) describe the tile buffer, at most 32 KiB
 * (32 x tile_h x samples x pixel_bytes; iOS halves the tile above that and
 * for 4 samples); the kernel derives the tile-dependent registers from
 * them (utile_config 0x10008/0x10148, the tile buffer size 0x11f70, the
 * per-macrotile counts 0x16038 and ISP_RGN, the TPC stride, the sample
 * positions 0x10018 and the firmware command's copies). With 32x16 tiles
 * the region headers and TPC double, so the tiles of a macrotile
 * (gfx_mtile_tiles()) may be at most 512 (e.g. 4096 x 2048). With
 * samples > 1 the depth and stencil planes hold every sample: samples
 * times their single-sample size (the default stencil plane follows the
 * whole depth plane, at the next 16 KiB).
 */
#define PVR_APPLE_RENDER_CLIENT_PROGRAMS	(1 << 10)
#define PVR_APPLE_RENDER_MAX_TILE_BYTES	32768
/*
 * The stencil plane (with a stencil load or store) at stencil_va, any
 * 256-byte aligned address in a client heap (iOS's separate Stencil8
 * textures), instead of after the depth plane; depth_va then holds the
 * depth plane alone.
 */
#define PVR_APPLE_RENDER_STENCIL_SEPARATE	(1 << 11)
/*
 * A depth tile's place: the texture twiddle over the tile grid (Asahi's
 * "twiddled" layout): Morton order, the y bit first, while both sides'
 * powers of two have bits, then the longer side's remaining bits, i.e.
 * square Morton blocks of the shorter side along the longer one. For the
 * panel's 1125x2436 this is the plain Morton index the store was measured
 * at (its last tile 35/76 in tile 6234); wide targets differ.
 */
static inline u64 pvr_apple_zs_tile(u32 x, u32 y, u32 tx, u32 ty)
{
	u32 lx = order_base_2(tx), ly = order_base_2(ty), m = min(lx, ly), b;
	u64 r = 0;

	for (b = 0; b < m; b++)
		r |= (u64)((y >> b) & 1) << (2 * b) | (u64)((x >> b) & 1) << (2 * b + 1);
	return r | (u64)((lx > ly ? x : y) >> m) << (2 * m);
}

/*
 * The depth buffer's size: 32x32 tiles of 4 KiB in that order, up to the
 * last tile's place. iOS's textures are denser (it backs only the pages
 * the image touches, K4e).
 */
static inline u64 pvr_apple_depth_size(u32 w, u32 h)
{
	u32 tx = (w + 31) / 32, ty = (h + 31) / 32;

	return (pvr_apple_zs_tile(tx - 1, ty - 1, tx, ty) + 1) * 4096;
}

/* 16-bit depth: the same tile order at 2 KiB per tile */
static inline u64 pvr_apple_depth16_size(u32 w, u32 h)
{
	return pvr_apple_depth_size(w, h) / 2;
}

/* the stencil plane: one byte per pixel, the depth plane's tiles at 1 KiB */
static inline u64 pvr_apple_stencil_offset(u32 w, u32 h)
{
	return (pvr_apple_depth_size(w, h) + 16383) & ~16383ULL;
}

static inline u64 pvr_apple_stencil_size(u32 w, u32 h)
{
	return pvr_apple_depth_size(w, h) / 4;
}

/*
 * The command stream of an Apple compute job (version 1): SUBMIT_JOBS with
 * one job of type DRM_PVR_JOB_TYPE_COMPUTE, no flags, and this as its
 * command stream. The kernel runs a compute command on the CDM that reads
 * the client's CDM control stream (launch words pointing at the client's
 * state programs in its USC heap, barriers, the terminate 0x80000000) at
 * stream_va; everything the stream names is the client's. The lab always
 * mapped the rest of the stream's 2 MiB (the CDM read on past the stream
 * while its read pointer was set wrongly; whether it reads past the
 * terminate otherwise is unchecked), so a client keeps mapped memory after
 * the stream (pvr-compute: 64 KiB).
 */
#define PVR_APPLE_COMPUTE_MAGIC	0x31434458	/* "XDC1" */

struct pvr_apple_compute {
	__u32 magic;			/* PVR_APPLE_COMPUTE_MAGIC */
	__u32 vm_context_handle;	/* the VM the stream is in; 0 with a context */
	__u64 stream_va;		/* the CDM control stream, 16-byte aligned */
	__u32 flags;			/* 0 */
	__u32 _reserved0;		/* 0 */
	__u64 _reserved1;		/* 0 */
};

struct pvr_vm_context;
struct pvr_context;
struct pvr_file;
struct drm_pvr_ioctl_submit_jobs_args;

#if IS_ENABLED(CONFIG_DRM_POWERVR_APPLE)
int pvr_apple_switch_vm(struct pvr_device *pvr_dev, struct pvr_vm_context *vm_ctx);
int pvr_apple_vm_init(struct pvr_device *pvr_dev, struct pvr_vm_context *vm_ctx);
void pvr_apple_vm_fini(struct pvr_device *pvr_dev, struct pvr_vm_context *vm_ctx, bool reserved);
int pvr_apple_submit_jobs(struct pvr_device *pvr_dev, struct pvr_file *pvr_file,
			  struct drm_pvr_ioctl_submit_jobs_args *args);
int pvr_apple_context_init(struct pvr_context *ctx);
void pvr_apple_context_fini(struct pvr_context *ctx);
void pvr_apple_shutdown(struct pvr_device *pvr_dev);
int pvr_apple_suspend(struct pvr_device *pvr_dev);
void pvr_apple_resume(struct pvr_device *pvr_dev);
int pvr_apple_fw_init(struct pvr_device *pvr_dev);
void pvr_apple_fw_fini(struct pvr_device *pvr_dev);
void pvr_apple_device_info_init(struct pvr_device *pvr_dev);
#else
static inline int pvr_apple_switch_vm(struct pvr_device *pvr_dev, struct pvr_vm_context *vm_ctx)
{ return -ENODEV; }
static inline int pvr_apple_vm_init(struct pvr_device *pvr_dev, struct pvr_vm_context *vm_ctx)
{ return 0; }
static inline void pvr_apple_vm_fini(struct pvr_device *pvr_dev, struct pvr_vm_context *vm_ctx,
				     bool reserved) {}
static inline int pvr_apple_submit_jobs(struct pvr_device *pvr_dev, struct pvr_file *pvr_file,
					struct drm_pvr_ioctl_submit_jobs_args *args)
{ return -ENODEV; }
static inline int pvr_apple_context_init(struct pvr_context *ctx) { return -ENODEV; }
static inline void pvr_apple_context_fini(struct pvr_context *ctx) {}
static inline void pvr_apple_shutdown(struct pvr_device *pvr_dev) {}
static inline int pvr_apple_suspend(struct pvr_device *pvr_dev) { return 0; }
static inline void pvr_apple_resume(struct pvr_device *pvr_dev) {}
static inline int pvr_apple_fw_init(struct pvr_device *pvr_dev) { return -ENODEV; }
static inline void pvr_apple_fw_fini(struct pvr_device *pvr_dev) {}
static inline void pvr_apple_device_info_init(struct pvr_device *pvr_dev) {}
#endif

#endif /* PVR_APPLE_H */
