"""Build the five release images and validate their seven model mappings."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess

from package_s3_release import BOARD_TAG, get_embedded_version, ota_slot_size

ROOT = Path(__file__).resolve().parents[1]
IMAGES = {
    "gh_release": ("x4", ["x3", "x4"]),
    "x4c_release": ("x4c", ["x4_classic"]),
    "x4pro_release": ("x4pro", ["x4_pro"]),
    "sticky_release": ("sticky", ["sticky"]),
    "eego_a4_release": ("eego_a4", ["eego_a4", "eego_a4_no_frontlight"]),
}


def inspect(env, version):
    tag, models = IMAGES[env]
    folder = ROOT / ".pio/build" / env
    image = folder / "firmware.bin"
    limit = ota_slot_size((folder / "partitions.bin").read_bytes())
    data = image.read_bytes()
    chip = 5 if env == "gh_release" else 9
    if not 56 < len(data) <= limit or data[0] != 0xe9 or int.from_bytes(data[12:14], "little") != chip:
        raise ValueError(f"{env}: invalid application, chip or OTA size")
    if set(re.findall(BOARD_TAG, data)) != {tag.encode()} or get_embedded_version(image) != version:
        raise ValueError(f"{env}: board or version mismatch")
    if hashlib.sha256(data[:-32]).digest() != data[-32:]:
        raise ValueError(f"{env}: image digest failed")
    return dict(models=models, version=version, tag=tag, bytes=len(data), slot=limit,
                available=limit-len(data), sha256=hashlib.sha256(data).hexdigest())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--existing", action="store_true", help="Inspect built files only. Does not establish freshness.")
    args = parser.parse_args()
    version = re.search(r"^version\s*=\s*(\S+)", (ROOT / "platformio.ini").read_text(), re.M)[1]
    if not args.existing:
        subprocess.run([ROOT / "scripts/pio.sh", "run", "-j", "6",
                        *[arg for env in IMAGES for arg in ("-e", env)]], cwd=ROOT, check=True)
    report = {env: inspect(env, version) for env in IMAGES}
    output = ROOT / "build/crosspoint/images.json"
    output.parent.mkdir(exist_ok=True, parents=True)
    output.write_text(json.dumps(report, indent=2) + "\n")
    for env, result in report.items():
        print(env, result["bytes"], "bytes,", result["available"], "available")
