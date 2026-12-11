# iPhone X audio bring-up

These separate test artifacts enable the Orchard ASoC card on D22 and D221.
Both boards use the iPhone 8 Plus driver stack with iPhone X wiring from the
iOS 16.7.16 (20H392) device trees. The CS42L75 codec uses SPI2 and AOP reset
GPIO 22. The CS35L26 earpiece amplifier uses I²C2 address 0x40 and AP reset
GPIO 9. The AOP handles the bottom speaker. MCA2 supplies playback, and MCA1
receives the microphone channels. The kernel config already builds these
drivers as modules.

From `loi-workspace`, build the test DTB from the same patched Linux source as
the Android kernel and extract the codec's CLP firmware locally:

```sh
sh loi-kernel-apple/experiments/audio/build-dtb.sh d221 out/linux out/audio-test
python3 loi-kernel-apple/experiments/audio/prepare-firmware.py d221 \
    --orchard-data orchard --out out/audio-test
```

Use `d22` in both commands for the Global model. The firmware script expects
Orchard's `fw build` command on `PATH`. It verifies the input and output
against the pinned SHA-256 values for the board and produces
`out/audio-test/lib/firmware/apple/cs42l75-clp.bin`. Keep the extracted file
local. For a test build, put it at
`out/<board>/firmware/vendor/firmware/apple/cs42l75-clp.bin` before building
the boot files. The boot builder copies the private firmware tree into
`/lib/firmware` in the initrd, where the codec can find it before Android
mounts `/vendor`.

On the experimental boot, check for the CS42L75 preset and CLP load messages,
the CS35L26 and AOP amplifier binds, and an `iPhone X` card in
`/proc/asound/cards`. Enumerate playback and capture with `tinypcminfo` before
testing the individual audio routes. Only route Android audio to ALSA after
both low-volume playback and microphone capture have been demonstrated.
The release build still uses the stub Android audio HAL.

The ADT describes the Taptic Engine separately under MCA5, with CS42L75
session, reconfiguration, gain and actuator hooks. The current codec driver
doesn't expose that path, so this experiment includes no vibrator service.
