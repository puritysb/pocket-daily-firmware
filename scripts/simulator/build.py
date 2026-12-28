"""Build isolated Pocket Daily macOS simulators without editing the device project."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
WORK = ROOT / "build/pocket-sim"
SIM = WORK / "sim"
FW = WORK / "firmware"
REVISION = "841f1db957b4210a9807fb6f4d8fdaef4fd499e5"
MODELS = ("x4", "x3", "x4_classic", "x4_pro", "sticky", "eego_a4", "eego_a4_no_frontlight")


def run(*args, cwd=WORK):
    subprocess.run(args, cwd=cwd, check=True)


def apply_patch(folder, name):
    # From a subdirectory Git can silently skip diff --git entries while
    # applying adjacent unified diffs. Prefix every path from the repo root.
    run("git", "apply", "--unidiff-zero", "--directory", folder.relative_to(ROOT), HERE / name, cwd=ROOT)


def check_logging(src, temp):
    probe = temp / "logging-check"
    logging = FW / "lib/Logging"
    run("c++", "-std=c++20", "-pthread", "-Wall", "-Werror", "-DSIMULATOR",
        "-DENABLE_SERIAL_LOG", "-DLOG_LEVEL=2", "-I", src, "-I", logging,
        HERE / "check_logging.cpp", logging / "Logging.cpp", src / "ESP.cpp", src / "SimLog.cpp", "-o", probe)
    result = subprocess.run([probe], stderr=subprocess.PIPE, text=True, timeout=30)
    events = [line.partition("[INF] [WEB] ")[2] for line in result.stderr.splitlines()]
    expected = {f"receipt {writer}/{i}" for writer in range(4) for i in range(64)}
    if result.returncode or len(events) != len(expected) or set(events) != expected:
        raise RuntimeError(f"Simulator serial/WAIT check failed ({result.returncode}): "
                           f"{len(set(events) & expected)}/{len(expected)} unique receipts")


def check_storage(src, temp):
    # Exercise the same patched HAL as the simulator on an empty virtual SD.
    probe = temp / "storage-check"
    run("c++", "-std=c++20", "-Wall", "-Werror", "-DSIMULATOR", "-I", src,
        HERE / "check_storage.cpp", src / "HalStorage.cpp", "-o", probe)
    result = subprocess.run([probe], env=dict(os.environ, CROSSPOINT_SIM_SD=str(temp / "sd")),
                            stderr=subprocess.PIPE, text=True)
    # Only read-only ENOENT is a normal first-run lookup. Both write failures
    # and reads through a non-directory must keep their diagnostics.
    lines = result.stderr.splitlines()
    if (result.returncode or len(lines) != 2 or "/missing-write " not in lines[0]
            or "/regular/child " not in lines[1]):
        raise RuntimeError(f"Simulator storage check failed ({result.returncode}): {result.stderr}")


def check_vector_font(env, temp):
    archives = list((FW / ".pio/build" / env).glob("lib*/libFreeInkFont.a"))
    if len(archives) != 1:
        raise RuntimeError(f"{env}: expected one FreeInkFont archive, found {len(archives)}")
    probe = temp / "vector-font-check"
    include = FW / "freeink-sdk/libs/font/FreeInkFont/third_party/freetype/include"
    run("c++", "-std=c++20", "-Wall", "-Werror", "-I", include,
        HERE / "check_vector_font.cpp", archives[0], "-o", probe)
    run(probe, FW / "lib/EpdFont/builtinFonts/source/OpenDyslexic/OpenDyslexic-Regular.otf")
    print(f"{env}: OpenType CFF glyph rendered")


def prepare():
    WORK.mkdir(parents=True, exist_ok=True)
    source = WORK / "upstream"
    if not source.exists():
        run("git", "init", "-q", source)
    if subprocess.run(["git", "cat-file", "-e", REVISION], cwd=source).returncode:
        run("git", "fetch", "--depth=1", "https://github.com/crosspoint-reader/crosspoint-simulator.git",
            REVISION, cwd=source)
    with tempfile.TemporaryDirectory(dir=WORK) as temp:
        unpacked = Path(temp)
        with (WORK / "sim.tar").open("wb") as archive:
            subprocess.run(["git", "archive", REVISION], cwd=source, stdout=archive, check=True)
        run("tar", "-xf", WORK / "sim.tar", cwd=unpacked)
        apply_patch(unpacked, "simulator.patch")
        for name in ("DirectoryAccounting.cpp", "DirectoryAccounting.h", "DevButtonTrace.h", "HalIoCounters.h"):
            shutil.copy2(ROOT / "lib/hal" / name, unpacked / "src")
        run("rsync", "-ac", "--delete", str(unpacked) + "/", str(SIM) + "/")
    with tempfile.TemporaryDirectory(dir=WORK) as temp:
        check_storage(SIM / "src", Path(temp))
    FW.mkdir(exist_ok=True)
    for folder in ("src", "lib", "scripts", "assets", "freeink-sdk"):
        run("rsync", "-a", "--delete", "--exclude=.git", str(ROOT / folder) + "/", str(FW / folder) + "/")
    shutil.copy2(ROOT / "platformio.ini", FW)
    shutil.copy2(HERE / "native.ini", FW / "platformio.local.ini")
    shutil.copytree(HERE / "stubs", FW / "src/sim_stub")
    apply_patch(FW, "firmware.patch")
    with tempfile.TemporaryDirectory(dir=WORK) as temp:
        check_logging(SIM / "src", Path(temp))
    shutil.copy2(FW / "src/network/FirmwareFlasher.cpp", FW / "src/network/SimulatorFlasher.cpp")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("models", nargs="*", default=list(MODELS))
    args = parser.parse_args()
    if not set(args.models).issubset(MODELS):
        parser.error(f"Choose from {MODELS}")
    prepare()
    envs = ["simulator" if name == "x4" else "simulator_" + name for name in args.models]
    run(ROOT / "scripts/pio.sh", "run", "-j", "6", *[arg for env in envs for arg in ("-e", env)], cwd=FW)
    with tempfile.TemporaryDirectory(dir=WORK) as temp:
        for env in envs:
            if env not in ("simulator", "simulator_x3"):
                check_vector_font(env, Path(temp))
