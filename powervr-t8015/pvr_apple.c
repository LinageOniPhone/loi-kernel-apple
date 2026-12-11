// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Apple A11 (T8015) support: the A11's GPU ("G10") runs Apple's GFX firmware
 * instead of Imagination's. Its page tables are Rogue's (16 KiB pages) and
 * its tiler and 3D pipeline take Rogue-style state, but every job goes
 * through Apple's firmware, so this file replaces pvr_fw.c and friends.
 *
 * The shape follows OrchardLinux's A10 (T8010) variant of this driver
 * (pvr_apple.c there); the A11 specifics come from x-droid's bring-up
 * (docs/GPU.md, docs/GPU-DRIVER.md) and its gfx-kf test driver, whose boot
 * sequence and self-test this file runs unchanged:
 *
 *  - the firmware runs on "gfx-kf", an A7IOP V4 coprocessor, and speaks
 *    RTKit through the V4 mailbox at coprocessor + 0x8000;
 *  - it is copied into a 1 MiB DMA window at coprocessor address 0, which
 *    is programmed in two copies (Fender and coprocessor); the coprocessor
 *    gets the AP's timebase, then the Fender run bit starts it;
 *  - after the RTKit handshake the GPU endpoints are started (init 0x20,
 *    doorbell 0x21) and the Fender is asked for power state 1;
 *  - the init data (xdroid-gfx-layout.c) goes into the window's host part
 *    and a 64 MiB heap the firmware maps; the init message names it.
 *
 * Milestone K2a: the device probes as a DRM device and the firmware is
 * initialized; with powervr.apple_selftest=1 it clears the screen, with 2
 * it keeps a cube turning (x-droid's gfx-kf self-tests, xdroid-gfx-render.c).
 * K2b: the GPU runs on powervr's page tables (the kernel VM context's root
 * for every GPU context) and the self-test's memory is mapped through
 * powervr's MMU code (powervr.apple_heap_tables=1: the lab's tables in the
 * heap, as in K2a).
 * K2c to K4n: SUBMIT_JOBS takes compute and render jobs in this driver's
 * own format (struct pvr_apple_compute, struct pvr_apple_render;
 * pvr_apple_submit_jobs() below), which Mesa's xdroid driver writes. The
 * ioctls for Imagination's firmware objects (free lists, HWRT datasets)
 * return -EOPNOTSUPP: Apple's firmware takes none.
 *
 * Nothing happens unless the driver is enabled: powervr.apple_enable=1 on
 * the kernel command line when it is built in; the out-of-tree module
 * (PVR_T8015_MODULE) is named powervr_t8015, so there it is
 * powervr_t8015.apple_enable=1, or apple_enable=1 to insmod. The other
 * parameters named powervr.* in this file follow the same rule.
 * The gfx-kf test driver (xdroid_gfx_kf.enable=1) drives the same hardware:
 * enable one of the two.
 */

#include "pvr_apple.h"
#include "pvr_context.h"
#include "pvr_device.h"
#include "pvr_drv.h"
#include "pvr_sync.h"
#include "pvr_power.h"
#include "pvr_vm.h"

#include <drm/drm_print.h>
#include <drm/gpu_scheduler.h>
#include <linux/dma-fence.h>
#include <linux/delay.h>
#include <linux/devfreq.h>
#include <linux/devfreq_cooling.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/pm_runtime.h>
#include <linux/refcount.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/uaccess.h>
#include <linux/version.h>

#include <asm/arch_timer.h>

#include <uapi/drm/pvr_drm.h>

#include "xdroid-gfx-layout.h"
#include "xdroid-gfx-render.h"

/* Coprocessor ("iop"): firmware window, timebase (iOS AppleA7IOPV4) */
#define IOP_WINDOW		0x0008	/* 6 fields, 8-byte stride */
#define IOP_WINDOW_ENABLE	0x0038
#define IOP_TIMEBASE_CTRL	0x080c
#define IOP_TIMEBASE_SYNC	BIT(1)
#define IOP_TIMEBASE_LO		0x10030
#define IOP_TIMEBASE_HI		0x10038

/* Fender: power state, window copy, run bit (iOS AppleA7IOPV4GFX) */
#define FENDER_POWER_STATE	0x1000
#define FENDER_POWER_STATE_MASK	0x1f
#define FENDER_POWER_REQUEST	0x10	/* | target state */
#define FENDER_WINDOW		0x200c	/* 6 fields, 4-byte stride */
#define FENDER_RUN		0x2048
#define FENDER_RUN_ENABLE	BIT(0)

/* GPU endpoints */
#define EP_AGX_INIT		0x20
#define EP_AGX_DOORBELL		0x21
/* what the firmware sends on EP_AGX_INIT after completed commands */
#define MSG_AGX_DONE		0x0042000000000000ULL

#define APPLE_FW_RUNTIME	0x8f000		/* image + firmware runtime data */
#define APPLE_HEAP_SIZE		SZ_64M

/* T+0xb188: set to 1 by the firmware's main task once it took the init data */
#define HEAP_T_INIT_DONE	(GFX_HEAP_T + 0xb188)
/* X+0x69c8: the firmware's count of commands in flight (per priority: u16 at X+0x69d4) */
#define HEAP_X_INFLIGHT		(GFX_HEAP_X + 0x69c8)

struct pvr_apple {
	struct pvr_device *pvr_dev;
	struct device *dev;
	void __iomem *iop;
	void __iomem *fender;
	struct apple_rtkit *rtk;

	void *win;
	dma_addr_t win_dma;
	size_t win_next;	/* RTKit buffers are carved after the image */
	const void *fw_image;	/* the firmware image, for a restart (pvr_apple_restart()) */
	size_t fw_size;
	void *heap;
	dma_addr_t heap_dma;

	struct mutex vm_lock;	/* vm_root and the GPU MMU's roots */
	dma_addr_t vm_root;	/* the page tables every GPU context runs on */

	bool booted;		/* firmware running, Fender state 1: GPU registers powered */
	bool initialized;	/* init data taken; holds a runtime PM reference */
	atomic_t done_msgs;	/* MSG_AGX_DONE received */
	u32 events;		/* firmware events expected so far, one per retired command */

	struct gfx_target target;	/* self-test */
	struct task_struct *cube;

	/* the self-test's GPU mappings in the kernel VM context, for unmapping */
	struct pvr_apple_run {
		u64 va, pa, size;
		u32 flags;
	} runs[32];
	unsigned int nruns;
	u32 next_frame;		/* the next frame's ring entry (frame 0: the init's job) */
	u32 next_compute;	/* the next compute run (ring 2 entry, scheduling entry) */

	/* the driver's pages every client VM maps (a client job's mappings, no scanout) */
	struct pvr_apple_run reserved[32];
	unsigned int nreserved;

	/* the scheduler for client contexts' render jobs (K2c-4) */
	struct drm_gpu_scheduler sched;
	bool sched_ready;
	spinlock_t fence_lock;
	u64 fence_ctx;
	u64 fence_seqno;

	struct mutex job_lock;	/* the jobs in the heap, the rings, next_frame/compute */
	bool base_job;		/* a kernel job ran: its structures are in the heap */
	void *own_target;	/* that job's target without a self-test (64x64) */
	dma_addr_t own_target_dma;
	bool wedged;		/* no more jobs: the firmware could not be restarted
				 * after a job that did not complete, or not woken,
				 * or the device is shut down */
	/*
	 * The GPU's performance states (Fender + 0x1000, as on the A10,
	 * Orchard's power-display.md): 1 is the slowest, perf_max the fastest.
	 * m1n1 fills the GPU node's operating-points-v2 table from the Apple
	 * device tree's sgx perf-states (kboot_gpu.c), opp-level being the
	 * state; without a table only state 1 is known.
	 */
	u32 perf_max;
	u32 perf_mhz[16];
	u32 perf_state;		/* the state requested, while booted */
	/*
	 * Scaling with the load (apple_perf_state 0), as Orchard's A10 driver
	 * does: devfreq's simple_ondemand governor picks an OPP every 20 ms
	 * from the time jobs ran (busy_ns, busy_since while one runs, under
	 * busy_lock); its level is the state. perf_want: the one it picked,
	 * which a firmware restart comes back in.
	 */
	struct devfreq *devfreq;
	struct thermal_cooling_device *cooling;	/* thermal zones cap devfreq's choice */
	u32 perf_want;
	spinlock_t busy_lock;
	ktime_t busy_since;
	u64 busy_ns;
	ktime_t stat_since;
	/*
	 * Powered down while idle (apple_idle_off_ms, docs/POWER.md): after
	 * that long without a job the firmware is stopped as for a restart
	 * and the runtime PM reference is dropped, so the GFX power domain
	 * goes off; the next job boots it again (pvr_apple_wake()). Under
	 * job_lock. rpm_dropped: the reference taken at init is not held.
	 */
	struct delayed_work idle_work;
	unsigned long last_job;	/* jiffies at the end of the last job */
	bool asleep;
	bool rpm_dropped;
	bool sys_suspended;	/* system sleep: no wake until resume */
};

static bool pvr_apple_enable = true;
module_param_named(apple_enable, pvr_apple_enable, bool, 0400);
MODULE_PARM_DESC(apple_enable,
		 "Apple A11: start the GPU firmware at probe (default true; pass apple_enable=0 to disable)");

static unsigned int pvr_apple_selftest;
module_param_named(apple_selftest, pvr_apple_selftest, uint, 0400);
MODULE_PARM_DESC(apple_selftest,
		 "Apple A11 bring-up: after firmware init, 1 = clear the screen, 2 = endless rotating cube, 3 = GPU VM switch probe, then the cube");

/*
 * How long a job may take before it counts as hung: dEQP's flush_finish
 * cases render for over a second on purpose, and a heavy frame may too.
 */
static unsigned int pvr_apple_job_timeout_ms = 5000;
module_param_named(apple_job_timeout_ms, pvr_apple_job_timeout_ms, uint, 0644);
MODULE_PARM_DESC(apple_job_timeout_ms,
		 "Apple A11: milliseconds a GPU job may run before the firmware is restarted (default 5000)");

/*
 * The performance state: 0 (default) scales it with the GPU's load
 * (devfreq, from the GPU's table), 1 (the slowest) up to the highest state
 * of the table fixes it. Without a table only state 1. Writable at
 * runtime: the firmware takes a change between jobs.
 */
static unsigned int pvr_apple_perf_state;
static struct pvr_apple *pvr_apple_the_gpu;	/* one GPU, for the parameter */
static DEFINE_MUTEX(pvr_apple_perf_lock);
static int pvr_apple_set_perf_state(struct pvr_apple *apple, u32 state);
static void pvr_apple_idle_fn(struct work_struct *work);
static void pvr_apple_idle_arm(struct pvr_apple *apple);

static int pvr_apple_perf_state_set(const char *val, const struct kernel_param *kp)
{
	unsigned int state;
	int err = kstrtouint(val, 0, &state);

	if (err)
		return err;
	mutex_lock(&pvr_apple_perf_lock);
	if (pvr_apple_the_gpu && state > max(pvr_apple_the_gpu->perf_max, 1u))
		err = -ERANGE;
	else if (pvr_apple_the_gpu)	/* 0: back to what the scaling picked */
		err = pvr_apple_set_perf_state(pvr_apple_the_gpu,
					       state ? state : pvr_apple_the_gpu->perf_want);
	if (!err)
		pvr_apple_perf_state = state;
	mutex_unlock(&pvr_apple_perf_lock);
	return err;
}

static const struct kernel_param_ops pvr_apple_perf_state_ops = {
	.set = pvr_apple_perf_state_set,
	.get = param_get_uint,
};
module_param_cb(apple_perf_state, &pvr_apple_perf_state_ops, &pvr_apple_perf_state, 0644);
MODULE_PARM_DESC(apple_perf_state,
		 "Apple A11: GPU performance state: 0 (default) scales it with the load, 1 (slowest) up to the highest in the GPU's table (from m1n1) fixes it");

/*
 * Idle power-off: milliseconds without a GPU job before the firmware is
 * stopped and the GFX power domain released; 0 keeps the GPU on. A wake
 * boots the firmware again (12 ms on the phone, apple_wake_us), so the
 * delay is long against a frame. iOS powers the GPU core off after 40 ms
 * idle with the firmware left running: the firmware does it, configured
 * by the kext (gpu-fender-idle-off-delay-ms), presumably through the init
 * data; those fields are not known yet (docs/POWER.md).
 */
static unsigned int pvr_apple_idle_off_ms = 1000;
module_param_named(apple_idle_off_ms, pvr_apple_idle_off_ms, uint, 0644);
MODULE_PARM_DESC(apple_idle_off_ms,
		 "Apple A11: power the GPU down after this many milliseconds without a job (default 1000, 0 = never)");

/* what the idle power-off did, for measurements */
static unsigned int pvr_apple_sleeps, pvr_apple_wakes, pvr_apple_wake_us;
module_param_named(apple_sleeps, pvr_apple_sleeps, uint, 0444);
MODULE_PARM_DESC(apple_sleeps, "Apple A11: times the GPU was powered down while idle");
module_param_named(apple_wakes, pvr_apple_wakes, uint, 0444);
MODULE_PARM_DESC(apple_wakes, "Apple A11: times the GPU firmware was booted again for a job");
module_param_named(apple_wake_us, pvr_apple_wake_us, uint, 0444);
MODULE_PARM_DESC(apple_wake_us, "Apple A11: microseconds the last wake took (domain, firmware boot, init, first job)");

static bool pvr_apple_heap_tables;
module_param_named(apple_heap_tables, pvr_apple_heap_tables, bool, 0400);
MODULE_PARM_DESC(apple_heap_tables,
		 "Apple A11 bring-up: GPU page tables in the firmware heap, as x-droid's lab builds them, instead of powervr's");

static int pvr_apple_shmem_setup(void *cookie, struct apple_rtkit_shmem *bfr)
{
	struct pvr_apple *apple = cookie;
	size_t size = ALIGN(bfr->size, SZ_16K);

	if (bfr->iova) {
		/* Firmware-chosen address: must lie inside the window */
		if (bfr->iova + bfr->size > GFX_WIN_SIZE)
			return -EINVAL;
		bfr->buffer = apple->win + bfr->iova;
		bfr->is_mapped = true;
		return 0;
	}
	if (apple->win_next + size > GFX_WIN_INIT)
		return -ENOMEM;
	bfr->iova = apple->win_next;
	bfr->buffer = apple->win + apple->win_next;
	apple->win_next += size;
	return 0;
}

static void pvr_apple_shmem_destroy(void *cookie, struct apple_rtkit_shmem *bfr)
{
	/* Carved from the window, which lives as long as the device */
}

static void pvr_apple_recv_message(void *cookie, u8 endpoint, u64 message)
{
	struct pvr_apple *apple = cookie;

	/* One per completed command (or several): counted, not logged */
	if (endpoint == EP_AGX_INIT && message == MSG_AGX_DONE) {
		atomic_inc(&apple->done_msgs);
		return;
	}
	dev_info_ratelimited(apple->dev, "firmware endpoint %#x message %#018llx\n", endpoint,
			     message);
}

static void pvr_apple_crashed(void *cookie, const void *crashlog, size_t size)
{
	struct pvr_apple *apple = cookie;

	dev_err(apple->dev, "GFX firmware crashed (%zu byte crashlog)\n", size);
	if (crashlog)
		print_hex_dump(KERN_ERR, "crashlog: ", DUMP_PREFIX_OFFSET, 16, 4, crashlog,
			       min_t(size_t, size, 1024), true);
}

static const struct apple_rtkit_ops pvr_apple_rtkit_ops = {
	.crashed = pvr_apple_crashed,
	.recv_message = pvr_apple_recv_message,
	.shmem_setup = pvr_apple_shmem_setup,
	.shmem_destroy = pvr_apple_shmem_destroy,
};

/* Both copies of the window: Fender with a 4-byte, coprocessor with an 8-byte stride. */
static void pvr_apple_set_window(struct pvr_apple *apple)
{
	const u32 fields[] = {
		lower_32_bits(apple->win_dma), upper_32_bits(apple->win_dma),
		0, 0, GFX_WIN_SIZE, 0,
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(fields); i++) {
		writel(fields[i], apple->fender + FENDER_WINDOW + 4 * i);
		writel(fields[i], apple->iop + IOP_WINDOW + 8 * i);
	}
	writel(1, apple->iop + IOP_WINDOW_ENABLE);
}

/* iOS AppleA7IOPV4 (force-timebase-sync): hand the coprocessor the AP's time. */
static void pvr_apple_sync_timebase(struct pvr_apple *apple)
{
	u32 ctrl = readl(apple->iop + IOP_TIMEBASE_CTRL);
	u64 now;

	writel(ctrl & ~IOP_TIMEBASE_SYNC, apple->iop + IOP_TIMEBASE_CTRL);
	now = __arch_counter_get_cntvct();
	writel(lower_32_bits(now), apple->iop + IOP_TIMEBASE_LO);
	writel(upper_32_bits(now), apple->iop + IOP_TIMEBASE_HI);
	writel(ctrl | IOP_TIMEBASE_SYNC, apple->iop + IOP_TIMEBASE_CTRL);
}

static void pvr_apple_stop(struct pvr_apple *apple)
{
	writel(readl(apple->fender + FENDER_RUN) & ~FENDER_RUN_ENABLE, apple->fender + FENDER_RUN);
}

/*
 * devm: a probe that failed after the boot, or the device going away,
 * leaves no coprocessor running. Only while booted: every stop
 * (pvr_apple_fw_stop()) clears booted and the run bit, and after one the
 * GFX power domain may be off (idle power-down, 0070), where the Fender
 * read here is an SError. rmmod of a module that had powered the GPU
 * down panicked here (2026-11-28).
 */
static void pvr_apple_stop_action(void *data)
{
	struct pvr_apple *apple = data;

	if (apple->booted)
		pvr_apple_stop(apple);
}

static int pvr_apple_request_power_state(struct pvr_apple *apple, u32 state)
{
	u32 val;
	int err;

	writel(FENDER_POWER_REQUEST | state, apple->fender + FENDER_POWER_STATE);
	err = readl_poll_timeout(apple->fender + FENDER_POWER_STATE, val,
				 (val & FENDER_POWER_STATE_MASK) == state, 100, 100000);
	if (err)
		dev_err(apple->dev, "Fender power state %u not reached (%#x)\n", state, val);
	return err;
}

static void pvr_apple_forget_action(void *data)
{
	mutex_lock(&pvr_apple_perf_lock);
	if (pvr_apple_the_gpu == data)
		pvr_apple_the_gpu = NULL;
	mutex_unlock(&pvr_apple_perf_lock);
}

/* The table m1n1 filled from the Apple device tree (see struct pvr_apple). */
static void pvr_apple_read_perf_states(struct pvr_apple *apple)
{
	struct device_node *opps = of_parse_phandle(apple->dev->of_node, "operating-points-v2", 0);
	struct device_node *opp;
	u32 n = 0;

	if (opps) {
		for_each_available_child_of_node(opps, opp) {
			u32 level;
			u64 hz;

			if (of_property_read_u32(opp, "opp-level", &level) || !level ||
			    level >= ARRAY_SIZE(apple->perf_mhz) ||
			    of_property_read_u64(opp, "opp-hz", &hz))
				continue;
			apple->perf_mhz[level] = div_u64(hz, 1000000);
			apple->perf_max = max(apple->perf_max, level);
			n++;
		}
		of_node_put(opps);
	}
	if (!n) {
		dev_info(apple->dev, "no performance-state table (m1n1 fills it from the Apple device tree): state 1 only\n");
		return;
	}
	dev_info(apple->dev, "%u performance states from m1n1, state 1 at %u MHz, state %u at %u MHz\n",
		 n, apple->perf_mhz[1], apple->perf_max, apple->perf_mhz[apple->perf_max]);
}

/*
 * Request a performance state (0 meaning 1) while the firmware runs,
 * between jobs. Caller holds pvr_apple_perf_lock.
 */
static int pvr_apple_set_perf_state(struct pvr_apple *apple, u32 state)
{
	int err = 0;

	state = max(state, 1u);
	mutex_lock(&apple->job_lock);
	if (apple->booted && state != apple->perf_state) {
		err = pvr_apple_request_power_state(apple, state);
		if (!err) {
			apple->perf_state = state;
			/* devfreq changes it many times a second: debug only */
			dev_dbg(apple->dev, "performance state %u (%u MHz)\n", state,
				apple->perf_mhz[state]);
		}
	}
	mutex_unlock(&apple->job_lock);
	return err;
}

/* the time jobs run, for the scaling: around each render and compute job */
static void pvr_apple_busy_begin(struct pvr_apple *apple)
{
	unsigned long flags;

	spin_lock_irqsave(&apple->busy_lock, flags);
	apple->busy_since = ktime_get();
	spin_unlock_irqrestore(&apple->busy_lock, flags);
}

static void pvr_apple_busy_end(struct pvr_apple *apple)
{
	unsigned long flags;

	spin_lock_irqsave(&apple->busy_lock, flags);
	if (apple->busy_since)
		apple->busy_ns += ktime_to_ns(ktime_sub(ktime_get(), apple->busy_since));
	apple->busy_since = 0;
	spin_unlock_irqrestore(&apple->busy_lock, flags);
}

/* devfreq: the OPP's level is the state; a fixed apple_perf_state wins */
static int pvr_apple_devfreq_target(struct device *dev, unsigned long *freq, u32 flags)
{
	struct dev_pm_opp *opp = devfreq_recommended_opp(dev, freq, flags);
	u32 level;
	int err = 0;

	if (IS_ERR(opp))
		return PTR_ERR(opp);
	level = dev_pm_opp_get_level(opp);
	*freq = dev_pm_opp_get_freq(opp);
	dev_pm_opp_put(opp);

	mutex_lock(&pvr_apple_perf_lock);
	if (pvr_apple_the_gpu && pvr_apple_the_gpu->dev == dev &&
	    level >= 1 && level <= pvr_apple_the_gpu->perf_max) {
		pvr_apple_the_gpu->perf_want = level;
		if (!pvr_apple_perf_state)
			err = pvr_apple_set_perf_state(pvr_apple_the_gpu, level);
	}
	mutex_unlock(&pvr_apple_perf_lock);
	return err;
}

static int pvr_apple_devfreq_status(struct device *dev, struct devfreq_dev_status *status)
{
	struct pvr_apple *apple = pvr_apple_the_gpu;
	ktime_t now = ktime_get();
	unsigned long flags;
	u64 busy = 0;

	if (!apple || apple->dev != dev)
		return -ENODEV;
	spin_lock_irqsave(&apple->busy_lock, flags);
	busy = apple->busy_ns;
	if (apple->busy_since) {
		busy += ktime_to_ns(ktime_sub(now, apple->busy_since));
		apple->busy_since = now;
	}
	apple->busy_ns = 0;
	spin_unlock_irqrestore(&apple->busy_lock, flags);

	status->busy_time = busy;
	status->total_time = ktime_to_ns(ktime_sub(now, apple->stat_since));
	apple->stat_since = now;
	status->current_frequency = apple->devfreq ? apple->devfreq->previous_freq : 0;
	return 0;
}

static struct devfreq_simple_ondemand_data pvr_apple_ondemand = {
	/* a frame must finish well inside 16.7 ms: fast early (Orchard's A10 values) */
	.upthreshold = 40,
	.downdifferential = 10,
};

static void pvr_apple_cooling_remove(void *cooling)
{
	devfreq_cooling_unregister(cooling);
}

/* Scale the clock once the firmware runs and its first job went through. */
static void pvr_apple_devfreq_start(struct pvr_apple *apple)
{
	static struct devfreq_dev_profile profile = {
		.polling_ms = 20,
		.target = pvr_apple_devfreq_target,
		.get_dev_status = pvr_apple_devfreq_status,
	};
	unsigned long freq = 0;
	struct dev_pm_opp *opp;

	if (apple->devfreq || !apple->perf_max || dev_pm_opp_get_opp_count(apple->dev) <= 0)
		return;
	opp = dev_pm_opp_find_freq_ceil(apple->dev, &freq);	/* the slowest: state 1 */
	if (IS_ERR(opp))
		return;
	dev_pm_opp_put(opp);
	profile.initial_freq = freq;
	apple->perf_want = 1;
	apple->stat_since = ktime_get();
	apple->devfreq = devm_devfreq_add_device(apple->dev, &profile, DEVFREQ_GOV_SIMPLE_ONDEMAND,
						 &pvr_apple_ondemand);
	if (IS_ERR(apple->devfreq)) {
		dev_warn(apple->dev, "no GPU frequency scaling: %pe\n", apple->devfreq);
		apple->devfreq = NULL;
		return;
	}
	dev_info(apple->dev, "GPU frequency scaling with the load (apple_perf_state 0)\n");

	/*
	 * A cooling device for the thermal zones that name the GPU node (the
	 * D221's battery and SoC zones, docs/POWER.md): its state caps the
	 * frequency devfreq may pick, through a PM QoS request. Removed before
	 * devfreq (devm, in reverse order).
	 */
	if (!IS_ENABLED(CONFIG_DEVFREQ_THERMAL))
		return;
	apple->cooling = of_devfreq_cooling_register(apple->dev->of_node, apple->devfreq);
	if (IS_ERR(apple->cooling)) {
		dev_warn(apple->dev, "no GPU cooling device: %pe\n", apple->cooling);
		apple->cooling = NULL;
		return;
	}
	if (devm_add_action_or_reset(apple->dev, pvr_apple_cooling_remove, apple->cooling))
		apple->cooling = NULL;
}

static int pvr_apple_power_init(struct pvr_device *pvr_dev)
{
	struct device *dev = from_pvr_device(pvr_dev)->dev;
	struct platform_device *pdev = to_platform_device(dev);
	const struct firmware *fw;
	struct pvr_apple *apple;
	struct resource *res;
	const char *name;
	int err;

	if (!pvr_apple_enable) {
		dev_info(dev, "Apple GPU not started (boot with " KBUILD_MODNAME
			 ".apple_enable=1)\n");
		return -ENODEV;
	}

	apple = devm_kzalloc(dev, sizeof(*apple), GFP_KERNEL);
	if (!apple)
		return -ENOMEM;
	apple->pvr_dev = pvr_dev;
	apple->dev = dev;
	atomic_set(&apple->done_msgs, 0);
	pvr_dev->apple = apple;
	err = devm_mutex_init(dev, &apple->vm_lock);
	if (!err)
		err = devm_mutex_init(dev, &apple->job_lock);
	if (err)
		return err;
	spin_lock_init(&apple->fence_lock);
	spin_lock_init(&apple->busy_lock);
	INIT_DELAYED_WORK(&apple->idle_work, pvr_apple_idle_fn);

	/*
	 * Mapped without claiming it: the mailbox claims its part (+0x8000).
	 * Orchard's t8015.dtsi lists only 0x4000 bytes for iop, while timebase
	 * sync writes IOP_TIMEBASE_{LO,HI} at +0x10030/+0x10038; map at least
	 * 0x20000 (SZ_128K) so both DT layouts work.
	 */
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "iop");
	if (!res)
		return dev_err_probe(dev, -EINVAL, "no iop registers\n");
	apple->iop = devm_ioremap(dev, res->start,
				  max_t(resource_size_t, resource_size(res), SZ_128K));
	if (!apple->iop)
		return -ENOMEM;
	apple->fender = devm_platform_ioremap_resource_byname(pdev, "fender");
	if (IS_ERR(apple->fender))
		return PTR_ERR(apple->fender);
	pvr_apple_read_perf_states(apple);
	/* the same table for devfreq (pvr_apple_devfreq_start()) */
	if (apple->perf_max && devm_pm_opp_of_add_table(dev))
		dev_warn(dev, "the performance-state table is not usable for scaling\n");

	/* The firmware addresses host memory physically through its own MMU. */
	err = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(40));
	if (err)
		return dev_err_probe(dev, err, "no 40-bit DMA\n");
	apple->win = dmam_alloc_coherent(dev, GFX_WIN_SIZE, &apple->win_dma, GFP_KERNEL);
	apple->heap = dmam_alloc_coherent(dev, APPLE_HEAP_SIZE, &apple->heap_dma, GFP_KERNEL);
	apple->own_target = dmam_alloc_coherent(dev, SZ_16K, &apple->own_target_dma, GFP_KERNEL);
	if (!apple->win || !apple->heap || !apple->own_target)
		return dev_err_probe(dev, -ENOMEM, "no firmware window or heap (cma= too small?)\n");
	if (!IS_ALIGNED(apple->win_dma, SZ_16K) || !IS_ALIGNED(apple->heap_dma, SZ_16K) ||
	    !IS_ALIGNED(apple->own_target_dma, SZ_16K))
		return dev_err_probe(dev, -EINVAL, "window %pad, heap %pad or target %pad not 16 KiB aligned\n",
				     &apple->win_dma, &apple->heap_dma, &apple->own_target_dma);

	err = of_property_read_string(dev->of_node, "firmware-name", &name);
	if (err)
		return dev_err_probe(dev, err, "no firmware-name\n");
	err = request_firmware(&fw, name, dev);
	if (err)
		return dev_err_probe(dev, err, "cannot load %s\n", name);
	if (fw->size > APPLE_FW_RUNTIME) {
		release_firmware(fw);
		return dev_err_probe(dev, -EINVAL, "%s too large (%zu bytes)\n", name, fw->size);
	}
	memset(apple->win, 0, GFX_WIN_SIZE);
	memcpy(apple->win, fw->data, fw->size);
	apple->win_next = ALIGN(APPLE_FW_RUNTIME, SZ_16K);
	/* a restart boots the coprocessor from a clean image again */
	apple->fw_image = devm_kmemdup(dev, fw->data, fw->size, GFP_KERNEL);
	apple->fw_size = apple->fw_image ? fw->size : 0;
	dev_info(dev, "%s (%zu bytes) in window %pad, heap %pad\n", name, fw->size,
		 &apple->win_dma, &apple->heap_dma);
	release_firmware(fw);

	/* The mailbox first: the firmware talks as soon as it runs */
	apple->rtk = devm_apple_rtkit_init(dev, apple, NULL, 0, &pvr_apple_rtkit_ops);
	if (IS_ERR(apple->rtk))
		return dev_err_probe(dev, PTR_ERR(apple->rtk), "RTKit init failed\n");

	err = devm_add_action(dev, pvr_apple_stop_action, apple);
	if (err)
		return err;
	mutex_lock(&pvr_apple_perf_lock);
	pvr_apple_the_gpu = apple;
	mutex_unlock(&pvr_apple_perf_lock);
	return devm_add_action_or_reset(dev, pvr_apple_forget_action, apple);
}

static int pvr_apple_power_on(struct pvr_device *pvr_dev)
{
	struct pvr_apple *apple = pvr_dev->apple;
	u32 state;
	int err;

	if (apple->booted)
		return 0;

	pvr_apple_set_window(apple);
	pvr_apple_sync_timebase(apple);
	writel(readl(apple->fender + FENDER_RUN) | FENDER_RUN_ENABLE, apple->fender + FENDER_RUN);

	err = apple_rtkit_boot(apple->rtk);
	if (err) {
		dev_err(apple->dev, "GFX firmware boot failed: %d\n", err);
		goto err_stop;
	}
	err = apple_rtkit_start_ep(apple->rtk, EP_AGX_INIT);
	if (!err)
		err = apple_rtkit_start_ep(apple->rtk, EP_AGX_DOORBELL);
	/* a fixed state, if the table has it; else what the scaling picked (a
	 * restart), else the slowest */
	state = pvr_apple_perf_state ? pvr_apple_perf_state : apple->perf_want;
	if (state < 1 || state > max(apple->perf_max, 1u))
		state = 1;
	if (!err)
		err = pvr_apple_request_power_state(apple, state);
	if (err)
		goto err_shutdown;

	/* every wake from idle boots it too: logged once */
	if (apple->initialized)
		dev_dbg(apple->dev, "GFX firmware running, Fender power state %u\n", state);
	else
		dev_info(apple->dev, "GFX firmware running, Fender power state %u\n", state);
	apple->perf_state = state;
	apple->booted = true;
	return 0;

err_shutdown:
	apple_rtkit_shutdown(apple->rtk);
err_stop:
	pvr_apple_stop(apple);
	return err;
}

/*
 * Runtime resume: before init (probe) the firmware boots here. Once it was
 * initialized, the GFX domain is simply on again: the firmware boots with
 * its init data on the next job (pvr_apple_wake()), which takes this
 * resume first.
 */
static int pvr_apple_power_on_op(struct pvr_device *pvr_dev)
{
	if (pvr_dev->apple->initialized)
		return 0;
	return pvr_apple_power_on(pvr_dev);
}

static int pvr_apple_power_off(struct pvr_device *pvr_dev)
{
	/*
	 * Runtime suspend: the firmware is already stopped. The runtime PM
	 * reference is dropped only after pvr_apple_fw_stop() (idle power-off,
	 * system sleep, pvr_apple_fw_fini()), and the domain goes off after
	 * this returns.
	 */
	return 0;
}

const struct pvr_power_sequence_ops pvr_power_sequence_ops_apple = {
	.init = pvr_apple_power_init,
	.power_on = pvr_apple_power_on_op,
	.power_off = pvr_apple_power_off,
};

/* GPU MMU fault registers (GPU.md; the firmware programs the roots with fw 0x19abe) */
#define GPU_MMU_FAULT_PENDING	0x17018
#define GPU_MMU_FAULT_STATUS	0x17028
#define GPU_MMU_FAULT_INFO	0x17040		/* 64-bit: valid, type, unit, context, address */

/*
 * How long a GPU MMU fault must persist, with the job's stamp still
 * missing, before the job counts as failed. A real fault stays (K4k's
 * reproducer: pending 1, status 0x80001, info valid until the restart).
 * Under a long dEQP-GLES3 run the pending bit came up once for a few
 * milliseconds with no fault record (status 0x1, info not valid at the
 * restart) and a job that would have completed was failed (2026-11-28).
 */
#define APPLE_FAULT_GRACE_US	50000

/*
 * A fault the GPU MMU holds now: pending (0x17018 bit 0) with a valid
 * fault record (0x17040 bit 0, the bit iOS's fault decoder
 * 0xfffffff006b92e48 tests; it reads nothing else to decide) and the
 * status's fault bit (0x17028 bit 19: 0x80001 with every fault seen, 0x1
 * after clean runs, GPU.md). Bit 0 of the status is set in both.
 */
static bool pvr_apple_mmu_faulted(struct pvr_apple *apple)
{
	struct pvr_device *pvr_dev = apple->pvr_dev;

	return (pvr_cr_read32(pvr_dev, GPU_MMU_FAULT_PENDING) & 1) &&
	       (pvr_cr_read32(pvr_dev, GPU_MMU_FAULT_INFO) & 1) &&
	       (pvr_cr_read32(pvr_dev, GPU_MMU_FAULT_STATUS) & BIT(19));
}

/*
 * Poll a heap word (coherent memory the firmware writes) for a value: a
 * job's completion stamp, or the firmware's init flag. A job ends early,
 * as iOS's restart reasons "firmware assert" and "BIF page fault" do
 * (AGXG10P's GPU restart report), when the firmware crashed (-ETIMEDOUT:
 * it will not complete) or when the GPU MMU holds a fault
 * (pvr_apple_mmu_faulted()) that came up during the wait and is still
 * there APPLE_FAULT_GRACE_US later with the stamp missing (-EFAULT); a
 * fault that went away in between is forgotten. Otherwise a stuck job ran
 * into the full timeout first (5 s, then the restart's), and every other
 * client waited that long. A fault already there when the wait starts is
 * left to the timeout: only a new one counts. Both checks start after
 * 2 ms, so short jobs never see them.
 */
static int pvr_apple_wait_word(struct pvr_apple *apple, u32 off, u32 val, s64 *us)
{
	ktime_t start = ktime_get();
	bool fault_seen = !apple->booted || pvr_apple_mmu_faulted(apple);
	s64 fault_at = -1;
	u32 now;

	while ((now = READ_ONCE(*(u32 *)(apple->heap + off))) != val) {
		s64 waited = ktime_us_delta(ktime_get(), start);

		if (waited > (s64)max(pvr_apple_job_timeout_ms, 1000u) * USEC_PER_MSEC) {
			dev_err(apple->dev, "heap %#x = %#x, waited for %#x\n", off, now, val);
			return -ETIMEDOUT;
		}
		if (waited >= 2000 && apple_rtkit_is_crashed(apple->rtk)) {
			dev_err(apple->dev, "heap %#x = %#x, waited for %#x: the firmware crashed\n",
				off, now, val);
			return -ETIMEDOUT;
		}
		if (waited >= 2000 && !fault_seen && fault_at < 0 && pvr_apple_mmu_faulted(apple))
			fault_at = waited;
		if (fault_at >= 0 && waited - fault_at > APPLE_FAULT_GRACE_US) {
			if (!pvr_apple_mmu_faulted(apple)) {
				dev_dbg(apple->dev, "GPU MMU fault at %lld us went away\n", fault_at);
				fault_at = -1;
			} else {
				dev_err(apple->dev, "heap %#x = %#x, waited for %#x: GPU MMU fault after %lld us\n",
					off, now, val, fault_at);
				return -EFAULT;
			}
		}
		/* short jobs answer within microseconds; long ones need no fast polling */
		if (waited < 2000)
			usleep_range(20, 50);
		else
			usleep_range(200, 500);
	}
	rmb();
	*us = ktime_us_delta(ktime_get(), start);
	return 0;
}

/*
 * The firmware writes a command's stamp before it retires the command and
 * posts an event to the host after the retirement (OrchardLinux's A10
 * driver, "rule 4"). A command dispatched in between drops out of the
 * firmware's in-flight accounting: with the cube, X+0x69c8 grew by about
 * 42 a second until the per-priority u16 wrapped after 26 minutes and the
 * firmware panicked "Underflow of perpriority_inflight_commands[0]". So
 * after a command's stamp, wait for its event too, then acknowledge the
 * events (with its 256-entry ring full the firmware takes no more work).
 */
static int pvr_apple_wait_retired(struct pvr_apple *apple)
{
	u8 want = ++apple->events;
	ktime_t start = ktime_get();
	u32 prod;

	while ((s8)((u8)(prod = READ_ONCE(*(u32 *)(apple->heap + GFX_EVENT_IDX + 0x20))) - want) < 0) {
		if (ktime_us_delta(ktime_get(), start) > USEC_PER_SEC) {
			dev_err(apple->dev, "no firmware event %u after the stamp (producer %#x)\n",
				apple->events, prod);
			return -ETIMEDOUT;
		}
		usleep_range(20, 50);
	}
	WRITE_ONCE(*(u32 *)(apple->heap + GFX_EVENT_IDX), prod);
	return 0;
}

static int pvr_apple_doorbell(struct pvr_apple *apple)
{
	wmb();
	return apple_rtkit_send_message(apple->rtk, EP_AGX_DOORBELL, GFX_DOORBELL, NULL, false);
}

/* The self-test's target: the device tree's simple-framebuffer (m1n1's, x2r10g10b10). */
static int pvr_apple_fb_target(struct pvr_apple *apple, struct gfx_target *t, size_t *size)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "simple-framebuffer");
	const char *format;
	struct resource res;
	u32 stride, hidden = 0;
	int err;

	if (!np)
		return -ENODEV;
	err = of_address_to_resource(np, 0, &res);
	if (!err)
		err = of_property_read_u32(np, "width", &t->width);
	if (!err)
		err = of_property_read_u32(np, "height", &t->height);
	if (!err)
		err = of_property_read_u32(np, "stride", &stride);
	if (!err)
		err = of_property_read_string(np, "format", &format);
	/* x-droid's m1n1: the rows hidden above it (the notch); the display scans them out too */
	if (!err && !of_property_read_u32(np, "x-droid,hidden-rows", &hidden) && hidden >= 1024)
		hidden = 0;
	of_node_put(np);
	if (err)
		return err;
	if (strcmp(format, "x2r10g10b10") || stride % 16 || res.start % 16)
		return -EINVAL;
	t->fb_pa = res.start - (u64)hidden * stride;
	t->stride_px = stride / 4;
	t->height += hidden;
	t->rows = t->height;
	*size = resource_size(&res) + (size_t)hidden * stride;
	return 0;
}

/*
 * The target of the kernel's first job, whose structures client frames
 * reuse (gfx_client_frame() rewrites only the per-render part). With a
 * self-test (1-3) the screen, as before; without one a 64x64 buffer of the
 * driver's own: under Android the display driver owns the panel, and the
 * simple-framebuffer m1n1 describes is no longer what is scanned out.
 */
#define APPLE_OWN_TARGET_PX	64	/* 64 x 64 x 4 bytes: one 16 KiB GPU page */

static int pvr_apple_base_target(struct pvr_apple *apple, struct gfx_target *t, size_t *size)
{
	if (pvr_apple_selftest >= 1 && pvr_apple_selftest <= 3)
		return pvr_apple_fb_target(apple, t, size);
	memset(t, 0, sizeof(*t));
	t->fb_pa = apple->own_target_dma;
	t->stride_px = t->rows = t->width = t->height = APPLE_OWN_TARGET_PX;
	*size = SZ_16K;
	return 0;
}

/*
 * The endless cube: frame k (one degree further each frame) resubmitted
 * without restarting the firmware, paced to 60 frames a second.
 */
/*
 * Run frame k, whose TA command is queued (gfx_frame_ta() or
 * gfx_client_frame()): the tiler, then the 3D command, each waited for until
 * the firmware has retired it.
 */
static int pvr_apple_run_frame(struct pvr_apple *apple, u32 k, s64 *ta_us, s64 *d3_us)
{
	int err;

	err = pvr_apple_doorbell(apple);
	if (!err)
		err = pvr_apple_wait_word(apple, GFX_TA_DONE_OFF, GFX_TA_DONE_VAL, ta_us);
	if (!err)
		err = pvr_apple_wait_retired(apple);
	if (!err) {
		gfx_frame_3d(apple->heap, k);
		err = pvr_apple_doorbell(apple);
	}
	if (!err)
		err = pvr_apple_wait_word(apple, GFX_3D_DONE_OFF, gfx_frame_3d_done(k), d3_us);
	if (!err)
		err = pvr_apple_wait_retired(apple);
	return err;
}

/* cube frame k (k >= 1) */
static int pvr_apple_cube_frame(struct pvr_apple *apple, u32 k, s64 *ta_us, s64 *d3_us)
{
	const struct gfx_target *t = &apple->target;
	u32 mvp[16];

	gfx_cube_mvp(k % 360, t->width, t->height, mvp);
	gfx_frame_ta(apple->heap, k, mvp);
	return pvr_apple_run_frame(apple, k, ta_us, d3_us);
}

static int pvr_apple_cube_thread(void *data)
{
	struct pvr_apple *apple = data;
	ktime_t next = ktime_get(), mark = next;
	s64 ta_us = 0, d3_us = 0;
	u32 k;
	int err = 0;

	for (k = apple->next_frame; !kthread_should_stop(); k++) {
		err = pvr_apple_cube_frame(apple, k, &ta_us, &d3_us);
		if (err)
			break;
		if (k % 3600 == 0) {	/* about a minute */
			dev_info(apple->dev,
				 "self-test: cube frame %u, %lld frames/s (last: tiler %lld us, 3D %lld us), %d completion messages, %u in flight\n",
				 k, 3600LL * USEC_PER_SEC / ktime_us_delta(ktime_get(), mark), ta_us,
				 d3_us, atomic_read(&apple->done_msgs),
				 READ_ONCE(*(u32 *)(apple->heap + HEAP_X_INFLIGHT)));
			mark = ktime_get();
		}
		next = ktime_add_us(next, 16667);
		if (ktime_after(next, ktime_get()))
			usleep_range(ktime_us_delta(next, ktime_get()),
				     ktime_us_delta(next, ktime_get()) + 100);
		else
			next = ktime_get();
	}
	if (err)
		dev_err(apple->dev, "self-test: cube stopped at frame %u: %d\n", k, err);
	while (!kthread_should_stop())
		msleep(100);
	return err;
}

/* GPU MMU registers the firmware programs the roots with (fw 0x19abe) */
#define GPU_MMU_CTX		0x17030		/* context number */
#define GPU_MMU_ROOT		0x17038		/* that context's root >> 12 */
/* and invalidates the TLB with (fw 0x16288): 0x7ff, then bit 0 of the status */
#define GPU_MMU_INVAL		0x18030
#define GPU_MMU_INVAL_DONE	0x18038
/*
 * Per-context MMU invalidation (fw 0x19cd4, run when a context's generation
 * T+0x9148[k] differs from its acknowledged copy X+0x100[k]): level mask
 * (fw table 0x2fc40: 4 = PC, a full invalidation; 2 = PD; 1 = PT) | context
 * << 3, then poll until those bits clear. Rogue's MMU_CTRL_INVAL layout.
 */
#define GPU_MMU_CTX_INVAL	0x17020
#define GPU_MMU_CTX_INVAL_PC	0x4

/*
 * Invalidate the GPU MMU's TLB as the firmware does (fw 0x16288). powervr's
 * own MMU flush needs Imagination's firmware and is skipped here, so client
 * jobs call this before they run: mappings may have changed since.
 */
static int pvr_apple_tlb_inval(struct pvr_apple *apple)
{
	u32 v, k, req;
	int err;

	/* after shutdown (Fender state 0) a GPU register access is an SError */
	if (!apple->booted)
		return 0;
	pvr_cr_write32(apple->pvr_dev, GPU_MMU_INVAL, 0x7ff);
	err = readl_poll_timeout(apple->pvr_dev->regs + GPU_MMU_INVAL_DONE, v, v & 1, 10, 10000);
	if (err) {
		dev_warn(apple->dev, "GPU TLB invalidation not acknowledged (%#x)\n", v);
		return err;
	}
	/*
	 * The 0x7ff flush alone leaves the MMU's cached page-table entries:
	 * a page mapped after a job had walked its neighbours faulted (or a
	 * remapped address ran the old page). Invalidate every context's
	 * page-table caches as the firmware does for a full generation change
	 * (all 32 contexts hold the same root, K2c-1).
	 */
	for (k = 0; k < GFX_CONTEXTS; k++) {
		req = GPU_MMU_CTX_INVAL_PC | k << 3;
		pvr_cr_write32(apple->pvr_dev, GPU_MMU_CTX_INVAL, req);
		err = readl_poll_timeout(apple->pvr_dev->regs + GPU_MMU_CTX_INVAL, v, !(v & req),
					 10, 10000);
		if (err) {
			dev_warn(apple->dev, "GPU MMU context %u invalidation not acknowledged (%#x)\n",
				 k, v);
			return err;
		}
	}
	return 0;
}

static u64 pvr_apple_hw_root(struct pvr_apple *apple, u32 ctx)
{
	pvr_cr_write32(apple->pvr_dev, GPU_MMU_CTX, ctx);
	return (u64)pvr_cr_read32(apple->pvr_dev, GPU_MMU_ROOT) << 12;
}

/*
 * Switch every GPU context to the page tables at root, in steps:
 * 1 = the root array T+0x914c only (the firmware loads it into the GPU MMU
 * on its power-up path), 2 = also bump every context's generation (Orchard's
 * A10: the firmware invalidates the TLB on a change), 3 = also write the GPU
 * MMU's root registers and invalidate its TLB from the host, the way the
 * firmware does. The GPU must be idle.
 */
static int pvr_apple_switch_root(struct pvr_apple *apple, u64 root, int level)
{
	u32 gens, k;
	int err = 0;

	gfx_layout_set_gpu_root(apple->heap, root);
	if (level >= 2) {
		gens = READ_ONCE(*(u32 *)(apple->heap + GFX_HEAP_T + 0x9148)) - GFX_FW_VA_HEAP;
		for (k = 0; k < GFX_CONTEXTS; k++) {
			u32 *gen = (u32 *)(apple->heap + gens + 4 * k);

			WRITE_ONCE(*gen, READ_ONCE(*gen) + 0x400000);
		}
	}
	wmb();
	/* nothing to tell a GPU that is powered off (shutdown, kexec) */
	if (level >= 3 && apple->booted) {
		for (k = 0; k < GFX_CONTEXTS; k++) {
			pvr_cr_write32(apple->pvr_dev, GPU_MMU_CTX, k);
			pvr_cr_write32(apple->pvr_dev, GPU_MMU_ROOT, (u32)(root >> 12));
		}
		err = pvr_apple_tlb_inval(apple);
	}
	return err;
}

/**
 * pvr_apple_switch_vm() - Run every GPU context on @vm_ctx's page tables
 * @pvr_dev: Target device.
 * @vm_ctx: VM context to switch to.
 *
 * One GPU VM at a time (OrchardLinux's rule 6). The GPU MMU takes a new root
 * only from its registers (measured with self-test 3: neither the root array
 * nor generation bumps nor idle time make the firmware reload it), so this
 * writes the root array, the generations, the registers of all 32 contexts
 * and invalidates the TLB. The caller makes sure no job is in flight.
 *
 * Return: 0, or -%ETIMEDOUT if the TLB invalidation was not acknowledged.
 */
int pvr_apple_switch_vm(struct pvr_device *pvr_dev, struct pvr_vm_context *vm_ctx)
{
	struct pvr_apple *apple = pvr_dev->apple;
	dma_addr_t root = pvr_vm_get_page_table_root_addr(vm_ctx);
	int err = 0;

	mutex_lock(&apple->vm_lock);
	if (root != apple->vm_root) {
		err = pvr_apple_switch_root(apple, root, 3);
		apple->vm_root = root;
	}
	mutex_unlock(&apple->vm_lock);
	return err;
}

/**
 * pvr_apple_vm_init() - Map the driver's own pages into a client VM
 * @pvr_dev: Target device.
 * @vm_ctx: The client's new VM context.
 *
 * A client job's TA and 3D commands use the driver's pages at fixed GPU
 * addresses (its shader page, data pages, tiler heap; GPU.md), so every
 * client VM maps them, outside the client's heaps. Their list was read back
 * from a client job's tables at init (pvr_apple_fw_init()).
 */
int pvr_apple_vm_init(struct pvr_device *pvr_dev, struct pvr_vm_context *vm_ctx)
{
	struct pvr_apple *apple = pvr_dev->apple;
	unsigned int i;
	int err = 0;

	for (i = 0; i < apple->nreserved && !err; i++) {
		const struct pvr_apple_run *run = &apple->reserved[i];

		err = pvr_vm_map_contig(vm_ctx, run->va, run->pa, run->size,
					run->flags & GFX_MAP_PM ? DRM_PVR_BO_PM_FW_PROTECT : 0);
	}
	if (err)
		while (i--)
			pvr_vm_unmap_contig(vm_ctx, apple->reserved[i].va, apple->reserved[i].size);
	return err;
}

/* A VM context goes away: the GPU must not keep its page tables; then its driver pages go. */
void pvr_apple_vm_fini(struct pvr_device *pvr_dev, struct pvr_vm_context *vm_ctx, bool reserved)
{
	struct pvr_apple *apple = pvr_dev->apple;
	unsigned int i;

	if (!apple || !pvr_dev->kernel_vm_ctx || vm_ctx == pvr_dev->kernel_vm_ctx)
		return;
	if (apple->initialized &&
	    pvr_vm_get_page_table_root_addr(vm_ctx) == READ_ONCE(apple->vm_root)) {
		/* no job of this VM can be in flight: jobs run synchronously under job_lock */
		mutex_lock(&apple->job_lock);
		pvr_apple_switch_vm(pvr_dev, pvr_dev->kernel_vm_ctx);
		mutex_unlock(&apple->job_lock);
	}
	if (reserved)
		for (i = 0; i < apple->nreserved; i++)
			pvr_vm_unmap_contig(vm_ctx, apple->reserved[i].va, apple->reserved[i].size);
}

/*
 * Self-test 3: does a GPU context take a changed page-table root after
 * init, and how? VM B is a second VM context with the self-test's mappings,
 * except that the framebuffer's GPU address points at a scratch buffer: a
 * frame that lands in the scratch buffer ran on VM B. The steps of
 * pvr_apple_switch_root() are tried in order until one works; the GPU MMU's
 * root register (context 0) is logged before and after each frame. Then
 * back to the kernel VM context the same way, checked the same way.
 */
static void pvr_apple_vm_probe(struct pvr_apple *apple, u32 *k)
{
	struct pvr_device *pvr_dev = apple->pvr_dev;
	dma_addr_t root_a = pvr_vm_get_page_table_root_addr(pvr_dev->kernel_vm_ctx), root_b;
	static const char *const steps[] = { "", "roots", "roots after 2 s idle",
					     "roots + generations", "roots + generations + MMU registers" };
	static const int levels[] = { 0, 1, 1, 2, 3 };
	struct pvr_vm_context *vm_b;
	u64 fb_size = 0, before;
	dma_addr_t scratch_dma;
	unsigned int i, step, worked = 0;
	s64 ta_us, d3_us;
	u32 *scratch;
	int err = 0;

	for (i = 0; i < apple->nruns; i++)
		if (apple->runs[i].va == GFX_FB_VA)
			fb_size = apple->runs[i].size;
	if (!fb_size) {
		dev_err(apple->dev, "vm probe: no framebuffer mapping\n");
		return;
	}
	scratch = dma_alloc_coherent(apple->dev, fb_size, &scratch_dma, GFP_KERNEL);
	if (!scratch) {
		dev_err(apple->dev, "vm probe: no scratch buffer\n");
		return;
	}
	vm_b = pvr_vm_create_context(pvr_dev, false);
	if (IS_ERR(vm_b)) {
		dma_free_coherent(apple->dev, fb_size, scratch, scratch_dma);
		return;
	}
	for (i = 0; i < apple->nruns && !err; i++) {
		const struct pvr_apple_run *run = &apple->runs[i];

		err = pvr_vm_map_contig(vm_b, run->va, run->va == GFX_FB_VA ? scratch_dma : run->pa,
					run->size,
					run->flags & GFX_MAP_PM ? DRM_PVR_BO_PM_FW_PROTECT : 0);
	}
	root_b = pvr_vm_get_page_table_root_addr(vm_b);
	dev_info(apple->dev, "vm probe: VM A (kernel) root %pad, VM B root %pad, hw root %#llx, mapping %d\n",
		 &root_a, &root_b, pvr_apple_hw_root(apple, 0), err);

	for (step = 1; !err && step < ARRAY_SIZE(steps) && !worked; step++) {
		memset(scratch, 0, fb_size);
		wmb();
		pvr_apple_switch_root(apple, root_b, levels[step]);
		if (step == 2)
			msleep(2000);
		before = pvr_apple_hw_root(apple, 0);
		err = pvr_apple_cube_frame(apple, (*k)++, &ta_us, &d3_us);
		rmb();
		worked = READ_ONCE(scratch[0]) != 0;
		dev_info(apple->dev,
			 "vm probe: %s: frame %d, scratch %08x -> %s (hw root %#llx before the frame, %#llx after)\n",
			 steps[step], err, READ_ONCE(scratch[0]), worked ? "ran on VM B" : "still VM A",
			 before, pvr_apple_hw_root(apple, 0));
	}
	if (err) {
		/* a frame did not complete: the GPU may still use VM B and the scratch buffer */
		dev_err(apple->dev, "vm probe: stopped (%d); VM B and its scratch buffer stay allocated\n",
			err);
		return;
	}
	if (!worked) {
		/* VM B never took: the GPU still runs on A */
		pvr_apple_switch_root(apple, root_a, 1);
		goto out_free;
	}

	/* back to VM A the same way: the scratch buffer must stay empty */
	memset(scratch, 0, fb_size);
	wmb();
	pvr_apple_switch_root(apple, root_a, levels[step - 1]);
	if (step - 1 == 2)
		msleep(2000);
	err = pvr_apple_cube_frame(apple, (*k)++, &ta_us, &d3_us);
	rmb();
	dev_info(apple->dev, "vm probe: back to VM A with \"%s\": frame %d, scratch %08x -> %s (hw root %#llx)\n",
		 steps[step - 1], err, READ_ONCE(scratch[0]),
		 READ_ONCE(scratch[0]) ? "STILL VM B" : "on VM A", pvr_apple_hw_root(apple, 0));
	if (err || READ_ONCE(scratch[0])) {
		/* the GPU may still use VM B and the scratch buffer: keep both */
		dev_err(apple->dev, "vm probe: VM B and its scratch buffer stay allocated\n");
		return;
	}
out_free:
	for (i = 0; i < apple->nruns; i++)
		pvr_vm_unmap_contig(vm_b, apple->runs[i].va, apple->runs[i].size);
	pvr_vm_context_put(vm_b);
	dma_free_coherent(apple->dev, fb_size, scratch, scratch_dma);
}

/*
 * The first job after the init message, already in work ring 0: tiler, then
 * (only after the tiler retired) the 3D command, as x-droid's gfx-kf
 * self-test. 1: a full-screen clear to (0.6, 0.2, 1, 1), read back as
 * x2r10g10b10 0xe66337ff; 2: the cube's frame 0 on white, then the thread.
 */
/*
 * Run the kernel's job that the init data queued (frame 0: the tiler, then
 * the 3D command). Its structures stay in the heap for client frames, which
 * rewrite only their per-render part (gfx_client_frame()).
 */
static int pvr_apple_run_base_job(struct pvr_apple *apple, s64 *ta_us, s64 *d3_us)
{
	int err;

	err = pvr_apple_wait_word(apple, GFX_TA_DONE_OFF, GFX_TA_DONE_VAL, ta_us);
	if (!err)
		err = pvr_apple_wait_retired(apple);
	if (err)
		return err;
	WRITE_ONCE(*(u32 *)(apple->heap + GFX_RING_IDX(1) + 0x20), 1);
	err = pvr_apple_doorbell(apple);
	if (!err)
		err = pvr_apple_wait_word(apple, GFX_3D_DONE_OFF, GFX_3D_DONE_VAL, d3_us);
	if (!err)
		err = pvr_apple_wait_retired(apple);
	if (err)
		return err;

	/* the kernel's job and its structures are in the heap: client frames can follow */
	apple->next_frame = 1;
	apple->base_job = true;
	return 0;
}

static int pvr_apple_selftest_run(struct pvr_apple *apple, const struct gfx_target *t,
				  size_t fb_size)
{
	const u32 want = 0xe66337ff;
	s64 ta_us, d3_us;
	u32 px[3], *fb;
	int err, i;

	err = pvr_apple_run_base_job(apple, &ta_us, &d3_us);
	if (err)
		return err;

	if (pvr_apple_selftest >= 2) {
		dev_info(apple->dev,
			 "self-test: cube frame 0: tiler %lld us, 3D %lld us; turning at 60 frames/s\n",
			 ta_us, d3_us);
		apple->target = *t;
		if (pvr_apple_selftest == 3 && !pvr_apple_heap_tables)
			pvr_apple_vm_probe(apple, &apple->next_frame);
		apple->cube = kthread_run(pvr_apple_cube_thread, apple, "pvr-apple-cube");
		if (IS_ERR(apple->cube)) {
			err = PTR_ERR(apple->cube);
			apple->cube = NULL;
		}
		return err;
	}

	fb = memremap(t->fb_pa, fb_size, MEMREMAP_WC);
	if (!fb)
		return -ENOMEM;
	px[0] = READ_ONCE(fb[0]);
	px[1] = READ_ONCE(fb[t->stride_px * (t->height / 2) + t->width / 2]);
	px[2] = READ_ONCE(fb[t->stride_px * (t->height - 1) + t->width - 1]);
	memunmap(fb);
	for (i = 0; i < 3; i++)
		if (px[i] != want)
			err = -EIO;
	dev_info(apple->dev,
		 "self-test %s: tiler %lld us, 3D %lld us after the doorbell; pixels %08x %08x %08x (want %08x)\n",
		 err ? "FAILED" : "passed", ta_us, d3_us, px[0], px[1], px[2], want);
	return err;
}

/* gfx_job_mappings() callback: one run of the job's mappings into the kernel VM context */
static int pvr_apple_map_run(void *priv, u64 va, u64 pa, u64 size, u32 flags)
{
	struct pvr_apple *apple = priv;
	int err;

	if (apple->nruns == ARRAY_SIZE(apple->runs))
		return -ENOSPC;
	err = pvr_vm_map_contig(apple->pvr_dev->kernel_vm_ctx, va, pa, size,
				flags & GFX_MAP_PM ? DRM_PVR_BO_PM_FW_PROTECT : 0);
	if (err)
		return err;
	apple->runs[apple->nruns].va = va;
	apple->runs[apple->nruns].pa = pa;
	apple->runs[apple->nruns].size = size;
	apple->runs[apple->nruns].flags = flags;
	apple->nruns++;
	return 0;
}

static void pvr_apple_unmap_runs(struct pvr_apple *apple)
{
	while (apple->nruns) {
		struct pvr_apple_run *run = &apple->runs[--apple->nruns];

		pvr_vm_unmap_contig(apple->pvr_dev->kernel_vm_ctx, run->va, run->size);
	}
}

/*
 * Milestone K2b: the self-test's GPU memory goes through powervr's page
 * tables (the kernel VM context) instead of the lab's tables in the heap.
 * The job still writes the lab's tables; gfx_job_mappings() reads them
 * back, so the translations stay exactly the ones proven on the phone, and
 * powervr's MMU code builds its own tables from them (same format: Rogue
 * page tables with 16 KiB pages; the parameter manager's pages keep bit
 * 62). Every GPU context's root then points at the kernel VM context's.
 */
static int pvr_apple_map_job(struct pvr_apple *apple)
{
	u64 pages = 0;
	unsigned int i;
	int err;

	err = gfx_job_mappings(apple->heap, apple->heap_dma, APPLE_HEAP_SIZE, pvr_apple_map_run,
			       apple);
	if (err) {
		pvr_apple_unmap_runs(apple);
		return err;
	}
	for (i = 0; i < apple->nruns; i++)
		pages += apple->runs[i].size / GFX_GPU_PAGE;
	/* every wake from idle maps them again: logged once */
	if (apple->initialized)
		dev_dbg(apple->dev, "self-test: %u GPU mappings (%llu pages) through powervr's page tables\n",
			apple->nruns, pages);
	else
		dev_info(apple->dev, "self-test: %u GPU mappings (%llu pages) through powervr's page tables\n",
			 apple->nruns, pages);
	return 0;
}

static int pvr_apple_sched_init(struct pvr_apple *apple);

/* gfx_job_mappings() callback: one run of a client job's driver pages */
static int pvr_apple_add_reserved(void *priv, u64 va, u64 pa, u64 size, u32 flags)
{
	struct pvr_apple *apple = priv;

	if (apple->nreserved == ARRAY_SIZE(apple->reserved))
		return -ENOSPC;
	/*
	 * GPU VA 0: the lab's tables give it the zero page with the
	 * parameter-manager bit, but in the kernel's jobs that run on the phone
	 * the scanout buffer's tables overwrite it without the bit (GPU.md,
	 * K2b). Non-PM units must be able to touch it: no bit.
	 */
	if (!va)
		flags &= ~GFX_MAP_PM;
	apple->reserved[apple->nreserved].va = va;
	apple->reserved[apple->nreserved].pa = pa;
	apple->reserved[apple->nreserved].size = size;
	apple->reserved[apple->nreserved].flags = flags;
	apple->nreserved++;
	return 0;
}

/* The driver pages a client job uses: a client job's mappings, read back from a scratch copy. */
static int pvr_apple_find_reserved(struct pvr_apple *apple)
{
	const struct gfx_target t = { 0, 64, 64, 64, 64 };
	const u32 rgba[4] = { 0, 0, 0, 0 };
	u8 *job;
	int err;

	job = kvzalloc(GFX_HEAP_JOB_SPAN, GFP_KERNEL);
	if (!job)
		return -ENOMEM;
	gfx_job_client(job, apple->heap_dma, &t, rgba, PVR_APPLE_GENERAL_HEAP_BASE,
		       PVR_APPLE_GENERAL_HEAP_BASE);
	apple->nreserved = 0;
	err = gfx_job_mappings(job, apple->heap_dma, GFX_HEAP_JOB_SPAN, pvr_apple_add_reserved, apple);
	kvfree(job);
	return err;
}

int pvr_apple_fw_init(struct pvr_device *pvr_dev)
{
	/* white for the cube: the panel's edges and the area beside the notch are easy to check */
	const u32 cube_rgba[4] = { gfx_f32_ratio(1, 1), gfx_f32_ratio(1, 1),
				   gfx_f32_ratio(1, 1), gfx_f32_ratio(1, 1) };
	const u32 clear_rgba[4] = { gfx_f32_ratio(6, 10), gfx_f32_ratio(2, 10),
				    gfx_f32_ratio(1, 1), gfx_f32_ratio(1, 1) };
	struct pvr_apple *apple = pvr_dev->apple;
	struct gfx_target t = {};
	bool base = false;
	size_t fb_size = 0;
	u32 mvp[16];
	s64 init_us, ta_us, d3_us;
	u64 msg;
	int err;

	memset(apple->win + GFX_WIN_INIT, 0, GFX_WIN_SIZE - GFX_WIN_INIT);
	memset(apple->heap, 0, APPLE_HEAP_SIZE);
	apple->events = 0;
	err = pvr_apple_find_reserved(apple);
	if (err)
		return dev_err_probe(apple->dev, err, "client job mappings\n");
	msg = gfx_layout_init(apple->win, apple->heap, apple->win_dma, apple->heap_dma);
	if (!pvr_apple_heap_tables) {
		dma_addr_t root = pvr_vm_get_page_table_root_addr(pvr_dev->kernel_vm_ctx);

		gfx_layout_set_gpu_root(apple->heap, root);
		apple->vm_root = root;
		dev_info(apple->dev, "GPU page-table root: the kernel VM context's at %pad\n", &root);
	}

	if (pvr_apple_selftest <= 3) {
		err = pvr_apple_base_target(apple, &t, &fb_size);
		if (err) {
			dev_err(apple->dev, "self-test: no usable simple-framebuffer: %d\n", err);
		} else {
			base = true;
			if (pvr_apple_selftest)
				dev_info(apple->dev, "self-test: %s %ux%u at %#llx (stride %u px)\n",
					 pvr_apple_selftest >= 2 ? "cube on" : "clearing", t.width,
					 t.height, t.fb_pa, t.stride_px);
			if (pvr_apple_selftest >= 2) {
				gfx_cube_mvp(0, t.width, t.height, mvp);
				gfx_job_cube(apple->heap, apple->heap_dma, &t, cube_rgba, mvp);
			} else {
				gfx_job_clear(apple->heap, apple->heap_dma, &t, clear_rgba);
			}
			if (!pvr_apple_heap_tables) {
				err = pvr_apple_map_job(apple);
				if (err) {
					dev_err(apple->dev, "self-test: GPU mappings failed: %d\n", err);
					/* a job without its mappings must not reach the firmware */
					memset(apple->heap, 0, APPLE_HEAP_SIZE);
					msg = gfx_layout_init(apple->win, apple->heap, apple->win_dma,
							      apple->heap_dma);
					gfx_layout_set_gpu_root(apple->heap,
						pvr_vm_get_page_table_root_addr(pvr_dev->kernel_vm_ctx));
					base = false;
				}
			}
		}
	}
	/* the compute queue and command (work ring 2), for client compute jobs */
	gfx_compute_init(apple->heap, GFX_COMPUTE_BASE, GFX_RING2_ENT);
	apple->next_compute = 0;
	wmb();

	err = apple_rtkit_send_message(apple->rtk, EP_AGX_INIT, msg, NULL, false);
	if (err)
		return dev_err_probe(apple->dev, err, "init message not sent\n");
	if (pvr_apple_wait_word(apple, HEAP_T_INIT_DONE, 1, &init_us))
		dev_warn(apple->dev, "GFX firmware did not report taking the init data\n");
	else
		dev_info(apple->dev, "GFX firmware initialized (%lld us)\n", init_us);

	/* in use: the GPU stays powered until the idle power-off drops this */
	pm_runtime_get_noresume(apple->dev);
	apple->initialized = true;

	err = pvr_apple_sched_init(apple);
	if (err)
		dev_err(apple->dev, "no scheduler for client contexts: %d\n", err);

	/* A failing self-test leaves the device registered, for inspection. */
	if (base && pvr_apple_selftest) {
		pvr_apple_selftest_run(apple, &t, fb_size);
	} else if (base) {
		err = pvr_apple_run_base_job(apple, &ta_us, &d3_us);
		if (err)
			dev_err(apple->dev, "first job (a clear of its own target) failed: %d; no client renders\n",
				err);
		else
			dev_info(apple->dev, "first job: a clear of its own %ux%u target, tiler %lld us, 3D %lld us\n",
				 t.width, t.height, ta_us, d3_us);
		if (!err) {
			pvr_apple_devfreq_start(apple);
			/* no client may come: power down after the idle time from here */
			mutex_lock(&apple->job_lock);
			pvr_apple_idle_arm(apple);
			mutex_unlock(&apple->job_lock);
		}
	}
	return 0;
}

/*
 * The GPU MMU's fault record, decoded as iOS's restart report does
 * (AGXG10P's fault decoder 0xfffffff006b92e48, GPU.md "The tiler is
 * reliable"): info bit 0 valid, bits 1-3 the type, 8-15 the requesting
 * unit (0x01 PM, 0x03 CDM, 0x04 IPP, then per cluster), 16-20 the MMU
 * context, the address from bit 24 (low 6 bits clear).
 */
static void pvr_apple_log_fault(struct pvr_apple *apple)
{
	static const char *const types[] = {
		"page invalid", "AF fault", "read-only", "PM protected", "PM read out of range",
		"PM write out of range", "PM client access out of range",
		"PM context mapping not loaded",
	};
	struct pvr_device *pvr_dev = apple->pvr_dev;
	u32 pending = pvr_cr_read32(pvr_dev, GPU_MMU_FAULT_PENDING);
	u32 status = pvr_cr_read32(pvr_dev, GPU_MMU_FAULT_STATUS);
	u64 info = (u64)pvr_cr_read32(pvr_dev, GPU_MMU_FAULT_INFO + 4) << 32 |
		   pvr_cr_read32(pvr_dev, GPU_MMU_FAULT_INFO);

	if (!(info & 1)) {
		dev_warn(apple->dev, "GPU MMU: no fault (pending %#x, status %#x)\n", pending, status);
		return;
	}
	dev_warn(apple->dev,
		 "GPU MMU fault: %s, unit %#llx, context %llu, address %#llx (pending %#x, status %#x, info %#llx)\n",
		 types[(info >> 1) & 7], (info >> 8) & 0xff, (info >> 16) & 0x1f,
		 (info >> 24) & ~0x3fULL, pending, status, info);
}

/*
 * Stop the firmware and power the GPU core down, the one way every path
 * does it (a restart, shutdown and kexec, driver removal):
 *  - Fender power state 0 first. A hung firmware still acknowledges it, and
 *    the Fender must be in state 0 before the GFX domain can go off: cut
 *    with the core on, it wedged until the next reboot (GPU.md, lab
 *    session 6);
 *  - RTKit shut down. A hung firmware may not answer: then RTKit is reset
 *    by hand (apple_rtkit_shutdown() re-initializes it only when the
 *    firmware acknowledged), as x-droid's gfx-kf restart does;
 *  - the run bit cleared.
 * After it, booted is clear: no GPU register access (an SError once the
 * core is off). Called under job_lock, or with nothing else running.
 */
static void pvr_apple_fw_stop(struct pvr_apple *apple, int *perr, int *serr)
{
	int p, s = -EIO;

	apple->booted = false;
	p = pvr_apple_request_power_state(apple, 0);
	if (apple_rtkit_is_running(apple->rtk) && !apple_rtkit_is_crashed(apple->rtk))
		s = apple_rtkit_shutdown(apple->rtk);
	if (s)
		apple_rtkit_reinit(apple->rtk);
	pvr_apple_stop(apple);
	if (perr)
		*perr = p;
	if (serr)
		*serr = s;
}

/*
 * After a job that did not complete: restart the GPU firmware as a kexec
 * does, without one. Stop it as pvr_apple_shutdown() does (Fender power
 * state 0, RTKit shut down, which also re-initializes RTKit; the run bit
 * cleared), copy its image into the window again (the run changed its
 * data; booted from that, RTKit timed out, -62), boot it
 * (pvr_apple_power_on()), give it fresh init data
 * and run the boot's clear job into the boot framebuffer, whose structures
 * client frames build on. The failed job's client gets its error; the
 * others carry on. Called under job_lock; on failure the GPU stays wedged.
 */
static int pvr_apple_restart(struct pvr_apple *apple)
{
	const u32 clear_rgba[4] = { gfx_f32_ratio(6, 10), gfx_f32_ratio(2, 10),
				    gfx_f32_ratio(1, 1), gfx_f32_ratio(1, 1) };
	struct pvr_device *pvr_dev = apple->pvr_dev;
	struct gfx_target t = {};
	dma_addr_t root;
	size_t fb_size = 0;
	s64 init_us, ta_us, d3_us;
	u64 msg;
	int err;

	if (!apple->initialized || pvr_apple_heap_tables || !apple->fw_image)
		return -ENODEV;
	dev_warn(apple->dev, "restarting the GFX firmware\n");
	apple->base_job = false;
	if (apple->booted) {
		int perr, serr;

		/* the MMU's fault record, while the GPU is powered */
		pvr_apple_log_fault(apple);
		pvr_apple_fw_stop(apple, &perr, &serr);
		dev_warn(apple->dev, "GFX firmware stopped: Fender state 0 %d, RTKit shutdown %d\n",
			 perr, serr);
	}
	pvr_apple_unmap_runs(apple);
	/*
	 * The coprocessor ran out of the window: its image's data and the
	 * runtime area after it changed. A kexec'd kernel copies the image in
	 * afresh, and so does this; RTKit's buffers (carved after the runtime
	 * area) are requested again at boot.
	 */
	memset(apple->win, 0, GFX_WIN_INIT);
	memcpy(apple->win, apple->fw_image, apple->fw_size);
	apple->win_next = ALIGN(APPLE_FW_RUNTIME, SZ_16K);
	err = pvr_apple_power_on(pvr_dev);
	if (err)
		return err;

	memset(apple->win + GFX_WIN_INIT, 0, GFX_WIN_SIZE - GFX_WIN_INIT);
	memset(apple->heap, 0, APPLE_HEAP_SIZE);
	apple->events = 0;
	msg = gfx_layout_init(apple->win, apple->heap, apple->win_dma, apple->heap_dma);
	root = pvr_vm_get_page_table_root_addr(pvr_dev->kernel_vm_ctx);
	gfx_layout_set_gpu_root(apple->heap, root);
	apple->vm_root = root;
	err = pvr_apple_base_target(apple, &t, &fb_size);
	if (err)
		return err;
	gfx_job_clear(apple->heap, apple->heap_dma, &t, clear_rgba);
	err = pvr_apple_map_job(apple);
	if (err)
		return err;
	gfx_compute_init(apple->heap, GFX_COMPUTE_BASE, GFX_RING2_ENT);
	apple->next_compute = 0;
	wmb();

	err = apple_rtkit_send_message(apple->rtk, EP_AGX_INIT, msg, NULL, false);
	if (!err)
		err = pvr_apple_wait_word(apple, HEAP_T_INIT_DONE, 1, &init_us);
	if (!err)
		err = pvr_apple_run_base_job(apple, &ta_us, &d3_us);
	if (err)
		return err;
	dev_warn(apple->dev, "GFX firmware restarted: init %lld us, clear %lld + %lld us\n",
		 init_us, ta_us, d3_us);
	return 0;
}

struct pvr_apple_restart_work {
	struct work_struct work;
	struct pvr_apple *apple;
	int err;
};

static void pvr_apple_restart_fn(struct work_struct *work)
{
	struct pvr_apple_restart_work *r = container_of(work, struct pvr_apple_restart_work, work);

	r->err = pvr_apple_restart(r->apple);
}

/*
 * Restart the firmware after a hung job, from a worker: a synchronous job
 * runs in its client's ioctl, and a signal (the client killed while it
 * waited) broke RTKit's interruptible boot wait (-ERESTARTSYS), which left
 * the GPU wedged for everyone. Called under job_lock. Return: whether the
 * GPU is usable again.
 */
static bool pvr_apple_recover(struct pvr_apple *apple)
{
	struct pvr_apple_restart_work r = { .apple = apple };

	INIT_WORK_ONSTACK(&r.work, pvr_apple_restart_fn);
	queue_work(system_dfl_wq, &r.work);
	flush_work(&r.work);
	destroy_work_on_stack(&r.work);
	return !r.err;
}

/* ---- idle power-off ---- */

/*
 * What iOS does (docs/POWER.md): the GPU core goes off after
 * gpu-fender-idle-off-delay-ms (40 by default) and wakes on the next kick,
 * with the firmware left running. The firmware does that itself (the
 * kext's Fender timer and ConfigRAM methods are stubs on the A11); the
 * GFX coprocessor itself is shut down only for system sleep (its ADT node:
 * shutdown-sleep). How the kext configures the firmware's idle-off is not
 * known yet, and a core powered off by the host under the running firmware
 * would lose the state its power-up path set (GPU.md). So the host does the whole of
 * it, the way iOS sleeps: after apple_idle_off_ms without a job the
 * firmware is stopped exactly as for a restart (Fender state 0 first, RTKit
 * to sleep, the run bit cleared: pvr_apple_fw_stop()), its mailbox is
 * stopped and the runtime PM reference dropped, so the GFX domain (PMGR
 * ps_gfx: the coprocessor, the Fender, the GPU) goes off. The next job
 * takes the reference again and boots the firmware from a clean image with
 * fresh init data and the base job, as a restart does: client state lives
 * in the clients' VMs and buffers, never in the firmware.
 */

/* Under job_lock, at the end of every job: power down after the idle time. */
static void pvr_apple_idle_arm(struct pvr_apple *apple)
{
	unsigned int ms = READ_ONCE(pvr_apple_idle_off_ms);

	apple->last_job = jiffies;
	if (ms)
		mod_delayed_work(system_wq, &apple->idle_work, msecs_to_jiffies(ms));
}

/*
 * Stop the firmware for a power-down while idle or for system sleep. Under
 * job_lock. Return: 1 when stopped and the GFX domain may go off (the
 * caller drops the runtime PM reference, outside job_lock), 0 when there
 * was nothing to stop, -EBUSY when the domain must stay on.
 */
static int pvr_apple_sleep(struct pvr_apple *apple)
{
	ktime_t start = ktime_get();
	int perr, serr;

	if (apple->asleep || !apple->booted || !apple->initialized || apple->wedged || apple->cube)
		return 0;
	pvr_apple_fw_stop(apple, &perr, &serr);
	apple->asleep = true;
	apple->base_job = false;
	pvr_apple_sleeps++;
	/*
	 * Cut with the Fender not in state 0, the GFX domain wedged it until
	 * the next reboot (GPU.md, lab session 6): then the domain stays on
	 * and the next job restarts the firmware under it.
	 */
	if (perr) {
		dev_warn(apple->dev, "GPU powered down, but Fender state 0 not reached (%d): GFX domain kept on\n",
			 perr);
		return -EBUSY;
	}
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 3, 0)
	/* a started mailbox keeps the domain on (it lives in ps_gfx) */
	apple_rtkit_mbox_stop(apple->rtk);
#endif
	dev_dbg(apple->dev, "GPU powered down (RTKit %d, %lld us)\n", serr,
		ktime_us_delta(ktime_get(), start));
	return 1;
}

static void pvr_apple_idle_fn(struct work_struct *work)
{
	struct pvr_apple *apple = container_of(to_delayed_work(work), struct pvr_apple, idle_work);
	unsigned int ms = READ_ONCE(pvr_apple_idle_off_ms);
	bool put = false;

	if (!ms)
		return;
	mutex_lock(&apple->job_lock);
	/* a job since the work was queued re-armed it */
	if (!time_before(jiffies, apple->last_job + msecs_to_jiffies(ms)) &&
	    !apple->sys_suspended && pvr_apple_sleep(apple) > 0 && !apple->rpm_dropped) {
		apple->rpm_dropped = true;
		put = true;
	}
	mutex_unlock(&apple->job_lock);
	if (put)
		pm_runtime_put_autosuspend(apple->dev);
}

/*
 * Boot the stopped firmware from a clean image with fresh init data and
 * the base job, as pvr_apple_restart() does after its stop.
 */
static int pvr_apple_boot_fresh(struct pvr_apple *apple)
{
	const u32 clear_rgba[4] = { gfx_f32_ratio(6, 10), gfx_f32_ratio(2, 10),
				    gfx_f32_ratio(1, 1), gfx_f32_ratio(1, 1) };
	struct pvr_device *pvr_dev = apple->pvr_dev;
	struct gfx_target t = {};
	size_t fb_size = 0;
	s64 init_us, ta_us, d3_us;
	dma_addr_t root;
	u64 msg;
	int err;

	if (!apple->fw_image)
		return -ENODEV;
	/* the mailbox was stopped with the firmware: RTKit starts it again */
	err = apple_rtkit_reinit(apple->rtk);
	if (err)
		return err;
	pvr_apple_unmap_runs(apple);
	memset(apple->win, 0, GFX_WIN_INIT);
	memcpy(apple->win, apple->fw_image, apple->fw_size);
	apple->win_next = ALIGN(APPLE_FW_RUNTIME, SZ_16K);
	err = pvr_apple_power_on(pvr_dev);
	if (err)
		return err;

	memset(apple->win + GFX_WIN_INIT, 0, GFX_WIN_SIZE - GFX_WIN_INIT);
	memset(apple->heap, 0, APPLE_HEAP_SIZE);
	apple->events = 0;
	msg = gfx_layout_init(apple->win, apple->heap, apple->win_dma, apple->heap_dma);
	root = pvr_vm_get_page_table_root_addr(pvr_dev->kernel_vm_ctx);
	gfx_layout_set_gpu_root(apple->heap, root);
	mutex_lock(&apple->vm_lock);
	apple->vm_root = root;
	mutex_unlock(&apple->vm_lock);
	err = pvr_apple_base_target(apple, &t, &fb_size);
	if (err)
		return err;
	gfx_job_clear(apple->heap, apple->heap_dma, &t, clear_rgba);
	err = pvr_apple_map_job(apple);
	if (err)
		return err;
	gfx_compute_init(apple->heap, GFX_COMPUTE_BASE, GFX_RING2_ENT);
	apple->next_compute = 0;
	wmb();

	err = apple_rtkit_send_message(apple->rtk, EP_AGX_INIT, msg, NULL, false);
	if (!err)
		err = pvr_apple_wait_word(apple, HEAP_T_INIT_DONE, 1, &init_us);
	if (!err)
		err = pvr_apple_run_base_job(apple, &ta_us, &d3_us);
	return err;
}

struct pvr_apple_wake_work {
	struct work_struct work;
	struct pvr_apple *apple;
	int err;
};

static void pvr_apple_wake_fn(struct work_struct *work)
{
	struct pvr_apple_wake_work *w = container_of(work, struct pvr_apple_wake_work, work);

	w->err = pvr_apple_boot_fresh(w->apple);
}

/*
 * Power the GPU up again for a job. Under job_lock. The boot runs from a
 * worker, as pvr_apple_recover()'s restart does: RTKit's boot wait is
 * interruptible, and a synchronous job runs in its client's ioctl. On
 * failure the GPU is wedged, as after a failed restart.
 */
static int pvr_apple_wake(struct pvr_apple *apple)
{
	struct pvr_apple_wake_work w = { .apple = apple };
	ktime_t start = ktime_get();
	int err = 0;

	/* system sleep stops the scheduler, and user space is frozen */
	if (WARN_ON(apple->sys_suspended)) {
		apple->wedged = true;
		return -EBUSY;
	}
	if (apple->rpm_dropped) {
		err = pm_runtime_resume_and_get(apple->dev);
		if (err) {
			dev_err(apple->dev, "GPU power domain not on again: %d; no more jobs\n", err);
			apple->wedged = true;
			return err;
		}
		apple->rpm_dropped = false;
	}
	INIT_WORK_ONSTACK(&w.work, pvr_apple_wake_fn);
	queue_work(system_dfl_wq, &w.work);
	flush_work(&w.work);
	destroy_work_on_stack(&w.work);
	apple->asleep = false;
	if (w.err) {
		dev_err(apple->dev, "GFX firmware did not boot again after idle: %d; no more jobs\n",
			w.err);
		apple->wedged = true;
		return w.err;
	}
	pvr_apple_wakes++;
	pvr_apple_wake_us = ktime_us_delta(ktime_get(), start);
	dev_dbg(apple->dev, "GPU powered up for a job (%u us)\n", pvr_apple_wake_us);
	return 0;
}

/* Under job_lock, before a job touches the GPU: wake it if it sleeps (wedged on failure). */
static void pvr_apple_job_begin(struct pvr_apple *apple)
{
	if (apple->asleep && !apple->wedged)
		pvr_apple_wake(apple);
}

/**
 * pvr_apple_suspend() - System sleep: no jobs, the GPU powered down
 * @pvr_dev: Target device.
 *
 * User space is frozen, but the scheduler's queued jobs would still run:
 * its submission stops until pvr_apple_resume(). The firmware stops as
 * for the idle power-off and the runtime PM reference is dropped, so the
 * caller's pm_runtime_force_suspend() turns the GFX domain off; the next
 * job after resume boots the firmware.
 *
 * Return: 0, or -%EBUSY (sleep refused) while a firmware that could not
 * be stopped still runs or the Fender is not in state 0.
 */
int pvr_apple_suspend(struct pvr_device *pvr_dev)
{
	struct pvr_apple *apple = pvr_dev->apple;
	bool put = false;
	int err = 0;

	if (!apple || !apple->initialized)
		return 0;
	if (apple->sched_ready)
		drm_sched_wqueue_stop(&apple->sched);
	cancel_delayed_work_sync(&apple->idle_work);
	mutex_lock(&apple->job_lock);
	apple->sys_suspended = true;
	if (pvr_apple_sleep(apple) < 0 || apple->booted) {
		apple->sys_suspended = false;
		err = -EBUSY;
	} else if (!apple->rpm_dropped) {
		apple->rpm_dropped = true;
		put = true;
	}
	mutex_unlock(&apple->job_lock);
	if (put)
		pm_runtime_put_noidle(apple->dev);
	if (err) {
		dev_warn(apple->dev, "GPU firmware still running: system sleep refused\n");
		if (apple->sched_ready)
			drm_sched_wqueue_start(&apple->sched);
	}
	return err;
}

/**
 * pvr_apple_resume() - System resume: jobs again, the GPU still off
 * @pvr_dev: Target device.
 */
void pvr_apple_resume(struct pvr_device *pvr_dev)
{
	struct pvr_apple *apple = pvr_dev->apple;

	if (!apple || !apple->initialized)
		return;
	mutex_lock(&apple->job_lock);
	apple->sys_suspended = false;
	mutex_unlock(&apple->job_lock);
	if (apple->sched_ready)
		drm_sched_wqueue_start(&apple->sched);
}

/**
 * pvr_apple_shutdown() - Stop the GPU firmware for a reboot or kexec
 * @pvr_dev: Target device.
 *
 * A kexec'd kernel boots the firmware again from scratch, which needs the
 * coprocessor stopped: no new renders (the one in flight finishes first),
 * no cube, Fender power state 0, RTKit shut down, the run bit cleared, as
 * pvr_apple_fw_fini() and x-droid's gfx-kf restart do.
 *
 * Clients may still be running (a kexec kills them only afterwards): the
 * firmware is stopped under job_lock, and a VM context torn down later
 * (pvr_apple_vm_fini() at the client's exit) finds booted cleared and
 * leaves the powered-off GPU's MMU registers alone.
 */
void pvr_apple_shutdown(struct pvr_device *pvr_dev)
{
	struct pvr_apple *apple = pvr_dev->apple;

	if (!apple)
		return;
	if (apple->cube) {
		kthread_stop(apple->cube);
		apple->cube = NULL;
	}
	cancel_delayed_work_sync(&apple->idle_work);
	mutex_lock(&apple->job_lock);
	apple->wedged = true;
	if (apple->booted)
		pvr_apple_fw_stop(apple, NULL, NULL);
	mutex_unlock(&apple->job_lock);
	dev_info(apple->dev, "GFX firmware stopped for shutdown\n");
}

/*
 * The driver goes away (rmmod; sysfs unbind is not offered, see pvr_drv.c):
 * no client is left, since every open file, mapping and exported buffer
 * holds the module. The firmware is stopped as for a kexec, so the next
 * probe (the module loaded again) boots it from a clean image, and the
 * runtime PM reference taken at init is dropped. The devm resources (RTKit,
 * window, heap, devfreq) go after this, in the device's unbind cleanup.
 */
void pvr_apple_fw_fini(struct pvr_device *pvr_dev)
{
	struct pvr_apple *apple = pvr_dev->apple;
	int perr = 0, serr = 0;
	bool was_booted;

	if (apple->cube) {
		kthread_stop(apple->cube);
		apple->cube = NULL;
	}
	if (apple->sched_ready) {
		/* every context, hence every entity, is gone by now */
		drm_sched_fini(&apple->sched);
		apple->sched_ready = false;
	}
	cancel_delayed_work_sync(&apple->idle_work);
	mutex_lock(&apple->job_lock);
	apple->wedged = true;		/* nothing reaches the firmware any more */
	apple->base_job = false;
	was_booted = apple->booted;
	if (was_booted)
		pvr_apple_fw_stop(apple, &perr, &serr);
	mutex_unlock(&apple->job_lock);
	if (was_booted)
		dev_info(apple->dev, "GFX firmware stopped: Fender state 0 %d, RTKit shutdown %d\n",
			 perr, serr);
	if (apple->initialized) {
		/* powered down while idle, the reference is already dropped */
		if (!apple->rpm_dropped)
			pm_runtime_put_noidle(apple->dev);
		apple->rpm_dropped = false;
		apple->initialized = false;
	}
	/* the GPU is stopped: its mappings can go */
	pvr_apple_unmap_runs(apple);
}

/* ---- client jobs: renders (K2c-3) and compute jobs ---- */

static_assert(sizeof(struct pvr_apple_render) == 152);
static_assert(offsetof(struct pvr_apple_render, stencil_va) == 144);
static_assert(offsetof(struct pvr_apple_render, samples) == 128);
static_assert(offsetof(struct pvr_apple_render, eot_prog) == 120);
static_assert(offsetof(struct pvr_apple_render, bg_prog) == 104);
static_assert(offsetof(struct pvr_apple_render, oclqry_va) == 96);
static_assert(offsetof(struct pvr_apple_render, scissor_va) == 80);
static_assert(offsetof(struct pvr_apple_render, depth_va) == 64);

/*
 * ISP tiles per macrotile the job's tiler areas hold (GFX_TA_BIG_HEAP: 128
 * KiB each for the TPC, 8 bytes per ISP tile of each of the 16
 * macrotiles, and the region headers, 5 bytes): 4096 x 4096 in 32x32
 * tiles, half that in 32x16 tiles.
 */
#define PVR_APPLE_RENDER_MAX_MTILE_UTILES	1024

/* Check a render job's command stream; fill the target it describes. */
static int pvr_apple_render_check(struct pvr_device *pvr_dev, const struct pvr_apple_render *r,
				  struct gfx_target *t)
{
	const bool twiddled = r->flags & PVR_APPLE_RENDER_TWIDDLED;
	const bool client = r->flags & PVR_APPLE_RENDER_CLIENT_PROGRAMS;
	const bool sep = r->flags & PVR_APPLE_RENDER_STENCIL_SEPARATE;
	const u32 bpp = r->format < GFX_FMT_COUNT ? gfx_fmt_bpp(r->format) : 4;
	const u64 target_size = twiddled
		? (u64)bpp * roundup_pow_of_two(r->width) * roundup_pow_of_two(r->height)
		: (u64)r->stride_px * bpp * r->height;

	const u32 depth = PVR_APPLE_RENDER_DEPTH_LOAD | PVR_APPLE_RENDER_DEPTH_STORE;
	const u32 stencil = PVR_APPLE_RENDER_STENCIL_LOAD | PVR_APPLE_RENDER_STENCIL_STORE;
	/* every sample in the depth and stencil planes (iOS's msaa4-ds: x 4) */
	const u64 samples = client ? r->samples : 1;
	const u64 depth_size = samples * (r->flags & PVR_APPLE_RENDER_DEPTH_16
		? pvr_apple_depth16_size(r->width, r->height)
		: pvr_apple_depth_size(r->width, r->height));
	const u64 stencil_size = samples * pvr_apple_stencil_size(r->width, r->height);
	const u64 stencil_offset = (samples * pvr_apple_depth_size(r->width, r->height) +
				    16383) & ~16383ULL;
	const u64 zs_size = (r->flags & stencil) && !sep ? stencil_offset + stencil_size
							 : depth_size;

	if (r->magic != PVR_APPLE_RENDER_MAGIC || r->format >= GFX_FMT_COUNT || r->_reserved ||
	    r->_reserved2 || r->stencil_clear > 0xff ||
	    (r->flags & ~(PVR_APPLE_RENDER_LOAD | depth | stencil | PVR_APPLE_RENDER_DEPTH_16 |
			  PVR_APPLE_RENDER_TWIDDLED | PVR_APPLE_RENDER_SCISSOR |
			  PVR_APPLE_RENDER_DEPTH_BIAS | PVR_APPLE_RENDER_OCCLUSION |
			  PVR_APPLE_RENDER_CLIENT_PROGRAMS | PVR_APPLE_RENDER_STENCIL_SEPARATE)) ||
	    (client && ((r->flags & PVR_APPLE_RENDER_LOAD) ||
			(r->samples != 1 && r->samples != 2 && r->samples != 4) ||
			r->pixel_bytes < 8 || r->pixel_bytes > 64 || r->pixel_bytes % 8 ||
			(r->tile_h != 32 && r->tile_h != 16) ||
			32 * r->tile_h * r->samples * r->pixel_bytes >
			PVR_APPLE_RENDER_MAX_TILE_BYTES ||
			gfx_mtile_tiles(r->width, r->height) * (32 / r->tile_h) >
			PVR_APPLE_RENDER_MAX_MTILE_UTILES)) ||
	    (sep && (!(r->flags & stencil) || r->stencil_va % 256 ||
		     !pvr_find_heap_containing(pvr_dev, r->stencil_va, stencil_size))) ||
	    ((r->flags & PVR_APPLE_RENDER_SCISSOR) && (r->scissor_va % 16 ||
	      !pvr_find_heap_containing(pvr_dev, r->scissor_va, PVR_APPLE_RENDER_TABLE_SIZE))) ||
	    ((r->flags & PVR_APPLE_RENDER_DEPTH_BIAS) && (r->dbias_va % 16 ||
	      !pvr_find_heap_containing(pvr_dev, r->dbias_va, PVR_APPLE_RENDER_TABLE_SIZE))) ||
	    ((r->flags & PVR_APPLE_RENDER_OCCLUSION) && (r->oclqry_va % 16 ||
	      !pvr_find_heap_containing(pvr_dev, r->oclqry_va, PVR_APPLE_RENDER_OCCLUSION_SIZE))) ||
	    (twiddled && (r->format == GFX_FMT_X2R10G10B10 || r->stride_px)) ||
	    ((r->flags & PVR_APPLE_RENDER_DEPTH_16) &&
	     ((r->flags & stencil) || !(r->flags & depth) || r->depth_clear > 0xffff)) ||
	    ((r->flags & (depth | stencil)) && (r->depth_va % 16384 ||
	      !pvr_find_heap_containing(pvr_dev, r->depth_va, zs_size))) ||
	    ((r->flags & PVR_APPLE_RENDER_LOAD) && r->format == GFX_FMT_X2R10G10B10) ||
	    !r->width || r->width > PVR_APPLE_RENDER_MAX_W ||
	    !r->height || r->height > PVR_APPLE_RENDER_MAX_H ||
	    (!twiddled && (r->stride_px < r->width || r->stride_px * bpp % 16 ||
			   r->stride_px > 4096)) ||
	    r->target_va % 16 || r->stream_va % 16 ||
	    !pvr_find_heap_containing(pvr_dev, r->target_va, target_size) ||
	    !pvr_find_heap_containing(pvr_dev, r->stream_va, GFX_DRAW_STREAM_SIZE))
		return -EINVAL;
	t->fb_pa = 0;
	t->stride_px = r->stride_px;
	t->rows = r->height;
	t->width = r->width;
	t->height = r->height;
	t->format = r->format;
	t->load = !!(r->flags & PVR_APPLE_RENDER_LOAD);
	t->twiddled = twiddled;
	t->scissor_va = r->flags & PVR_APPLE_RENDER_SCISSOR ? r->scissor_va : 0;
	t->dbias_va = r->flags & PVR_APPLE_RENDER_DEPTH_BIAS ? r->dbias_va : 0;
	t->oclqry_va = r->flags & PVR_APPLE_RENDER_OCCLUSION ? r->oclqry_va : 0;
	t->depth_va = r->flags & (depth | stencil) ? r->depth_va : 0;
	t->depth_clear = r->depth_clear;
	t->depth_load = !!(r->flags & PVR_APPLE_RENDER_DEPTH_LOAD);
	t->depth_store = !!(r->flags & PVR_APPLE_RENDER_DEPTH_STORE);
	t->depth16 = !!(r->flags & PVR_APPLE_RENDER_DEPTH_16);
	t->stencil_va = !(r->flags & stencil) ? 0 : sep ? r->stencil_va
						      : r->depth_va + stencil_offset;
	t->stencil_clear = r->stencil_clear;
	t->stencil_load = !!(r->flags & PVR_APPLE_RENDER_STENCIL_LOAD);
	t->stencil_store = !!(r->flags & PVR_APPLE_RENDER_STENCIL_STORE);
	t->client_progs = client;
	if (client) {
		t->bg_prog[0] = r->bg_prog[0];
		t->bg_prog[1] = r->bg_prog[1];
		t->eot_prog[0] = r->eot_prog[0];
		t->eot_prog[1] = r->eot_prog[1];
		t->samples = r->samples;
		t->pixel_bytes = r->pixel_bytes;
		t->tile_h = r->tile_h;
	}
	return 0;
}

/*
 * One client render, start to end: switch the GPU to the client's VM,
 * invalidate its TLB (the client may have remapped; powervr's own flush
 * needs Imagination's firmware), rewrite the per-render part of the kernel's
 * job (gfx_client_frame()) and run the TA, then the 3D, each waited for until
 * retired (stamp, then event), on the next ring entry. A render that does not
 * complete stops all further jobs.
 */
static int pvr_apple_render(struct pvr_apple *apple, struct pvr_vm_context *vm_ctx,
			    const struct gfx_target *t, const u32 rgba[4], u64 stream_va,
			    u64 target_va)
{
	struct pvr_device *pvr_dev = apple->pvr_dev;
	s64 ta_us = 0, d3_us = 0;
	u32 k;
	int err;

	mutex_lock(&apple->job_lock);
	pvr_apple_job_begin(apple);	/* powered down while idle: up again, or wedged */
	if (apple->wedged)
		err = -EIO;
	else if (!apple->base_job)
		err = -ENODEV;
	else if (apple->cube)
		err = -EBUSY;
	else
		err = pvr_apple_switch_vm(pvr_dev, vm_ctx);
	if (!err)
		err = pvr_apple_tlb_inval(apple);
	if (!err) {
		k = apple->next_frame++;
		gfx_client_frame(apple->heap, k, t, rgba, stream_va, target_va);
		pvr_apple_busy_begin(apple);
		err = pvr_apple_run_frame(apple, k, &ta_us, &d3_us);
		pvr_apple_busy_end(apple);
		if (err) {
			dev_err(apple->dev, "client render (frame %u) did not complete: %d\n", k, err);
			apple->wedged = !pvr_apple_recover(apple);
		} else {
			dev_dbg(apple->dev, "client render %ux%u (frame %u): tiler %lld us, 3D %lld us\n",
				t->width, t->height, k, ta_us, d3_us);
		}
	}
	pvr_apple_idle_arm(apple);
	mutex_unlock(&apple->job_lock);
	return err;
}

/*
 * One client compute job, start to end: switch the GPU to the client's VM,
 * invalidate its TLB, queue the compute command on work ring 2 for the
 * client's CDM stream (gfx_compute_submit()), ring the doorbell, wait for
 * the command's completion record, then for the firmware's retirement
 * event. A job that does not complete stops all further jobs.
 */
static_assert(sizeof(struct pvr_apple_compute) == 32);

static int pvr_apple_compute_check(struct pvr_device *pvr_dev, const struct pvr_apple_compute *c)
{
	if (c->magic != PVR_APPLE_COMPUTE_MAGIC || c->flags || c->_reserved0 || c->_reserved1 ||
	    c->stream_va % 16 || !pvr_find_heap_containing(pvr_dev, c->stream_va, 16))
		return -EINVAL;
	return 0;
}

/*
 * After a compute job that did not complete: what the firmware wrote. The
 * stamps (0x11111111 started, 0x44444444 after compute done, 0x22222222
 * finalized, the completion record), op 41's words (its zero words, the
 * counter, the launch records), ring 2's and the event ring's indices, the
 * in-flight count and the GPU MMU's fault registers.
 */
static void pvr_apple_compute_dump(struct pvr_apple *apple)
{
	const u32 S = GFX_COMPUTE_BASE, cmd = S + 0x4000, stamp = S + 0xd000, misc = S + 0x10000;
	const u32 *h = apple->heap;

	dev_err(apple->dev, "compute: stamps %08x %08x %08x %08x %08x, cmd +0x274 %08x +0x2bc %08x\n",
		h[(stamp + 0xc) / 4], h[stamp / 4], h[(stamp + 4) / 4], h[(stamp + 8) / 4],
		h[(stamp + 0x10) / 4], h[(cmd + 0x274) / 4], h[(cmd + 0x2bc) / 4]);
	dev_err(apple->dev, "compute: counter %08x %08x, zero words %08x %08x %08x %08x, launch %*ph\n",
		h[misc / 4], h[(misc + 4) / 4], h[(misc + 0x10) / 4], h[(misc + 0x14) / 4],
		h[(misc + 0x18) / 4], h[(misc + 0x1c) / 4], 0x30, apple->heap + misc + 0x100);
	dev_err(apple->dev, "compute: ring 2 idx %*ph, events %08x/%08x, in flight %08x\n",
		0x28, apple->heap + GFX_RING_IDX(2), h[(GFX_EVENT_IDX + 0x20) / 4],
		h[GFX_EVENT_IDX / 4], h[HEAP_X_INFLIGHT / 4]);
	dev_err(apple->dev, "compute: cmd %*ph, ctx %08x fence %08x %08x\n", 0x20, apple->heap + cmd,
		h[(S + 0x8000) / 4], h[(S + 0xe000) / 4], h[(S + 0xe008) / 4]);
	dev_err(apple->dev, "compute: GPU MMU fault %08x status %08x info %08x va>>8 %08x\n",
		pvr_cr_read32(apple->pvr_dev, 0x17018), pvr_cr_read32(apple->pvr_dev, 0x17028),
		pvr_cr_read32(apple->pvr_dev, 0x17040), pvr_cr_read32(apple->pvr_dev, 0x17044));
}

static int pvr_apple_compute(struct pvr_apple *apple, struct pvr_vm_context *vm_ctx,
			     u64 stream_va)
{
	struct pvr_device *pvr_dev = apple->pvr_dev;
	s64 us = 0;
	u32 k;
	int err;

	mutex_lock(&apple->job_lock);
	pvr_apple_job_begin(apple);	/* powered down while idle: up again, or wedged */
	if (apple->wedged)
		err = -EIO;
	else if (apple->cube)
		err = -EBUSY;
	else
		err = pvr_apple_switch_vm(pvr_dev, vm_ctx);
	if (!err)
		err = pvr_apple_tlb_inval(apple);
	if (!err) {
		k = apple->next_compute++;
		gfx_compute_submit(apple->heap, GFX_COMPUTE_BASE, GFX_RING2_ENT, k, stream_va);
		pvr_apple_busy_begin(apple);
		err = pvr_apple_doorbell(apple);
		if (!err)
			err = pvr_apple_wait_word(apple, GFX_COMPUTE_DONE_OFF(GFX_COMPUTE_BASE),
						  gfx_compute_done(k), &us);
		pvr_apple_busy_end(apple);
		if (!err)
			err = pvr_apple_wait_retired(apple);
		if (err) {
			dev_err(apple->dev, "client compute job (run %u, stream %#llx) did not complete: %d\n",
				k, stream_va, err);
			pvr_apple_compute_dump(apple);
			apple->wedged = !pvr_apple_recover(apple);
		} else {
			dev_dbg(apple->dev, "client compute job (run %u): %lld us\n", k, us);
		}
	}
	pvr_apple_idle_arm(apple);
	mutex_unlock(&apple->job_lock);
	return err;
}

/*
 * A job that stopped the GPU (no completion: -ETIMEDOUT, or a GPU MMU
 * fault: -EFAULT): its client is guilty and the firmware was restarted.
 */
static bool pvr_apple_job_hung(int err)
{
	return err == -ETIMEDOUT || err == -EFAULT;
}

/* ---- the scheduler for client contexts (K2c-4) ---- */

/*
 * A context's guilt: set when one of its jobs hung the GPU. Its entity's
 * guilty flag (the scheduler then cancels the context's queued jobs, and
 * pvr_apple_queue_job() refuses new ones), shared with the context's jobs
 * by reference: drm_sched clears a job's entity pointer when it takes the
 * job off the entity's queue, before run_job, so the job cannot reach the
 * flag through it, and the context may be gone by the time the job ends.
 */
struct pvr_apple_guilt {
	refcount_t ref;
	atomic_t hung;
};

static void pvr_apple_guilt_put(struct pvr_apple_guilt *g)
{
	if (g && refcount_dec_and_test(&g->ref))
		kfree(g);
}

/* A context's entity on the Apple scheduler, with its guilt. */
struct pvr_apple_entity {
	struct drm_sched_entity base;
	struct pvr_apple_guilt *guilt;
};

struct pvr_apple_job {
	struct drm_sched_job base;
	struct pvr_apple *apple;
	struct pvr_vm_context *vm_ctx;		/* referenced: the context may go first */
	struct pvr_apple_guilt *guilt;		/* referenced: its context's */
	bool compute;				/* a compute job: stream_va only */
	struct gfx_target t;
	u32 rgba[4];
	u64 stream_va, target_va;
};

static const char *pvr_apple_fence_driver_name(struct dma_fence *fence)
{
	return "powervr";
}

static const char *pvr_apple_fence_timeline_name(struct dma_fence *fence)
{
	return "apple-gpu";
}

static const struct dma_fence_ops pvr_apple_fence_ops = {
	.get_driver_name = pvr_apple_fence_driver_name,
	.get_timeline_name = pvr_apple_fence_timeline_name,
};

/*
 * The render runs here, from the scheduler's work queue: the GPU does one
 * render at a time and the firmware's completion is read from its stamps
 * and events, so the job's hardware fence is signalled (with the error, if
 * the render failed) before it is returned.
 */
static struct dma_fence *pvr_apple_run_job(struct drm_sched_job *sched_job)
{
	struct pvr_apple_job *job = container_of(sched_job, struct pvr_apple_job, base);
	struct pvr_apple *apple = job->apple;
	struct dma_fence *fence;
	int err;

	fence = kzalloc(sizeof(*fence), GFP_KERNEL);
	if (!fence)
		return ERR_PTR(-ENOMEM);
	dma_fence_init(fence, &pvr_apple_fence_ops, &apple->fence_lock, apple->fence_ctx,
		       ++apple->fence_seqno);

	err = sched_job->s_fence->finished.error;	/* a failed dependency, a killed entity */
	if (!err && job->compute)
		err = pvr_apple_compute(apple, job->vm_ctx, job->stream_va);
	else if (!err)
		err = pvr_apple_render(apple, job->vm_ctx, &job->t, job->rgba, job->stream_va,
				       job->target_va);
	/* a job that hung the GPU: the context's later jobs are cancelled (its entity's guilty flag) */
	if (pvr_apple_job_hung(err) && job->guilt)
		atomic_set(&job->guilt->hung, 1);
	if (err)
		dma_fence_set_error(fence, err);
	dma_fence_signal(fence);
	return fence;
}

static enum drm_gpu_sched_stat pvr_apple_timedout_job(struct drm_sched_job *sched_job)
{
	/* run_job returns signalled fences: a job cannot hang in the scheduler */
	return DRM_GPU_SCHED_STAT_NO_HANG;
}

static void pvr_apple_free_job(struct drm_sched_job *sched_job)
{
	struct pvr_apple_job *job = container_of(sched_job, struct pvr_apple_job, base);

	drm_sched_job_cleanup(sched_job);
	pvr_vm_context_put(job->vm_ctx);
	pvr_apple_guilt_put(job->guilt);
	kfree(job);
}

static const struct drm_sched_backend_ops pvr_apple_sched_ops = {
	.run_job = pvr_apple_run_job,
	.timedout_job = pvr_apple_timedout_job,
	.free_job = pvr_apple_free_job,
};

static int pvr_apple_sched_init(struct pvr_apple *apple)
{
	const struct drm_sched_init_args args = {
		.ops = &pvr_apple_sched_ops,
		.submit_wq = apple->pvr_dev->sched_wq,
		.timeout_wq = apple->pvr_dev->sched_wq,
		.num_rqs = DRM_SCHED_PRIORITY_COUNT,
		.credit_limit = 64,
		.hang_limit = 0,
		.timeout = msecs_to_jiffies(10000),
		.name = "pvr-apple-render",
		.dev = apple->dev,
	};
	int err;

	apple->fence_ctx = dma_fence_context_alloc(1);
	err = drm_sched_init(&apple->sched, &args);
	if (!err)
		apple->sched_ready = true;
	return err;
}

/* A render or compute context: one entity on the Apple scheduler. */
int pvr_apple_context_init(struct pvr_context *ctx)
{
	struct pvr_apple *apple = ctx->pvr_dev->apple;
	struct drm_gpu_scheduler *sched = &apple->sched;
	struct pvr_apple_entity *e;
	int err;

	if (!apple->sched_ready)
		return -ENODEV;
	e = kzalloc(sizeof(*e), GFP_KERNEL);
	if (e)
		e->guilt = kzalloc(sizeof(*e->guilt), GFP_KERNEL);
	if (!e || !e->guilt) {
		kfree(e);
		return -ENOMEM;
	}
	refcount_set(&e->guilt->ref, 1);
	err = drm_sched_entity_init(&e->base, DRM_SCHED_PRIORITY_NORMAL, &sched, 1,
				    &e->guilt->hung);
	if (err) {
		kfree(e->guilt);
		kfree(e);
		return err;
	}
	ctx->apple_entity = &e->base;
	return 0;
}

/* The context goes away: its queued jobs run (or are dropped on timeout) first. */
void pvr_apple_context_fini(struct pvr_context *ctx)
{
	struct pvr_apple_entity *e;

	if (!ctx->apple_entity)
		return;
	e = container_of(ctx->apple_entity, struct pvr_apple_entity, base);
	drm_sched_entity_destroy(&e->base);
	pvr_apple_guilt_put(e->guilt);
	kfree(e);
	ctx->apple_entity = NULL;
}

/*
 * A job on a client context (a render on a render context, a compute job on
 * a compute context): dependencies and signals from its sync operations.
 * r and t for a render, c for a compute job.
 */
static int pvr_apple_queue_job(struct pvr_device *pvr_dev, struct pvr_file *pvr_file,
			       const struct drm_pvr_job *args, const struct pvr_apple_render *r,
			       const struct gfx_target *t, const struct pvr_apple_compute *c)
{
	struct drm_pvr_sync_op *sync_ops = NULL;
	struct pvr_apple_guilt *guilt;
	struct pvr_apple_job *job;
	struct pvr_context *ctx;
	struct xarray signal_array;
	int err;

	ctx = pvr_context_lookup(pvr_file, args->context_handle);
	if (!ctx)
		return -EINVAL;
	if (!ctx->apple_entity ||
	    ctx->type != (c ? DRM_PVR_CTX_TYPE_COMPUTE : DRM_PVR_CTX_TYPE_RENDER)) {
		err = -EINVAL;
		goto out_put_ctx;
	}
	/*
	 * A context whose job hung the GPU (its entity's guilty flag, set by
	 * pvr_apple_run_job()) gets no more jobs, as a client of the
	 * synchronous path does (apple_hung): its later jobs would be dropped
	 * silently, and the client would never learn its renders fail.
	 */
	guilt = container_of(ctx->apple_entity, struct pvr_apple_entity, base)->guilt;
	if (atomic_read(&guilt->hung)) {
		err = -EIO;
		goto out_put_ctx;
	}
	if (args->sync_ops.count) {
		err = PVR_UOBJ_GET_ARRAY(sync_ops, &args->sync_ops);
		if (err)
			goto out_put_ctx;
	}

	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (!job) {
		err = -ENOMEM;
		goto out_free_ops;
	}
	job->apple = pvr_dev->apple;
	job->vm_ctx = pvr_vm_context_get(ctx->vm_ctx);
	refcount_inc(&guilt->ref);
	job->guilt = guilt;
	if (c) {
		job->compute = true;
		job->stream_va = c->stream_va;
	} else {
		job->t = *t;
		memcpy(job->rgba, r->clear_rgba, sizeof(job->rgba));
		job->stream_va = r->stream_va;
		job->target_va = r->target_va;
	}

	err = drm_sched_job_init(&job->base, ctx->apple_entity, 1, NULL,
				 from_pvr_file(pvr_file)->client_id);
	if (err) {
		pvr_vm_context_put(job->vm_ctx);
		pvr_apple_guilt_put(job->guilt);
		kfree(job);
		goto out_free_ops;
	}

	xa_init_flags(&signal_array, XA_FLAGS_ALLOC);
	err = pvr_sync_signal_array_collect_ops(&signal_array, from_pvr_file(pvr_file),
						args->sync_ops.count, sync_ops);
	if (!err)
		err = pvr_sync_add_deps_to_job(pvr_file, &job->base, args->sync_ops.count,
					       sync_ops, &signal_array);
	if (!err) {
		drm_sched_job_arm(&job->base);
		err = pvr_sync_signal_array_update_fences(&signal_array, args->sync_ops.count,
							  sync_ops, &job->base.s_fence->finished);
	}
	if (err) {
		drm_sched_job_cleanup(&job->base);
		pvr_vm_context_put(job->vm_ctx);
		pvr_apple_guilt_put(job->guilt);
		kfree(job);
	} else {
		/* from here on the job's finished fence is visible */
		drm_sched_entity_push_job(&job->base);
		pvr_sync_signal_array_push_fences(&signal_array);
	}
	pvr_sync_signal_array_cleanup(&signal_array);
out_free_ops:
	kvfree(sync_ops);
out_put_ctx:
	pvr_context_put(ctx);
	return err;
}

/**
 * pvr_apple_submit_jobs() - SUBMIT_JOBS on the A11
 * @pvr_dev: Target device.
 * @pvr_file: The client.
 * @args: The ioctl's arguments.
 *
 * One job of type DRM_PVR_JOB_TYPE_COMPUTE (no flags) whose command stream is
 * a &struct pvr_apple_compute, or of type DRM_PVR_JOB_TYPE_GEOMETRY (no
 * flags, no HWRT dataset) whose command stream is a &struct pvr_apple_render:
 *
 *  - with a context handle (K2c-4; a render context for a render, a compute
 *    context for a compute job): the job is queued on the context's entity
 *    and the ioctl returns at once; the job waits for the sync operations'
 *    WAIT fences and its finished fence goes to their SIGNAL syncobjs
 *    (binary or timeline). The VM is the context's (the job's
 *    vm_context_handle must be 0);
 *  - without one (K2c-3): the job runs synchronously in the VM named by
 *    vm_context_handle and the ioctl returns when it has completed; no sync
 *    operations.
 *
 * A render needs the kernel's job in the heap (run at probe: the
 * self-test's, or without a self-test a clear of the driver's own 64x64
 * target); neither runs while the self-test's cube does (selftest 2/3).
 *
 * Return: 0, -%EINVAL for a malformed job, or the queueing or job error
 * (-%ENODEV without a kernel job for a render, -%EBUSY while the cube runs,
 * -%EIO after an earlier job failed, -%ETIMEDOUT if the firmware did not
 * complete it).
 */
int pvr_apple_submit_jobs(struct pvr_device *pvr_dev, struct pvr_file *pvr_file,
			  struct drm_pvr_ioctl_submit_jobs_args *args)
{
	struct pvr_apple *apple = pvr_dev->apple;
	struct pvr_vm_context *vm_ctx;
	struct pvr_apple_compute c;
	struct pvr_apple_render r;
	struct drm_pvr_job job;
	struct gfx_target t = {};
	int err;

	if (args->jobs.count != 1 || !args->jobs.stride)
		return -EINVAL;
	err = copy_struct_from_user(&job, sizeof(job), u64_to_user_ptr(args->jobs.array),
				    args->jobs.stride);
	if (err)
		return err;
	if (job.type == DRM_PVR_JOB_TYPE_COMPUTE) {
		if (job.flags || job.hwrt.set_handle || job.hwrt.data_index ||
		    job.cmd_stream_len != sizeof(c))
			return -EINVAL;
		if (copy_from_user(&c, u64_to_user_ptr(job.cmd_stream), sizeof(c)))
			return -EFAULT;
		err = pvr_apple_compute_check(pvr_dev, &c);
		if (err)
			return err;
		if (job.context_handle) {
			if (c.vm_context_handle)
				return -EINVAL;
			return pvr_apple_queue_job(pvr_dev, pvr_file, &job, NULL, NULL, &c);
		}
		if (job.sync_ops.count)
			return -EINVAL;
		if (atomic_read(&pvr_file->apple_hung))
			return -EIO;
		vm_ctx = pvr_vm_context_lookup(pvr_file, c.vm_context_handle);
		if (!vm_ctx)
			return -EINVAL;
		err = pvr_apple_compute(apple, vm_ctx, c.stream_va);
		pvr_vm_context_put(vm_ctx);
		if (pvr_apple_job_hung(err))
			atomic_set(&pvr_file->apple_hung, 1);
		return err;
	}
	/* the 64-byte command (no depth buffer), the 80-byte one (no tables),
	 * the 96-byte one (no occlusion queries), the 104-byte one (no client
	 * programs or separate stencil) or the whole one */
	if (job.type != DRM_PVR_JOB_TYPE_GEOMETRY || job.flags ||
	    job.hwrt.set_handle || job.hwrt.data_index ||
	    (job.cmd_stream_len != sizeof(r) &&
	     job.cmd_stream_len != offsetof(struct pvr_apple_render, bg_prog) &&
	     job.cmd_stream_len != offsetof(struct pvr_apple_render, oclqry_va) &&
	     job.cmd_stream_len != offsetof(struct pvr_apple_render, scissor_va) &&
	     job.cmd_stream_len != offsetof(struct pvr_apple_render, depth_va)))
		return -EINVAL;
	memset(&r, 0, sizeof(r));
	if (copy_from_user(&r, u64_to_user_ptr(job.cmd_stream), job.cmd_stream_len))
		return -EFAULT;
	err = pvr_apple_render_check(pvr_dev, &r, &t);
	if (err)
		return err;

	if (job.context_handle) {
		if (r.vm_context_handle)
			return -EINVAL;
		return pvr_apple_queue_job(pvr_dev, pvr_file, &job, &r, &t, NULL);
	}

	if (job.sync_ops.count)
		return -EINVAL;
	/* a client whose job hung the GPU gets no more time on it: each hang costs about 2 s */
	if (atomic_read(&pvr_file->apple_hung))
		return -EIO;
	vm_ctx = pvr_vm_context_lookup(pvr_file, r.vm_context_handle);
	if (!vm_ctx)
		return -EINVAL;
	err = pvr_apple_render(apple, vm_ctx, &t, r.clear_rgba, r.stream_va, r.target_va);
	pvr_vm_context_put(vm_ctx);
	if (pvr_apple_job_hung(err))
		atomic_set(&pvr_file->apple_hung, 1);
	return err;
}

/*
 * Static device information: Apple's firmware carries no IMG header. Three
 * clusters (the A11's per-cluster units, docs/GPU.md), 32x32-pixel tiles,
 * 40-bit GPU virtual and physical addresses (Rogue page tables, 16 KiB
 * pages; the firmware's 40-bit DMA).
 */
void pvr_apple_device_info_init(struct pvr_device *pvr_dev)
{
	pvr_dev->features.has_num_clusters = true;
	pvr_dev->features.num_clusters = 3;
	pvr_dev->features.has_phys_bus_width = true;
	pvr_dev->features.phys_bus_width = 40;
	pvr_dev->features.has_virtual_address_space_bits = true;
	pvr_dev->features.virtual_address_space_bits = 40;
	pvr_dev->features.has_tile_size_x = true;
	pvr_dev->features.tile_size_x = 32;
	pvr_dev->features.has_tile_size_y = true;
	pvr_dev->features.tile_size_y = 32;
}
