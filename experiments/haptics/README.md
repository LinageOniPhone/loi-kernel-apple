# iPhone X Taptic Engine (d221/d22)

## What the hardware and ADT say (iOS 16.7.16)

- The Taptic Engine is driven as audio. There is no PWM or force-feedback
  device. The actuator's amplifier is the AOP SPUApp `arc` amplifier
  (`spkamp-config_arc`, carried as `apple,arc-config` in
  `experiments/audio/t8015-x-audio.dtsi`). The CS42L75 codec owns
  `haptic_master` → `mca5a/audio-haptic` (`audio-data,actuator`, 48 kHz),
  along with `haptics_session`, `haptics_reconfigure` and
  `travel_gain_scalar`.
- Patch 0018 (from Orchard's A12 work) sends the haptic samples in a third
  speaker TX slot. The codec forwards that slot to the bus where the `arc`
  amplifier listens. `t8020-speakers` offers a padded 4×S16 PCM
  (`cfg-haptic-pcm:4`) when the cpu TX mask is three adjacent 16-bit slots.
- Patch 0021 adds the A11 `Haptics` DAPM switch to the SPUApp bottom-amp
  component. The switch is off at boot. While it is on, a running stream puts
  `arc` in PLAY.

## Routing on d221 (checked by `routing-check.py`)

```
SoC MCA2 TX slot 14 ─▶ CS42L75 ASP3 RX ch7 (bit clock 224 = 14×16)
                     ─▶ router 0x320002 = ASP3_RX(7), raw, no CLP
                     ─▶ ASP1 TX ch2 (bit clock 0xa0 = slot 10)
                     ─▶ SPUApp 'arc' amplifier, RX slot = spkamp-config_arc[2] = 0x0a
```

The evidence is consistent across three independent sources:

| Link | Source | Value |
| --- | --- | --- |
| Speaker slots | DT mask, codec ASP3 RX ch8/ch9 | 12 / 13 (unchanged) |
| Haptic slot in | codec op `0x460007 = 0xe0` | slot 14 |
| Haptic slot out | codec op `0x410002 = 0xa0` | ASP1 slot 10 |
| `arc` RX slot | ADT `spkamp-config_arc` byte 2 | `0x0a` = 10 ✓ |
| `btmspk` RX slot | ADT `spkamp-config_btmspk` byte 2 | `0x00` = ASP1 TX ch0 (mixer, tested) ✓ |
| Sense slots | config bytes 0/1 (arc 2/3, btm 5/6) | no collision with slot 10 ✓ |

`spkamp-config_arc_p1` has RX slot 8. The default `arc` blob is what the DT
carries.

**How this differs from iOS:** ADT `routing-source_clp_asp_tx` (LE bytes
`59 58 1e 1f 00 14 1a 1b 1c 1d`, one per ASP1 TX channel) matches Linux's
mixer sources on ch0 and ch1 (0x59, 0x58) exactly. For ch2, iOS feeds `arc`
from `0x1e`, a CLP DSP output, so the Callan firmware's protection, parking
and calibration sit in that path. Linux routes the SoC slot to the amplifier
raw. The path is electrically valid, but it is **unprotected**, which is why
`taptic-diag` enforces hard limits.

## DT change: 3-slot TX mask

`t8015-x-audio.dtsi` `sound/cpu` `dai-tdm-slot-tx-mask` is now
`<0 0 0 0 0 0 0 0 0 0 0 0 1 1 1>` (slots 12, 13, 14). The stereo path keeps
its tested behaviour:

| Stream | Mask at hw_params | MCA crop → slots |
| --- | --- | --- |
| 1 ch | 12–14 | 12 |
| 2 ch (Android HAL) | 12–14 | **12, 13 (unchanged)** |
| 3 ch | 12–14 | 12, 13, 14 |
| 4 ch (haptic PCM) | 11–14 (pad 11) | 11, 12, 13, 14; ch3 = slot 14 |

At open, the FE channel constraint becomes 1..4 instead of 1..2. Android's
audio policy is stereo (`primary_audio_policy_configuration.xml`), so the HAL
is unaffected.

## `taptic-diag`: the bounded test tool

`taptic-diag/` is a static aarch64-musl binary with no dependencies. It uses
raw ALSA ioctls, and its uapi layout is checked against `<sound/asound.h>`.

| Command | Device effect |
| --- | --- |
| `plan`, `wav PATH`, `abi` | none |
| `check` | Read-only. Checks that a card advertises `cfg-haptic-pcm:4`, that `Haptics Switch` exists and is **off**, and that `pcmC0D0p` refines 2ch and 4ch S16 48 kHz. The PCM is opened non-blocking (EBUSY if the HAL holds it, never stolen) and plays nothing. |
| `reset` | Writes `Haptics Switch` = 0 only. |
| `pulse --arm` | Runs `check`, sets the switch on, plays **one** pulse, sets the switch off, and verifies it is off. |

Hard limits (rejected at parse, exit 2): ≤ 100 ms, ≤ −12 dBFS, 50–300 Hz,
raised-cosine ramps ≥ 1 ms. Default: 170 Hz, 20 ms, −20 dBFS (peak 3276),
3 ms ramps. Only channel 3 (slot 14) is non-zero. 10 ms of silence comes
before the pulse and 40 ms after it. There is a 2 s cooldown
(`/data/local/tmp/taptic-diag.last`), stamped before playback. SIGINT, SIGTERM
and SIGHUP drop the stream, and the switch is restored on every path. The tool
refuses to start if the switch is already on.

### Host tests

```sh
# from loi-workspace; touches no device
sh loi-kernel-apple/experiments/haptics/test.sh            # out/linux, out/audio-haptics-work/taptic-test
```

The script runs the unit tests (bounds, waveform, parsing, cooldown, WAV,
uapi sizes), compares the ABI against the host headers, and does a static
aarch64 build (`rust-lld`, like loi-agent). It then builds the d221 audio DTB
and runs `routing-check.py`, which models 0018's detection and padding and
mca.c's crop, and checks the codec ops, the SPUApp blobs and the 0019/0021
presence.

## Hardware result (d221, 2026-12-12)

The tester felt vibration during a five-pulse diagnostic run on an iPhone X.
The sequence included three 100 ms pulses at 170 Hz and two 40 ms pulses
at 150 Hz. The audio HAL was paused to release the speaker PCM and restarted
afterward. DAPM showed the Haptic Amp switching on during a separate pulse.

This confirms physical actuation on d221.

## Android result (d221, 2026-12-12)

Android vibrates through the `IVibrator/default` service that
[loi-vendor-a11 patch 0007](https://github.com/LinageOniPhone/loi-vendor-a11/blob/main/patches/0007-audio-taptic-vibrator.patch)
adds to the audio HAL. The audio HAL opens the speaker as 4 channels
(pad, left, right, haptic), mixes vibration waveforms into channel 3, and
switches `Haptics Switch` on only around each waveform. With no stream
running, it plays the waveform on its own PCM. `dumpsys vibrator_manager`
reports `vibratorIds = [0]` with `ON_CALLBACK, PERFORM_CALLBACK,
AMPLITUDE_CONTROL`. The tester confirmed Android vibration works after
`cmd vibrator_manager` played a one-shot and predefined click effects.

Still unverified: vibration during simultaneous speaker playback, and d22.

## On-device validation

Boot with `--usb-console`. The binary is `out/audio-haptics-work/taptic-test/taptic-diag`.

1. Run plain stereo playback first (Android AudioTrack or the HAL as usual).
   It must sound unchanged. Pause the audio HAL to release the PCM before
   running `taptic-diag check`. Restore the HAL after testing, even on failure.
2. Run `taptic-diag pulse --arm` (defaults). Feel for a short tick and
   confirm the switch returns to off. Successful PLAY and OFF commands can
   be silent in dmesg. Check DAPM power state during the pulse if needed.
3. Only if that is clean, try `--dbfs -16` or `--ms 40`. Stay within the
   tool's bounds.
4. If anything misbehaves, run `taptic-diag reset`. Removing the third mask
   bit restores the old card exactly.

## Known limitations

- The path is raw, with no CLP or Callan protection. Calibration (`TCal`,
  `PSCl`, `haptics-coefficients`), parking and thermal budget are not
  modelled. Output amplitude is uncalibrated.
- If the switch is left on (only possible via a manual `tinymix` write),
  ordinary 2-ch playback powers `arc` while slot 14 is not driven by DMA.
  What the MCA puts in a masked slot (zero or hi-Z) is unverified.
  `taptic-diag` refuses to run in that state, and `reset` clears it.
- The haptic channel shares the speaker PCM, so the vibrator HAL lives in the
  audio HAL process. iOS uses a dedicated MCA5 (SIO 0x78) DAI instead, whose
  A11 codec routing is unknown.
- Because the path is unprotected, the HAL allows at most 100 ms of
  vibration per 2.1 s. Longer effects are cut short. A double-click (two
  20 ms taps with a 90 ms gap) counts its gap too, so its second tap can be
  cut off.
- Individual slot assignments are inferred from source and ADT agreement.
  The bus signals have not been captured.
