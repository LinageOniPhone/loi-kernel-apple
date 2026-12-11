# iPhone X Taptic Engine (d221/d22)

## What the hardware and ADT say (iOS 16.7.16)

- The Taptic Engine is driven as audio. There is no PWM or force-feedback
  device. The actuator amplifier is the AOP SPUApp's `arc` amplifier
  (`spkamp-config_arc`, already in `experiments/audio/t8015-x-audio.dtsi` as
  `apple,arc-config`). The CS42L75 codec owns `haptic_master` →
  `mca5a/audio-haptic` (`audio-data,actuator`, 48 kHz, `data-sources` slot
  byte 0x0a), along with `haptics_session`, `haptics_reconfigure` and
  `travel_gain_scalar`.
- Patch 0018 (Orchard A12) sends the haptic samples as a third speaker TX
  slot. The codec forwards ASP3 RX ch7 to ASP1 TX slot 10, where the `arc`
  amplifier listens. `t8020-speakers` then offers a padded 4×S16 PCM
  (`cfg-haptic-pcm:4`) when the cpu TX mask is three adjacent 16-bit slots.

## Kernel: `patches/0021-soc-apple-aop-spuapp-taptic-engine-amplifier.patch`

On A11 nothing ever switched the `arc` amplifier on. The A12 code path
(AmpManager in `clk-apple-aop-audio`) is `t8020`-only. 0021 adds a
`Haptics` DAPM switch to the SPUApp bottom-amp component. The switch is off
by default. While it is on, a playing stream puts `arc` in PLAY. It is the A11
counterpart of Orchard's bc16c18407b1. It builds with `W=1` and no warnings,
and `git apply --check` passes against `out/linux`. It is not tested on
hardware.

## Needed from the audio DT owner (not changed here)

In `t8015-x-audio.dtsi`, the `sound/cpu` TX mask must become three adjacent
slots, `<0 0 0 0 0 0 0 0 0 0 0 0 1 1 1>`, so the haptic PCM appears. Do this
only after the 2-ch speaker path is validated.

## On-device validation order (for whoever boots it)

1. With the 3-slot mask: confirm `cfg-haptic-pcm:4` in the card components.
   Plain 2-ch playback must still work, with the `Haptics` switch off.
2. `tinymix 'Haptics Switch' 1`. Play a short, low-amplitude 4-ch S16 buffer
   at 48 kHz with only channel 3 non-zero (for example 20 ms of a 170 Hz
   sine at -20 dBFS). Check the SPUApp `arc` state messages in dmesg.
3. Only then write an Android vibrator HAL.

## Android vibrator HAL: blocked

- The haptic channel shares the speaker PCM, so a vibrator service would have
  to go through the audio HAL. Opening the PCM device directly would fight
  the audio HAL. The alternative is a dedicated MCA5 (SIO 0x78) DAI. iOS
  uses that path, but its codec routing on A11 is unknown.
- The Callan amplitude and calibration tuning (`TCal`, `PSCl`,
  `haptics-coefficients`, `parking_config`) is not modelled. Effects would
  be uncalibrated PCM.
- `bridges/subsystems.toml` keeps `haptics` as `withheld`. That is still
  correct.
