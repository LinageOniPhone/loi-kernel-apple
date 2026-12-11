// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * A11 GPU render job: a full-target clear through the tiler (TA) and the 3D
 * pipeline, ported 1:1 from the x-droid lab (scripts/host/gpu-lab.py
 * job_ta3d, job_ta, job_3d with their default settings). Every value is
 * explained there and in docs/GPU.md; the comments here only name the parts.
 */
#include "xdroid-gfx-render.h"

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <string.h>
#endif

/* heap offsets of the GPU page tables (context 0, root at GFX_HEAP_GPU_ROOT) */
#define L1A	0x104000	/* USC */
#define L2A	0x10c000
#define L1B	0x108000	/* data pages */
#define L2B	0x10c400
#define L1D	0x148000	/* tiler heap */
#define L2D	0x10cc00
#define L1_VA0	0x15c000	/* GPU VA 0 */
#define L2_VA0	0x10d000
#define FB_L1	0x1b8000	/* the scanout buffer */
#define FB_L2	0x10d000
#define TA_L2_BASE 0x1d0000	/* tiler heap L2 tables after the first */

/* heap pages behind GPU mappings */
#define SHADER		0x110000	/* mapped at GFX_USC_BASE */
#define STREAM		0x114000	/* data page 0: the VDM stream */
#define BUFFER		0x118000	/* data page 1 */
#define ZERO_PAGE	0x158000	/* behind GPU VA 0 */
#define EOT_HEAP	0x1b0000	/* data page 16: end-of-tile / background data */
#define PBE_HEAP	0x1b4000	/* data page 17: spare target, pre-filled */
#define MTILE_HEAP	0x1c0000	/* data pages 36-38: macro-tile array + VHEAP */
#define PREEMPT1_HEAP	0x160000	/* data pages 20-27 */
#define PREEMPT2_HEAP	0x180000	/* data pages 28-35 */

#define EOT_PAGE	16
#define PBE_PAGE	17
#define PREEMPT1	20
#define PREEMPT2	28
#define MTILE_PAGE	36
#define VHEAP_PAGE	38
#define TA_BIG_TPC	40
#define TA_BIG_RGN	48
#define TA_BIG_PAGES	8

#define TA_SLOT		1	/* parameter-manager slot of the pair */
#define PM_LEAF		(1 | 1ULL << 62)	/* PTE bit 62: parameter-manager page */

/*
 * Per render-target format, from iOS captures (the lab's PBE_FMT table,
 * scripts/host/gpu-lab.py): the PBE image descriptor's word 0, the PBE and
 * background state words of the end-of-tile data block, the background's
 * descriptor word 0, and the tile stores of the clear (f32 source) and of
 * the cube's fragment shader (f16 source).
 */
struct gfx_fmt {
	u32 w0, pbe, bgstate, bgdesc;
	u8 store_f32[8], store_f16[8];
	u32 shifts, widths;	/* the load shader's: each component's lowest bit, width */
	u8 sel;			/* the PBE selector (end-of-tile block +0xd0, a byte offset
				 * into the tile pixel) */
};

static const struct gfx_fmt FMTS[GFX_FMT_COUNT] = {
	[GFX_FMT_X2R10G10B10] = { 0xfb6304ca, 0x93, 0x10021300, 0x1fe304ca,
			       { 0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf3, 0xff },
			       { 0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf1, 0xff },
			       0x00000000, 0x00000000, 0 },
	[GFX_FMT_XRGB8888] = { 0xfb63050a, 0x83, 0x10020300, 0x1fe3050a,
			       { 0x09, 0x02, 0x00, 0x00, 0x00, 0x00, 0xf2, 0xff },
			       { 0x09, 0x02, 0x00, 0x00, 0x00, 0x00, 0xf0, 0xff },
			       0x18000810, 0x08080808, 0 },
	/* RGBA8: XRGB8888's words with the PBE swizzle R, G, B, A = channels
	 * 0, 1, 2, 3 (bits 15-22, 2 bits each; iOS's PBEStateEncoderGen4) */
	[GFX_FMT_RGBA8] = { 0xfb72050a, 0x83, 0x10020300, 0x1ff2050a,
			       { 0x09, 0x02, 0x00, 0x00, 0x00, 0x00, 0xf2, 0xff },
			       { 0x09, 0x02, 0x00, 0x00, 0x00, 0x00, 0xf0, 0xff },
			       0x18100800, 0x08080808, 0 },
	/*
	 * The 16-bit packed formats: the end-of-tile store (PBE) copies tile
	 * bytes, its selects naming which (measured: for a two-byte format,
	 * byte 0 = tile byte selector + R's select, byte 1 = selector + G's;
	 * it converts nothing, whatever the PBE and background words). So the
	 * tile is the 8-bit one, the shader packing the pixel into its first
	 * two bytes (Mesa, xd_gl.c), and the PBE copies them (R5G6B5's two-byte
	 * size, selects 0, 1). The load shader puts the pixel's bytes back.
	 */
	[GFX_FMT_B5G6R5] = { 0x0072016a, 0x83, 0x10020300, 0x1ff2050a,
			       { 0x09, 0x02, 0x00, 0x00, 0x00, 0x00, 0xf2, 0xff },
			       { 0x09, 0x02, 0x00, 0x00, 0x00, 0x00, 0xf0, 0xff },
			       0x00000800, 0x00000808, 0 },
	[GFX_FMT_A4B4G4R4] = { 0x0072016a, 0x83, 0x10020300, 0x1ff2050a,
			       { 0x09, 0x02, 0x00, 0x00, 0x00, 0x00, 0xf2, 0xff },
			       { 0x09, 0x02, 0x00, 0x00, 0x00, 0x00, 0xf0, 0xff },
			       0x00000800, 0x00000808, 0 },
	[GFX_FMT_A1B5G5R5] = { 0x0072016a, 0x83, 0x10020300, 0x1ff2050a,
			       { 0x09, 0x02, 0x00, 0x00, 0x00, 0x00, 0xf2, 0xff },
			       { 0x09, 0x02, 0x00, 0x00, 0x00, 0x00, 0xf0, 0xff },
			       0x00000800, 0x00000808, 0 },
	[GFX_FMT_B5G5R5A1] = { 0x0072016a, 0x83, 0x10020300, 0x1ff2050a,
			       { 0x09, 0x02, 0x00, 0x00, 0x00, 0x00, 0xf2, 0xff },
			       { 0x09, 0x02, 0x00, 0x00, 0x00, 0x00, 0xf0, 0xff },
			       0x00000800, 0x00000808, 0 },
	/*
	 * One byte (GL's R8, and A8: the shader puts alpha there): the same
	 * byte copy with the channels R8. The channel field holds the
	 * texture channel code shifted right by one (RGBA8 0x28 -> 0x14,
	 * BGR10A2 0x26 -> 0x13, RGBA16F 0x32 -> 0x19, R5G6B5 0x0b -> 5); R8's
	 * code is 0.
	 */
	[GFX_FMT_R8] = { 0x0072002a, 0x83, 0x10020300, 0x1ff2050a,
			       { 0x09, 0x02, 0x00, 0x00, 0x00, 0x00, 0xf2, 0xff },
			       { 0x09, 0x02, 0x00, 0x00, 0x00, 0x00, 0xf0, 0xff },
			       0x00000000, 0x00000008, 0 },
};

static const struct gfx_fmt *fmt_of(const struct gfx_target *t)
{
	return &FMTS[t->format < GFX_FMT_COUNT ? t->format : GFX_FMT_X2R10G10B10];
}
static const u8 AGC_EOT[12] = { 0x02, 0x00, 0x04, 0x00, 0x71, 0x01, 0x00, 0x41, 0x00, 0x74, 0x08, 0x01 };
static const u8 G10_STOP[2] = { 0x08, 0x01 };
static const u8 G10_WAIT[2] = { 0x38, 0x00 };

/*
 * The cube (gfx_job_cube): Apple's compiled vertex shader
 * scripts/host/kernels/vcube.metal (g10-compile.py, vcube: position =
 * mvp * buffer(0) vertex, colour passed on), and the start of its fragment
 * shader fcol (iterate the vec4 colour into the colour halves).
 */
static const u8 VCUBE[214] = {
	0x6e, 0x12, 0x00, 0x8a, 0x05, 0x80, 0x1e, 0x00, 0xc2, 0x00, 0x00, 0x00, 0xc2, 0x02,
	0x02, 0x00, 0x8e, 0xb0, 0xca, 0x1c, 0x26, 0x80, 0x80, 0x00, 0x8e, 0x88, 0xc4, 0x00,
	0x26, 0x80, 0xc0, 0x10, 0x05, 0x01, 0x4c, 0x05, 0x20, 0xc8, 0xf2, 0x00, 0x05, 0x69,
	0x02, 0x05, 0x20, 0xc8, 0xf2, 0x00, 0x05, 0x41, 0x12, 0x05, 0x20, 0xc8, 0xf2, 0x00,
	0x05, 0x21, 0x22, 0x05, 0x20, 0xc8, 0xf2, 0x00, 0x05, 0x91, 0x32, 0x05, 0x20, 0xc8,
	0xf2, 0x00, 0x05, 0xb1, 0x5c, 0x45, 0x20, 0xc8, 0x72, 0x00, 0x38, 0x00, 0xca, 0x8b,
	0xda, 0x80, 0x24, 0xe4, 0x04, 0x00, 0xca, 0x63, 0xdc, 0x80, 0x24, 0xe6, 0x04, 0x00,
	0xca, 0x69, 0xde, 0x80, 0x24, 0xe8, 0x04, 0x00, 0xca, 0x01, 0xe0, 0xc0, 0x24, 0xea,
	0x04, 0x00, 0xca, 0x41, 0xd0, 0x82, 0x24, 0xe2, 0x04, 0x00, 0xca, 0x63, 0xd2, 0x82,
	0x24, 0xd8, 0x04, 0x00, 0xca, 0x4b, 0xd4, 0x82, 0x24, 0xda, 0x04, 0x00, 0xca, 0x03,
	0xd6, 0xc2, 0x24, 0xc0, 0x04, 0x00, 0xca, 0x41, 0xc8, 0x84, 0x24, 0xd0, 0x04, 0x00,
	0xca, 0x21, 0xca, 0x84, 0x24, 0xd8, 0x04, 0x00, 0xca, 0x09, 0xcc, 0x84, 0x24, 0xd2,
	0x04, 0x00, 0xca, 0x01, 0xce, 0xc4, 0x24, 0xc0, 0x04, 0x00, 0x38, 0x01, 0x01, 0x19,
	0x44, 0x80, 0x01, 0xb1, 0x45, 0x80, 0x01, 0xb9, 0x46, 0x80, 0x01, 0xc1, 0x47, 0x80,
	0x01, 0x41, 0x40, 0x80, 0x01, 0x21, 0x41, 0x80, 0x01, 0x09, 0x42, 0x80, 0x81, 0x01,
	0x43, 0x80, 0x08, 0x01
};
static const u8 FCOL_ITERATE[8] = { 0x51, 0x00, 0x01, 0x80, 0x00, 0x00, 0x10, 0x00 };
static const u8 PACK_F16[8] = { 0x48, 0x00, 0xc2, 0x00, 0x48, 0x0c, 0x00, 0x00 };
static const u8 FS58[4] = { 0x58, 0xf3, 0x02, 0x00 };
/* iOS's varying block for one vec4 varying (capture v-vary64) */
static const u8 VARYING_VEC4[12] = { 0x05, 0x05, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x1f, 0x01, 0x01, 0x00 };
/*
 * The load background program's pixel shader (USC LOAD_FMAIN): the
 * target's pixel at the tile pixel (sr80/81), read from memory (address in
 * u4:u5, pitch in pixels in u6, the last column and row in u7: tiles reach
 * past the image's edges, whose pixels read the edge; u8 the mode:
 * twiddled, 16- or 8-bit pixels, the twiddle's interleave; u9 and u10 each
 * component's lowest bit and width) and stored to the tile from halves
 * (16- and 8-bit formats: the pixel's bytes, as their shaders store them), x-droid's
 * compiler's code for kernel/gfx/shaders/bgload.frag without the two
 * pixel waits before the store (Apple's background programs have none).
 */
static const u8 BG_LOAD[] = {
	0x52, 0x00, 0x00, 0x00, 0x00, 0x00, 0x62, 0x02, 0x10, 0x04, 0xbe, 0x08, 0x0a, 0x42,
	0x61, 0x00, 0x8a, 0x09, 0x42, 0x20, 0x04, 0x00, 0xbe, 0x08, 0x08, 0x42, 0x21, 0x00,
	0x62, 0x04, 0x11, 0x04, 0xbe, 0x10, 0x0a, 0x44, 0x61, 0x00, 0x8a, 0x11, 0x44, 0x20,
	0x04, 0x00, 0xbe, 0x10, 0x08, 0x44, 0x21, 0x00, 0x42, 0x06, 0x0e, 0x00, 0x52, 0x08,
	0xff, 0xff, 0x00, 0x00, 0x7e, 0x20, 0x46, 0x48, 0x87, 0x00, 0x6e, 0x18, 0x00, 0x46,
	0x05, 0x80, 0x10, 0x00, 0x42, 0x0a, 0x10, 0x00, 0x7e, 0x30, 0x4a, 0x01, 0x83, 0x00,
	0x1e, 0x09, 0x42, 0x48, 0x0f, 0x42, 0x48, 0x00, 0x1e, 0x11, 0x44, 0x46, 0x0f, 0x44,
	0x46, 0x00, 0x1e, 0x04, 0x4c, 0x00, 0x62, 0x00, 0x6e, 0x18, 0x00, 0x4a, 0x05, 0x80,
	0x08, 0x00, 0x7e, 0x20, 0x46, 0x1f, 0x83, 0x00, 0x52, 0x0c, 0x01, 0x00, 0x00, 0x00,
	0x2e, 0x20, 0x00, 0x4c, 0x0d, 0x80, 0x48, 0x00, 0x4e, 0x20, 0x48, 0x01, 0x05, 0x00,
	0x7e, 0x30, 0x42, 0x48, 0x87, 0x00, 0x7e, 0x20, 0x44, 0x48, 0x87, 0x00, 0x52, 0x0e,
	0xff, 0xff, 0x00, 0x00, 0x7e, 0x30, 0x4c, 0x4e, 0x87, 0x00, 0x52, 0x0e, 0xff, 0xff,
	0x00, 0x00, 0x7e, 0x20, 0x48, 0x4e, 0x87, 0x00, 0x2e, 0x38, 0x00, 0x4c, 0x05, 0x80,
	0x08, 0x00, 0x2e, 0x40, 0x00, 0x48, 0x05, 0x80, 0x08, 0x00, 0x7e, 0x30, 0x4c, 0x4e,
	0xe7, 0x00, 0x7e, 0x20, 0x48, 0x50, 0xe7, 0x00, 0x52, 0x0e, 0xff, 0x00, 0xff, 0x00,
	0x7e, 0x30, 0x4c, 0x4e, 0x87, 0x00, 0x52, 0x0e, 0xff, 0x00, 0xff, 0x00, 0x7e, 0x20,
	0x48, 0x4e, 0x87, 0x00, 0x2e, 0x38, 0x00, 0x4c, 0x05, 0x80, 0x04, 0x00, 0x2e, 0x40,
	0x00, 0x48, 0x05, 0x80, 0x04, 0x00, 0x7e, 0x30, 0x4c, 0x4e, 0xe7, 0x00, 0x7e, 0x20,
	0x48, 0x50, 0xe7, 0x00, 0x52, 0x0e, 0x0f, 0x0f, 0x0f, 0x0f, 0x7e, 0x30, 0x4c, 0x4e,
	0x87, 0x00, 0x52, 0x0e, 0x0f, 0x0f, 0x0f, 0x0f, 0x7e, 0x20, 0x48, 0x4e, 0x87, 0x00,
	0x2e, 0x38, 0x00, 0x4c, 0x05, 0x80, 0x02, 0x00, 0x2e, 0x40, 0x00, 0x48, 0x05, 0x80,
	0x02, 0x00, 0x7e, 0x30, 0x4c, 0x4e, 0xe7, 0x00, 0x7e, 0x20, 0x48, 0x50, 0xe7, 0x00,
	0x52, 0x0e, 0x33, 0x33, 0x33, 0x33, 0x7e, 0x30, 0x4c, 0x4e, 0x87, 0x00, 0x52, 0x0e,
	0x00, 0x00, 0x01, 0x00, 0x7e, 0x38, 0x4a, 0x4e, 0x87, 0x00, 0x52, 0x10, 0x33, 0x33,
	0x33, 0x33, 0x7e, 0x20, 0x48, 0x50, 0x87, 0x00, 0x2e, 0x40, 0x00, 0x4c, 0x05, 0x80,
	0x01, 0x00, 0x2e, 0x48, 0x00, 0x48, 0x05, 0x80, 0x01, 0x00, 0x7e, 0x30, 0x4c, 0x50,
	0xe7, 0x00, 0x7e, 0x40, 0x46, 0x1f, 0x83, 0x00, 0x1e, 0x39, 0x4e, 0x00, 0x23, 0x44,
	0x42, 0x00, 0x7e, 0x20, 0x48, 0x52, 0xe7, 0x00, 0x52, 0x12, 0x55, 0x55, 0x55, 0x55,
	0x7e, 0x30, 0x4c, 0x52, 0x87, 0x00, 0x2e, 0x40, 0x00, 0x50, 0x05, 0x80, 0x01, 0x00,
	0x7e, 0x18, 0x46, 0x1f, 0x83, 0x00, 0x6e, 0x18, 0x00, 0x4e, 0x0d, 0x80, 0x46, 0x00,
	0x52, 0x0e, 0x55, 0x55, 0x55, 0x55, 0x7e, 0x20, 0x48, 0x4e, 0x87, 0x00, 0x2e, 0x30,
	0x00, 0x4c, 0x05, 0x80, 0x01, 0x00, 0x7e, 0x38, 0x50, 0x1f, 0x83, 0x00, 0x2e, 0x18,
	0x00, 0x46, 0x0d, 0x80, 0x4e, 0x00, 0x7e, 0x20, 0x48, 0x4c, 0xe7, 0x00, 0x7e, 0x30,
	0x48, 0x46, 0xe7, 0x00, 0x26, 0x00, 0x00, 0x00, 0x40, 0x40, 0x42, 0x06, 0x0c, 0x00,
	0x8e, 0x10, 0x44, 0x46, 0x0d, 0x00, 0x0e, 0x30, 0x44, 0x42, 0x15, 0x00, 0xde, 0x00,
	0x00, 0x00, 0x40, 0x00, 0x7e, 0x08, 0x4a, 0x08, 0x83, 0x00, 0x1e, 0x04, 0x42, 0x00,
	0x62, 0x00, 0x6e, 0x08, 0x00, 0x4c, 0x05, 0x80, 0x02, 0x00, 0x42, 0x04, 0x08, 0x00,
	0x42, 0x06, 0x0a, 0x00, 0x0e, 0x08, 0x44, 0x42, 0x1a, 0x12, 0x05, 0x09, 0x02, 0x05,
	0x00, 0xc0, 0x12, 0x00, 0x2e, 0x10, 0x00, 0x4c, 0x05, 0x80, 0x03, 0x00, 0x7e, 0x10,
	0x44, 0x1f, 0x83, 0x00, 0x38, 0x00, 0x6e, 0x08, 0x00, 0x42, 0x0d, 0x80, 0x44, 0x00,
	0x7e, 0x10, 0x42, 0x3f, 0x83, 0x30, 0x26, 0x00, 0x00, 0x00, 0x40, 0x40, 0x7e, 0x08,
	0x4a, 0x04, 0x83, 0x00, 0x1e, 0x04, 0x42, 0x00, 0x62, 0x00, 0x6e, 0x08, 0x00, 0x4c,
	0x05, 0x80, 0x01, 0x00, 0x42, 0x06, 0x08, 0x00, 0x42, 0x08, 0x0a, 0x00, 0x0e, 0x18,
	0x46, 0x42, 0x1a, 0x12, 0x05, 0x09, 0x06, 0x05, 0x00, 0xc0, 0x12, 0x00, 0x2e, 0x18,
	0x00, 0x4c, 0x05, 0x80, 0x04, 0x00, 0x7e, 0x18, 0x46, 0x1f, 0x83, 0x00, 0x38, 0x00,
	0x6e, 0x08, 0x00, 0x42, 0x0d, 0x80, 0x46, 0x00, 0x52, 0x06, 0xff, 0xff, 0x00, 0x00,
	0x7e, 0x10, 0x42, 0x46, 0x87, 0x00, 0x26, 0x00, 0x00, 0x00, 0x40, 0x40, 0x42, 0x06,
	0x08, 0x00, 0x42, 0x08, 0x0a, 0x00, 0x0e, 0x18, 0x46, 0x4c, 0x1a, 0x12, 0x05, 0x11,
	0x06, 0x05, 0x00, 0xc0, 0x12, 0x00, 0x38, 0x00, 0xde, 0x00, 0x00, 0x00, 0x40, 0x00,
	0xde, 0x00, 0x00, 0x00, 0x40, 0x00, 0x42, 0x02, 0x14, 0x00, 0x6e, 0x18, 0x00, 0x42,
	0x05, 0x80, 0x08, 0x00, 0x6e, 0x20, 0x00, 0x42, 0x05, 0x80, 0x10, 0x00, 0x42, 0x0a,
	0x12, 0x00, 0x6e, 0x30, 0x00, 0x4a, 0x05, 0x80, 0x08, 0x00, 0x6e, 0x38, 0x00, 0x4a,
	0x05, 0x80, 0x10, 0x00, 0x7e, 0x40, 0x42, 0x3f, 0x83, 0x30, 0x6e, 0x08, 0x00, 0x42,
	0x05, 0x80, 0x18, 0x00, 0x7e, 0x18, 0x46, 0x3f, 0x83, 0x30, 0x7e, 0x20, 0x48, 0x3f,
	0x83, 0x30, 0x7e, 0x48, 0x4a, 0x3f, 0x83, 0x30, 0x6e, 0x28, 0x00, 0x4a, 0x05, 0x80,
	0x18, 0x00, 0x7e, 0x30, 0x4c, 0x3f, 0x83, 0x30, 0x7e, 0x38, 0x4e, 0x3f, 0x83, 0x30,
	0x7e, 0x50, 0x50, 0x1f, 0x83, 0x00, 0x52, 0x16, 0x01, 0x00, 0x00, 0x00, 0x2e, 0x50,
	0x00, 0x56, 0x0d, 0x80, 0x54, 0x00, 0x7e, 0x58, 0x42, 0x1f, 0x83, 0x00, 0x52, 0x18,
	0x01, 0x00, 0x00, 0x00, 0x2e, 0x58, 0x00, 0x58, 0x0d, 0x80, 0x56, 0x00, 0x7e, 0x60,
	0x46, 0x1f, 0x83, 0x00, 0x52, 0x1a, 0x01, 0x00, 0x00, 0x00, 0x2e, 0x60, 0x00, 0x5a,
	0x0d, 0x80, 0x58, 0x00, 0x7e, 0x68, 0x48, 0x1f, 0x83, 0x00, 0x52, 0x1c, 0x01, 0x00,
	0x00, 0x00, 0x2e, 0x68, 0x00, 0x5c, 0x0d, 0x80, 0x5a, 0x00, 0x4e, 0x50, 0x54, 0x01,
	0x05, 0x00, 0x4e, 0x58, 0x56, 0x01, 0x05, 0x00, 0x4e, 0x60, 0x58, 0x01, 0x05, 0x00,
	0x4e, 0x68, 0x5a, 0x01, 0x05, 0x00, 0x7e, 0x48, 0x52, 0x1f, 0x83, 0x00, 0x6e, 0x48,
	0x00, 0x44, 0x0d, 0x80, 0x52, 0x00, 0x7e, 0x30, 0x4c, 0x1f, 0x83, 0x00, 0x6e, 0x30,
	0x00, 0x44, 0x0d, 0x80, 0x4c, 0x00, 0x7e, 0x38, 0x4e, 0x1f, 0x83, 0x00, 0x6e, 0x38,
	0x00, 0x44, 0x0d, 0x80, 0x4e, 0x00, 0x7e, 0x28, 0x4a, 0x1f, 0x83, 0x00, 0x6e, 0x28,
	0x00, 0x44, 0x0d, 0x80, 0x4a, 0x00, 0xbe, 0x10, 0x0a, 0x54, 0x61, 0x00, 0xbe, 0x70,
	0x0a, 0x56, 0x61, 0x00, 0xbe, 0x78, 0x0a, 0x58, 0x61, 0x00, 0xbe, 0x80, 0x0a, 0x5a,
	0x61, 0x00, 0x7e, 0x48, 0x52, 0x54, 0x87, 0x00, 0x7e, 0x30, 0x4c, 0x58, 0x87, 0x00,
	0x7e, 0x38, 0x4e, 0x5a, 0x87, 0x00, 0x7e, 0x28, 0x4a, 0x56, 0x87, 0x00, 0x0a, 0x11,
	0x44, 0x44, 0x0a, 0x51, 0x5c, 0x44, 0x0a, 0x59, 0x5e, 0x44, 0x0a, 0x61, 0x60, 0x44,
	0xbe, 0x48, 0x0a, 0x52, 0x61, 0x00, 0xbe, 0x30, 0x0a, 0x4c, 0x61, 0x00, 0xbe, 0x38,
	0x0a, 0x4e, 0x61, 0x00, 0xbe, 0x28, 0x0a, 0x4a, 0x61, 0x00, 0x4a, 0x11, 0x52, 0x44,
	0x24, 0x00, 0x4a, 0x31, 0x4c, 0x56, 0x24, 0x00, 0x4a, 0x39, 0x4e, 0x58, 0x24, 0x00,
	0x4a, 0x29, 0x4a, 0x54, 0x24, 0x00, 0x1e, 0x11, 0x50, 0x00, 0x23, 0x00, 0x44, 0x00,
	0x1e, 0x19, 0x46, 0x00, 0x23, 0x00, 0x4c, 0x00, 0x1e, 0x21, 0x48, 0x00, 0x23, 0x00,
	0x4e, 0x00, 0x52, 0x0c, 0x00, 0x00, 0x80, 0x3f, 0x1e, 0x09, 0x42, 0x00, 0x23, 0x4c,
	0x4a, 0x00, 0x8a, 0x28, 0x44, 0x00, 0x04, 0x20, 0x8a, 0x2c, 0x46, 0x00, 0x04, 0x20,
	0x8a, 0x30, 0x48, 0x00, 0x04, 0x20, 0x8a, 0x34, 0x42, 0x00, 0x04, 0x20, 0x09, 0x2a,
	0x00, 0x00, 0x00, 0x00, 0xf0, 0xff, 0x08, 0x01
};
/* its registers in chunks of 16 halves (the compiler's count: 34 halves) */
#define BG_LOAD_CHUNKS	3

#define LOAD_PROG	0x140	/* its state program */
#define LOAD_FMAIN	0x2000
#define LOAD_DATA	0x700	/* in the end-of-tile data block: address, pitch */
#define DRAW_VS_PROG	0x600	/* USC offsets of the draw's programs */
#define DRAW_FS_PROG	0x640
#define DRAW_VARYING	0x680
#define DRAW_VMAIN	0x700
#define DRAW_FMAIN	0x800
#define VERTS_OFF	0x1000	/* in the stream page: matrix + vertices */
#define VERTS_PTR_OFF	0x3e8	/* their GPU address, loaded into u0:u1 */
#define CUBE_VERTS	36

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

static void put_words(u8 *buf, u32 off, const u32 *w, int n)
{
	int i;

	for (i = 0; i < n; i++)
		put32(buf, off + 4 * i, w[i]);
}

static u64 data_va(int page)
{
	return GFX_GPU_DATA_VA + (u64)GFX_GPU_PAGE * page;
}

u32 gfx_f32_ratio(u64 num, u64 den)
{
	int k = 0, exp;
	u64 m, rem;
	u32 m24;

	if (!num || !den)
		return 0;
	while (num / den < (1ULL << 24)) {
		num <<= 1;
		k++;
	}
	while (num / den >= (1ULL << 25)) {
		den <<= 1;
		k--;
	}
	m = num / den;		/* 25 bits: 24-bit mantissa + rounding bit */
	rem = num % den;
	m24 = (u32)(m >> 1);
	if ((m & 1) && (rem || (m24 & 1)))
		m24++;
	exp = 1 - k + 23;
	if (m24 == 1U << 24) {
		m24 >>= 1;
		exp++;
	}
	return (u32)(exp + 127) << 23 | (m24 & 0x7fffff);
}

static u32 f32_signed(s64 num, u64 den)
{
	if (!num)
		return 0;
	return num < 0 ? 0x80000000 | gfx_f32_ratio(-num, den) : gfx_f32_ratio(num, den);
}

/* sin(d degrees), Q30, d = 0..90 */
static const s32 SIN_Q30[91] = {
	0, 18739379, 37473049, 56195305, 74900443, 93582766, 112236583, 130856211, 149435979,
	167970228, 186453311, 204879599, 223243478, 241539355, 259761657, 277904834, 295963357,
	313931728, 331804471, 349576144, 367241333, 384794656, 402230767, 419544355, 436730145,
	453782903, 470697435, 487468587, 504091252, 520560366, 536870912, 553017922, 568996477,
	584801711, 600428808, 615873009, 631129609, 646193961, 661061475, 675727625, 690187940,
	704438018, 718473518, 732290163, 745883746, 759250125, 772385229, 785285058, 797945680,
	810363241, 822533958, 834454122, 846120104, 857528349, 868675383, 879557810, 890172315,
	900515665, 910584710, 920376381, 929887697, 939115760, 948057759, 956710970, 965072759,
	973140576, 980911966, 988384560, 995556083, 1002424350, 1008987269, 1015242840,
	1021189159, 1026824413, 1032146887, 1037154959, 1041847103, 1046221891, 1050277989,
	1054014162, 1057429273, 1060522280, 1063292242, 1065738315, 1067859754, 1069655912,
	1071126243, 1072270298, 1073087729, 1073578288, 1073741824
};

static s64 sin_deg(u32 d)
{
	d %= 360;
	if (d <= 90)
		return SIN_Q30[d];
	if (d <= 180)
		return SIN_Q30[180 - d];
	if (d <= 270)
		return -SIN_Q30[d - 180];
	return -SIN_Q30[360 - d];
}

static void mat_mul_q30(s64 r[4][4], s64 a[4][4], s64 b[4][4])
{
	int i, j, k;

	for (i = 0; i < 4; i++)
		for (j = 0; j < 4; j++) {
			s64 acc = 0;

			for (k = 0; k < 4; k++)
				acc += a[i][k] * b[k][j] >> 30;
			r[i][j] = acc;
		}
}

void gfx_cube_mvp(u32 deg, u32 width, u32 height, u32 mvp[16])
{
	const s64 one = 1LL << 30, c = sin_deg(deg + 90), sn = sin_deg(deg);
	/* x scale: the cube's bounding sphere (radius sqrt 3, 4.5 away) spans 80 %
	 * of the width (0.8 sqrt(17.25) / sqrt(3) in Q30); y keeps pixels square */
	const s64 sx = 2059793955LL, sy = sx * width / height;
	s64 proj[4][4] = { { sx, 0, 0, 0 }, { 0, sy, 0, 0 },
			   { 0, 0, -10 * one / 9, -10 * one / 9 }, { 0, 0, -one, 0 } };
	s64 view[4][4] = { { one, 0, 0, 0 }, { 0, one, 0, 0 }, { 0, 0, one, -9 * one / 2 },
			   { 0, 0, 0, one } };
	s64 ry[4][4] = { { c, 0, sn, 0 }, { 0, one, 0, 0 }, { -sn, 0, c, 0 }, { 0, 0, 0, one } };
	s64 rx[4][4] = { { one, 0, 0, 0 }, { 0, c, -sn, 0 }, { 0, sn, c, 0 }, { 0, 0, 0, one } };
	s64 m1[4][4], m2[4][4], m[4][4];
	int r, k;

	mat_mul_q30(m1, ry, rx);
	mat_mul_q30(m2, view, m1);
	mat_mul_q30(m, proj, m2);
	for (k = 0; k < 4; k++)		/* column-major, as Metal's float4x4 */
		for (r = 0; r < 4; r++)
			mvp[4 * k + r] = f32_signed(m[r][k], 1ULL << 30);
}

/* one 16 KiB GPU page: L0 (32-bit), L1 and L2 (64-bit) entries */
static void gpu_map(u8 *heap, u64 heap_pa, u64 va, u32 heap_off, u32 l1, u32 l2, u64 leaf)
{
	u32 i0 = (va >> 30) & 0x3ff, i1 = (va >> 21) & 0x1ff, i2 = (va >> 14) & 0x7f;

	put32(heap, GFX_HEAP_GPU_ROOT + 4 * i0, (u32)(((heap_pa + l1) >> 12) << 4) | 1);
	put64(heap, l1 + 8 * i1, (heap_pa + l2) | 3);
	put64(heap, l2 + 8 * i2, (heap_pa + heap_off) | leaf);
}

static u32 get32(const u8 *buf, u32 off)
{
	return buf[off] | buf[off + 1] << 8 | buf[off + 2] << 16 | (u32)buf[off + 3] << 24;
}

static u64 get64(const u8 *buf, u32 off)
{
	return get32(buf, off) | (u64)get32(buf, off + 4) << 32;
}

#define PTE_PA		0xffffffc000ULL		/* L2 entry: page PA, bits 39..14 */
#define L1E_PA		0xfffffffc00ULL		/* L1 entry: L2 table PA, 1 KiB aligned */

int gfx_job_mappings(const u8 *heap, u64 heap_pa, u32 heap_size,
		     int (*map)(void *priv, u64 va, u64 pa, u64 size, u32 flags), void *priv)
{
	u64 run_va = 0, run_pa = 0, run_size = 0;
	u32 run_flags = 0, i0, i1, i2;
	int err;

	for (i0 = 0; i0 < 1024; i0++) {
		u32 e0 = get32(heap, GFX_HEAP_GPU_ROOT + 4 * i0);
		u64 l1 = (u64)(e0 >> 4) << 12;

		if (!(e0 & 1))
			continue;
		if ((e0 & 0xf) != 1 || l1 < heap_pa || l1 - heap_pa + 0x1000 > heap_size)
			return -EINVAL;
		for (i1 = 0; i1 < 512; i1++) {
			u64 e1 = get64(heap, (u32)(l1 - heap_pa) + 8 * i1), l2 = e1 & L1E_PA;

			if (!(e1 & 1))
				continue;
			if ((e1 & ~L1E_PA) != 3 || l2 < heap_pa || l2 - heap_pa + 0x400 > heap_size)
				return -EINVAL;
			for (i2 = 0; i2 < 128; i2++) {
				u64 e2 = get64(heap, (u32)(l2 - heap_pa) + 8 * i2);
				u64 va = (u64)i0 << 30 | (u64)i1 << 21 | (u64)i2 << 14, pa = e2 & PTE_PA;
				u32 flags = e2 >> 62 & 1 ? GFX_MAP_PM : 0;

				if (!(e2 & 1))
					continue;
				if (e2 & ~(PTE_PA | 1 | 1ULL << 62))
					return -EINVAL;
				if (run_size && va == run_va + run_size && pa == run_pa + run_size &&
				    flags == run_flags) {
					run_size += GFX_GPU_PAGE;
					continue;
				}
				if (run_size) {
					err = map(priv, run_va, run_pa, run_size, run_flags);
					if (err)
						return err;
				}
				run_va = va;
				run_pa = pa;
				run_size = GFX_GPU_PAGE;
				run_flags = flags;
			}
		}
	}
	return run_size ? map(priv, run_va, run_pa, run_size, run_flags) : 0;
}

/* the region size the tiler and ISP agree on, from the tiles per macrotile */
static void mtile_dims(const struct gfx_target *t, u32 *tx, u32 *ty, u32 *mx, u32 *my)
{
	*tx = (t->width + 31) / 32;
	*ty = (t->height + 31) / 32;
	*mx = ((*tx + 3) / 4 + 3) / 4 * 4;
	*my = ((*ty + 3) / 4 + 3) / 4 * 4;
}

/*
 * A render's tile parameters (docs/G10-CAPTURES-SET4.md 3.2, 5 and "Kernel
 * reads"): samples S, the tile pixel's bytes P (all attachments at their
 * tile offsets, rounded up to 8) and the ISP tile, 32 x tile_h pixels. The
 * tiler keeps its 32x32 tiles and macrotiles (TE_SCREEN, TE_MTILE*, iOS's
 * 32x16 renders leave them as they are); a 32x16 ISP tile is two ISP tiles
 * per tiler tile (upt, Asahi's utiles_per_tile), which doubles the
 * per-macrotile counts. The kernel's own programs: 1 sample, 8 bytes,
 * 32x32, as before.
 */
struct tile_params {
	u32 samples, pixel_bytes, tile_h;
	u32 upt;		/* ISP tiles per tiler tile: 1 (32x32) or 2 (32x16) */
};

static void tile_params(const struct gfx_target *t, struct tile_params *tp)
{
	tp->samples = t->client_progs ? t->samples : 1;
	tp->pixel_bytes = t->client_progs ? t->pixel_bytes : 8;
	tp->tile_h = t->client_progs && t->tile_h == 16 ? 16 : 32;
	tp->upt = 32 / tp->tile_h;
}

/*
 * utile_config (0x10008, and the tiler's 0x10148): iOS's 3D builder
 * (certain): tile width 32 0x2000 (16: 0x1000) | height 32 0x8000 (16:
 * 0x4000) | the samples code (2 -> 1, 4 -> 2). Kernel reads: 0xa000 plain,
 * 0x6002 4 samples, 0x6000 64-byte pixels. The tiler's word is built from
 * a kernel object on iOS (not seen); the same value (likely; Asahi gives
 * both units the same utile_config).
 */
static u32 utile_config(const struct tile_params *tp)
{
	return 0x2000 | (tp->tile_h == 32 ? 0x8000 : 0x4000) |
	       (tp->samples == 4 ? 2 : tp->samples == 2 ? 1 : 0);
}

/*
 * 0x10018: the sample positions, one byte per sample from the low byte up,
 * x in 1/16 pixel in the low nibble, y in the high one. Kernel reads
 * (certain): 0x88 for 1 sample (the centre), 0xeaa26e26 for iOS's 4-sample
 * render, whose record has (6,2) (14,6) (2,10) (10,14). 2 samples: the
 * record's (12,12) (4,4) in the same encoding (likely).
 */
static u32 sample_positions(u32 samples)
{
	return samples == 4 ? 0xeaa26e26 : samples == 2 ? 0x44cc : 0x88;
}

/* the 0x88-byte parameter-manager slot block */
static void pm_slot_block(u8 *heap, u32 off, u64 pl_va, u32 pages)
{
	put32(heap, off + 0xc, 0xffffffff);
	put64(heap, off + 0x1c, pl_va);
	put32(heap, off + 0x24, 4 * pages);
	put32(heap, off + 0x28, pages);
	put32(heap, off + 0x44, pages - 1);
	put64(heap, off + 0x58, 0);
	put32(heap, off + 0x74, 1);
	put32(heap, off + 0x78, pages << 5);
	put32(heap, off + 0x7c, pages << 5);
}

/* queue + command ring + work-ring entry for command `cmd` */
static void queue(u8 *heap, u32 ent, u32 dm, u32 q, u32 cmd, u32 S)
{
	u32 status = q + 0x1000, qstate = q + 0x2000, cmdring = q + 0x3000;

	put32(heap, ent + 0x0, dm);
	put32(heap, ent + 0x4, gfx_fw_va(q));
	put32(heap, ent + 0x8, 1);
	put32(heap, ent + 0xc, 0);
	put32(heap, q + 0x00, gfx_fw_va(qstate));
	put32(heap, q + 0x04, gfx_fw_va(cmdring));
	put32(heap, q + 0x08, gfx_fw_va(S + 0x9000));	/* context chain */
	put32(heap, q + 0x0c, gfx_fw_va(S + 0x6000));	/* scheduling entries */
	put32(heap, q + 0x20, dm);
	put32(heap, q + 0x30, 1);
	put32(heap, q + 0x38, 1);
	put32(heap, q + 0x44, 1);
	put32(heap, q + 0x84, gfx_fw_va(status));
	put32(heap, qstate + 0x50, 0x100);
	put32(heap, cmdring, gfx_fw_va(cmd));
}

/* ---- the tiler command (work ring 0) ---- */

/*
 * What differs between the kernel's own jobs and a client's: a client's
 * job reads the client's VDM stream and stores into the client's render
 * target, both GPU addresses in its VM; the kernel then writes no stream
 * and maps no scanout buffer. 0: the kernel's stream page / scanout buffer.
 */
struct job_params {
	u64 stream_va;
	u64 target_va;
};

/*
 * The TA command's per-render part: its register blocks (screen and tiling
 * for the target, the VDM stream base) and its program (the TE_TPC stride
 * depends on the target too). Written by job_ta() and before every client
 * frame. Returns the program's length in words.
 */
static u32 ta_regs(u8 *heap, const struct gfx_target *t, const struct job_params *jp)
{
	const u32 S = GFX_HEAP_SCRATCH;
	const u32 cmd = S + 0x4000, useq = S + 0xc000;
	const u32 stamp = S + 0xd000, misc = S + 0x10000, pb = S + 0x12000;
	const u32 blka = cmd + 0x3b4, blkb = cmd + 0x30;
	u32 tx, ty, mx, my, tpm, prog[96], n = 0, off35, i;
	struct tile_params tp;
	u64 blk_b[12];
	u32 blk_a[8];

	mtile_dims(t, &tx, &ty, &mx, &my);
	tpm = mx * my;
	tile_params(t, &tp);

#define W(v) (prog[n++] = (u32)(v))
#define ST(o, v) do { W(0x2000000e); W(gfx_fw_va(stamp + (o))); W(v); } while (0)
	/*
	 * scissor / depth-bias bases (op 6), TE_TPC stride (op 5): 8 bytes
	 * per ISP tile of a macrotile, in words (Asahi's tpc_mtile_stride;
	 * twice as many ISP tiles with 32x16 tiles: likely)
	 */
	W(6 | 2 << 8 | 0x15108 << 12); W((u32)data_va(11)); W(data_va(11) >> 32);
	W(6 | 2 << 8 | 0x15100 << 12); W((u32)data_va(12)); W(data_va(12) >> 32);
	W(5 | 2 << 8 | 0x14ca8 << 12); W(8 * tpm * tp.upt / 4);
	/* op 0x22: TA start */
	W(0x22); W(gfx_fw_va(blka)); W(gfx_fw_va(blkb)); W(gfx_fw_va(misc + 0x10));
	W(gfx_fw_va(pb)); W(gfx_fw_va(misc + 0x100)); W(0x5a5a); W(0); W(0); W(0);
	W(TA_SLOT); W(0); W(0); W(0); W(0); W(gfx_fw_va(misc + 0x10));
	W(gfx_fw_va(misc + 0x10)); W(0); W(0); W(0); W(0); W(0); W(gfx_fw_va(misc)); W(0);
	ST(0x10, 0x34343434);
	W(0x801);				/* wait: TA done */
	ST(0x18, 0x01010101);
	ST(0, 0x44444444);
	/* op 0x23: TA end, then op 0x18: end of program (retires the command) */
	off35 = 4 * n;
	W(0x23); W(gfx_fw_va(pb)); W(gfx_fw_va(misc + 0x10)); W(gfx_fw_va(misc + 0x100));
	W(0); W(0); W(0); W(0); W(0); W(0);
	W(gfx_fw_va(stamp + 4)); W(GFX_TA_DONE_VAL); W(gfx_fw_va(useq + off35 + 0x34));
	W(0x40000018);
#undef ST
#undef W

	/* register blocks A (32-bit) and B (64-bit) */
	blk_a[0] = 0x20000;					/* 0x14c88 */
	blk_a[1] = 0x88;					/* 0x10130 */
	blk_a[2] = 0x202;					/* 0x10120 PPP_CTRL */
	blk_a[3] = (t->width - 1) | (t->height - 1) << 16;	/* 0x10128 PPP_SCREEN */
	blk_a[4] = (ty - 1) << 12 | (tx - 1);			/* 0x14c78 TE_SCREEN */
	blk_a[5] = 3 * mx | 2 * mx << 9 | mx << 18;		/* 0x14c68 TE_MTILE1 */
	blk_a[6] = 3 * my | 2 * my << 9 | my << 18;		/* 0x14c70 TE_MTILE2 */
	blk_a[7] = tpm;						/* 0x14c80 TE_MTILE */
	blk_b[0] = 0x200;					/* 0x10140 */
	blk_b[1] = 0x1e3ce5081e3ce508ULL;			/* 0x14820 */
	blk_b[2] = data_va(TA_BIG_RGN);				/* 0x14c98 region headers */
	blk_b[3] = data_va(TA_BIG_TPC);				/* 0x14ca0 TPC */
	blk_b[4] = utile_config(&tp);				/* 0x10148 utile_config */
	/*
	 * 0x10138: the tiler's sample positions (0x10018's encoding). iOS's
	 * 4-sample tiler command has eaa26e26 right after 0x10148 (kernel
	 * reads, certain). Left 0 the tiler takes every sample at the pixel's
	 * corner and drops multisampled triangles that cover no corner, e.g.
	 * Skia's atlas masks of 1-pixel round caps (gles-test mswedge). One
	 * sample keeps 0 (its draws are complete with it).
	 */
	blk_b[5] = tp.samples > 1 ? sample_positions(tp.samples) : 0;	/* 0x10138 */
	blk_b[6] = data_va(PREEMPT1);				/* 0x10110 */
	blk_b[7] = data_va(PREEMPT2);				/* 0x10118 */
	blk_b[8] = 1;						/* 0x14c38 */
	blk_b[9] = data_va(4) | 1ULL << 63;			/* 0x14c30 heapmeta */
	blk_b[10] = jp->stream_va ? jp->stream_va : data_va(0);	/* 0x14c20 VDM stream base */
	blk_b[11] = 0;						/* cluster 0 */

	put_words(heap, blka, blk_a, 8);
	for (i = 0; i < 12; i++)
		put64(heap, blkb + 8 * i, blk_b[i]);
	put_words(heap, useq, prog, n);
	return n;
}

static void job_ta(u8 *heap, u64 heap_pa, const struct gfx_target *t, const u32 *mvp,
		   const struct job_params *jp)
{
	const u32 S = GFX_HEAP_SCRATCH;
	const u32 q = S, cmd = S + 0x4000, ctx = S + 0x8000, useq = S + 0xc000;
	const u32 stamp = S + 0xd000, misc = S + 0x10000, pb = S + 0x12000;
	const u32 npages = GFX_TA_HEAP_SIZE / 0x4000;
	u32 tx, ty, mx, my, n, i, c;
	u64 term_va;
	static const struct { int page; u32 off; } ta_pages[] = {
		{ 0, STREAM }, { 2, 0x124000 }, { 3, 0x128000 }, { 4, 0x12c000 },
		{ 5, 0x130000 }, { 6, 0x134000 }, { 7, 0x138000 }, { 8, 0x13c000 },
		{ 9, 0x140000 }, { 10, 0x144000 }, { 11, 0x14c000 }, { 12, 0x150000 },
		{ 13, 0x154000 },
	};

	mtile_dims(t, &tx, &ty, &mx, &my);
	n = ta_regs(heap, t, jp);

	/* parameter-manager page list: physical page numbers of the PM heap */
	for (i = 0; i < npages; i++)
		put32(heap, 0x154000 + 4 * i, (u32)((heap_pa + GFX_TA_HEAP + 0x4000ULL * i) >> 12));
	pm_slot_block(heap, misc + 0x400, data_va(13), npages);
	put32(heap, misc + 0x460, gfx_fw_va(misc + 0x500));
	/* PB Info +0xa0: block list, macro-tile array, VHEAP */
	put64(heap, pb + 0xa0, data_va(7));
	put64(heap, pb + 0xa8, data_va(MTILE_PAGE));
	put64(heap, pb + 0xb0, data_va(VHEAP_PAGE));
	if (jp->stream_va) {
		/* the client's stream */
	} else if (mvp) {
		gfx_cube_draw(heap + STREAM, data_va(0), heap + SHADER, 0, t, mvp);
	} else {
		/* iOS's clear stream: barrier, PPP state = the terminate, stream terminate */
		term_va = data_va(0) + 0x400;
		put32(heap, STREAM + 0x0, 0x20000160);
		put32(heap, STREAM + 0x4, 3 << 8 | (u32)(term_va >> 32));
		put32(heap, STREAM + 0x8, (u32)term_va);
		put32(heap, STREAM + 0xc, 0xc0000000);
		put32(heap, STREAM + 0x400, 0x02000000);
		put32(heap, STREAM + 0x404, (tx - 1) << 18 | (ty - 1));
		put32(heap, STREAM + 0x408, 0);
	}
	put32(heap, pb + 0xc, 0xffffffff);			/* PB cur_id = -1 */

	/* GPU mappings */
	for (i = 0; i < sizeof(ta_pages) / sizeof(ta_pages[0]); i++)
		gpu_map(heap, heap_pa, data_va(ta_pages[i].page), ta_pages[i].off, L1B, L2B, 1);
	for (i = 0; i < TA_BIG_PAGES; i++) {
		gpu_map(heap, heap_pa, data_va(TA_BIG_TPC + i), GFX_TA_BIG_HEAP + GFX_GPU_PAGE * i, L1B, L2B, 1);
		gpu_map(heap, heap_pa, data_va(TA_BIG_RGN + i),
			GFX_TA_BIG_HEAP + GFX_GPU_PAGE * (TA_BIG_PAGES + i), L1B, L2B, 1);
	}
	for (i = 0; i < 3; i++)
		gpu_map(heap, heap_pa, data_va(MTILE_PAGE + i), MTILE_HEAP + GFX_GPU_PAGE * i, L1B, L2B, 1);
	for (i = 0; i < 8; i++) {
		gpu_map(heap, heap_pa, data_va(PREEMPT1 + i), PREEMPT1_HEAP + GFX_GPU_PAGE * i, L1B, L2B, 1);
		gpu_map(heap, heap_pa, data_va(PREEMPT2 + i), PREEMPT2_HEAP + GFX_GPU_PAGE * i, L1B, L2B, 1);
	}
	gpu_map(heap, heap_pa, 0, ZERO_PAGE, L1_VA0, L2_VA0, PM_LEAF);
	/* the tiler heap: one L2 table (128 x 16 KiB) per 2 MiB */
	for (c = 0; c < GFX_TA_HEAP_SIZE / 0x200000; c++) {
		u64 va = GFX_TA_HEAP_VA + 0x200000ULL * c;
		u32 l2 = c ? TA_L2_BASE + 0x400 * (c - 1) : L2D;
		u32 i0 = (va >> 30) & 0x3ff, i1 = (va >> 21) & 0x1ff;

		put32(heap, GFX_HEAP_GPU_ROOT + 4 * i0, (u32)(((heap_pa + L1D) >> 12) << 4) | 1);
		put64(heap, L1D + 8 * i1, (heap_pa + l2) | 3);
		for (i = 0; i < 128; i++)
			put64(heap, l2 + 8 * i, (heap_pa + GFX_TA_HEAP + 0x200000ULL * c + GFX_GPU_PAGE * i) | PM_LEAF);
	}

	/* queue, command (type 0) */
	queue(heap, GFX_RING0_ENT, 0, q, cmd, S);
	put32(heap, cmd + 0x00, 0);
	put32(heap, cmd + 0x14, gfx_fw_va(ctx));		/* context state */
	put32(heap, cmd + 0x18, TA_SLOT);
	put32(heap, cmd + 0x20, gfx_fw_va(misc + 0x400));	/* PM slot block */
	put32(heap, cmd + 0x24, gfx_fw_va(pb));			/* PB Info */
	put32(heap, cmd + 0x28, gfx_fw_va(misc + 0x600));
	put32(heap, ctx, gfx_fw_va(S + 0xe000));
	put32(heap, S + 0x9004, gfx_fw_va(S + 0xa000));
	put32(heap, S + 0x9008, gfx_fw_va(S + 0xf000));
	put32(heap, S + 0xa004, gfx_fw_va(S + 0xb000));
	put32(heap, cmd + 0x464, gfx_fw_va(useq));
	put32(heap, cmd + 0x468, 4 * n);
	put32(heap, cmd + 0x584, gfx_fw_va(misc + 0x200));
	put32(heap, cmd + 0x588, gfx_fw_va(misc + 0x240));
	put32(heap, cmd + 0x548, gfx_fw_va(stamp + 8));		/* completion record */
	put32(heap, cmd + 0x54c, 0);
	put32(heap, cmd + 0x550, 0x33000033);
	put32(heap, cmd + 0x554, 0);
	put32(heap, misc + 0x0, 1);
	put32(heap, misc + 0x4, 0);
	put32(heap, GFX_RING_IDX(0) + 0x20, 1);			/* ring 0 producer */
}

/* ---- the 3D command (work ring 1) ---- */

static u64 ld(u32 opc, u64 addr)
{
	return (opc & ((1U << 26) - 1)) | (addr >> 2) << 26;
}

static u64 frag_launch(u32 off, u32 chunks)
{
	return 0xf | (chunks & 0xf) << 4 | 1 << 8 | 1 << 16 | 1 << 19 | 1ULL << 32 | 3ULL << 36
		| (u64)(off >> 6) << 38;
}

/*
 * The words that depend on the target's format: the clear's tile store and
 * the end-of-tile block's PBE and background state (job_3d() writes the
 * same at build time; a client frame may change the format).
 */
static void fmt_regs(u8 *heap, const struct gfx_target *t)
{
	const struct gfx_fmt *f = fmt_of(t);

	memcpy(heap + SHADER + 0x418, f->store_f32, 8);
	put32(heap + EOT_HEAP, 0x238, f->pbe);
	put32(heap + EOT_HEAP, 0x498, f->pbe);
	put32(heap + EOT_HEAP, 0x4c0, f->bgdesc);
	put32(heap + EOT_HEAP, 0x64c, f->bgstate);
	put32(heap + EOT_HEAP, 0xd0, f->sel);	/* the PBE selector */
}

/*
 * The 3D command's per-render part: its register blocks (sizes for the
 * target), the PBE image descriptor (the target's address, size and
 * pitch) and the clear colour in the background pixel shader. Written by
 * job_3d() and before every client frame.
 */
static void d3_regs(u8 *heap, const struct gfx_target *t, const u32 rgba[4],
		    const struct job_params *jp)
{
	const u32 S = GFX_HEAP_SCRATCH + 0x30000;
	const u32 cmd = S + 0x4000;
	const u32 blka = cmd + 0x3b0, blkb = cmd + 0x68;
	const u32 cp = t->client_progs;
	u32 tx, ty, mx, my, rgn, blk_a[15], i;
	u64 blk_b[20], pbe_va, w0, w1, pitch;
	struct tile_params tp;
	u8 *p;

	mtile_dims(t, &tx, &ty, &mx, &my);
	tile_params(t, &tp);
	/*
	 * ISP_RGN: the region headers' macrotile stride in words, 5 bytes per
	 * ISP tile of a macrotile (Asahi's rgn_size; kernel reads, certain:
	 * 0x14 for 4x4 tiles of 32x32, 0x28 with 32x16 tiles)
	 */
	rgn = ((5 * mx * my * tp.upt + 3) / 4 * 4) / 4;

	/* register blocks: A (32-bit), B (64-bit) */
	blk_a[0] = cp ? t->eot_prog[0] : 0xffff8212;	/* 0x15378/0x15380: end of tile */
	blk_a[1] = cp ? t->eot_prog[1] : 0x300 | 1 << 2;
	blk_a[2] = gfx_f32_ratio(267949, 1000000ULL * t->width);	/* tan 15 / W */
	blk_a[3] = gfx_f32_ratio(267949, 1000000ULL * t->height);
	blk_a[4] = gfx_f32_ratio(1732051, 1000000ULL * t->width);	/* tan 60 / W */
	blk_a[5] = gfx_f32_ratio(1732051, 1000000ULL * t->height);
	blk_a[6] = gfx_f32_ratio(16ULL * t->width, 1);
	blk_a[7] = gfx_f32_ratio(16ULL * t->height, 1);
	/*
	 * 0x16038: ISP tiles per macrotile, x << 16 | y (Asahi's
	 * isp_mtile_size; kernel reads, certain: 0x00040004, 0x00040008 with
	 * 32x16 tiles)
	 */
	blk_a[8] = (mx & 0x3ff) << 16 | ((my * tp.upt) & 0x3ff);
	/*
	 * 0x11f70: the tile buffer in 2 KiB units, 32 x tile_h x S x P / 2048
	 * (kernel reads, certain: 4 plain, 8 for 4 samples, 0x10 for 64-byte
	 * pixels at 32x16). The kernel's own programs keep 0 (8-byte pixels
	 * worked with it).
	 */
	blk_a[9] = cp ? 32 * tp.tile_h * tp.samples * tp.pixel_bytes / 2048 : 0;
	blk_a[10] = t->depth_va ? t->depth_clear : 0x3f800000;	/* 0x15300 ISP_BGOBJDEPTH */
	blk_a[11] = 0x300 | (t->stencil_va ? t->stencil_clear : 0);	/* 0x15308 ISP_BGOBJVALS */
	blk_a[12] = 0x1f;			/* 0x15358 */
	blk_a[13] = 0;
	blk_a[14] = 0;
	memset(blk_b, 0, sizeof(blk_b));
	blk_b[0] = utile_config(&tp);		/* 0x10008 utile_config */
	blk_b[1] = cp ? t->bg_prog[0] : 0x22;	/* 0x15368/0x15370: background */
	blk_b[2] = cp ? t->bg_prog[1] : (t->load ? LOAD_PROG : 0x100) | 1 << 2;
	blk_b[3] = sample_positions(tp.samples);	/* 0x10018 */
	blk_b[4] = t->scissor_va ? t->scissor_va : data_va(11);	/* 0x15108 scissor base */
	blk_b[5] = t->dbias_va ? t->dbias_va : data_va(12);	/* 0x15100 depth-bias base */
	blk_b[10] = t->oclqry_va;	/* 0x15310 ISP_OCLQRY_BASE (iOS: desc +0x438 & ~0xf) */
	blk_b[16] = data_va(MTILE_PAGE);	/* 0x16040: the PM's macro-tile array */
	blk_b[17] = rgn;			/* 0x16048 ISP_RGN */
	blk_b[18] = 0x10280;			/* 0x10038 tile_config (process empty tiles) */
	/*
	 * A depth buffer (iOS's Depth32Float render passes, user-space captures
	 * d-*: the record's ZLS words; M1's names from Asahi's driver):
	 * ISP_ZLS_PIXELS, ISP_ZLSCTL = 0x22000 (a twiddled depth plane) | load
	 * 0x8000 | store 0x80000, the depth load and store bases. Without one
	 * the depth lives in the tile only, as before (all 0).
	 */
	if (t->depth_va) {
		blk_b[9] = (t->width - 1) | (u64)(t->height - 1) << 15;	/* 0x15320 */
		blk_b[11] = 0x22000 | (t->depth_load ? 0x8000 : 0) |
			    (t->depth_store ? 0x80000 : 0);			/* 0x15318 */
		/* Depth16Unorm (iOS's d16 captures): ISP_ZLSCTL | 0x05000000
		 * (M1's Z format field 2, and bit 24), ISP_CTL 0x44000 */
		if (t->depth16) {
			blk_b[11] |= 0x05000000;
			blk_b[7] = 0x44000;					/* 0x15020 */
		}
		blk_b[12] = t->depth_va;				/* 0x15328 */
		blk_b[13] = t->depth_va;				/* 0x15330 */
	}
	/*
	 * A stencil plane (iOS's Depth32Float_Stencil8: ISP_ZLSCTL | load
	 * 0x4000 | store 0x40000, with 0xc0000000 in its upper word; the clear
	 * value in ISP_BGOBJVALS' low byte; the stencil load and store bases)
	 */
	if (t->stencil_va) {
		blk_b[11] |= (t->stencil_load ? 0x4000 : 0) | (t->stencil_store ? 0x40000 : 0) |
			     0xc0000000ULL << 32;
		blk_b[14] = t->stencil_va;				/* 0x15338 */
		blk_b[15] = t->stencil_va;				/* 0x15340 */
	}

	put_words(heap, blka, blk_a, 15);
	for (i = 0; i < 20; i++)
		put64(heap, blkb + 8 * i, blk_b[i]);

	/*
	 * Fields of the firmware 3D command outside the register blocks that
	 * iOS's kernel fills for every render (its own commands read back,
	 * docs/G10-CAPTURES-SET4.md "Kernel reads": a plain, a 4-sample and a
	 * four-RGBA32Uint render, whose blocks A/B sit at +0x3b0/+0x68 as
	 * ours). The firmware's use of them is open; ours left them 0, which
	 * worked for 1 sample and 8-byte pixels. Written with the client's
	 * programs only (0 otherwise: the kernel's renders as before):
	 *  +0x34  0x10018, the sample positions (certain: 0x88, 0xeaa26e26)
	 *  +0x3c  S (certain: 1, 4, 1; desc +0x7c0 likely)
	 *  +0x40  0x16038's value (certain: 0x00040004, 0x00040008)
	 *  +0x44  4 x ISP_RGN, the macrotile stride in bytes (certain: 0x50,
	 *         0xa0)
	 *  +0x6b8 0x11f70's value (certain: 4, 8, 0x10; desc +0x6b8)
	 *  +0x728 P (certain: 8, 8, 0x40; desc +0x418, record +0x6a4)
	 *  +0x88c 1 for several samples (likely the MSAA flag of record
	 *         +0x5c8 byte 1 / desc +0x78f: 1 in iOS's 4-sample command
	 *         only; the +0x86c byte 3 the user-space notes named is 0
	 *         there)
	 * iOS also keeps copies of 0x15120..0x15148 at +0x48, of the program
	 * pairs, isp_ctl, 0x15048 and bgobj (+0x5f8..+0x724): not tile
	 * dependent, left out as before.
	 */
	put32(heap, cmd + 0x34, cp ? (u32)blk_b[3] : 0);
	put32(heap, cmd + 0x3c, cp ? tp.samples : 0);
	put32(heap, cmd + 0x40, cp ? blk_a[8] : 0);
	put32(heap, cmd + 0x44, cp ? 4 * rgn : 0);
	put32(heap, cmd + 0x6b8, cp ? blk_a[9] : 0);
	put32(heap, cmd + 0x728, cp ? tp.pixel_bytes : 0);
	put32(heap, cmd + 0x88c, cp && tp.samples > 1 ? 1 : 0);

	p = heap + SHADER;
	for (i = 0; i < 4; i++) {		/* r0..r3 = the colour (f32), the format's tile store */
		p[0x400 + 6 * i] = 0x52;
		p[0x401 + 6 * i] = 2 * i;
		put32(p, 0x402 + 6 * i, rgba[i]);
	}

	pbe_va = jp->target_va ? jp->target_va : GFX_FB_VA + (t->fb_pa & (GFX_GPU_PAGE - 1));
	/* linear: the row pitch / 16 - 1 at bit 44; twiddled (layout 0x0a, a
	 * texture level padded to powers of two): one layer there, 0 */
	pitch = t->twiddled ? 0 : (u64)(t->stride_px * gfx_fmt_bpp(t->format) / 16 - 1) << 12;
	w0 = (((fmt_of(t)->w0 & ~0x3fULL) | (t->twiddled ? 0x0a : 0x02)) & 0x007fffff) |
	     (u64)((t->width - 1) & 0x1ff) << 23;
	w1 = ((t->width - 1) >> 9 & 0x1f) | ((t->height - 1) & 0x3fff) << 5;
	p = heap + EOT_HEAP;
	put32(p, 0x00, (u32)w0);
	put32(p, 0x04, (u32)w1);
	put32(p, 0x08, (u32)(pbe_va >> 4));
	put32(p, 0x0c, (u32)((pbe_va >> 36) | pitch));
	fmt_regs(heap, t);

	/*
	 * A load instead of a clear: the background state program loads what
	 * the clear's does (iOS's load pass, capture v-load64, differs only in
	 * the pixel shader), then the target's address and pitch into u4-u6,
	 * and starts BG_LOAD. Written only for such frames: the default job
	 * stays the golden layout.
	 */
	if (t->load && !cp) {
		const u64 D = data_va(EOT_PAGE);

		p = heap + SHADER;
		put64(p, LOAD_PROG, ld(0x1000017, D + 0x4c0));
		put64(p, LOAD_PROG + 0x08, ld(0x600003, D + 0x640));
		put64(p, LOAD_PROG + 0x10, ld(0xe00003 | 4 << 9, D + LOAD_DATA));
		put64(p, LOAD_PROG + 0x18, frag_launch(LOAD_FMAIN, BG_LOAD_CHUNKS));
		memcpy(p + LOAD_PROG + 0x20, G10_STOP, 2);
		memcpy(p + LOAD_FMAIN, BG_LOAD, sizeof(BG_LOAD));
		put64(heap + EOT_HEAP, LOAD_DATA, pbe_va);
		put32(heap + EOT_HEAP, LOAD_DATA + 8, t->stride_px);
		put32(heap + EOT_HEAP, LOAD_DATA + 12, (t->width - 1) | (t->height - 1) << 16);
		{	/* the mode (bgload.frag) */
			u32 wl = 0, hl = 0;

			while ((1U << wl) < t->width)
				wl++;
			while ((1U << hl) < t->height)
				hl++;

			put32(heap + EOT_HEAP, LOAD_DATA + 16,
			      (t->twiddled ? 1 : 0) | (gfx_fmt_bpp(t->format) == 2 ? 4 : 0) |
			      (gfx_fmt_bpp(t->format) == 1 ? 8 : 0) |
			      (wl < hl ? wl : hl) << 8 | (wl > hl ? 1 << 16 : 0));
			put32(heap + EOT_HEAP, LOAD_DATA + 20, fmt_of(t)->shifts);
			put32(heap + EOT_HEAP, LOAD_DATA + 24, fmt_of(t)->widths);
		}
	}
}

static void job_3d(u8 *heap, u64 heap_pa, const struct gfx_target *t, const u32 rgba[4],
		   const struct job_params *jp)
{
	const u32 S = GFX_HEAP_SCRATCH + 0x30000;
	const u32 q = S, cmd = S + 0x4000, ctx = S + 0x8000, useq = S + 0xc000;
	const u32 stamp = S + 0xd000, misc = S + 0x10000;
	const u32 pb = GFX_HEAP_SCRATCH + 0x12000;		/* the TA's PB Info */
	const u32 slot_blk = GFX_HEAP_SCRATCH + 0x10400;	/* and slot block */
	const u32 blka = cmd + 0x3b0, blkb = cmd + 0x68;
	const u64 D = data_va(EOT_PAGE);
	u32 prog[96], n = 0, off25, i, l1;
	u64 npages, pa0;
	u8 *p;

	d3_regs(heap, t, rgba, jp);

	/* program: op 0x24 (3D start), wait, op 0x25 (3D end), op 0x18 */
#define W(v) (prog[n++] = (u32)(v))
#define ST(o, v) do { W(0x2000000e); W(gfx_fw_va(stamp + (o))); W(v); } while (0)
	W(0x24); W(gfx_fw_va(blka)); W(gfx_fw_va(blkb)); W(gfx_fw_va(pb)); W(gfx_fw_va(misc + 0x100));
	W(gfx_fw_va(cmd + 0x860)); W(gfx_fw_va(cmd + 0x864)); W(gfx_fw_va(cmd + 0x890));
	W(0x5a5a); W(gfx_fw_va(cmd)); W(0); W(0); W(0); W(TA_SLOT);
	W(0); W(0); W(0); W(0); W(gfx_fw_va(cmd + 0x748)); W(gfx_fw_va(cmd + 0x8c0));
	W(0); W(0); W(0); W(0); W(0); W(0); W(0); W(0); W(gfx_fw_va(misc));
	ST(0x10, 0x36363636);
	W(0x201);				/* wait: 3D done */
	ST(0, 0x44444444);
	off25 = 4 * n;
	W(0x25); W(0); W(gfx_fw_va(stamp + 0x14)); W(0x18181818); W(gfx_fw_va(pb));
	W(gfx_fw_va(slot_blk)); W(1); W(gfx_fw_va(misc + 0x100)); W(gfx_fw_va(cmd + 0x890));
	W(gfx_fw_va(cmd + 0x860)); W(0x5a5a); W(gfx_fw_va(cmd)); W(0); W(gfx_fw_va(cmd + 0x748));
	W(0); W(0); W(0); W(gfx_fw_va(useq + off25 + 0x48));
	ST(0xc, 0x25252525);
	W(0x40000018);
#undef ST
#undef W


	/* USC: background state program (0x100), end of tile (0x300), clear pixel shader (0x400) */
	p = heap + SHADER;
	put64(p, 0x100, ld(0x1000017, D + 0x4c0));
	put64(p, 0x108, ld(0x600003, D + 0x640));
	put64(p, 0x110, frag_launch(0x400, 2));
	memcpy(p + 0x118, G10_STOP, 2);
	put64(p, 0x300, ld(0x800017, D));
	put64(p, 0x308, ld(0x100013, D + 0xc0));
	put64(p, 0x310, ld(0x800003, D + 0xc8));
	put64(p, 0x318, frag_launch(0x500, 3));
	memcpy(p + 0x320, G10_WAIT, 2);
	p[0x322] = 0x40;			/* jump to 0x580 */
	p[0x323] = 0xc0;
	put32(p, 0x324, 0x580);
	memcpy(p + 0x418, fmt_of(t)->store_f32, 8);
	memcpy(p + 0x420, G10_STOP, 2);
	memcpy(p + 0x500, AGC_EOT, sizeof(AGC_EOT));
	memcpy(p + 0x580, G10_STOP, 2);

	/* end-of-tile / background data block: the PBE image descriptor and state */
	p = heap + EOT_HEAP;
	put32(p, 0x14, 0xc0000000);
	put32(p, 0xc0, 0x000e0000);
	put32(p, 0xc4, 0x340);
	put64(p, 0xc8, D + 0xd0);
	put32(p, 0xd0, fmt_of(t)->sel);		/* the PBE selector */
	put32(p, 0xd4, 1);
	for (i = 0; i < 4; i++)
		put32(p, 0xd8 + 4 * i, rgba[i]);
	put32(p, 0x158, 0x3f800000);
	put32(p, 0x164, 0x3f800000);
	put32(p, 0x238, fmt_of(t)->pbe);
	put32(p, 0x498, fmt_of(t)->pbe);
	put32(p, 0x258, 0x81101);
	put32(p, 0x4c0, fmt_of(t)->bgdesc);
	put32(p, 0x4c4, 0x000007e0);
	put32(p, 0x4c8, 0x50000000);
	put32(p, 0x4cc, 0x00000201);
	put64(p, 0x640, D + 0x648);
	put32(p, 0x648, 0);
	put32(p, 0x64c, fmt_of(t)->bgstate);
	put32(p, 0x694, 1);
	put32(p, 0x698, 0x00400081);
	put32(p, 0x6dc, 0xffffffff);
	gpu_map(heap, heap_pa, D, EOT_HEAP, L1B, L2B, 1);

	/* the scanout buffer at GFX_FB_VA: L0 entry, one L2 table per 2 MiB */
	pa0 = t->fb_pa & ~(u64)(GFX_GPU_PAGE - 1);
	npages = (t->fb_pa - pa0 + 4ULL * t->stride_px * t->rows + GFX_GPU_PAGE - 1) / GFX_GPU_PAGE;
	if (!jp->target_va) {
		put32(heap, GFX_HEAP_GPU_ROOT + 4 * ((GFX_FB_VA >> 30) & 0x3ff),
		      (u32)(((heap_pa + FB_L1) >> 12) << 4) | 1);
		for (l1 = 0; l1 < (npages + 127) / 128; l1++) {
			u32 l2 = FB_L2 + 0x400 * l1;

			put64(heap, FB_L1 + 8 * (((GFX_FB_VA >> 21) & 0x1ff) + l1), (heap_pa + l2) | 3);
			for (i = 0; i < 128 && 128 * l1 + i < npages; i++)
				put64(heap, l2 + 8 * i, (pa0 + (u64)GFX_GPU_PAGE * (128 * l1 + i)) | 1);
		}
	}

	/* the spare target page (pre-filled, any stray store shows) */
	memset(heap + PBE_HEAP, 0xa5, GFX_GPU_PAGE);
	gpu_map(heap, heap_pa, data_va(PBE_PAGE), PBE_HEAP, L1B, L2B, 1);
	gpu_map(heap, heap_pa, GFX_USC_BASE, SHADER, L1A, L2A, 1);
	gpu_map(heap, heap_pa, data_va(1), BUFFER, L1B, L2B, 1);
	gpu_map(heap, heap_pa, data_va(8), 0x13c000, L1B, L2B, 1);
	gpu_map(heap, heap_pa, data_va(10), 0x144000, L1B, L2B, 1);
	gpu_map(heap, heap_pa, data_va(11), 0x124000, L1B, L2B, 1);
	gpu_map(heap, heap_pa, data_va(12), 0x128000, L1B, L2B, 1);

	/* queue, command (type 1) */
	queue(heap, GFX_RING1_ENT, 1, q, cmd, S);
	put32(heap, cmd + 0x00, 1);
	put32(heap, cmd + 0x1c, gfx_fw_va(ctx));		/* context state */
	put32(heap, ctx, gfx_fw_va(S + 0xe000));
	put32(heap, S + 0x9004, gfx_fw_va(S + 0xa000));
	put32(heap, S + 0x9008, gfx_fw_va(S + 0xf000));
	put32(heap, S + 0xa004, gfx_fw_va(S + 0xb000));
	put32(heap, cmd + 0x14, gfx_fw_va(useq));
	put32(heap, cmd + 0x18, 4 * n);
	put32(heap, cmd + 0x8d8, gfx_fw_va(misc + 0x200));
	put32(heap, cmd + 0x8dc, gfx_fw_va(misc + 0x240));
	put32(heap, cmd + 0x89c, gfx_fw_va(stamp + 8));		/* completion record */
	put32(heap, cmd + 0x8a0, 0);
	put32(heap, cmd + 0x8a4, GFX_3D_DONE_VAL);
	put32(heap, cmd + 0x8a8, 0);
	put32(heap, misc + 0x0, 1);
	put32(heap, misc + 0x4, 0);
	put_words(heap, useq, prog, n);

	/* the 3D command reads the TA's slot block and PB Info when it retires */
	put32(heap, cmd + 0x20, gfx_fw_va(slot_blk));
	put32(heap, cmd + 0x24, gfx_fw_va(pb));
	put32(heap, pb + 0xbc, gfx_fw_va(pb + 0x800));
}

void gfx_job_clear(u8 *heap, u64 heap_pa, const struct gfx_target *t, const u32 rgba[4])
{
	const struct job_params jp = { 0, 0 };

	job_ta(heap, heap_pa, t, NULL, &jp);
	job_3d(heap, heap_pa, t, rgba, &jp);
}

void gfx_job_cube(u8 *heap, u64 heap_pa, const struct gfx_target *t, const u32 rgba[4],
		  const u32 mvp[16])
{
	const struct job_params jp = { 0, 0 };

	job_ta(heap, heap_pa, t, mvp, &jp);
	job_3d(heap, heap_pa, t, rgba, &jp);
}

void gfx_job_client(u8 *heap, u64 heap_pa, const struct gfx_target *t, const u32 rgba[4],
		    u64 stream_va, u64 target_va)
{
	const struct job_params jp = { stream_va, target_va };

	job_ta(heap, heap_pa, t, NULL, &jp);
	job_3d(heap, heap_pa, t, rgba, &jp);
}

/*
 * The cube's draw (gpu-lab.py ta_draw_stream / draw_programs with
 * XD_DRAW_CUBE=1): programs in USC memory, the VDM stream with iOS's
 * draw-state words for one vec4 varying, the PPP chunks, the vertex buffer.
 */
static const s8 CUBE_FACES[6][5] = {	/* normal axis, sign, colour */
	{ 0, 1, 1, 0, 0 }, { 0, -1, 0, 1, 1 }, { 1, 1, 0, 1, 0 },
	{ 1, -1, 1, 0, 1 }, { 2, 1, 0, 0, 1 }, { 2, -1, 1, 1, 0 },
};

void gfx_cube_draw(u8 *stream, u64 stream_va, u8 *usc, u32 usc_off, const struct gfx_target *t,
		   const u32 mvp[16])
{
	static const u8 order[6] = { 0, 1, 2, 0, 2, 3 };
	static const s8 quad[4][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, 1 } };
	const u64 va0 = stream_va, ua = va0 + VERTS_PTR_OFF;
	const u32 vs_prog = usc_off + DRAW_VS_PROG, fs_prog = usc_off + DRAW_FS_PROG;
	const u32 varying = usc_off + DRAW_VARYING, vmain = usc_off + DRAW_VMAIN;
	const u32 fmain = usc_off + DRAW_FMAIN;
	u32 chunks[64], ptr_n[8], ptr_off[8], words[48];
	u32 n = 0, nw = 0, c, i, f, v, off = VERTS_OFF, tx, ty, mx, my;
	u8 *p = usc;

	mtile_dims(t, &tx, &ty, &mx, &my);

	/* programs: vertex state (iOS: load u0:u1 with opcode 0x03, launch with
	 * all register chunks and bit 36), fragment state (launch, bit 15 =
	 * varyings), the shaders, the varying block */
	put64(p, DRAW_VS_PROG, 0x03 | 2 << 21 | (ua >> 2) << 26);
	put64(p, DRAW_VS_PROG + 8, 0x1000f | 1ULL << 36 | (u64)(vmain >> 6) << 38);
	memcpy(p + DRAW_VS_PROG + 16, G10_STOP, 2);
	put64(p, DRAW_FS_PROG, 0x9051f | 0x8000 | 1ULL << 32 | (u64)(fmain >> 6) << 38);
	memcpy(p + DRAW_FS_PROG + 8, FS58, 4);
	memcpy(p + DRAW_FS_PROG + 12, G10_STOP, 2);
	memcpy(p + DRAW_VMAIN, VCUBE, sizeof(VCUBE));
	memcpy(p + DRAW_FMAIN, FCOL_ITERATE, 8);
	memcpy(p + DRAW_FMAIN + 8, PACK_F16, 8);
	memcpy(p + DRAW_FMAIN + 16, fmt_of(t)->store_f16, 8);
	memcpy(p + DRAW_FMAIN + 24, G10_STOP, 2);
	memcpy(p + DRAW_VARYING, VARYING_VEC4, 12);
	memcpy(p + DRAW_VARYING + 12, VARYING_VEC4, 12);
	memcpy(p + DRAW_VARYING + 24, VARYING_VEC4, 12);

	/* PPP chunks at stream +0x400 (each: words, then its pointer in the stream) */
#define CHUNK_BEGIN() (ptr_off[c] = 0x400 + 4 * n)
#define C(v) (chunks[n++] = (u32)(v))
	c = 0; CHUNK_BEGIN(); C(0x000c0000); C(4); C(0);				/* varyings: 4 f32 */
	ptr_n[c++] = 3; CHUNK_BEGIN();
	C(0x000000c0); C(0xffff8002); C(fs_prog | 1 << 2); C(varying); C(2);
	ptr_n[c++] = 5; CHUNK_BEGIN(); C(0x00020000); C(0x08010000);		/* OUTPUT_SEL */
	ptr_n[c++] = 2; CHUNK_BEGIN();
	C(0x0000001f); C(0x00040000); C(0x002e0f00); C(0x0e000000); C(0x002e0f00); C(0x0e000000);
	ptr_n[c++] = 6; CHUNK_BEGIN();						/* region clip, viewport */
	C(0x00000c00); C(0x80000000 | (tx - 1)); C(ty - 1);
	C(gfx_f32_ratio(t->width, 2)); C(gfx_f32_ratio(t->width, 2));
	C(gfx_f32_ratio(t->height, 2)); C(0x80000000 | gfx_f32_ratio(t->height, 2));
	C(0); C(0x3f800000);
	ptr_n[c++] = 9; CHUNK_BEGIN(); C(0x00210000); C(0x1e3ce508); C(0x4a0 | 1);	/* cull back faces */
	ptr_n[c++] = 3; CHUNK_BEGIN(); C(0x00000020); C(0);
	ptr_n[c++] = 2; CHUNK_BEGIN(); C(0x02000000); C((tx - 1) << 18 | (ty - 1)); C(0);	/* terminate */
	ptr_n[c++] = 3;
#undef C
#undef CHUNK_BEGIN

	/* VDM: barrier, vertex state (8 outputs), the PPP pointers, the index list */
#define WD(v) (words[nw++] = (u32)(v))
	WD(0x20000160); WD(0x48004000); WD(2); WD(vs_prog | 1 << 2); WD(8);
	for (i = 0; i < 7; i++) {
		u64 a = va0 + ptr_off[i];

		WD(ptr_n[i] << 8 | (u32)(a >> 32)); WD((u32)a);
	}
	WD(0x6e440600); WD(CUBE_VERTS); WD(0); WD(0); WD(0xaa);
	WD(ptr_n[7] << 8 | (u32)((va0 + ptr_off[7]) >> 32)); WD((u32)(va0 + ptr_off[7]));
	WD(0xc0000000);
#undef WD
	put_words(stream, 0, words, nw);
	put64(stream, VERTS_PTR_OFF, va0 + VERTS_OFF);
	put_words(stream, 0x400, chunks, n);

	/* the vertex buffer: the matrix, then 36 vertices (x y z, r g b a) */
	put_words(stream, off, mvp, 16);
	off += 64;
	for (f = 0; f < 6; f++) {
		int ax = CUBE_FACES[f][0], sg = CUBE_FACES[f][1];
		int u = (ax + 1) % 3, w = (ax + 2) % 3;

		for (v = 0; v < 6; v++) {
			s32 q[3];

			q[ax] = sg;
			q[u] = quad[order[v]][0] * sg;
			q[w] = quad[order[v]][1];
			for (i = 0; i < 3; i++, off += 4)
				put32(stream, off, f32_signed(q[i], 1));
			for (i = 0; i < 3; i++, off += 4)
				put32(stream, off, CUBE_FACES[f][2 + i] ? 0x3f800000 : 0);
			put32(stream, off, 0x3f800000);
			off += 4;
		}
	}
}

/*
 * Frame k >= 1 of the animation without restarting the firmware (gpu-lab.py
 * anim_frame): new matrix, the parameter manager back to frame 0's state,
 * the tiler command resubmitted with the next scheduling entry; work-ring
 * slots and indices mod 256, tokens mod 128. The caller rings the doorbell,
 * waits for GFX_TA_DONE, calls gfx_frame_3d(), rings again and waits for
 * gfx_frame_3d_done(k).
 */
void gfx_frame_ta(u8 *heap, u32 k, const u32 mvp[16])
{
	const u32 S = GFX_HEAP_SCRATCH, misc = S + 0x10000, pb = S + 0x12000, cmd = S + 0x4000;
	const u32 e = k % GFX_RING_ENTRIES, next = (k + 1) % GFX_RING_ENTRIES;

	memset(heap + S + 0xd000, 0, 0x20);
	memset(heap + S + 0x30000 + 0xd000, 0, 0x20);
	memset(heap + MTILE_HEAP, 0, 3 * GFX_GPU_PAGE);
	if (mvp)
		put_words(heap, STREAM + VERTS_OFF, mvp, 16);
	memset(heap + misc + 0x400, 0, 0x88);
	pm_slot_block(heap, misc + 0x400, data_va(13), GFX_TA_HEAP_SIZE / 0x4000);
	put32(heap, misc + 0x460, gfx_fw_va(misc + 0x500));
	put32(heap, pb + 0xc, 0xffffffff);
	put32(heap, cmd + 0x550, (0x33000033 & ~0x7f00) | (k % 128) << 8);
	put32(heap, S + 0x3000 + 4 * e, gfx_fw_va(cmd));
	put32(heap, GFX_RING0_ENT + 0x20 * e + 0x0, 0);
	put32(heap, GFX_RING0_ENT + 0x20 * e + 0x4, gfx_fw_va(S));
	put32(heap, GFX_RING0_ENT + 0x20 * e + 0x8, next);
	put32(heap, GFX_RING0_ENT + 0x20 * e + 0xc, 0);
	put32(heap, GFX_RING_IDX(0) + 0x20, next);
}

void gfx_client_frame(u8 *heap, u32 k, const struct gfx_target *t, const u32 rgba[4],
		      u64 stream_va, u64 target_va)
{
	const struct job_params jp = { stream_va, target_va };

	ta_regs(heap, t, &jp);
	d3_regs(heap, t, rgba, &jp);
	gfx_frame_ta(heap, k, NULL);
}

u32 gfx_frame_3d_done(u32 k)
{
	return (GFX_3D_DONE_VAL & ~0x7f00) | ((k + 1) % 128) << 8;
}

void gfx_frame_3d(u8 *heap, u32 k)
{
	const u32 S = GFX_HEAP_SCRATCH + 0x30000, cmd = S + 0x4000;
	const u32 e = k % GFX_RING_ENTRIES, next = (k + 1) % GFX_RING_ENTRIES;

	put32(heap, cmd + 0x8a4, gfx_frame_3d_done(k));
	put32(heap, S + 0x3000 + 4 * e, gfx_fw_va(cmd));
	put32(heap, GFX_RING1_ENT + 0x20 * e + 0x0, 1);
	put32(heap, GFX_RING1_ENT + 0x20 * e + 0x4, gfx_fw_va(S));
	put32(heap, GFX_RING1_ENT + 0x20 * e + 0x8, next);
	put32(heap, GFX_RING1_ENT + 0x20 * e + 0xc, 0);
	put32(heap, GFX_RING_IDX(1) + 0x20, next);
}

/* ---- compute (work ring 2, the CDM) ---- */

/*
 * gpu-lab.py job_compute2 + job_dispatch, at heap offset base: the queue
 * (base), its command ring (+0x3000), the type-3 command (+0x4000), its
 * scheduling entries (+0x6000), context state (+0x8000) and context chain
 * (+0x9000..), the microsequence (+0xc000; iOS's tail: op 42, op 0x18),
 * stamps (+0xd000), fence words
 * (+0xe000, +0xf000) and op 41's counter, zero words and launch records
 * (+0x10000).
 */
void gfx_compute_init(u8 *heap, u32 base, u32 ent)
{
	const u32 S = base, q = S, cmd = S + 0x4000, ctx = S + 0x8000, useq = S + 0xc000;
	const u32 stamp = S + 0xd000, misc = S + 0x10000;
	u32 prog[48], n = 0, off42;

#define W(v) (prog[n++] = (u32)(v))
#define ST(o, v) do { W(0x2000000e); W(gfx_fw_va(stamp + (o))); W(v); } while (0)
	ST(0xc, 0x11111111);
	/* op 41: CDM start (handler 0xed3a) */
	W(0x29); W(gfx_fw_va(cmd + 0x18)); W(gfx_fw_va(cmd + 0x68));
	W(gfx_fw_va(misc + 0x100));		/* +0x0c: launch records */
	W(0x5a5a);
	W(0);					/* +0x14: GPU+0x10200 bits 8+ */
	W(0); W(0);				/* +0x1c: GPU+0x10200 bits 0-5 (context) */
	W(0); W(0); W(0);
	W(gfx_fw_va(misc + 0x10));		/* +0x2c: -> 0 */
	W(0); W(0);
	W(gfx_fw_va(misc + 0x10));		/* +0x38: kill flag, 0 = run */
	W(0); W(0);				/* +0x3c: u64 sequence, below *(+0x44) */
	W(gfx_fw_va(misc));			/* +0x44: -> u64 counter (1) */
	W(0x101);				/* wait: compute done */
	ST(0, 0x44444444);
	/*
	 * op 42: CDM end (iOS's encoder 0xfffffff006b944d4; op 41's launch
	 * records, cmd+0x10, zero word, +0x34 and kill flag again, the stamp
	 * address and value, the address after the op), then op 0x18 (end of
	 * program: retires the command). The lab's op 43 (a finalize that also
	 * retires) left the next compute command consumed but never started.
	 */
	off42 = 4 * n;
	W(0x2a); W(gfx_fw_va(misc + 0x100)); W(0x5a5a); W(0); W(gfx_fw_va(misc + 0x10)); W(0);
	W(0); W(gfx_fw_va(stamp + 4)); W(0x22222222); W(gfx_fw_va(useq + off42 + 0x2c));
	W(gfx_fw_va(misc + 0x10));
	W(0x40000018);
#undef ST
#undef W

	queue(heap, ent, 2, q, cmd, S);
	put32(heap, cmd + 0x00, 3);
	put32(heap, cmd + 0x14, gfx_fw_va(ctx));		/* context state */
	put32(heap, ctx, gfx_fw_va(S + 0xe000));
	put32(heap, S + 0x9004, gfx_fw_va(S + 0xa000));
	put32(heap, S + 0x9008, gfx_fw_va(S + 0xf000));
	put32(heap, S + 0xa004, gfx_fw_va(S + 0xb000));
	put32(heap, cmd + 0x1e8, gfx_fw_va(useq));
	put32(heap, cmd + 0x1ec, 4 * n);
	put_words(heap, useq, prog, n);
	put32(heap, misc + 0x0, 1);
	put32(heap, misc + 0x4, 0);
	put32(heap, cmd + 0x26c, gfx_fw_va(stamp + 8));		/* completion record */
	put32(heap, cmd + 0x270, 0);
	put32(heap, cmd + 0x278, 0);
}

u32 gfx_compute_done(u32 k)
{
	return (0x33000033 & ~0x7f00) | (k % 128) << 8;
}

/*
 * Run k on the command: stamps cleared, the CDM block pointed at the
 * client's stream (+0: start, GPU+0x14020; +8: read pointer, GPU+0x14000,
 * also the start), the completion value for k (its bits 8-14 pick the
 * scheduling entry), the command in queue slot and ring entry k mod 256,
 * ring 2's producer index past it (as gfx_frame_ta() does for the tiler).
 */
void gfx_compute_submit(u8 *heap, u32 base, u32 ent, u32 k, u64 stream_va)
{
	const u32 S = base, cmd = S + 0x4000;
	const u32 e = k % GFX_RING_ENTRIES, next = (k + 1) % GFX_RING_ENTRIES;

	memset(heap + S + 0xd000, 0, 0x20);
	put64(heap, cmd + 0x68, stream_va);
	put64(heap, cmd + 0x70, stream_va);
	put32(heap, cmd + 0x274, gfx_compute_done(k));
	put32(heap, S + 0x3000 + 4 * e, gfx_fw_va(cmd));
	put32(heap, ent + 0x20 * e + 0x0, 2);
	put32(heap, ent + 0x20 * e + 0x4, gfx_fw_va(S));
	put32(heap, ent + 0x20 * e + 0x8, next);
	put32(heap, ent + 0x20 * e + 0xc, 0);
	put32(heap, GFX_RING_IDX(2) + 0x20, next);
}
