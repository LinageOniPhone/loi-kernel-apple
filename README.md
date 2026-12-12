# loi-kernel-apple — Android 17 kernel for Apple A11 (iPhone X)

This repo builds the Linux kernel for LineageOS 24 / Android 17 on iPhone X
(T8015: `d22` = iPhone10,3, `d221` = iPhone10,6). It starts from OrchardLinux's
pinned Apple 16K tree (Linux 7.3-rc1, see `upstream.toml`) and its
`orchard_apple16k_defconfig`, then adds Android's requirements.

Usually you build through [loi-workspace](https://github.com/LinageOniPhone/loi-workspace)
with `loi build --only kernel`. This repo also builds on its own:

```sh
cargo run --release -- build                 # clones the pinned tree into ./linux
cargo run --release -- build --source ~/src/orchard-linux --out out --jobs 16
cargo run --release -- build --config-only   # resolve and verify .config only
cargo run -- boards
```

`build` does the following:

1. Fetches `linux.url` at `linux.commit`, or checks that `--source` is at that commit.
   Then applies `patches/*.patch` in name order with `git apply`. The tree records
   what it holds in `.git/loi-patches` (name and blob id per patch), so each build
   applies only the new patches. A tree with local changes but no record, or a
   recorded patch that has since been edited, renamed or removed, stops the build:
   fetch the source again.
2. Runs `make orchard_apple16k_defconfig`, then `merge_config.sh` with the fragments, then `olddefconfig` (`ARCH=arm64 LLVM=1`, out of tree in `out/obj`).
3. Checks every option the fragments request against the final `.config`. It fails if any option was dropped or changed, and says when a symbol doesn't exist in the tree.
4. Builds `Image.gz`, both board DTBs and the modules.
5. Collects the results in `out/artifacts/`: `Image.gz`, `t8015-d22.dtb`, `t8015-d221.dtb`, `config`, `kernel.release` and `modules/`.
6. Flattens the modules into `out/artifacts/ramdisk-modules/` for Android's first-stage init: every `.ko`, a `modules.dep` with `/lib/modules/<name>.ko` paths, a `modules.load` listing all of them except bring-up drivers held back in `src/ramdisk.rs` (now `t8010_isp`, loaded by hand while the camera is tested), plus `modules.alias` and `modules.softdep`. All modules go in the ramdisk, so drivers that need firmware (`brcmfmac`, touch) probe while the ramdisk's `/lib/firmware` is reachable, and no vendor `modprobe` step is needed.

The host needs `clang lld llvm bc bison flex dtc pahole libelf openssl`. CI
(`.github/workflows/kernel.yml`) runs the same command on Ubuntu and uploads the artifacts.

## Config fragments

| Fragment | Adds |
| --- | --- |
| `configs/android17-base.cfg` | binderfs, PSI, EROFS (LZ4/LZMA), f2fs, FBE and fs-verity, loop/dm-verity (APEX), SELinux in the LSM stack, cgroups and uclamp, eBPF plus legacy iptables for netd, dmabuf heaps and sync_file, FunctionFS/NCM, uinput/uhid, zram, PM_SLEEP/SUSPEND/PM_WAKELOCKS, `/proc/config.gz` |
| `configs/apple-a11.cfg` | Pins the A11 drivers Android uses, with Orchard's values: AIC/RTKit/SART/DART, cpufreq/cpuidle, SMC (buttons, battery), NVMe, DSI panel and backlight, PowerVR, brcmfmac Wi-Fi, BCM UART Bluetooth, SPI touch, ASoC, V4L2 |
| `configs/16k-pages.cfg` | 16 KiB pages (Apple A11 MMU), which Android 15+ supports |

Changes from the first draft of the fragments:

- `CONFIG_APPLE_SMC` doesn't exist. It is now `CONFIG_MFD_MACSMC`, `CONFIG_INPUT_MACSMC` and `CONFIG_MACSMC_POWER`.
- `CONFIG_NETFILTER_XT_MATCH_QTAGUID` was removed from mainline and is dropped. netd uses eBPF instead.
- `CONFIG_ANDROID_BINDER_DEVICES=""` is no longer overridden. Orchard's `binder,hwbinder,vndbinder` is kept, and binderfs is added on top.
- The iptables filter, mangle and raw tables need `CONFIG_NETFILTER_XTABLES_LEGACY` and `CONFIG_IP{,6}_NF_IPTABLES_LEGACY`. `CONFIG_NET_CLS_BPF` and `CONFIG_NET_ACT_BPF` need `CONFIG_NET_SCHED` and `CONFIG_NET_CLS_ACT`. All of these are now set.
- `CFG80211`, `MEDIA_SUPPORT`, `VIDEO_DEV`, `NVME_APPLE`, `BT` and `SND` stay modules, as in Orchard. The first-stage ramdisk has to load `nvme-apple` before it can mount `/system`.
- Removed `CONFIG_DRM_KMS_HELPER` and `CONFIG_DRM_GEM_DMA_HELPER`. They are selected by drivers and can't be set directly.

## Suspend / resume

`tools/suspend-check.sh` runs on the phone, via `adb shell` as root or over USB SSH under Linux. It reports:

- `/sys/power` and `suspend_stats`;
- the busiest wakeup sources;
- whether the drivers needed after resume are bound: `brcmfmac`, `apple-hidspi-ts`, `apple-dsi-bl`, `macsmc*`, `nvme-apple`.

With `--suspend` it writes `freeze` once to `/sys/power/state`. Press the side button to wake the phone, then run the script again to compare.

What's known so far (`orchard/devices/*/device.toml`):

| Board | Linux (Orchard) | Android |
| --- | --- | --- |
| d221 | s2idle suspend and resume work: panel off, side button wakes it, Wi-Fi and touch come back | untested |
| d22 | untested | untested |

The Android config keeps `PM_SLEEP`, `SUSPEND`, `ARM_APPLE_CPUIDLE` and the resume drivers above. The build checks all of them.
