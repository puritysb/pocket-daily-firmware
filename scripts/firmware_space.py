"""Measure OTA images and selected symbols for the ESP32-C3 build."""
import argparse
import csv
import json
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GROUPS = {
    "noto_serif": "notoserif", "noto_sans": "notosans", "ubuntu": "ubuntu",
    "hyphenation": "_trie_data", "translations": "i18n_strings",
    "starter_font": "StarterFont::compressed", "product_namespace": "PocketDaily::",
    "web": "PageHtml|Js$|Html$",
}


def capacity(table):
    with table.open() as source:
        rows = csv.reader(source, skipinitialspace=True)
        slots = {row[2].strip(): int(row[4].strip(), 0) for row in rows
                 if len(row) >= 5 and row[1].strip() == "app"}
    return min(slots["ota_0"], slots["ota_1"])


def measure(image, limit, nm=None):
    size = image.stat().st_size
    if not 0 < size <= limit:
        raise ValueError(f"{image}: {size} bytes outside OTA capacity {limit}")
    report = dict(image=str(image), bytes=size, available=limit-size)
    if nm:
        groups = dict.fromkeys(GROUPS, 0)
        symbols = subprocess.check_output([nm, "-SC", "--size-sort", image.with_suffix(".elf")], text=True)
        patterns = [(key, re.compile(expr, re.I)) for key, expr in GROUPS.items()]
        for line in symbols.splitlines():
            fields = line.split(maxsplit=3)
            if len(fields) != 4 or not fields[0].startswith(("3c", "42")):
                continue
            for key, pattern in patterns:
                if pattern.search(fields[3]):
                    groups[key] += int(fields[1], 16)
                    break
        # The old .incbin symbols have no size in nm. Use the linker map.
        layout = image.with_suffix(".map").read_text()
        blob = re.search(r"0x3c[0-9a-f]+\s+(0x[0-9a-f]+) [^\n]*PocketSansJP_12.cpfont.txt.o", layout)
        if blob:
            groups["starter_font"] += int(blob[1], 16)
        report["selected_symbols"] = groups
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("images", nargs="+", type=Path)
    parser.add_argument("--nm", help="Path to riscv32-esp-elf-nm for C3 ELF and map breakdown")
    args = parser.parse_args()
    limit = capacity(ROOT / "partitions.csv")
    print(json.dumps(dict(slot=limit, images=[measure(p, limit, args.nm) for p in args.images]), indent=2))
