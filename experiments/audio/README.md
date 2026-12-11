# iPhone X audio bring-up

The d221 boot builder uses these helpers to enable the Orchard ASoC card on D22 and D221.
Both boards use the iPhone 8 Plus driver stack with iPhone X wiring from the
iOS 16.7.16 (20H392) device trees. The CS42L75 codec uses SPI2 and AOP reset
GPIO 22. The CS35L26 earpiece amplifier uses I²C2 address 0x40 and AP reset
GPIO 9. The AOP handles the bottom speaker. MCA2 supplies playback, and MCA1
receives the microphone channels. The kernel config already builds these
drivers as modules.

From `loi-workspace`, build the test DTB from the same patched Linux source as
the Android kernel and extract the codec CLP and SmartIO firmware locally:

```sh
sh loi-kernel-apple/experiments/audio/build-dtb.sh d221 out/linux out/audio-test
python3 loi-kernel-apple/experiments/audio/prepare-firmware.py d221 \
    --orchard-data orchard --out out/audio-test
```

The d221 boot step runs these helpers automatically. Orchard verifies the
20H392 inputs and the helper checks both output hashes before staging
`cs42l75-clp.bin` and `t8015-smartio.bin` in the vendor ramdisk under
`/lib/firmware/apple`. Keep both files local. The d22 build retains the
stock device tree and stub output until tested.

Android uses 48 kHz S16_LE playback on card 0 device 0 and capture on
card 0 device 2. The vendor audio policy and APEX patch preserve the
explicit capture address. Verify with Android AudioTrack and AudioRecord
while checking the corresponding PCM hw_params and standby state.

The audio tree reserves TX slots 12 and 13 for stereo and slot 14 for the
[Taptic diagnostic](../haptics/README.md). The amplifier switch defaults
to off. Verify stereo on hardware before testing the third slot.
