"""Compare identical Korean EPUBs in seven native readers. Requires Pillow and numpy."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import zipfile

import numpy as np
from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parents[2]
MODELS = [
    "x4",
    "x3",
    "x4_classic",
    "x4_pro",
    "sticky",
    "eego_a4",
    "eego_a4_no_frontlight",
]
CASES = ["before", "offline", "after", "serif", "justify"]


def fixture(path):
    with zipfile.ZipFile(path, "w") as z:
        z.writestr("mimetype", "application/epub+zip")
        z.writestr(
            "META-INF/container.xml",
            """<container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container">
        <rootfiles><rootfile full-path="book.opf" media-type="application/oebps-package+xml"/></rootfiles></container>""",
        )
        z.writestr(
            "book.opf",
            """<package version="2.0" unique-identifier="id" xmlns="http://www.idpf.org/2007/opf">
        <metadata xmlns:dc="http://purl.org/dc/elements/1.1/"><dc:identifier id="id">test-ko</dc:identifier>
        <dc:title>한글</dc:title><dc:language>ko-KR</dc:language></metadata>
        <manifest><item id="p" href="p.xhtml" media-type="application/xhtml+xml"/>
        <item id="ncx" href="toc.ncx" media-type="application/x-dtbncx+xml"/></manifest>
        <spine toc="ncx"><itemref idref="p"/></spine></package>""",
        )
        z.writestr(
            "toc.ncx",
            """<?xml version="1.0" encoding="utf-8"?>
        <ncx xmlns="http://www.daisy.org/z3986/2005/ncx/" version="2005-1">
        <head><meta name="dtb:uid" content="test-ko"/></head>
        <docTitle><text>한글</text></docTitle>
        <navMap><navPoint id="p1" playOrder="1"><navLabel><text>한글</text></navLabel>
        <content src="p.xhtml"/></navPoint></navMap></ncx>""",
        )
        # Every space is flanked by identical ink. Different word lengths vary line slack.
        words = " ".join(
            "한" * n
            for n in [2, 2, 2, 2, 8, 2, 4, 3, 5, 2, 2, 5, 2, 4, 3, 3, 3, 6, 2, 3] * 10
        )
        z.writestr(
            "p.xhtml",
            f"""<html xmlns="http://www.w3.org/1999/xhtml"><head><title>한글</title></head>
        <body><p>밥을 잔뜩 먹고 나서 타카디아스타제를 마신다.</p><p>마시고 나서 책을 펼친다.</p>
        <p>두세 페이지를 읽으면 졸린다.</p><p>{words}</p></body></html>""",
        )


def run(config):
    args, model, case, size = config
    target = "simulator" + ("_" + model if model != "x4" else "")
    binary = (
        args.baseline / target
        if case == "before"
        else ROOT / "build/pocket-sim/firmware/.pio/build" / target / "program"
    )
    out = args.out / model / (case + str(size))
    sd = out / "sd"
    cp = sd / ".crosspoint"
    cp.mkdir(parents=True)
    if case != "offline":
        fonts = args.app / "Support/PreviewFont"
        for file in [
            fonts / "PocketSansWorld_12.cpfont",
            *([] if case == "before" else (fonts / "Korean").glob("*.cpfont")),
        ]:
            family = sd / ".fonts" / file.stem.split("_")[0]
            family.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(file, family / file.name)
    fixture(sd / "test.epub")
    settings = dict(
        fontSize=size,
        paragraphAlignment=0,
        extraParagraphSpacing=1,
        lineSpacing=1,
        hyphenationEnabled=0,
        screenMargin=10,
        wordSpacing=100,
        characterSpacing=2,
        fontFamily=0,
        screenInverted=0,
    )
    if case == "justify":
        settings["languageAlignmentV1"] = True
    if case == "serif":
        settings["sdFontFamilyName"] = "PocketMyeongjo"
    (cp / "settings.json").write_text(json.dumps(settings))
    (cp / "state.json").write_text(
        json.dumps(
            dict(
                openEpubPath="/test.epub",
                readerActivityLoadCount=0,
                lastSleepFromReader=True,
                sleptCleanly=True,
                showBootScreen=False,
            )
        )
    )
    env = dict(
        os.environ,
        SDL_VIDEODRIVER="dummy",
        SDL_RENDER_DRIVER="software",
        SIM_SURFACE="none",
        CROSSPOINT_SIM_SD=str(sd),
        CROSSPOINT_SIM_WAKE_REASON="power",
        CROSSPOINT_SIM_INPUT_SCRIPT="1200:SHOT:sample.bmp;1350:DOWN;1800:SHOT:measure.bmp;2000:QUIT",
    )
    with (out / "reader.log").open("w") as log:
        subprocess.run(
            [binary],
            cwd=out,
            env=env,
            stdout=log,
            stderr=subprocess.STDOUT,
            timeout=20,
            check=True,
        )
    family = dict(
        before="PocketSansWorld", offline="PocketHangul", serif="PocketMyeongjo"
    ).get(case, "PocketGothic")
    pt = 12 if case in ("before", "offline") else size
    log = (out / "reader.log").read_text()
    assert f"{family}_{pt}.cpfont size={pt}" in log, out
    if case != "before":
        cache = next(cp.glob("epub_*/book.bin")).read_bytes()
        _, spine_count, toc_count = struct.unpack_from("<IHH", cache, 1)
        assert spine_count == toc_count == 1, out
        assert "[ERR]" not in log and "warning:" not in log.lower(), out
    return out


def bands(vector):
    return np.flatnonzero(np.diff(np.r_[0, vector, 0])).reshape(-1, 2)


def measure(folder):
    # Compare white runs separating the same glyph at a constant threshold.
    image = np.asarray(Image.open(folder / "measure.bmp").convert("L")) < 128
    gaps = []
    stems = []
    for start, end in bands(image.any(axis=1)):
        if end - start < 19 or start > len(image) - 50:
            continue  # footer
        columns = bands(image[start:end].any(axis=0))
        # Upper quarter of 한: the rightmost black run is the straight
        # vertical stroke of ㅏ, above its horizontal arm.
        for left, right in columns:
            if right - left < 16:
                continue
            widths = []
            for line in image[start : start + (end - start) // 4, left:right]:
                if line.any():
                    x0, x1 = bands(line)[-1]
                    widths.append(int(x1 - x0))
            if widths:
                stems.append(widths)
        blanks = columns[1:, 0] - columns[:-1, 1]
        gaps.extend(blanks[blanks >= 6].tolist())  # intra-word runs span 1–4 px
    if len(gaps) < 15:
        raise ValueError(f"Insufficient spaces in {folder}")
    example = np.asarray(Image.open(folder / "sample.bmp").convert("L")) < 128
    rows = bands(example.any(axis=1))
    # First sentence wraps once. The next two sentences are short paragraphs.
    gap = int(rows[2, 0] - rows[1, 1])
    return dict(
        stemSamples=len(stems),
        stemMin=min(map(min, stems)),
        stemMax=max(map(max, stems)),
        n=len(gaps),
        minimum=min(gaps),
        median=float(np.median(gaps)),
        p95=int(np.percentile(gaps, 95, method="higher")),
        maximum=max(gaps),
        paragraphGap=gap,
        gaps=gaps,
    )


def report(out, models):
    import zlib
    from hashlib import sha256

    starter = zlib.decompress(
        (ROOT / "assets/fonts/PocketKR/PocketHangul.deflate").read_bytes(), -15
    )
    results = {}
    cards = []
    for model in models:
        pt = 14 if model in ("x4", "x4_classic", "x4_pro") else 16
        folder = out / model
        installed = folder / f"offline{pt}" / "sd/.fonts/PocketHangul"
        assert (installed / "PocketHangul_12.cpfont").read_bytes() == starter
        assert (installed / "OFL.txt").read_bytes() == (
            ROOT / "assets/fonts/PocketKR/OFL.txt"
        ).read_bytes()
        results[model] = {}
        shots = []
        for case in CASES:
            directory = folder / f"{case}{pt}"
            stat = measure(directory)
            results[model][case] = stat
            im = Image.open(directory / "sample.bmp").convert("RGB")
            shots.append(im)
            if case not in ("before", "justify"):
                settings = json.loads(
                    (directory / "sd/.crosspoint/settings.json").read_text()
                )
                assert settings["paragraphAlignment"] == 5
            if case in ("after", "serif"):
                hashes = {
                    sha256(
                        (folder / f"{case}{size}" / "sample.bmp").read_bytes()
                    ).digest()
                    for size in [12, 14, 16, 18]
                }
                assert len(hashes) == 4
        row = results[model]
        assert (
            row["after"]["p95"] < row["before"]["p95"]
            and row["after"]["maximum"] - row["after"]["minimum"] <= 2
        ), model
        assert row["after"]["stemMin"] == row["after"]["stemMax"] == 3, model
        assert row["justify"]["p95"] > row["after"]["p95"]
        # Integer nearest-neighbour magnification preserves the actual raster.
        detail = Image.new("RGB", (3 * 328, 312), "#e6e5e0")
        for i, case in enumerate(CASES[:3]):
            raw = Image.open(folder / f"{case}{pt}" / "measure.bmp").convert("L")
            box = raw.point(lambda v: 255 if v < 128 else 0).getbbox()
            _, y = box[:2]
            ink = np.asarray(raw) < 128
            _, bottom = bands(ink.any(axis=1))[0]
            left, right = bands(ink[y:bottom].any(axis=0))[0]
            glyph = raw.crop((left - 1, y - 1, right + 1, bottom + 1))
            crop = Image.new("L", (40, 38), 255)
            crop.paste(glyph, ((40 - glyph.width) // 2, (38 - glyph.height) // 2))
            detail.paste(
                crop.resize((320, 304), Image.Resampling.NEAREST), (i * 328 + 4, 4)
            )
        detail.save(folder / "stroke.png")
        width, height = shots[0].size
        sheet = Image.new("RGB", ((width + 8) * 4 + 8, height + 52), "#e6e5e0")
        draw = ImageDraw.Draw(sheet)
        for i, (im, label) in enumerate(
            zip(shots, ["Before", "Offline", "PocketGothic", "PocketMyeongjo"])
        ):
            x = 8 + (width + 8) * i
            draw.text(
                (x, 10),
                f"{model}   /   {pt} pt   /   {label}",
                fill="#222222",
                font_size=18,
            )
            sheet.paste(im, (x, 44))
        sheet.save(folder / "compare.png")
        cards.append(
            f'<h2>{model} · {pt} pt</h2><p>공백 폭 상위 5% 경계 · 기존 {row["before"]["p95"]}px → 오프라인 {row["offline"]["p95"]}px → 고딕 {row["after"]["p95"]}px</p><p>‘한’의 ㅏ 세로획 상단을 8배로 확대했습니다. 왼쪽부터 기존, 오프라인, 크기별 고딕입니다. 밝기 128 미만을 검은 획으로 계산했습니다.</p><img style="max-width:984px" src="{model}/stroke.png"><p>전체 화면</p><a href="{model}/compare.png"><img src="{model}/compare.png"></a>'
        )
    (out / "metrics.json").write_text(json.dumps(results, indent=2))
    (out / "index.html").write_text(
        '<!doctype html><meta charset="utf-8"><title>Pocket Daily · 한글 조판</title><style>body{font:16px system-ui;margin:4%;color:#24221c}img{width:100%}h2{margin-top:2em}</style><h1>Pocket Daily · 한글 조판 비교</h1><p>기존 / 앱 없이 첫 부팅 / 크기별 고딕 / 선택형 명조. 이미지를 누르면 원본 크기로 볼 수 있습니다. 아래의 반복 글자는 공백 측정용입니다.</p><p>두 번째 페이지에서 같은 ‘한’ 글자 사이의 흰 픽셀 폭을 쟀습니다. 읽기 속도 및 실물 화면의 잔상은 측정하지 않았습니다. <a href="metrics.json">측정값</a></p>'
        + "".join(cards)
    )


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--app", type=Path, default=ROOT.parent / "pocket-daily")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--baseline", type=Path, required=True)
    parser.add_argument("--report-only", action="store_true")
    parser.add_argument("--models", nargs="+", default=MODELS)
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.baseline = args.baseline.resolve()
    jobs = [
        (args, m, c, s)
        for m in args.models
        for c in CASES
        for s in (
            [12, 14, 16, 18]
            if c in ("after", "serif")
            else [14 if m in ("x4", "x4_classic", "x4_pro") else 16]
        )
    ]
    with ThreadPoolExecutor(5) as pool:
        for result in pool.map(run, [] if args.report_only else jobs):
            print(result, flush=True)
    report(args.out, args.models)
