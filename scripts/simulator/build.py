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
        run("git", "apply", "--unidiff-zero", HERE / "simulator.patch", cwd=unpacked)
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
    run("git", "apply", "--unidiff-zero", HERE / "firmware.patch", cwd=FW)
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
