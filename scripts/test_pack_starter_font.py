"""Exercise the actual boot decoder and its failure paths on a host."""
from pathlib import Path
import struct
import zlib
import subprocess
import sys
import tempfile
import unittest

import pack_starter_font as font

ROOT = Path(__file__).resolve().parents[1]
ASSET = Path("assets/fonts/PocketJP/PocketSansJP_12.cpfont")
BOOT = Path("src/pocket_daily/boot")


class StarterFontTest(unittest.TestCase):
    def test_korean_coverage(self):
        folder = ROOT / "assets/fonts/PocketKR"
        data = zlib.decompress((folder / "PocketHangul.deflate").read_bytes(), -15)
        self.assertEqual(data[:13], b"CPFONT\0\0\4\0\0\0\1")
        intervals, count = struct.unpack_from("<II", data, 36)
        start = 64 + 12 * intervals
        table = [struct.unpack_from("<III", data, offset) for offset in range(64, start, 12)]
        for character in "一二三四五六七八九十":
            self.assertTrue(any(lo <= ord(character) <= hi for lo, hi, _ in table))
        first = next(index for lo, hi, index in table if lo == 0xac00 and hi == 0xd7a3)
        base = start + count * 16
        for index in range(first, first + 11172):
            length, offset = struct.unpack_from("<H2xI", data, start + index * 16 + 8)
            self.assertEqual(length, 72)
            self.assertLessEqual(base + offset + length, len(data))
            self.assertTrue(any(data[base + offset:base + offset + length]))
        self.assertIn("SIL OPEN FONT LICENSE", (folder / "OFL.txt").read_text())

    def test_install(self):
        data = (ROOT / ASSET).read_bytes()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / ASSET).parent.mkdir(parents=True)
            (root / ASSET).write_bytes(data)
            (root / BOOT).mkdir(parents=True)
            (root / BOOT / "StarterFont.h").write_bytes((ROOT / BOOT / "StarterFont.h").read_bytes())
            font.generate(root)
            (root / "main.cpp").write_text("""
#include "StarterFont.h"
#include <cstdio>
struct Output {
  bool fail = false;
  bool discard = false;
  size_t written = 0;
  size_t write(const uint8_t *p, size_t n) {
    if (fail) return n - 1;
    written += n;
    return discard ? n : fwrite(p, 1, n, stdout);
  }
};
int main() {
  using namespace StarterFont;
  Output out;
  if (!unpack(out, compressed, sizeof(compressed))) return 1;
  out.fail = true;
  if (unpack(out, compressed, sizeof(compressed))) return 2;
  out.fail = false;
  if (unpack(out, compressed, 1)) return 3;
  if (unpack(out, compressed, 2)) return 4;
  // Valid deflate stream with exactly one altered byte in the last block.
  // It must pass all length checks and fail the final checksum.
  static uint8_t other[sizeof(compressed) * 2];
  const auto length = fread(other, 1, sizeof(other), stdin);
  out.discard = true;
  out.written = 0;
  if (unpack(out, other, length)) return 5;
  if (out.written != StarterFont::size) return 6;
  return 0;
}
""")
            flags = ["-ffunction-sections", "-fdata-sections", "-Ilib/uzlib/src"]
            subprocess.run(["cc", *flags, "-c", "lib/uzlib/src/tinflate.c", "-o", root / "inflate.o"],
                           check=True, cwd=ROOT)
            link = "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections"
            subprocess.run(["c++", "-std=c++20", *flags, link, "-Ilib/InflateReader", "-I", root / BOOT,
                            root / "main.cpp", root / "inflate.o", "lib/InflateReader/InflateReader.cpp",
                            "-o", root / "decode"], check=True, cwd=ROOT)
            damaged = data[:-1] + bytes([data[-1] ^ 1])
            self.assertEqual(subprocess.check_output([root / "decode"], input=font.pack(damaged)), data)
            self.assertLess(len(font.pack(data)), len(data) * 0.6)

    def test_empty(self):
        with self.assertRaises(ValueError):
            font.pack(b"")
