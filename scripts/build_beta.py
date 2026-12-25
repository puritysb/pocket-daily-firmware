"""Build all Pocket Daily beta images from the production profiles, without publishing."""
import argparse
import hashlib
import re
import shutil
import subprocess

from check_reader_images import IMAGES, ROOT, inspect
from package_s3_release import BOARD_TAGS


def beta_config(source, tag):
    match = re.search(r"^version = (\d+\.\d+\.\d+)$", source, re.M)
    if not match:
        raise ValueError("Missing numeric release version in platformio.ini")
    version = match[1]
    if not re.fullmatch(r"pocket-v" + re.escape(version) + r"-beta\.\d+", tag):
        raise ValueError(f"Expected pocket-v{version}-beta.<number>")
    # Only the temporary config sees the beta version. Exclude machine-local overrides.
    return source.replace("version = " + version + "\n", "version = " + tag[8:] + "\n", 1).replace(
        "extra_configs = platformio.local.ini\n", "")


def build(tag):
    work = ROOT / "build" / "beta"
    work.mkdir(parents=True, exist_ok=True)
    config = work / "platformio.ini"
    generated = beta_config((ROOT / "platformio.ini").read_text(), tag)
    assets = work / tag
    if assets.exists():
        raise FileExistsError(f"Preserve or move the previous beta output first: {assets}")
    config.write_text(generated)
    subprocess.run([ROOT / "scripts/pio.sh", "run", "-c", config,
                    *[arg for env in IMAGES for arg in ("-e", env)]], cwd=ROOT, check=True)
    version = tag[8:]
    results = {env: inspect(env, version) for env in IMAGES}
    assets.mkdir()
    for env, result in results.items():
        folder = ROOT / ".pio/build" / env
        name = "firmware.bin"
        if env == "gh_release":
            for extra in ("bootloader.bin", "partitions.bin", "firmware.elf", "firmware.map"):
                shutil.copyfile(folder / extra, assets / extra)
        else:
            board = next(key for key, value in BOARD_TAGS.items() if value == result["tag"])
            name = f"firmware-{board}.bin"
        image = assets / name
        shutil.copyfile(folder / "firmware.bin", image)
        digest = hashlib.sha256(image.read_bytes()).hexdigest()
        if digest != result["sha256"]:
            raise ValueError(f"Image changed during packaging: {name}")
        (assets / (name + ".sha256")).write_text(f"{digest}  {name}\n")
        print(name, version, digest)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    build(parser.parse_args().tag)
