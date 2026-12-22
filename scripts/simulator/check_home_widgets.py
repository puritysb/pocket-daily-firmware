"""Exercise Customize Home on isolated simulator SD cards for all seven models."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib

from build import FW, MODELS


def replay(folder, binary, actions):
    # A fresh process exercises boot-time selection of the two profile slots.
    script = ";".join(f"{1500 + i * 400}:{action}" for i, action in enumerate([*actions, "QUIT"]))
    env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_RENDER_DRIVER="software", SIM_SURFACE="none",
               CROSSPOINT_SIM_SD=str(folder / "sd"), CROSSPOINT_SIM_WAKE_REASON="power",
               CROSSPOINT_SIM_INPUT_SCRIPT=script, CROSSPOINT_SIM_INPUT_SCRIPT_AFTER_WAKE="")
    with (folder / "run.log").open("a") as log:
        subprocess.run([binary], cwd=folder, env=env, stdout=log, stderr=subprocess.STDOUT, timeout=45, check=True)


def check_record(meta, expected):
    records = []
    for path in meta.glob("pocket-profile-widgets.*.bin"):
        data = path.read_bytes()
        if (len(data) != 20 or data[:4] != b"PDPW" or zlib.crc32(data[:16]) != int.from_bytes(data[16:], "little")):
            raise ValueError(f"Invalid widget record in {path}")
        records.append((int.from_bytes(data[4:8], "little"), list(data[9:9 + data[8]])))
    if max(records, default=None) != expected:
        raise ValueError(f"{meta}: expected {expected}, got {records}")


def check_appearance(root, model, binary):
    """Use factory layouts so a stored dashboard cannot hide an ignored setting."""
    def capture(style, header, photo=False):
        folder = root / f"{model}-{style}-{header}-{photo}"
        meta = folder / "sd/.crosspoint"
        meta.mkdir(parents=True)
        settings = dict(homeClockStyle=style, homeHeaderTime=header)
        (meta / "settings.json").write_text(json.dumps(settings))
        if photo:
            (folder / "sd/PD-Home.bin").write_bytes(bytes([0x55, 0xaa]) * 3200)
        replay(folder, binary, ["SHOT:face.bmp"])
        saved = json.loads((meta / "settings.json").read_text())
        assert all(saved[key] == value for key, value in settings.items())
        data = (folder / "face.bmp").read_bytes()
        offset = struct.unpack_from("<I", data, 10)[0]
        height = struct.unpack_from("<i", data, 22)[0]
        stride = (len(data) - offset) // height

        def rows(start, end):
            return data[offset + (height - end) * stride:offset + (height - start) * stride]
        return rows(0, 46), rows(60, 152), rows(250, 515)

    if model == "sticky":
        cat, photo = capture(0, 0), capture(0, 0, True)
        assert len(set(cat[1])) > 1 and cat[1] != photo[1] and cat[2] == photo[2]
    if model == "x4":
        digits, dial, flip = (capture(style, 1) for style in range(3))
        assert len({digits[1], dial[1], flip[1]}) == 3
        assert digits[2] == dial[2] == flip[2] and len(set(digits[2])) > 1
        assert digits[0] != capture(0, 2)[0] == capture(0, 0)[0]


def check(root, model):
    binary = FW / ".pio/build" / ("simulator" if model == "x4" else "simulator_" + model) / "program"
    check_appearance(root, model, binary)
    folder = root / model
    meta = folder / "sd/.crosspoint"
    meta.mkdir(parents=True)
    (meta / "settings.json").write_text(json.dumps(dict(startupApp=1, clickSleepDefaults=1, longPressMenuOrder=1)))
    # Start from the same existing dashboard on every model. A new card
    # now has a model-specific layout, covered by check_sync_covers.
    payload = b"PDP1" + (1).to_bytes(4, "little") + bytes([1, 1, 14, 0, 0, 0, 0, 2, 0, 1, 1]) + bytes(9)
    (meta / "pocket-profile.0.bin").write_bytes(payload + zlib.crc32(payload).to_bytes(4, "little"))
    photo = folder / "sd/PD-Home.bin"
    photo.write_bytes(bytes([0x55, 0xaa]) * 3200)
    buttons = model in ("x3", "x4", "x4_classic")
    if buttons:
        enter = ["BACK", "DOWN", "DOWN", "DOWN", "CONFIRM"]
        save = ["RIGHT", *(["DOWN"] * 5), "CONFIRM", *(["DOWN"] * 6), "SHOT:before_save.bmp", "CONFIRM"]
        cancel = ["CONFIRM", "BACK"]
        reset = ["UP", "CONFIRM"]
    else:
        enter = ["TAP:0.83,0.94", "TAP:0.5,0.41"]
        save = ["TAP:0.90,0.16", "TAP:0.88,0.95", "TAP:0.88,0.95", "TAP:0.35,0.66", "SHOT:before_save.bmp", "TAP:0.62,0.95"]
        cancel = ["TAP:0.35,0.16", "TAP:0.12,0.95"]
        reset = ["TAP:0.38,0.95"]
    replay(folder, binary, ["SHOT:initial.bmp", *enter, "SHOT:editor.bmp", *save, "SHOT:saved.bmp"])
    check_record(meta, (2, [2, 1, 3, 7]))

    def save_label(name):
        # Bottom-up BMP. Sample the text inside the footer, excluding button outlines.
        data = (folder / f"{name}.bmp").read_bytes()
        offset = int.from_bytes(data[10:14], "little")
        width = int.from_bytes(data[18:22], "little")
        height = int.from_bytes(data[22:26], "little", signed=True)
        pixel = int.from_bytes(data[28:30], "little") // 8
        stride = (len(data) - offset) // height
        center = width // 2 if buttons else width * 5 // 8
        return b"".join(data[row - 24 * pixel:row + 24 * pixel] for y in range(14, 42)
                        for row in [offset + y * stride + center * pixel])

    label = save_label("editor")
    if len(set(label)) < 2 or label != save_label("before_save"):
        raise ValueError(f"{model}: missing or moving save label")
    replay(folder, binary, ["SHOT:boot.bmp", *enter, *cancel, "SHOT:cancel.bmp", *enter, *reset, "SHOT:reset.bmp"])
    # Reset can omit the empty widget sidecar in an unused slot. Verify the
    # newly published main slot and compare a second boot to the reset frame.
    generations = [int.from_bytes(p.read_bytes()[4:8], "little") for p in meta.glob("pocket-profile.*.bin")]
    if sorted(generations) != [2, 3] or photo.read_bytes() != bytes([0x55, 0xaa]) * 3200:
        raise ValueError(f"{model}: cancel or reset changed unexpected data")
    replay(folder, binary, ["SHOT:restored.bmp"])
    # Ignore minute/colon changes by checking the top of the month grid only.
    def band(name):
        data = (folder / f"{name}.bmp").read_bytes()
        offset = int.from_bytes(data[10:14], "little")
        height = abs(int.from_bytes(data[22:26], "little", signed=True))
        stride = (len(data) - offset) // height
        return data[offset + stride * (height - 140):offset + stride * (height - 60)]
    if not (band("saved") == band("boot") == band("cancel") != band("restored")):
        raise ValueError(f"{model}: saved, cancelled or restored screen mismatch")
    if buttons:
        # Holding OK on a widget saves immediately without toggling it on release.
        replay(folder, binary, [*enter, "RIGHT", "CONFIRM:1100", "SHOT:hold.bmp", "SHOT:held.bmp", "SHOT:released.bmp"])
        check_record(meta, (4, [2, 1, 3]))
    print(f"{model}: fixed save label, reorder, add, save, reboot, cancel, reset and retained photo passed", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("models", nargs="*", default=list(MODELS))
    args = parser.parse_args()
    if not set(args.models).issubset(MODELS):
        parser.error(f"Choose from {MODELS}")
    with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(max_workers=3) as workers:
        list(workers.map(lambda model: check(Path(work), model), args.models))
