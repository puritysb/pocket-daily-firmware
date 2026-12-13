"""Exercise EPUB clipping and nested StarDict lookup with isolated test cards."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import re
import struct
import tempfile
import zipfile

from check_reader_actions import BUILD, resume_card, run


def dictionary(sd):
    folder = sd / "dictionaries/demo"
    folder.mkdir(parents=True)
    with zipfile.ZipFile(sd / "book.epub") as archive:
        words = set(re.findall("[a-z]+", " ".join(archive.read(f).decode().lower()
                                                   for f in archive.namelist() if "html" in f)))
    words.update(["apple", "pear"])
    index, body = bytearray(), bytearray()
    for word in sorted(words):
        text = b"pear" if word == "apple" else b"apple"
        index.extend(word.encode() + b"\0" + struct.pack(">II", len(body), len(text)))
        body.extend(text)
    (folder / "demo.idx").write_bytes(index)
    (folder / "demo.dict").write_bytes(body)
    (folder / "demo.ifo").write_text("StarDict's dict ifo file\nversion=2.4.2\n"
                                     f"wordcount={len(words)}\nidxfilesize={len(index)}\n"
                                     "bookname=demo\nsametypesequence=m\n")


def check(root, model, touch):
    folder = root / model
    meta = resume_card(folder)
    dictionary(meta.parent)
    settings = dict(clickSleepDefaults=1, longPressMenuOrder=2, dictionaryName="demo")
    if not touch:
        settings["shortPwrBtn"] = 6
    (meta / "settings.json").write_text(json.dumps(settings))
    target = "simulator" if model == "x4" else "simulator_" + model
    binary = BUILD / "firmware/.pio/build" / target / "program"
    if touch:
        script = ("1200:TAP:0.40,0.36,820;2600:TAP:0.5,0.96;3050:TAP:0.77,0.46;"
                  "3800:TAP:0.84,0.96;4800:QUIT")
    else:
        script = ("1100:POWER:90;1850:ENTER;2250:RIGHT;2550:ENTER;4800:ENTER;5500:UP;"
                  "5800:UP;6200:ENTER;7050:SHOT:list.bmp;7500:ENTER;8200:SHOT:book.bmp;8500:QUIT")
    run(folder, binary, script)
    records = (meta.parent / "clippings/highlights.jsonl").read_text().splitlines()
    entry = json.loads(records[0])
    if (len(records) != 1 or entry["book"] != "/book.epub" or not entry["xpointer"]
            or len(entry["text"].split()) < 2):
        raise RuntimeError(f"{model}: clipped range or anchor missing")
    if not touch:
        if ("Entering activity: EpubReaderClippings" not in (folder / "run.log").read_text(errors="replace")
                or (folder / "list.bmp").read_bytes() == (folder / "book.bmp").read_bytes()):
            raise RuntimeError(f"{model}: failed to open clipping")
    print(model, "range and position passed")


def delete(folder):
    meta = resume_card(folder)
    (meta / "settings.json").write_text(json.dumps(dict(clickSleepDefaults=1, longPressMenuOrder=2, shortPwrBtn=6)))
    run(folder, BUILD / "firmware/.pio/build/simulator/program",
        "1100:POWER:90;1850:ENTER;2250:RIGHT;2550:ENTER;4800:ENTER;5500:UP;5800:UP;6200:ENTER;"
        "7050:SHOT:list.bmp;7300:ENTER:1000;8630:SHOT:confirm.bmp;8820:DOWN;9300:ENTER;10000:SHOT:empty.bmp;10500:QUIT")
    frames = {(folder / (name + ".bmp")).read_bytes() for name in ("list", "confirm", "empty")}
    if len(frames) != 3 or (meta.parent / "clippings/highlights.jsonl").read_bytes():
        raise RuntimeError("Clipping delete confirmation or persistence failed")
    print("Confirmed clipping deletion passed")


def history(folder, touch):
    meta = resume_card(folder)
    dictionary(meta.parent)
    (meta / "settings.json").write_text(json.dumps(dict(clickSleepDefaults=1, longPressMenuOrder=2,
                                                          longPressMenuFunction=3, dictionaryName="demo")))
    if touch:
        target = "simulator_sticky"
        script = ("1200:TAP:0.4,0.38,800;2650:TAP:0.16,0.96;3500:SHOT:first.bmp;3700:TAP:0.08,0.13,820;"
                  "5100:TAP:0.08,0.13;5790:SHOT:nested.bmp;6020:BACK;6780:SHOT:back.bmp;7200:QUIT")
    else:
        target = "simulator"
        script = ("1300:ENTER:1100;2900:ENTER;4050:SHOT:first.bmp;4300:ENTER;4900:ENTER;"
                  "5700:SHOT:nested.bmp;6000:BACK;6800:SHOT:back.bmp;7000:QUIT")
    run(folder, BUILD / "firmware/.pio/build" / target / "program", script)
    first, nested, back = [(folder / (name + ".bmp")).read_bytes() for name in ("first", "nested", "back")]
    if (first == nested or first != back or
            "Entering activity: DictionaryDefinition" not in (folder / "run.log").read_text(errors="replace")):
        raise RuntimeError("Nested definition or history mismatch")
    print("StarDict nested lookup and Back passed")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(dir=BUILD) as tmp, ThreadPoolExecutor(4) as pool:
        models = ["x4", "x3", "x4_classic", "sticky", "x4_pro", "eego_a4", "eego_a4_no_frontlight"]
        jobs = [pool.submit(check, Path(tmp), name, i >= 3) for i, name in enumerate(models)]
        jobs.append(pool.submit(history, Path(tmp) / "history", False))
        jobs.append(pool.submit(history, Path(tmp) / "touch-history", True))
        jobs.append(pool.submit(delete, Path(tmp) / "delete"))
        for job in jobs:
            job.result()
