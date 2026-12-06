# loi-kernel-apple — Android 17 / LineageOS 24 Kernel Layer for Apple A11 (iPhone X)

`loi-kernel-apple` maintains the Android 17 / LineageOS 24 kernel configuration fragments, Apple A11 (`T8015` — `d22` / `d221`) board descriptors, recovery initramfs recipe, and Rust build helper (`loi-kbuild`) used to layer Android/GSI requirements on top of mainline Apple A-series Linux kernels (such as OrchardLinux's `apple-16k` tree).

## What this repo layers onto mainline Apple Silicon Linux

| Config Fragment | Purpose |
| --- | --- |
| `configs/android17-base.cfg` | `CONFIG_ANDROID_BINDERFS`, `CONFIG_PSI`, `CONFIG_EROFS_FS`, `CONFIG_SECURITY_SELINUX`, Android eBPF/netfilter (`netd`), `CONFIG_MEMFD_CREATE`, `CONFIG_ASHMEM`/dmabuf heaps, `CONFIG_FUSE_FS` |
| `configs/apple-a11.cfg` | Apple A11 (`T8015`) SoC, NVMe ANS2, RTKit/AOP/SMC, Broadcom `brcmfmac` + `hci_bcm`, Z2 SPI touch, IIO sensors, V4L2 stateless video/ISP hooks, USB gadget (NCM + ADB FunctionFS) |
| `configs/16k-pages.cfg` | `CONFIG_ARM64_16K_PAGES=y` matching Apple A11 hardware MMU and Android 15+/17 16 KiB page support |

## Usage

```sh
# Validate and merge Android 17 + Apple A11 kernel config fragments
cargo run -- merge --board d221 --output ./out/a11-android17.config

# Print board DTB & loader targets
cargo run -- boards
```
