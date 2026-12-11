#!/usr/bin/env python3
"""Build the pinned iPhone X codec firmware using Orchard's peripheral tool."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile


BUILD = "20H392"
INPUT_HASH = "f7116eea993f10099c53d3a23e71255225a8b2932b661e422d90bfb450e58639"
OUTPUT_HASH = "aac3f6a6ba0bc78bf7a8b8be629db68f99d267c13ec6eccdfe035a80537a3203"
FIRMWARE_PATH = Path("lib/firmware/apple/cs42l75-clp.bin")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("board", choices=("d22", "d221"))
    parser.add_argument("--orchard-data", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()

    out = args.out.resolve()
    board_dir = Path("devices") / args.board
    device = args.orchard_data / board_dir
    base_recipe = json.loads((device / "firmware.json").read_text())
    product = {"d22": "iPhone10,3", "d221": "iPhone10,6"}[args.board]
    if base_recipe["ipsw"]["build"] != BUILD or base_recipe["device"] != product:
        parser.error(f"expected {product} / {BUILD} in the Orchard data")

    member = f"{args.board.upper()}_CallanFirmware.im4p"
    recipe = {
        "schema": 2,
        "device": product,
        "ipsw": base_recipe["ipsw"],
        "inputs": {member: {"ipsw": {"zip": f"Firmware/{member}"}, "sha256": INPUT_HASH}},
        "outputs": [{
            "destination": FIRMWARE_PATH.as_posix(),
            "sha256": OUTPUT_HASH,
            "steps": [
                {"step": "im4p-payload@1", "input": member},
                {"step": "cs42l75-clp@1"},
            ],
        }],
    }
    with tempfile.TemporaryDirectory(prefix="loi-clp-") as work:
        data = Path(work) / "data"
        build = Path(work) / "build"
        (data / board_dir).mkdir(parents=True)
        shutil.copyfile(device / "device.toml", data / board_dir / "device.toml")
        for name in ("chips", "methods.toml"):
            (data / name).symlink_to((args.orchard_data / name).resolve())
        (data / board_dir / "firmware.json").write_text(json.dumps(recipe))
        subprocess.run(
            ["orchard", "fw", "build", args.board, "--data", str(data),
             "--type", "peripheral", "--out", str(build)],
            check=True, timeout=90,
        )
        firmware = (build / FIRMWARE_PATH).read_bytes()
        if hashlib.sha256(firmware).hexdigest() != OUTPUT_HASH:
            raise ValueError("unexpected CS42L75 firmware SHA-256")
        destination = out / FIRMWARE_PATH
        destination.parent.mkdir(parents=True, exist_ok=True)
        with destination.open("xb") as file:
            file.write(firmware)
        print(destination)


if __name__ == "__main__":
    main()
