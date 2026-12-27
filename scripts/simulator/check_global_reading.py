"""Run isolated multilingual EPUBs through the native reader. Requires Pillow."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import html
import json
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[2]
MODELS = (
    "x4",
    "x3",
    "x4_classic",
    "x4_pro",
    "sticky",
    "eego_a4",
    "eego_a4_no_frontlight",
)
TOUCH = set(MODELS[3:])
# Expected direction is independent of the production tag parser.
BOOKS = {
    "en": (
        "",
        False,
        "A small book fits inside a coat pocket. Read one page before the next train.",
    ),
    "fr": (
        "",
        False,
        "À l’aube, près de la rivière, les premières lumières éclairent la fenêtre.",
    ),
    "de": (
        "",
        False,
        "Über den Dächern der Straße begrüßen wir den nächsten Frühling.",
    ),
    "tr": (
        "",
        False,
        "İstanbul’da küçük bir çay bahçesi, yağmurun ardından ışıl ışıl.",
    ),
    "vi": ("", False, "Buổi sáng, tôi mở cửa sổ và đọc một quyển sách dưới ánh nắng."),
    "pl": ("", False, "Zażółć gęślą jaźń. Wróble śpiewają wśród drzew na skraju łąki."),
    "el": ("", False, "Το πρωί άνοιξα το παράθυρο και διάβασα ένα μικρό βιβλίο."),
    "uk": (
        "",
        False,
        "Коли зійшло сонце, я відкрив книжку й прочитав кілька сторінок.",
    ),
    "ru": ("", False, "Вечером я открыл книгу и прочитал несколько страниц у окна."),
    "he-IL": ("", True, "בבוקר פתחתי את החלון וקראתי ספר קטן ליד השולחן."),
    "he-Latn": (
        "",
        False,
        "Shalom. A book in Latin transcription uses left to right gestures.",
    ),
    "he": (
        "ltr",
        False,
        "ספר קטן על השולחן. The publisher chose the opposite direction.",
    ),
    "ja": (
        "rtl",
        True,
        "朝の光が窓から差し込む。静かな部屋で本を開き、少しずつ読み進める。",
    ),
    "zh-Hans": ("", False, "早晨的阳光照进房间。我打开一本书，坐在窗前慢慢地读。"),
    "zh-Hant": ("", False, "早晨的陽光照進房間。我打開一本書，坐在窗前慢慢地讀。"),
    "ko": (
        "",
        False,
        "아침 햇살이 창가에 내려앉았다. 책을 펼치고 천천히 몇 쪽을 읽었다.",
    ),
}


SCRIPT_BOOKS = {
    "hi": (
        "Devanagari",
        "सुबह की धूप में पुस्तक पढ़ना अच्छा लगता है। शिक्षा और ज्ञान की यात्रा।",
    ),
    "bn": ("Bengali", "প্রতিদিন সকালে আমি একটি নতুন বই পড়ি। শিক্ষা আর জ্ঞানের আলো।"),
    "pa": ("Gurmukhi", "ਮੈਂ ਹਰ ਸਵੇਰ ਇੱਕ ਨਵੀਂ ਕਿਤਾਬ ਪੜ੍ਹਦਾ ਹਾਂ। ਪੰਜਾਬੀ ਭਾਸ਼ਾ।"),
    "gu": ("Gujarati", "દરરોજ સવારે હું એક નવું પુસ્તક વાંચું છું. પ્રકાશ અને જ્ઞાન."),
    "or": ("Oriya", "ମୁଁ ପ୍ରତିଦିନ ସକାଳେ ଏକ ନୂଆ ବହି ପଢ଼େ। ଶିକ୍ଷା ଓ ଜ୍ଞାନ।"),
    "ta": ("Tamil", "காலை நேரத்தில் ஒரு புதிய புத்தகம் படிக்கிறேன். தமிழ் மொழி."),
    "te": ("Telugu", "ప్రతి ఉదయం నేను ఒక కొత్త పుస్తకం చదువుతాను. విద్య మరియు జ్ఞానం."),
    "kn": (
        "Kannada",
        "ನಾನು ಪ್ರತಿದಿನ ಬೆಳಿಗ್ಗೆ ಒಂದು ಹೊಸ ಪುಸ್ತಕ ಓದುತ್ತೇನೆ. ಶಿಕ್ಷಣ ಮತ್ತು ಜ್ಞಾನ.",
    ),
    "ml": ("Malayalam", "രാവിലെ ഞാൻ ഒരു പുതിയ പുസ്തകം വായിക്കുന്നു. ഭാഷയും അറിവും."),
    "si": ("Sinhala", "මම සෑම උදෑසනකම අලුත් පොතක් කියවමි. සිංහල භාෂාව."),
    "ar": (
        "Arabic",
        "أقرأ كتابًا جديدًا كل صباح. العلم نور والقراءة حياة. لا تنس الصفحة 12.",
    ),
    "th": (
        "Thai",
        "ทุกเช้าฉันอ่านหนังสือเล่มใหม่ที่บ้านเพื่อเรียนรู้เรื่องราวที่น่าสนใจ",
    ),
}
BOOKS.update(
    {tag: ("", tag == "ar", sample) for tag, (_, sample) in SCRIPT_BOOKS.items()}
)


def write_book(path, tag, order, text):
    attr = f' page-progression-direction="{order}"' if order else ""
    with zipfile.ZipFile(path, "w") as book:
        book.writestr("mimetype", "application/epub+zip")
        book.writestr(
            "META-INF/container.xml",
            '<container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><rootfiles><rootfile full-path="book.opf" media-type="application/oebps-package+xml"/></rootfiles></container>',
        )
        book.writestr(
            "book.opf",
            '<package version="3.0" unique-identifier="id" xmlns="http://www.idpf.org/2007/opf">'
            '<metadata xmlns:dc="http://purl.org/dc/elements/1.1/">'
            f'<dc:identifier id="id">global-{tag}</dc:identifier><dc:title>Reading</dc:title>'
            f'<dc:language>{tag}</dc:language>'
            '<meta property="dcterms:modified">2026-01-01T00:00:00Z</meta></metadata>'
            '<manifest><item id="text" href="p.xhtml" media-type="application/xhtml+xml"/>'
            '<item id="nav" href="nav.xhtml" media-type="application/xhtml+xml" properties="nav"/>'
            f'</manifest><spine{attr}><itemref idref="text"/></spine></package>',
        )
        # Keep navigation out of the spine so the first turn still exercises the sample text.
        book.writestr(
            "nav.xhtml",
            '<html xmlns="http://www.w3.org/1999/xhtml" xmlns:epub="http://www.idpf.org/2007/ops">'
            '<head><title>Contents</title></head><body><nav epub:type="toc">'
            '<ol><li><a href="p.xhtml">Reading</a></li></ol></nav></body></html>',
        )
        body = "".join(f"<p>{html.escape(text)} {n}</p>" for n in range(1, 31))
        book.writestr(
            "p.xhtml",
            f'<html xmlns="http://www.w3.org/1999/xhtml" xml:lang="{tag}"><head><title>Reading</title></head><body>{body}</body></html>',
        )


def uncovered(path, text):
    with path.open("rb") as font:
        header = font.read(64)
        assert header[:6] == b"CPFONT"
        count = struct.unpack_from("<I", header, 36)[0]
        font.seek(struct.unpack_from("<I", header, 56)[0])
        ranges = list(struct.iter_unpack("<III", font.read(count * 12)))
    return sorted(
        c for c in set(text) if not any(lo <= ord(c) <= hi for lo, hi, _ in ranges)
    )


def clone_file(source, target):
    if sys.platform != "darwin":
        return False
    import ctypes

    # CLONE_NOFOLLOW_ANY from sys/clonefile.h. A clone never falls back to a
    # second full copy and is independently writable.
    clone = ctypes.CDLL(None).clonefile
    return clone(os.fsencode(source), os.fsencode(target), 0x0008) == 0


def copy_fixture(source, target):
    """Stage private, independently writable font data on each simulated SD."""
    if Path(source).suffix != ".cpfont":
        return shutil.copy2(source, target)
    if clone_file(source, target):
        return target
    with open(source, "rb") as original, open(target, "xb") as fresh:
        shutil.copyfileobj(original, fresh)
    return target


def attributes(path):
    """Read small macOS extended attributes. Preserve the original on any error."""
    import ctypes

    lib = ctypes.CDLL(None)
    lib.listxattr.restype = lib.getxattr.restype = ctypes.c_ssize_t
    name = os.fsencode(path)
    buf = ctypes.create_string_buffer(4096)
    size = lib.listxattr(name, buf, len(buf), 0)
    if size < 0:
        return None
    values = {}
    for key in buf.raw[:size].split(b"\0"):
        if not key:
            continue
        count = lib.getxattr(name, key, buf, len(buf), 0, 0)
        if count < 0:
            return None
        values[key] = buf.raw[:count]
    return values


def share_starter_fonts(out, results):
    """Boot writes two starter fonts on every fresh card. Only touch this run."""
    if sys.platform != "darwin":
        return 0
    sources = {}
    shared = 0
    for row in results:
        base = out / row["model"] / row["language"] / "sd/.fonts"
        for family in ("PocketHangul", "PocketSansJP"):
            dest = base / family / (family + "_12.cpfont")
            if not dest.is_file() or dest.resolve() != dest:
                continue
            info = dest.lstat()
            if info.st_uid != os.getuid() or info.st_nlink != 1 or info.st_flags:
                continue
            source = sources.setdefault(family, dest)
            if source == dest:
                continue
            parent = dest.parent.stat()
            try:
                with tempfile.TemporaryDirectory(dir=dest.parent) as temp:
                    copy = Path(temp) / "clone"
                    if not clone_file(source, copy):
                        continue
                    copy.chmod(stat.S_IMODE(info.st_mode))
                    os.utime(copy, ns=(info.st_atime_ns, info.st_mtime_ns))
                    attrs = attributes(dest)
                    if (attrs is None or attrs != attributes(copy) or copy.stat().st_gid != info.st_gid
                            or copy.read_bytes() != dest.read_bytes()
                            or dest.lstat().st_ino != info.st_ino
                            or dest.lstat().st_ctime_ns != info.st_ctime_ns):
                        continue
                    os.replace(copy, dest)
                    shared += 1
            finally:
                os.utime(dest.parent, ns=(parent.st_atime_ns, parent.st_mtime_ns))
    return shared


def compact_frames(out, results, before=False):
    """Keep the entire input set if any saved PNG has lost a pixel."""
    from PIL import Image

    verified = {}
    for row in results:
        folder = out / row["model"] / row["language"]
        names = ["first", "next", "return"]
        if before and row["language"] in SCRIPT_BOOKS:
            names.append("before")
        for name in names:
            raw = folder / (name + ".bmp")
            png = raw.with_suffix(".png")
            for file in (raw, png):
                if file.resolve() != file or not file.is_file() or file.stat().st_nlink != 1:
                    raise ValueError(f"Expected a fresh frame at {file}")
                info = file.stat()
                verified[file] = (info.st_ino, info.st_mtime_ns, info.st_ctime_ns, info.st_size)
            with Image.open(raw) as source, Image.open(png) as saved:
                if (saved.format != "PNG" or source.size != saved.size
                        or source.convert("RGBA").tobytes() != saved.convert("RGBA").tobytes()):
                    raise ValueError(f"PNG verification failed for {raw}")
    for file, previous in verified.items():
        info = file.lstat()
        if (info.st_ino, info.st_mtime_ns, info.st_ctime_ns, info.st_size) != previous:
            raise ValueError(f"Frame changed during verification at {file}")
    for file in verified:
        if file.suffix == ".bmp":
            file.unlink()


def run(args, model, tag):
    order, rtl, text = BOOKS[tag]
    folder = args.out / model / tag
    folder.mkdir(parents=True, exist_ok=False)
    from PIL import Image

    sd = folder / "sd"
    cp = sd / ".crosspoint"
    cp.mkdir(parents=True)
    write_book(sd / "global.epub", tag, order, text)
    fonts = args.app / "Support/PreviewFont"
    world = fonts / "PocketSansWorld_12.cpfont"
    if args.fleet:
        world = args.fleet / model / "sd/.fonts/PocketSansWorld" / world.name
    paths = [world]
    if tag in SCRIPT_BOOKS:
        paths = [fonts / "Scripts" / ("Pocket" + SCRIPT_BOOKS[tag][0] + "_12.cpfont")]
    if tag == "ko":
        paths.append(fonts / "Korean/PocketGothic_14.cpfont")
    for path in paths:
        dest = sd / ".fonts" / path.stem.split("_")[0]
        dest.mkdir(parents=True)
        copy_fixture(path, dest / path.name)
    missing = uncovered(paths[-1], text)
    settings = dict(fontSize=14, screenMargin=10, fontFamily=0)
    taps = model in TOUCH and tag in ("he-IL", "he", "ja", "en")
    if taps:
        settings.update(pageTurnGesture=0, previousPageGesture=0)
    (cp / "settings.json").write_text(json.dumps(settings))
    state = dict(
        openEpubPath="/global.epub",
        readerActivityLoadCount=0,
        lastSleepFromReader=True,
        sleptCleanly=True,
        showBootScreen=False,
    )
    (cp / "state.json").write_text(json.dumps(state))
    binary = (
        ROOT
        / "build/pocket-sim/firmware/.pio/build"
        / ("simulator" if model == "x4" else "simulator_" + model)
        / "program"
    )
    forward, back = "DOWN", "UP"
    if model in TOUCH:
        forward = "SWIPE:0.15,0.5,0.85,0.5" if rtl else "SWIPE:0.85,0.5,0.15,0.5"
        if taps:
            forward = "TAP:0.10,0.5" if rtl else "TAP:0.90,0.5"
        back = "SWIPE:0.85,0.5,0.15,0.5" if rtl else "SWIPE:0.15,0.5,0.85,0.5"
    script = f"1300:SHOT:first.bmp;1500:{forward};2900:SHOT:next.bmp;3150:{back};4550:SHOT:return.bmp;4750:QUIT"
    env = dict(
        os.environ,
        SDL_VIDEODRIVER="dummy",
        SDL_RENDER_DRIVER="software",
        SIM_SURFACE="none",
        CROSSPOINT_SIM_SD=str(sd),
        CROSSPOINT_SIM_WAKE_REASON="power",
        CROSSPOINT_SIM_INPUT_SCRIPT=script,
    )
    if args.before and tag in SCRIPT_BOOKS:
        old = args.before.resolve() / (
            "simulator" if model == "x4" else "simulator_" + model
        )
        old_sd = folder / "before-sd"
        shutil.copytree(sd, old_sd, copy_function=copy_fixture)
        with (folder / "before.log").open("w") as log:
            subprocess.run(
                [old],
                cwd=folder,
                env=dict(
                    env,
                    CROSSPOINT_SIM_SD=str(old_sd),
                    CROSSPOINT_SIM_INPUT_SCRIPT="1250:SHOT:before.bmp;1500:QUIT",
                ),
                stdout=log,
                stderr=subprocess.STDOUT,
                timeout=25,
                check=True,
            )
        with Image.open(folder / "before.bmp") as before:
            before.save(folder / "before.png")
    if args.baseline and tag == "ja":
        old = args.baseline.resolve() / binary.parent.name
        with (folder / "legacy.log").open("w") as log:
            subprocess.run(
                [old],
                cwd=folder,
                env=dict(
                    env, CROSSPOINT_SIM_INPUT_SCRIPT="850:SHOT:legacy.bmp;1000:QUIT"
                ),
                stdout=log,
                stderr=subprocess.STDOUT,
                timeout=18,
                check=True,
            )
        old_cache = next(cp.glob("epub_*/book.bin")).read_bytes()
        assert old_cache[0] == 10
        (cp / "state.json").write_text(json.dumps(state))
    with (folder / "reader.log").open("w") as log:
        subprocess.run(
            [binary],
            cwd=folder,
            env=env,
            stdout=log,
            stderr=subprocess.STDOUT,
            timeout=18,
            check=True,
        )
    frames = []
    for name in ("first", "next", "return"):
        with Image.open(folder / (name + ".bmp")) as frame:
            frame.save(folder / (name + ".png"))
            body = frame.crop((0, 0, frame.width, frame.height - 55)).convert("L")
            frames.append(body.tobytes())
    log = (folder / "reader.log").read_text(errors="replace")
    cache = next(cp.glob("epub_*/book.bin")).read_bytes()
    if args.baseline and tag == "ja":
        assert "Cache version mismatch" in log
        (cp / "state.json").write_text(json.dumps(state))
        with (folder / "warm.log").open("w") as output:
            subprocess.run(
                [binary],
                cwd=folder,
                env=dict(
                    env, CROSSPOINT_SIM_INPUT_SCRIPT=script.replace(".bmp", "-warm.bmp")
                ),
                stdout=output,
                stderr=subprocess.STDOUT,
                timeout=18,
                check=True,
            )
        assert (
            "Cache not found, building spine" not in (folder / "warm.log").read_text()
        )
        for index, name in enumerate(("first", "next", "return")):
            with Image.open(folder / (name + "-warm.bmp")) as warm:
                assert (
                    warm.crop((0, 0, warm.width, warm.height - 55))
                    .convert("L")
                    .tobytes()
                    == frames[index]
                ), (model, name)
    if args.before and tag in SCRIPT_BOOKS:
        with Image.open(folder / "before.png") as before:
            old_body = before.crop((0, 0, before.width, before.height - 55)).convert(
                "L"
            )
            assert old_body.tobytes() != frames[0], (model, tag, "unchanged")
    if tag in SCRIPT_BOOKS and tag not in ("th", "ar"):
        assert "[SHAPE] Face ready" in log and "[ERR] [SHAPE]" not in log, (model, tag)
    offset, spine_count, toc_count = struct.unpack_from("<IHH", cache, 1)
    return dict(
        model=model,
        language=tag,
        rtl=rtl,
        input=forward,
        missing=missing,
        tocCached=spine_count == toc_count == 1,
        cleanLog="[ERR]" not in log and "warning:" not in log.lower(),
        directionCached=cache[0] == 128
        and cache[offset - 1] == ["", "ltr", "rtl"].index(order),
        face=paths[-1].name + " size=" in log,
        visible=0.02 < frames[0].count(0) / len(frames[0]) < 0.60,
        forward=frames[0] != frames[1],
        restored=frames[0] == frames[2],
    )


def gallery(out, results, failed):
    import base64

    rows = []
    ink_path = out / "ink.json"
    ink = json.loads(ink_path.read_text()) if ink_path.is_file() else {}
    for r in results:
        folder = out / r["model"] / r["language"]
        frames = [
            base64.b64encode((folder / f"{name}.png").read_bytes()).decode()
            for name in ("first", "next", "return")
        ]
        if (folder / "before.png").is_file():
            frames.insert(
                0, base64.b64encode((folder / "before.png").read_bytes()).decode()
            )
        rows.append(
            dict(
                model=r["model"],
                lang=r["language"],
                rtl=r["rtl"],
                gesture=r["input"],
                ink=ink.get(f"{r['model']}/{r['language']}"),
                passed=r not in failed,
                frames=frames,
            )
        )
    page = """<!doctype html><html lang="ko"><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>Pocket Daily · 다국어 독서</title>
<style>body{margin:0 auto;padding:32px 5%;max-width:1250px;background:#f6f4ef;color:#232522;font:16px/1.55 system-ui}
header{letter-spacing:.08em;color:#436157;font-size:.85em}h1{margin:.4em 0}
select,button{font:inherit;background:white;padding:.4em .75em;margin:4px 4px 4px 0;border:1px solid #aba99f;border-radius:7px}button{cursor:pointer}
button.on{background:#244f45;color:white}main{display:grid;grid-template-columns:repeat(auto-fit,minmax(245px,1fr));gap:15px}img{width:100%;display:block;margin-top:8px}
summary{cursor:pointer}small{display:block;margin:16px 0;color:#575b53}dialog{padding:10px;border:none;border-radius:10px}dialog img{width:auto;max-width:90vw;max-height:85vh}
@media(max-width:640px){main{grid-template-columns:1fr}}</style>
<header>POCKET DAILY · NATIVE SIMULATOR</header><h1>다국어 독서 화면</h1>
<p id="summary"></p><label>기종 <select id="model"></select></label><div id="languages"></div>
<p id="info"></p><main></main><small>페이지 이동 전후의 본문 픽셀, 글꼴 선택, 예문에 사용한 글자와 EPUB 방향 캐시를 검사했습니다. 기기별 링크를 누르면 해당 화면을 확대할 수 있습니다. 번역 품질이나 실물 패널의 잔상, 전체 언어의 조판 정확도를 평가한 결과는 아닙니다.</small>
<dialog><button>닫기</button><img alt="확대 화면"></dialog>
<script>
const rows=DATA, by=id=>document.getElementById(id), models=[...new Set(rows.map(r=>r.model))], tags=[...new Set(rows.map(r=>r.lang))];
by("summary").textContent=models.length+"개 기종 · "+tags.length+"개 예문 · "+rows.filter(r=>r.passed).length+" / "+rows.length+" 통과";
for(const m of models)by("model").add(new Option(m.replaceAll("_"," ").toUpperCase(),m));
let lang=tags.includes("hi")?"hi":tags[0];
const names={hi:"힌디어",bn:"벵골어",gu:"구자라트어",pa:"펀자브어",or:"오디아어",ta:"타밀어",te:"텔루구어",kn:"칸나다어",ml:"말라얄람어",si:"싱할라어",ar:"아랍어",th:"태국어",en:"영어",fr:"프랑스어",de:"독일어",tr:"튀르키예어",vi:"베트남어",pl:"폴란드어",el:"그리스어",uk:"우크라이나어",ru:"러시아어","he-IL":"히브리어","he-Latn":"히브리어 로마자",he:"히브리어 LTR 지정",ja:"일본어 RTL 지정","zh-Hans":"중국어 간체","zh-Hant":"중국어 번체",ko:"한국어"};
const modal=document.querySelector("dialog");modal.onclick=()=>modal.close();
function show(){
const row=rows.find(r=>r.lang===lang&&r.model===by("model").value);
by("info").textContent=[row.passed?"통과":"확인 필요",row.lang,row.rtl?"오른쪽 → 왼쪽":"왼쪽 → 오른쪽",row.gesture].join(" · ");
if(row.ink) by("info").textContent += " · 첫 화면의 글자 누락 표시 "+row.ink.before.boxes+"개 → "+row.ink.first.boxes+"개";
document.querySelectorAll("#languages button").forEach(b=>b.className=b.value===lang?"on":"");
const main=document.querySelector("main");main.replaceChildren();
row.frames.forEach((data,i)=>{const panel=document.createElement("div"),im=new Image();panel.textContent=["개선 전","첫 화면","다음 페이지","이전 페이지로 복귀"][i+4-row.frames.length];im.alt=panel.textContent;im.src="data:image/png;base64,"+data;im.onclick=()=>{modal.querySelector("img").src=im.src;modal.showModal()};panel.append(im);main.append(panel)});
}
for(const t of tags){const b=document.createElement("button");b.textContent=names[t];b.value=t;b.onclick=()=>{lang=t;show()};by("languages").append(b)}
by("model").onchange=show;show()
</script></html>"""
    (out / "index.html").write_text(
        page.replace("rows=DATA", "rows=" + json.dumps(rows))
    )


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--app", type=Path, default=ROOT.parent / "pocket-daily")
    parser.add_argument("--fleet", type=Path)
    parser.add_argument(
        "--before", type=Path, help="Directory of previous native simulators"
    )
    parser.add_argument(
        "--baseline",
        type=Path,
        help="Directory of v10 simulator executables to verify cache migration",
    )
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument(
        "--keep-bmp", action="store_true", help="retain raw captures alongside the PNGs"
    )
    parser.add_argument("--models", nargs="+", choices=MODELS, default=MODELS)
    parser.add_argument("--tags", nargs="+", choices=BOOKS, default=BOOKS)
    args = parser.parse_args()
    args.out = args.out.resolve()
    jobs = [(m, t) for m in args.models for t in args.tags]
    with ThreadPoolExecutor(6) as pool:
        results = list(pool.map(lambda pair: run(args, *pair), jobs))
    failed = [
        r
        for r in results
        if r["missing"]
        or not all(
            r[k] for k in ("face", "visible", "forward", "restored", "directionCached", "tocCached", "cleanLog")
        )
    ]
    (args.out / "results.json").write_text(
        json.dumps(results, ensure_ascii=False, indent=2)
    )
    if args.before and not failed and any(t in SCRIPT_BOOKS for t in args.tags):
        subprocess.run(
            [sys.executable, Path(__file__).with_name("check_script_ink.py"), args.out],
            check=True,
        )
    gallery(args.out, results, failed)
    if not failed:
        if not args.keep_bmp:
            compact_frames(args.out, results, bool(args.before))
        print("Shared starter font copies:", share_starter_fonts(args.out, results))
    print(len(results), "cases,", len(failed), "failures", failed[:3])
    raise SystemExit(bool(failed))
