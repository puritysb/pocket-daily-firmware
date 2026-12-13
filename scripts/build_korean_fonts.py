"""Build renamed, OFL-licensed Korean fonts from pinned Google Fonts sources."""

import argparse
import hashlib
import json
from pathlib import Path
import struct
import urllib.request
import zlib

import freetype
import numpy as np
import zopfli.zlib

ROOT = Path(__file__).resolve().parents[1]
REVISION = "ec626514f79f831f1ab848a82114a0ce7e2d6372"
PINS = {
    "Sans": (
        "194018e6b2b293a7964f037b25c0249ce1418bc9ab3c971060a03aa57861e252",
        "1c05c68c34f9708415aada51f17e1b0092d2cea709bf4a94cd38114f9e73d7d9",
    ),
    "Serif": (
        "11f8d5de6f1b79195efba3828aaa2ec95c1178f5ae976fb23c8d53250a9938f3",
        "5e0da210fb04058a8c0087985d2d456b931c2579811a49655721d3cf0c36b6d6",
    ),
}
HANGUL = (0xAC00, 0xD7A3)
RANGES = [
    (32, 126),
    (160, 255),
    (0x1100, 0x11FF),
    (0x2000, 0x206F),
    (0x3000, 0x303F),
    (0x3130, 0x318F),
    HANGUL,
    (0xFF01, 0xFF5E),
]
ASSETS = ROOT / "assets/fonts/PocketKR"


def source(family, license_file):
    cache = (
        ROOT
        / "build/korean-font-sources"
        / (family + ("-txt" if license_file else "-ttf"))
    )
    filename = "OFL.txt" if license_file else f"Noto{family}KR%5Bwght%5D.ttf"
    url = f"https://raw.githubusercontent.com/google/fonts/{REVISION}/ofl/noto{family.lower()}kr/{filename}"
    cache.parent.mkdir(exist_ok=True, parents=True)
    if not cache.exists():
        cache.write_bytes(urllib.request.urlopen(url, timeout=90).read())
    if hashlib.sha256(cache.read_bytes()).hexdigest() != PINS[family][license_file]:
        raise ValueError("Unexpected font source: " + url)
    return cache


def render(face, size, starter=False):
    if starter:
        face.set_pixel_sizes(0, 24)
    else:
        face.set_char_size(size * 64, size * 64, 150, 150)
    intervals, records, bits = [], bytearray(), bytearray()
    # When there is no World face on the card, keep numbered chapter
    # headings readable. Enhanced faces use World for mixed CJK.
    ranges = RANGES
    if starter:
        numbers = [(ord(c), ord(c)) for c in "零一二三四五六七八九十百千萬万第章卷部上下中"]
        ranges = sorted(RANGES + numbers)
    for first, last in ranges:
        for cp in range(first, last + 1):
            if not face.get_char_index(cp):
                if HANGUL[0] <= cp <= HANGUL[1]:
                    raise ValueError("Missing Hangul syllable")
                continue
            if not intervals or cp != intervals[-1][1] + 1:
                intervals.append([cp, cp, len(records) // 16])
            intervals[-1][1] = cp
            face.load_char(cp, freetype.FT_LOAD_RENDER | freetype.FT_LOAD_NO_HINTING)
            g = face.glyph
            bm = g.bitmap
            left, top = g.bitmap_left, g.bitmap_top
            ink = np.array(bm.buffer, dtype=np.uint8).reshape(bm.rows, bm.pitch)[
                :, : bm.width
            ]
            if starter and HANGUL[0] <= cp <= HANGUL[1]:
                # Constant metrics keep the compressed metadata small and rows byte aligned.
                cell = np.zeros((24, 24), dtype=np.uint8)
                assert (
                    left >= 0
                    and top <= 21
                    and top + 3 >= bm.rows
                    and left + bm.width <= 24
                )
                cell[21 - top : 21 - top + bm.rows, left : left + bm.width] = ink
                ink, left, top = cell, 0, 21
            if starter:
                data = np.packbits(ink >= 112).tobytes()
            else:
                levels = (ink.astype(np.uint16) * 3 + 127) // 255
                data = np.packbits((levels.reshape(-1, 1) >> [1, 0]) & 1).tobytes()
            advance = (g.advance.x + 2) // 4
            if cp in (32, 160):
                advance = round(face.size.x_ppem * 16 * 0.32)
            records.extend(
                struct.pack(
                    "<BBHhhH2xI",
                    ink.shape[1],
                    ink.shape[0],
                    advance,
                    left,
                    top,
                    len(data),
                    len(bits),
                )
            )
            bits.extend(data)
    header = struct.pack("<8sHHB19x", b"CPFONT", 4, int(not starter), 1)
    header += struct.pack(
        "<B3xIIBhhHHBBBI4x",
        0,
        len(intervals),
        len(records) // 16,
        face.size.height // 64,
        face.size.ascender // 64,
        face.size.descender // 64,
        0,
        0,
        0,
        0,
        0,
        64,
    )
    return (
        header + b"".join(struct.pack("<III", *i) for i in intervals) + records + bits
    )


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--app", type=Path, required=True)
    args = parser.parse_args()
    dest = args.app / "Support/PreviewFont/Korean"
    dest.mkdir(exist_ok=True)
    ASSETS.mkdir(parents=True, exist_ok=True)
    manifest = {}
    for family, name in [("Sans", "PocketGothic"), ("Serif", "PocketMyeongjo")]:
        face = freetype.Face(str(source(family, False)))
        face.set_var_design_coords([500])
        notice = source(family, True).read_bytes()
        if family == "Serif":
            notice = b"(c) 2017-2024 Adobe (http://www.adobe.com/).\n" + notice
        (dest / (name + "-OFL.txt")).write_bytes(notice)
        if family == "Sans":
            starter = render(face, 12, True)
            packed = zopfli.zlib.compress(starter, numiterations=5)[2:-4]
            assert zlib.decompress(packed, -15) == starter
            (ASSETS / "PocketHangul.deflate").write_bytes(packed)
            (ASSETS / "OFL.txt").write_bytes(notice)
            print("starter", len(starter), len(packed), flush=True)
        for pt in (12, 14, 16, 18):
            # Offsets cover the glyphs only. Keep the entire notice with each SD copy.
            data = render(face, pt) + b"\n" + notice
            filename = f"{name}_{pt}.cpfont"
            (dest / filename).write_bytes(data)
            manifest[filename] = hashlib.sha256(data).hexdigest()
            print(filename, len(data), flush=True)
    (dest / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")


if __name__ == "__main__":
    main()
