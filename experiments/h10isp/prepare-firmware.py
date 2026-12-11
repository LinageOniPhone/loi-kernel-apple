#!/usr/bin/env python3
"""Build the hash-pinned H10ISP files from Apple restore images with Orchard."""

import argparse
import json
from pathlib import Path
import shutil
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("board", choices=("d22", "d221"))
    parser.add_argument("orchard_data", type=Path, help="Orchard checkout")
    parser.add_argument("output", type=Path, help="New output directory")
    parser.add_argument("--orchard-bin", default="orchard", help="Orchard command")
    args = parser.parse_args()
    if args.output.exists() or args.output.is_symlink():
        parser.error(f"output already exists: {args.output}")

    recipes = json.loads(Path(__file__).with_name("firmware.json").read_text())
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output.parent) as temporary:
        work = Path(temporary).absolute()
        data = work / "data"
        sources = ((args.board, "iphone_x"), ("d211", "d211"))
        for board, recipe in sources:
            device = args.orchard_data / "devices" / board
            board_recipe = json.loads((device / "firmware.json").read_text())
            if board_recipe["ipsw"]["build"] != "20H392":
                parser.error(f"the {board} source requires iOS 16.7.16 (20H392)")
            camera_recipe = recipes[recipe]
            for key in ("schema", "device", "ipsw"):
                camera_recipe[key] = board_recipe[key]
            recipe_dir = data / "devices" / board
            recipe_dir.mkdir(parents=True)
            shutil.copyfile(device / "device.toml", recipe_dir / "device.toml")
            (recipe_dir / "firmware.json").write_text(json.dumps(camera_recipe))
        firmware = work / "firmware"
        firmware.mkdir(mode=0o700)
        for board, _ in sources:
            try:
                subprocess.run(
                    [
                        args.orchard_bin,
                        "fw", "build", board,
                        "--type", "peripheral",
                        "--data", data,
                        "--out", firmware,
                    ],
                    check=True,
                )
            except (OSError, subprocess.CalledProcessError) as error:
                parser.exit(1, f"Orchard firmware extraction for {board} failed: {error}\n")
        firmware.rename(args.output)


if __name__ == "__main__":
    main()
