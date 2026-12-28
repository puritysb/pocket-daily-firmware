"""Prove that Sync draws the final box from gray rows on isolated simulator cards."""
from contextlib import ExitStack
import io
import json
import os
from pathlib import Path
import secrets
import socket
import struct
import subprocess
import tempfile
import time
import zipfile
from urllib.parse import urlencode
from urllib.request import Request, urlopen

from build import FW, MODELS
from check_cover_sizes import chart, epub
from check_home_widgets import replay


def free_port():
    for _ in range(50):
        port = 18000 + secrets.randbelow(9000) * 3
        try:
            with ExitStack() as stack:
                for offset in range(3):
                    stack.enter_context(socket.socket()).bind(("127.0.0.1", port + offset))
                return port
        except OSError:
            continue
    raise RuntimeError("No free simulator ports")


def save_position(path, cache):
    original = path.read_bytes()
    stamp = int(path.stat().st_mtime)
    progress = cache / "progress.bin"
    record = cache / "source.bin"
    assert not record.exists() and not progress.exists()
    progress.write_bytes(bytes([2, 0, 3, 0, 50, 0, 73]))
    digest = 2166136261
    for byte in original[:4096] + original[max(4096, len(original) - 65536):]:
        digest = ((digest ^ byte) * 16777619) & 0xffffffff
    record.write_bytes(struct.pack("<4I", 0x31494250, len(original), stamp, digest))
    return progress, record


def replace_epub(path):
    original = path.read_bytes()
    with zipfile.ZipFile(io.BytesIO(original)) as src, zipfile.ZipFile(path, "w") as dst:
        for info in src.infolist():
            data = src.read(info)
            if info.filename in ("book.opf", "book.xhtml"):
                data = data.replace(b"Chart", b"Second book")
            dst.writestr(info, data)
    assert path.stat().st_size != len(original)


def check_recent_replacement(root, binary, cache_name):
    # Same book on a fresh card and a card with a stale index must look alike,
    # including the title in the delete prompt. Do not confirm deletion.
    frames = []
    for stale in (False, True):
        folder = root / ("old" if stale else "fresh")
        sd = folder / "sd"
        meta = sd / ".crosspoint"
        cache = meta / cache_name
        cache.mkdir(parents=True)
        path = sd / "chart.epub"
        epub(path, chart(), "png")
        settings = dict(startupApp=1, libraryView=1, libraryUseMetadata=1, clickSleepDefaults=1, longPressMenuOrder=1)
        (meta / "settings.json").write_text(json.dumps(settings))
        book = dict(path="/chart.epub", title="Obsolete guide" if stale else "chart.epub",
                    author="Previous Writer" if stale else "", coverBmpPath="")
        recent = meta / "recent.json"
        recent.write_text(json.dumps(dict(books=[book])))
        if stale:
            replay(folder, binary, ["LEFT", "SHOT:original.bmp"])
            assert b"Chart" in (meta / "library.idx").read_bytes()
            saved = save_position(path, cache)
        else:
            saved = ()
        before = {p: p.read_bytes() for p in (recent, *saved)}
        replace_epub(path)
        new_book = path.read_bytes()
        replay(folder, binary, ["LEFT", "SHOT:list.bmp", "DOWN", "ENTER:1250", "SHOT:hold.bmp",
                                "SHOT:hold.bmp", "SHOT:hold.bmp", "SHOT:menu.bmp", "DOWN", "DOWN",
                                "ENTER", "SHOT:delete.bmp"])
        log = (folder / "run.log").read_text()
        assert "Entering activity: Confirmation" in log
        assert path.read_bytes() == new_book and all(p.read_bytes() == data for p, data in before.items())
        frames.append([(folder / name).read_bytes() for name in ("list.bmp", "delete.bmp")])
        assert b"Second book" in (meta / "library.idx").read_bytes()
        if stale:
            # The old source record stays until the book opens. It must not force
            # a second index rebuild on the next visit.
            index = meta / "library.idx"
            stamp = index.stat().st_mtime_ns
            replay(folder, binary, ["LEFT", "SHOT:again.bmp"])
            assert index.stat().st_mtime_ns == stamp
            assert (folder / "again.bmp").read_bytes() == frames[-1][0]
    assert frames[0] == frames[1], "Stale title, author, duplicate row or delete prompt"
    print("x4 Recent list and deletion label passed", flush=True)


def check_book_replacement(path, source, api, paint):
    # Swap the EPUB in place, bypassing the companion's cache eviction.
    original = path.read_bytes()
    stamp = int(path.stat().st_mtime)
    progress, record = save_position(path, source.parent)
    saved = {p: p.read_bytes() for p in (progress, record, source)}
    old = b"\x05\x00Chart\x02\x00QA"
    missing = b"\x0a\x00chart.epub\x00\x00\xff\x01"

    def snapshot():
        return api("layout-inputs", schema=5, maxSchema=6)

    try:
        before = snapshot()
        assert before.count(old) == 2, before.count(old)
        replace_epub(path)
        replaced = snapshot()
        assert old not in replaced and replaced.count(missing) == 2, (replaced.count(old), replaced.count(missing))
        assert paint("readingShelf")[0] == (0, 0)
        assert paint("reading", surface="brief")[0] == (0, 0)
        assert all(p.read_bytes() == value for p, value in saved.items())
        assert before.count(old + b"\x49\x01") == 2
    finally:
        path.write_bytes(original)
        os.utime(path, (stamp, stamp))
        progress.unlink()
        record.unlink()
    assert snapshot().count(old) == 2


def check(folder, model):
    port = free_port()
    identity = secrets.token_hex(4).upper()
    sd = folder / "sd"
    meta = sd / ".crosspoint"
    meta.mkdir(parents=True)
    ssid = "Simulator WiFi (fake)"
    (meta / "wifi.json").write_text(json.dumps(dict(lastConnectedSsid=ssid, credentials=[dict(ssid=ssid, password="")])))
    epub(sd / "chart.epub", chart(), "png")
    entry = dict(path="/chart.epub", title="Chart", author="QA", coverBmpPath="/old/thumb_[HEIGHT].bmp")
    (meta / "recent.json").write_text(json.dumps(dict(books=[entry])))
    target = "simulator" if model == "x4" else "simulator_" + model
    env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_RENDER_DRIVER="software",
               CROSSPOINT_SIM_SD=str(sd), CROSSPOINT_SIM_HTTP_PORT=str(port),
               CROSSPOINT_SIM_MAC="0000" + identity, CROSSPOINT_SIM_INPUT_SCRIPT="")

    def api(name, body=None, **query):
        path = "/api/pocket/v1/" + name + "?" + urlencode(dict(deviceID=identity, **query))
        data = None if body is None else json.dumps(body).encode()
        request = Request(f"http://127.0.0.1:{port}" + path, data, {"Content-Type": "application/json"})
        with urlopen(request, timeout=10) as response:
            if name == "layout-inputs":
                data = response.read(8193)
                assert 0 < len(data) <= 8192 and data.startswith(b"PDLI")
                return data
            result = json.load(response)
            assert result.get("deviceID", identity) == identity
            return result

    def paint(item, hit=False, surface="home"):
        generation = api("profile")["generation"]
        home = dict(items=[item], dailyWord=False, dailyMessage=0, weather="off", nextEvent=False, widgets=[])
        sections = ["reading"] if surface == "brief" else ["weather"]
        saved = api("profile", dict(schema=1, home=home, sleep=dict(mode="brief", sections=sections)),
                    generation=generation)
        query = dict(surface=surface, generation=saved["generation"])
        result = api("screen/present", {}, **query)
        for _ in range(80):
            if result["phase"] != "queued":
                break
            time.sleep(.1)
            result = api("screen/presentation", **query)
        assert result["phase"] == "rendered" and result["generation"] == saved["generation"]
        assert result["coverCacheHit"] == hit
        if result["coverWidth"]:
            assert result["coverSourceBytes"] == source.stat().st_size
            assert result["coverMaskBytes"] == 16 + (result["coverWidth"] + 7) // 8 * result["coverHeight"]
        return (result["coverWidth"], result["coverHeight"]), (folder / "frame.bin").read_bytes()

    with (folder / "boot.log").open("w") as log:
        proc = subprocess.Popen([FW / ".pio/build" / target / "program"], cwd=folder, env=env,
                                stdout=log, stderr=subprocess.STDOUT)
        try:
            for _ in range(120):
                try:
                    api("profile")
                    break
                except OSError:
                    assert proc.poll() is None
                    time.sleep(.1)
            initial = api("profile")
            expected = {"x3": ["readingShelf"], "x4": ["reading", "clockCompact"],
                        "x4_classic": ["readingList"], "x4_pro": ["readingDashboard"]}
            assert initial["home"]["items"] == expected.get(model, ["reading"]), initial["home"]
            assert initial["home"].get("widgets", []) == (["photo", "book"] if model == "sticky" else [])
            assert initial["sleep"]["mode"] == "brief" and initial["sleep"]["sections"] == ["reading"]
            source, = meta.rglob("*.g1")
            data = source.read_bytes()
            assert struct.unpack_from("<4sHHI", data) == (b"PDY1", 960, 1440, len(data))
            assert len(data) < 960 * 1440
            big, first = paint("readingShelf")
            mask, = meta.rglob("*.m[0-3]")
            packed = mask.read_bytes()
            assert paint("readingShelf", hit=True) == (big, first)
            small, listing = paint("readingList")
            assert big[0] > small[0] > 0 and big[1] > small[1] > 0
            assert paint("readingList", hit=True) == (small, listing)
            # Both a bit flip and a truncated mask must regenerate the exact result.
            for broken in [packed[:-1] + bytes([packed[-1] ^ 128]), packed[:20]]:
                mask.write_bytes(broken)
                assert paint("readingShelf") == (big, first)
                assert mask.read_bytes()[16:] == packed[16:]
            assert paint("readingShelf", hit=True) == (big, first)
            assert not list(meta.rglob("*.part"))
            cover, preview = paint("reading", surface="brief")
            assert cover[1] > big[1] and cover[1] > 600, (model, cover)
            assert paint("reading", hit=True, surface="brief") == (cover, preview)
            check_book_replacement(sd / "chart.epub", source, api, paint)
            source.write_bytes(data[:20])
            assert paint("readingShelf")[0] == (0, 0)
            print(model, big, small, "passed", flush=True)
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=4)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()

    if model == "x4":
        check_recent_replacement(folder / "library", FW / ".pio/build" / target / "program", source.parent.name)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        for name in MODELS:
            check(Path(work) / name, name)
