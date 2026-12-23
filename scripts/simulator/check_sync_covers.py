"""Prove that Sync draws the final box from gray rows on isolated simulator cards."""
from contextlib import ExitStack
import json
import os
from pathlib import Path
import secrets
import socket
import struct
import subprocess
import tempfile
import time
from urllib.parse import urlencode
from urllib.request import Request, urlopen

from build import FW, MODELS
from check_cover_sizes import chart, epub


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


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        for name in MODELS:
            check(Path(work) / name, name)
