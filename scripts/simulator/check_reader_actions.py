"""Replay restored Sticky and X4 actions on clean, isolated simulator cards."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / "build/pocket-sim"
BINARY = BUILD / "firmware/.pio/build/simulator_sticky/program"


def resume_card(folder):
    sd = folder / "sd"
    meta = sd / ".crosspoint"
    meta.mkdir(parents=True)
    shutil.copyfile(ROOT / "test/epubs/font-prewarm-benchmark.epub", sd / "book.epub")
    (meta / "state.json").write_text(json.dumps(dict(
        openEpubPath="/book.epub", readerActivityLoadCount=0, lastSleepFromReader=True,
        sleptCleanly=True, showBootScreen=False)))
    return meta


def run(folder, binary, script):
    sd = folder / "sd"
    env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_RENDER_DRIVER="software", SIM_SURFACE="none",
               CROSSPOINT_SIM_SD=str(sd), CROSSPOINT_SIM_WAKE_REASON="power",
               CROSSPOINT_SIM_INPUT_SCRIPT=script, CROSSPOINT_SIM_INPUT_SCRIPT_AFTER_WAKE="")
    with (folder / "run.log").open("w") as log:
        subprocess.run([binary], cwd=folder, env=env, stdout=log, stderr=subprocess.STDOUT, timeout=25, check=True)
    if "Entering activity: EpubReader" not in (folder / "run.log").read_text(errors="replace"):
        raise RuntimeError(f"Resume failed in {folder}")


def replay(folder, power, action):
    meta = resume_card(folder)
    sd = meta.parent
    values = dict(longPressMenuFunction=6, shortPwrBtn=power, imageRendering=3)
    (meta / "settings.json").write_text(json.dumps(dict(clickSleepDefaults=1, longPressMenuOrder=1, **values)))
    script = f"1300:SHOT:first.bmp;1600:{action};2800:SHOT:after.bmp;3100:QUIT"
    run(folder, BINARY, script)
    saved = json.loads((meta / "settings.json").read_text())
    if any(saved.get(k) != v for k, v in values.items()):
        raise RuntimeError(f"Action IDs changed in {folder}")
    font = sd / ".fonts/PocketSansJP/PocketSansJP_12.cpfont"
    if font.read_bytes() != (ROOT / "assets/fonts/PocketJP" / font.name).read_bytes():
        raise RuntimeError(f"Incorrect first-boot font in {folder}")
    first, after = [(folder / name).read_bytes() for name in ("first.bmp", "after.bmp")]
    if first == after or not after.startswith(b"BM"):
        raise RuntimeError(f"No reader response in {folder}")
    return first, after


def check_events(folder):
    meta = resume_card(folder)
    plugin = meta.parent / "plugins/audit"
    plugin.mkdir(parents=True)
    names = ["reader.open", "reader.session", "reader.exit"]
    (plugin / "device.json").write_text(json.dumps({"events": {name: {} for name in names}}))
    (meta / "settings.json").write_text(json.dumps(dict(pluginsEnabled=1, clickSleepDefaults=1,
                                                        longPressMenuOrder=1)))
    # Exceed the ten-second session threshold. The subscriber has no network handler.
    run(folder, BUILD / "firmware/.pio/build/simulator/program", "11500:DOWN;13400:BACK;15700:QUIT")
    entries = [json.loads(line) for line in (plugin / "events.jsonl").read_text().splitlines()]
    if [e["e"] for e in entries] != names or any(e["vars"]["book"] != "/book.epub" for e in entries):
        raise RuntimeError("Reader plugin event sequence changed")
    session = entries[1]["vars"]
    if int(session["duration_seconds"]) < 10 or int(session["end_progress_bp"]) <= int(session["start_progress_bp"]):
        raise RuntimeError("Reader plugin lost forward progress or dwell time")


def main():
    with tempfile.TemporaryDirectory(prefix="reader-actions-", dir=BUILD) as tmp:
        root = Path(tmp)
        check_events(root / "events")
        tap = replay(root / "tap", 9, "TAP:0.5,0.5")
        menu = replay(root / "power", 9, "POWER:100")
        if menu != tap:
            raise RuntimeError("Power menu differs from tap menu")
        replay(root / "bookmark", 7, "POWER:100")
        stored = root / "bookmark/sd/.crosspoint/bookmarks/book.json"
        entries = json.loads(stored.read_text())["bookmarks"]
        if len(entries) != 1 or not entries[0]["xpath"]:
            raise RuntimeError("Expected one positioned bookmark")
    print("X4 plugin events, Sticky menu, bookmark, settings IDs and installed font passed")


if __name__ == "__main__":
    main()
