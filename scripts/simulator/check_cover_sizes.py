"""Check per-box, source-derived covers and migration on isolated simulator cards."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import zipfile
import zlib

from build import FW, MODELS
from check_home_widgets import replay


def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


def chart():
    # Gray ramp and lines of different weights expose early quantization and resampling.
    width, height = 960, 1440
    ramp = bytes(x * 255 // width for x in range(width))
    rows = [b"\0" + ramp] * 480
    for period in range(2, 14):
        row = bytes(255 if x % period < period // 2 else 0 for x in range(width))
        rows.extend([b"\0" + row] * 80)
    header = struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
            + chunk(b"IDAT", zlib.compress(b"".join(rows))) + chunk(b"IEND", b""))


def epub(path, data, ext):
    mime = "jpeg" if ext == "jpg" else ext
    with zipfile.ZipFile(path, "w") as z:
        z.writestr("mimetype", "application/epub+zip")
        z.writestr("META-INF/container.xml",
                   '<container xmlns="urn:oasis:names:tc:opendocument:xmlns:container" version="1.0">'
                   '<rootfiles><rootfile full-path="book.opf" media-type="application/oebps-package+xml"/>'
                   '</rootfiles></container>')
        z.writestr("book.opf", '<package xmlns="http://www.idpf.org/2007/opf" version="3.0" unique-identifier="uid">'
                   '<metadata xmlns:dc="http://purl.org/dc/elements/1.1/"><dc:title>Chart</dc:title>'
                   '<dc:language>en</dc:language><dc:identifier id="uid">chart</dc:identifier>'
                   '<meta name="cover" content="pic"/></metadata><manifest>'
                   f'<item id="pic" href="image.{ext}" media-type="image/{mime}" properties="cover-image"/>'
                   '<item id="text" href="book.xhtml" media-type="application/xhtml+xml"/></manifest>'
                   '<spine><itemref idref="text"/></spine></package>')
        z.writestr("image." + ext, data)
        z.writestr("book.xhtml", '<html xmlns="http://www.w3.org/1999/xhtml"><head><title>Chart</title></head>'
                   '<body><p>Test book.</p></body></html>')


def xtc(path):
    width, height = 480, 800
    pixels = b"".join(bytes([255 if y % 7 < 3 else 0]) * (width // 8) for y in range(height))
    header = struct.pack("<4sBBH8xQQQQ8x", b"XTC\0", 1, 0, 1, 0, 56, 72, 0)
    page = struct.pack("<4sHHBBIQ", b"XTG\0", width, height, 0, 0, len(pixels), 0) + pixels
    path.write_bytes(header + struct.pack("<QIHH", 72, len(page), width, height) + page)


def verify(path):
    data = path.read_bytes()
    w, negative_h, planes, bits = struct.unpack_from("<iiHH", data, 18)
    h = -negative_h
    box_w, box_h = map(int, path.stem.split("_")[1].split("x"))
    assert data[:2] == b"BM" and planes == bits == 1
    assert 0 < w <= box_w and 0 < h <= box_h and min(box_w - w, box_h - h) <= 1
    assert len(data) == 62 + (w + 31) // 32 * 4 * h
    assert len(set(data[62:])) >= 2
    return w, h


def check(root, model, ext):
    folder = root / (model + "-" + ext)
    sd = folder / "sd"
    meta = sd / ".crosspoint"
    meta.mkdir(parents=True)
    book = sd / ("chart.xtc" if ext == "xtc" else "chart.epub")
    if ext == "xtc":
        xtc(book)
    else:
        epub(book, (root / ("chart." + ext)).read_bytes(), ext)
    (meta / "settings.json").write_text(json.dumps(dict(startupApp=1, clickSleepDefaults=1, longPressMenuOrder=1)))
    recent = dict(path="/" + book.name, title="Chart", author="Test", coverBmpPath="/old/thumb_[HEIGHT].bmp")
    (meta / "recent.json").write_text(json.dumps(dict(books=[recent])))
    binary = FW / ".pio/build" / ("simulator" if model == "x4" else "simulator_" + model) / "program"
    replay(folder, binary, ["SHOT:first.bmp", "DOWN", "SHOT:second.bmp"])
    files = sorted(meta.rglob("fit2_*.bmp"), key=lambda p: p.stat().st_size)
    assert len(files) >= 2, (folder, files)
    sizes = [verify(p) for p in files]
    assert sizes[0][1] < sizes[-1][1]
    if ext != "xtc":
        assert all(abs(w * 3 - h * 2) <= 3 for w, h in sizes)
        log = (folder / "run.log").read_text()
        for path in files:
            assert "target: " + path.stem.split("_")[1] in log
    expected = {p: p.read_bytes() for p in files}
    cache = files[0].parent
    legacy = cache / "thumb_192.bmp"
    legacy.write_bytes(expected[files[0]])
    recent["coverBmpPath"] = "/.crosspoint/" + cache.name + "/thumb_[HEIGHT].bmp"
    (meta / "recent.json").write_text(json.dumps(dict(books=[recent])))
    progress = cache / "progress.bin"
    progress.write_bytes(b"\x01\0\x02\0\x03\0\x32")
    files[-1].unlink()
    files[0].write_bytes(expected[files[0]][:62])
    replay(folder, binary, ["SHOT:upgraded.bmp", "DOWN", "SHOT:again.bmp"])
    assert all(p.read_bytes() == original for p, original in expected.items())
    assert progress.read_bytes() == b"\x01\0\x02\0\x03\0\x32"
    assert not list(cache.glob("*.part"))
    print(model, ext, sizes, "passed", flush=True)


def run(root, models):
    (root / "chart.png").write_bytes(chart())
    subprocess.run(["sips", "-s", "format", "jpeg", root / "chart.png", "--out", root / "chart.jpg"],
                   check=True, stdout=subprocess.DEVNULL)
    with ThreadPoolExecutor(max_workers=4) as workers:
        results = [workers.submit(check, root, model, ext) for model in models for ext in ("png", "jpg", "xtc")]
        for result in results:
            result.result()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("models", nargs="*", default=list(MODELS))
    args = parser.parse_args()
    if not set(args.models).issubset(MODELS):
        parser.error(f"Choose from {MODELS}")
    with tempfile.TemporaryDirectory() as work:
        run(Path(work), args.models)
