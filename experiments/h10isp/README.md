# Experimental iPhone X camera ISP

This backport covers Linux V4L2 capture on the T8015/H10ISP. Both iPhone X
board trees use the same camera node, with Apple camera platform `0xa2`
and camera PMU reset on AP GPIO 207. Those values and the ISP/DART register
windows match the D22 and D221 Apple Device Trees from iOS 16.7.16. The
upstream driver was exercised on the D211 (iPhone 8 Plus), whose platform
is `0xa1`. The patch is an opt-in test for D22/D221 and leaves Android
camera feature declarations and the Android provider outside its scope.

The driver, shared ISP device tree, and Apple DART changes come from
[OrchardLinux/linux #297](https://github.com/OrchardLinux/linux/pull/297).
The hash-pinned `_01` sensor tuning files for platform `0xa2` come from the
iOS 14.5 D211 restore image via the
[Orchard firmware recipe](https://github.com/OrchardLinux/orchard/pull/692).
The iPhone X ISP image itself comes from the D22/D221 shared iOS 16.7.16
restore image and is verified separately.

## Prepare a test build

Use a separate source tree at the pin in `upstream.toml`, with the LOI kernel
patches already applied. From the kernel repository:

```sh
git -C /path/to/test-linux apply --check "$PWD/patches/0022-media-apple-isp-t8015-h10isp-camera.patch"
git -C /path/to/test-linux apply "$PWD/patches/0022-media-apple-isp-t8015-h10isp-camera.patch"
cargo run --release -- build --source /path/to/test-linux --out out/h10isp-kernel
python3 experiments/h10isp/prepare-firmware.py d221 ../orchard out/h10isp-firmware
```

The firmware helper requires Orchard CLI 0.4.12 or compatible. It writes a
private tree with `lib/firmware/apple/isp-t8015-d22.bin` and the three sensor
set-files. Include those files under `/lib/firmware/apple` in the test ramdisk.

## Verify on hardware

Start with the rear camera. Check for three V4L2 nodes with `v4l2-ctl
--list-devices`. Select the node labeled rear and check `--list-formats-ext`
before attempting a short 1080p NV12 capture. Repeat on the front and
telephoto camera separately. Confirm that closing the last V4L2 handle and
reopening it succeeds, and check the kernel log for ISP firmware timeouts or
DART faults. There is one active capture channel at a time. Successful
V4L2 streaming establishes the kernel/firmware prerequisite for integrating
and validating an Android camera provider. The AOSP AIDL external camera
implementation in `hardware/interfaces/camera/device/default` accepts MJPEG
and Z16. An iPhone X provider also needs to handle padded NV12, use the V4L2
stride for its conversion, and expose the correct front and rear camera
metadata.
