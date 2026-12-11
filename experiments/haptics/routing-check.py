#!/usr/bin/env python3
"""Host check of the d221 Taptic routing: DTB + patched Linux tree, no device.

usage: routing-check.py t8015-d221-audio.dtb PATCHED_LINUX_TREE

Models what the kernel does with the speaker card's cpu TX mask
(t8020-speakers' 0018 haptic detection and padding, mca.c's crop) and
checks the slot chain end to end against the sources:

  SoC TX slot 14 -> cs42l75 ASP3 RX ch7 (bit clock 224)
                 -> router -> ASP1 TX ch2 (bit clock 160 = slot 10)
                 -> SPUApp 'arc' amplifier RX slot (spkamp-config_arc[2])
"""
import re
import subprocess
import sys

STEREO_SLOTS = {12, 13}  # the tested 2-slot mask (slots 12 + 13)


def fdt(dtb, node, prop, kind="u"):
    out = subprocess.run(["fdtget", "-t", kind, dtb, node, prop],
                         check=True, capture_output=True, text=True).stdout
    return [int(x, 16 if kind == "bx" else 10) for x in out.split()]


def find(dtb, compatible):
    dts = subprocess.run(["dtc", "-I", "dtb", "-O", "dts", dtb],
                         check=True, capture_output=True, text=True).stdout
    # Find the node path whose compatible matches, by walking the dts text.
    path, stack = None, []
    for line in dts.splitlines():
        s = line.strip()
        m = re.match(r'^(?:[\w-]+:\s*)?([\w,@.-]+|/)\s*\{', s)
        if m:
            stack.append(m.group(1))
            continue
        if s.startswith("};"):
            stack.pop()
            continue
        if s.startswith("compatible") and f'"{compatible}"' in s:
            path = "/" + "/".join(stack[1:])
    if not path:
        sys.exit(f"FAIL: no node compatible {compatible}")
    return path


def bits(mask):
    return {i for i in range(32) if mask >> i & 1}


def crop(mask, n):  # mca.c mca_crop_mask
    while bin(mask).count("1") > n:
        mask &= ~(1 << (mask.bit_length() - 1))
    return mask


def has_haptics(mask, width):  # 0018 t8020_speakers_has_haptics
    if bin(mask).count("1") != 3 or width != 16:
        return False
    first = (mask & -mask).bit_length() - 1
    return first > 0 and mask == ((1 << (first + 3)) - 1) ^ ((1 << first) - 1)


def check(cond, what):
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        check.failed = True


check.failed = False


def main(dtb, linux):
    sound = find(dtb, "apple,t8020-speakers")
    slots = fdt(dtb, sound, "apple,tdm-slots")[0]
    width = fdt(dtb, sound, "apple,tdm-slot-width")[0]
    bclk = fdt(dtb, sound, "apple,bclk-ratio")[0]
    txv = fdt(dtb, sound + "/cpu", "dai-tdm-slot-tx-mask")
    mask = sum(1 << i for i, v in enumerate(txv) if v)
    print(f"card {sound}: {slots}x{width} bclk {bclk}, cpu TX slots {sorted(bits(mask))}")

    check(slots * width <= bclk, f"{slots} slots x {width} bits fit {bclk} BCLK")
    check(has_haptics(mask, width), "0018 detects haptics (cfg-haptic-pcm:4)")
    first = (mask & -mask).bit_length() - 1
    padded = mask | 1 << (first - 1)
    check(bin(padded).count("1") == 4, f"open: padded mask {sorted(bits(padded))}, FE allows 1..4 ch")
    for ch in (1, 2, 3, 4):
        m = padded if ch == 4 else mask  # haptic_speakers_hw_params
        used = sorted(bits(crop(m, ch)))
        print(f"     {ch}ch -> SoC slots {used}")
    check(bits(crop(mask, 2)) == STEREO_SLOTS, "stereo stays on slots 12+13 (unchanged)")
    check(bits(crop(mask, 1)) == {12}, "mono stays on slot 12")
    four = sorted(bits(crop(padded, 4)))
    check(four[3] == 14 and four[0] == 11, "4ch: ch0 pad slot 11, ch3 -> slot 14")
    check(max(bits(mask)) < slots, "slot 14 inside the frame")

    src = open(f"{linux}/sound/soc/codecs/cs42l75.c").read()
    ops = src[src.index("cs42l75_speaker_ops[]"):]
    ops = ops[:ops.index("};")]
    w = {int(r, 16): v for r, v in re.findall(r"\{ 'W', (0x[0-9a-f]+), 0, ([^ ]+) \}", ops)}

    def slot(reg):
        return int(w[reg], 16) // width

    check(slot(0x460008) == 12 and slot(0x460009) == 13, "codec ASP3 RX ch8/ch9 at slots 12/13 (speakers)")
    check(0x460007 in w and slot(0x460007) == 14, "codec ASP3 RX ch7 at slot 14 (haptic)")
    check(w.get(0x460011) == w.get(0x460012) == "0x05", "codec ASP3 RX ch7 configured like ch8")
    check(w.get(0x320002) == "CS42L75_SRC_ASP3_RX(7)", "router: ASP1 TX ch2 <- ASP3 RX ch7 (raw, no CLP)")
    asp1_ch2 = slot(0x410002)
    check(w.get(0x41000c) == w.get(0x41000a) == "0x0d", "ASP1 TX ch2 enabled like ch0")

    spu = find(dtb, "apple,t8015-aop-spuapp")
    arc = fdt(dtb, spu, "apple,arc-config", "bx")
    btm = fdt(dtb, spu, "apple,btmspk-config", "bx")
    print(f"arc config {' '.join(f'{b:02x}' for b in arc)}")
    check(len(arc) == 20 and arc[2] == asp1_ch2 == 10,
          f"arc RX slot (config[2]={arc[2]}) == ASP1 TX ch2 slot {asp1_ch2}")
    check(btm[2] == 0, "btmspk RX slot 0 == ASP1 TX ch0 (mixer, tested)")
    sense = {arc[0], arc[1], btm[0], btm[1]}
    check(10 not in sense | {0, 1}, f"slot 10 free of amp sense slots {sorted(sense)} and slots 0/1")

    spuapp = open(f"{linux}/drivers/soc/apple/aop-spuapp.c").read()
    check('SND_SOC_DAPM_SWITCH("Haptics"' in spuapp and "SOC_DAPM_SINGLE_VIRT(\"Switch\", 1)" in spuapp,
          "0021: 'Haptics Switch' (virtual, connect=invert=0 -> off at boot)")
    check("if (!sp->amps[1].len)" in spuapp, "0021: no arc request without apple,arc-config")
    spk = open(f"{linux}/sound/soc/apple/t8020-speakers.c").read()
    check("cfg-haptic-pcm:4" in spk, "0018: t8020-speakers haptic PCM present in tree")
    sio = open(f"{linux}/drivers/soc/apple/apple-sio-core.c").read()
    check("{ 0x78, 0x79 }" in sio, "0019: SIO accepts the MCA5 endpoints in dma-configs")

    if check.failed:
        sys.exit("routing-check: FAIL")
    print("routing-check: PASS")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2])
