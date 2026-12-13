"""Inspect the body pixels of paired 14 pt simulator frames for missing-glyph boxes."""

import argparse
import json
from pathlib import Path

import numpy as np
from PIL import Image


def measure(path):
    # The native 1-bit renderer draws a dotted rectangle (renderMissingMark).
    # Find top left corners with five alternating dots on both axes, then
    # require both opposite sides and a completely clear interior.
    with Image.open(path) as source:
        ink = np.asarray(source.convert("L"))[:-55, :] < 128
    h, w = ink.shape
    candidates = ink[: h - 8, : w - 8].copy()
    for i in range(1, 9):
        candidates &= ink[i : h - 8 + i, : w - 8] == (i % 2 == 0)
        candidates &= ink[: h - 8, i : w - 8 + i] == (i % 2 == 0)
    boxes = 0
    for y, x in zip(*np.nonzero(candidates)):
        # Inner rows begin at x+1 and have no ink before the opposite edge.
        right = np.flatnonzero(ink[y + 1 : y + 3, x + 1 : x + 33].any(axis=0))
        bottom = np.flatnonzero(ink[y + 1 : y + 45, x + 1 : x + 3].any(axis=1))
        if not len(right) or not len(bottom):
            continue
        width, height = right[0] + 2, bottom[0] + 2
        if width < 9 or height < 9:
            continue
        patch = ink[y : y + height, x : x + width]
        yy, xx = np.indices(patch.shape)
        edge = (xx == 0) | (xx == width - 1) | (yy == 0) | (yy == height - 1)
        boxes += int(np.array_equal(patch, edge & ((xx + yy) % 2 == 0)))
    return {"boxes": boxes, "edgeInk": int(ink[:, [0, -1]].sum() + ink[0].sum())}


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("gallery", type=Path)
    root = parser.parse_args().gallery
    results = {}
    for old in sorted(root.glob("*/*/before.png")):
        results[str(old.parent.relative_to(root))] = {
            name: measure(old.with_name(name + ".png"))
            for name in ["before", "first", "next"]
        }
    (root / "ink.json").write_text(json.dumps(results, indent=2) + "\n")
    assert results
    for name in ["before", "first", "next"]:
        frames = [v[name] for v in results.values()]
        print(
            name,
            len(frames),
            "frames,",
            sum(f["boxes"] for f in frames),
            "boxes,",
            sum(f["edgeInk"] for f in frames),
            "pixels on top/side edges",
        )
    assert all(
        not any(v[n].values()) for v in results.values() for n in ("first", "next")
    )
