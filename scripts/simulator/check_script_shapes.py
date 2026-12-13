"""Compare the layout blobs actually shipped to the reader against HarfBuzz."""

import argparse
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from check_global_reading import ROOT, SCRIPT_BOOKS

parser = argparse.ArgumentParser()
parser.add_argument("--app", type=Path, default=ROOT.parent / "pocket-daily")
parser.add_argument(
    "--cli", type=Path, default=ROOT / "build/host-tests/ot_shaper/ot_shape_cli"
)
parser.add_argument(
    "--corpus", action="store_true", help="Also test the upstream syllable corpus"
)
args = parser.parse_args()
with tempfile.TemporaryDirectory() as tmp:
    if args.corpus:
        subprocess.run(
            [sys.executable, ROOT / "test/ot_shaper/generate_corpus.py", tmp],
            check=True,
        )
    for tag, (family, text) in SCRIPT_BOOKS.items():
        if tag in ("ar", "th"):
            continue
        font = args.app / "Support/PreviewFont/Scripts" / f"Pocket{family}_12.cpfont"
        raw = font.read_bytes()
        (start,) = struct.unpack_from("<I", raw, 60)
        magic, version, _, scale, size, _ = struct.unpack_from("<4sHHIII", raw, start)
        assert magic == b"CPSH" and version == 2
        layout = Path(tmp) / (family + ".layout")
        layout.write_bytes(raw[start + 20 : start + 20 + size])
        samples = Path(tmp) / "words.txt"
        cases = text.split()
        if args.corpus:
            cases.extend(
                (Path(tmp) / (family.lower() + ".txt")).read_text().splitlines()
            )
        samples.write_text("\n".join(cases))
        subprocess.run(
            [
                sys.executable,
                ROOT / "test/ot_shaper/compare_harfbuzz.py",
                "--cli",
                args.cli,
                "--font",
                layout,
                "--lang",
                tag,
                "--scale",
                str(scale),
                "--ppem",
                str(round(scale / 64)),
                samples,
            ],
            check=True,
        )
