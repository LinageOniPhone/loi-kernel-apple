# iPhone X rear flash as a torch

`patches/0023-media-apple-isp-t8015-firmware-flash-torch.patch` goes on top of
`patches/0022-media-apple-isp-t8015-h10isp-camera.patch`. Apply both to a clean tree
at the pin in `upstream.toml`.

## Why it is needed

The T8015 ISP match data already offers a torch (`torch_max = 255`, rear
`.torch = true`), but `isp_has_torch()` also needs `strobe-gpios`. The D22 and
D221 ADTs (iOS 16.7.16) have `product/camera flash = 1` but no strobe or flash
GPIO anywhere. A walk of every ADT node in `d22.adt.bin` and `d221.adt.bin`
turned up only `isp/camera-strobe-color-cal` (`syscfg/STRB`) and
`backlight/pre-strobe-nit`. With the h10isp patch alone, the iPhone X never
registers the `white:flash` LED or the V4L2 flash controls.

The patch adds the DT boolean `apple,firmware-flash`, which says the firmware
reaches the flash without an AP strobe line. It sets that property in
`t8015-x.dtsi`. The flash gets no commands until something writes the LED or
the control.

## Host checks done

- `t8010_isp.o` builds with `W=1` and no warnings (clang, arm64, the
  workspace `.config`).
- `t8015-d22.dtb` and `t8015-d221.dtb` build, and both contain
  `apple,firmware-flash`.
- `git apply --check` passes on pin `451f0f574b73` with h10isp applied.

## Still open (on hardware)

1. Nobody has yet confirmed that the A11 firmware's `CMD_CH_TORCH_ON` (0x603)
   lights the LEDs. The level scale is also unknown: A10 uses 1-255 in 50 mA
   steps per driver and A9 uses sixths. Run the first test at level 1:
   `echo 1 > /sys/class/leds/white:flash/brightness`, then `0`. Do this only
   after the h10isp V4L2 bring-up works, because the torch boots the same
   firmware.
2. Android has no torch path. `CameraManager.setTorchMode` needs a camera
   provider HAL that implements `setTorchMode` and reports
   `android.flash.info.available`, and none exists (`camera.provider` is
   withheld in `bridges/subsystems.toml`). The quick-settings tile will stay
   missing until a provider maps torch onto `white:flash` or
   `V4L2_CID_FLASH_LED_MODE`. The lights HAL can't serve this, because
   `LightType` has no torch.
