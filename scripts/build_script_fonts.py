"""Build the companion's 12 pt script faces using CrossPoint's .cpfont converter."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys
from fontTools.ttLib import TTFont

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "lib/EpdFont/builtinFonts/source"
LATIN = SOURCE / "NotoSans/NotoSans-Regular.ttf"
FAMILIES = "Devanagari Bengali Tamil Sinhala Thai Gujarati Gurmukhi Oriya Kannada Telugu Malayalam Arabic"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "sources", type=Path, help="Noto Sans Regular TTFs named <script>.ttf"
    )
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.mkdir(exist_ok=True, parents=True)
    manifest = {}
    license_text = (LATIN.parent / "OFL.txt").read_text()
    for script in FAMILIES.split():
        family = "Pocket" + script
        source = args.sources / (script + ".ttf")
        if script == "Arabic":
            source = SOURCE / "NotoSansArabic/NotoSansArabic-Regular.ttf"
        with TTFont(source) as font:
            notice = font["name"].getDebugName(0)
            if not notice or "OFL" not in (font["name"].getDebugName(14) or "").upper():
                raise ValueError(
                    "Check source license before conversion: " + str(source)
                )
        target = args.output / (family + "_12.cpfont")
        subprocess.run(
            [
                sys.executable,
                ROOT / "lib/EpdFont/scripts/fontconvert_sdcard.py",
                "--regular",
                source,
                "--fallback-regular",
                LATIN,
                "--intervals",
                "ascii," + script.lower(),
                "--name",
                family,
                "--size",
                "12",
                "-o",
                target,
            ],
            check=True,
        )
        with target.open("ab") as out:
            out.write(f"\nNoto Sans {script}\n{notice}\n{license_text}".encode())
        manifest[family] = dict(
            source=hashlib.sha256(source.read_bytes()).hexdigest(),
            sha256=hashlib.sha256(target.read_bytes()).hexdigest(),
        )
    (args.output / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")


if __name__ == "__main__":
    main()
