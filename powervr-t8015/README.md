# powervr-t8015: the A11 GPU driver as a standalone module

The Apple A11 (T8015) GPU driver of x-droid's phase-1 kernel, built out of
tree: powervr with x-droid's Apple variant (`pvr_apple.c`, which drives the
GPU through Apple's firmware) and the A11 GPU library
(`xdroid-gfx-layout.c`, `xdroid-gfx-render.c`), in one module,
`powervr-t8015.ko`. Android uses it (OrchardLinux's kernel, which has its own
powervr for the A10). The DRM driver keeps powervr's name and UAPI, which
Mesa's xdroid driver opens on the render node.

**Status (2026-12-07):** the sources are the phase-1 tree's with every
patch in `kernel/phase1-patches/` applied, through 0072 (0072 changes
comments and one message and is in no build yet). That is all of
`docs/GPU-DRIVER.md`'s milestones, K1 to K4n:
- compute and render jobs for Mesa's driver, with which Android runs
  OpenGL ES 3.0 on the phone (`docs/MESA-G10.md`, `docs/ANDROID-GPU.md`);
- a firmware restart after a job that hangs or faults (0047, 0061, 0063);
- the GPU's clock scaled with the load by devfreq, and the GPU as a thermal
  cooling device (0052, 0054, 0058);
- the GPU powered down after a second without a job and for system sleep
  (0070, 0071);
- unloading and reloading (0060, 0062).

What is open is listed at the top of `docs/GPU-DRIVER.md`.

**The sources are copies** of the phase-1 tree's
`drivers/gpu/drm/imagination` and `drivers/soc/apple/xdroid-gfx-*`
(`kernel/phase1-patches/`). Change them there, then run
`scripts/host/sync-powervr-t8015.sh`. The module's own differences are under
`PVR_T8015_MODULE`, which `Kbuild` defines (phase-1 patch 0050):
- the A11 alone in the match table;
- the platform driver named `powervr-t8015`;
- the A11's firmware, not Imagination's, in the module's information.

**Building:**

```
make KERNEL_SRC=<configured kernel> [O=<its build directory>]
make KERNEL_SRC=... modules_install
```

The kernel needs DRM with `DRM_GEM_SHMEM_HELPER`, `DRM_SCHED`, `DRM_GPUVM`,
`DRM_EXEC` (OrchardLinux: `CONFIG_DRM_POWERVR=y` brings them in),
`APPLE_RTKIT`, the Apple mailbox, and the GPU node and its mailbox in the
device tree (`kernel/android-patches/0008`). In the Android build, snowcastle
patch 0004 builds it as `TARGET_KERNEL_EXT_MODULES` and loads it from
`modules.load.normal`.

Optional, and the driver works without them:
- **Clock scaling** needs the GPU node's `operating-points-v2` table, which
  m1n1 fills at boot (`kernel/android-patches/0009`), and devfreq with the
  `simple_ondemand` governor. Without a table the GPU stays in performance
  state 1, the slowest.
- **The cooling device** needs `CONFIG_DEVFREQ_THERMAL` and thermal zones
  that name the GPU node (`kernel/android-patches/0016`, snowcastle patch
  0016).

**Parameters** (as `powervr_t8015.<name>=` on the kernel command line, or at
`insmod`; the phase-1 kernel's are `powervr.<name>`):

| Parameter | Default | Meaning |
| --- | --- | --- |
| `apple_enable` | off | `1` starts the GPU; the module is idle without it. Still needed: `scripts/build/build-lineage.sh` puts `powervr_t8015.apple_enable=1` on Android's command line |
| `apple_perf_state` | 0 | 0 scales the clock with the load; 1 (the slowest) up to the table's highest state fixes it. Writable at runtime |
| `apple_idle_off_ms` | 1000 | Milliseconds without a job before the firmware is stopped and the GPU's power domain released; 0 keeps the GPU on. Writable at runtime |
| `apple_job_timeout_ms` | 5000 | Milliseconds a job may run before it counts as hung and the firmware is restarted; at least 1000. Writable at runtime |
| `apple_sleeps`, `apple_wakes`, `apple_wake_us` | | Read-only: how often the GPU was powered down while idle, how often it was booted again for a job, and how long the last such boot took |
| `apple_selftest` | 0 | Bring-up on phase 1: 1 clears the screen, 2 turns a cube, 3 probes the VM switch first. The Android build does not set it |
| `apple_heap_tables` | off | Bring-up: the GPU's page tables in the firmware heap, as the lab builds them, instead of powervr's |

**Runtime power management.** The driver holds a runtime PM reference
while the firmware runs. After `apple_idle_off_ms` without a job it stops
the firmware (Fender power state 0, RTKit shut down, run bit cleared),
stops the mailbox and drops the reference, so the GFX power domain goes
off; the next job boots the firmware again from a clean image, in about
12 ms on the phone. System sleep stops the firmware the same way. See
`docs/POWER.md`, "GPU idle power".

**Unloading.** The Apple variant offers no sysfs `unbind`. `rmmod` waits
for the last client, then stops the firmware (0060; three clean
rmmod/insmod cycles on the phone, 2026-11-28). An rmmod after an idle
power-down panicked the phone on 2026-11-28; 0062 fixes that and is in
these sources, but the fix has not been checked on the phone.

**The firmware** is `apple/gfx-t8015.bin`, loaded with `request_firmware`.
In the Android build it comes with the images: `build-lineage.sh` copies
`firmware/apple/gfx-t8015.bin` (cut out of iOS 16.7.16's kernelcache by
`scripts/host/gpu-firmware.py`, checked against `GPU_FIRMWARE_SHA256` in
`pins.env`) into the device tree's prebuilt firmware. `generate_firmware`
on the phone does not extract it: the phone's own iOS 16.1.1 kernelcache
carries another version (`docs/ANDROID-GPU.md`, stage 2).
