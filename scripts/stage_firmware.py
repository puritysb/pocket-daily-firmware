"""
PlatformIO post-build script: stage the built firmware.bin to a convenient
location so you can copy it to an SD card and install on-device at any time,
without needing a USB connection for every iteration.

After every successful `pio run`, copies the freshly built binary to:

  firmware/update.bin                              -- always latest (SD install name)
  firmware/pocket-daily-<version>-<env>-<sha>.bin  -- versioned archive (keeps last 5)
  firmware/LATEST_BUILD.txt                        -- build metadata + install steps

Optional: set the FIRMWARE_STAGING_DIR environment variable (or the
`firmware_staging_dir` custom project option in platformio.local.ini) to also
copy update.bin to a mounted SD card reader path automatically.

The staging directory is gitignored.
"""

import configparser
import datetime
import glob
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile

STAGING_DIR_NAME = "firmware"
MAX_VERSIONED_COPIES = 5
LEARNING_PACK_RELATIVE = os.path.join("pocket-daily", "learning", "jp-n3-ko.pdl")
WORLD_FONT_RELATIVE = os.path.join(".fonts", "PocketSansWorld", "PocketSansWorld_12.cpfont")
# Glyph-fallback font (emoji and symbols) with its license files; see
# assets/fonts/PocketSymbols/README.md.
SYMBOLS_FONT_DIR_RELATIVE = os.path.join(".fonts", "PocketSymbols")
SYMBOLS_FONT_FILES = ("PocketSymbols_12.cpfont", "NotoEmoji-OFL.txt", "NotoSansSymbols2-OFL.txt",
                      "NotoSansMath-OFL.txt")


def _run_git(project_dir, args):
    try:
        return subprocess.check_output(
            ["git", *args], text=True, stderr=subprocess.DEVNULL, cwd=project_dir
        ).strip()
    except Exception:
        return None


def get_git_info(project_dir):
    branch = _run_git(project_dir, ["rev-parse", "--abbrev-ref", "HEAD"]) or "unknown"
    sha = _run_git(project_dir, ["rev-parse", "--short", "HEAD"]) or "unknown"
    if branch == "HEAD":
        branch = "detached"
    return branch, sha


def get_embedded_version(firmware_bin):
    """Use the image identity, including beta/dev suffixes, as staging truth."""
    with open(firmware_bin, "rb") as image:
        data = image.read()
    versions = set(re.findall(
        rb"CrossPoint version: (\d+\.\d+\.\d+(?:[-+][A-Za-z0-9._+-]+)?)\x00", data
    ))
    if len(versions) != 1:
        raise ValueError("firmware image must contain exactly one embedded version")
    version = next(iter(versions))
    # The companion, developer installer and SD confirmation read one complete token.
    if len(version) > 160:
        raise ValueError("firmware version exceeds the 160-byte reader limit")
    return version.decode("ascii")


def get_custom_staging_dir(env):
    """Return an extra copy destination if FIRMWARE_STAGING_DIR is set."""
    env_var = os.environ.get("FIRMWARE_STAGING_DIR")
    if env_var:
        return env_var
    project_dir = env.get("PROJECT_DIR", "")
    if project_dir:
        local_ini = os.path.join(project_dir, "platformio.local.ini")
        if os.path.isfile(local_ini):
            config = configparser.ConfigParser()
            config.read(local_ini)
            for section in config.sections():
                if config.has_option(section, "firmware_staging_dir"):
                    return config.get(section, "firmware_staging_dir").strip()
    return None


def prune_versioned_copies(staging_dir, prefix):
    """Keep only the most recent MAX_VERSIONED_COPIES versioned .bin files."""
    pattern = os.path.join(staging_dir, f"{prefix}*.bin")
    copies = sorted(glob.glob(pattern), key=os.path.getmtime, reverse=True)
    for old in copies[MAX_VERSIONED_COPIES:]:
        try:
            os.remove(old)
        except OSError:
            pass


def write_manifest(manifest_path, version, env_name, branch, sha, date_str, file_size, versioned_name,
                   learning_pack_size, world_font_size, symbols_font_size, image_sha256):
    lines = [
        "Pocket Daily Firmware Staging",
        "=============================",
        "",
        f"Version:      {version}",
        f"Environment:  {env_name}",
        f"Git branch:   {branch}",
        f"Git SHA:      {sha}",
        f"Built:        {date_str}",
        f"File size:    {file_size:,} bytes ({file_size / 1024:.0f} KB)",
        f"File:         {versioned_name}",
        f"SHA-256:      {image_sha256}",
        f"Learning:     jp-n3-ko.pdl ({learning_pack_size:,} bytes)",
        f"World font:   PocketSansWorld_12.cpfont ({world_font_size:,} bytes)",
        f"Symbols font: PocketSymbols_12.cpfont ({symbols_font_size:,} bytes, glyph fallback)",
        "",
        "Installation (SD card)",
        "----------------------",
        "1. Copy update.bin to the root of your SD card.",
        "2. Hold UP + POWER to boot into recovery firmware mode.",
        "3. Pick update.bin from the file browser.",
        "4. Confirm and wait for the flash + automatic restart.",
        "5. Copy the contents of sd-card/ to the SD card root for offline study and automatic CJK fonts.",
        "",
    ]
    with open(manifest_path, "w") as f:
        f.write("\n".join(lines))


def publish_update(source, destination):
    """A failed copy must leave the previous complete image readable."""
    with tempfile.NamedTemporaryFile(dir=os.path.dirname(destination), prefix=".update-", delete=False) as tmp:
        path = tmp.name
    try:
        shutil.copy2(source, path)
        os.replace(path, destination)
    finally:
        if os.path.exists(path):
            os.unlink(path)


def stage(source, target, env):
    """PlatformIO post-action callback: copy the built .bin to the staging dir."""
    project_dir = env["PROJECT_DIR"]
    env_name = env["PIOENV"]
    # The shared update.bin and optional SD copy target the universal X3/X4 image.
    # Keep other chips’ builds under their own PlatformIO build directories.
    if env.BoardConfig().get("build.mcu") != "esp32c3":
        return
    firmware_bin = str(target[0])

    if not os.path.isfile(firmware_bin):
        raise FileNotFoundError(f"selected firmware image is missing: {firmware_bin}")

    staging_dir = os.path.join(project_dir, STAGING_DIR_NAME)
    os.makedirs(staging_dir, exist_ok=True)

    version = get_embedded_version(firmware_bin)
    branch, sha = get_git_info(project_dir)
    image_time = datetime.datetime.fromtimestamp(os.path.getmtime(firmware_bin))
    date_str = image_time.strftime("%Y-%m-%d %H:%M:%S")
    date_compact = image_time.strftime("%Y%m%d-%H%M%S")

    prefix = f"pocket-daily-{version}-{env_name}"
    versioned_name = f"{prefix}-{sha}-{date_compact}.bin"
    versioned_path = os.path.join(staging_dir, versioned_name)
    update_path = os.path.join(staging_dir, "update.bin")

    # The complete study corpus belongs on SD, not in the already 83%-full OTA
    # application slot. Rebuild it from the reviewed source on every successful
    # firmware build so staged binaries and the companion SD tree cannot drift.
    learning_builder = os.path.join(project_dir, "scripts", "build-learning-pack.py")
    learning_source = os.path.join(project_dir, "learning", "content", "jp-n3-ko.json")
    learning_output = os.path.join(staging_dir, "sd-card", LEARNING_PACK_RELATIVE)
    os.makedirs(os.path.dirname(learning_output), exist_ok=True)
    subprocess.run(
        [sys.executable, learning_builder, "--source", learning_source, "--output", learning_output],
        check=True,
        cwd=project_dir,
    )
    learning_pack_size = os.path.getsize(learning_output)
    learning_manifest = os.path.splitext(learning_output)[0] + ".manifest.json"
    world_font_source = os.path.join(project_dir, "assets", "fonts", "PocketWorld", "PocketSansWorld_12.cpfont")
    world_font_output = os.path.join(staging_dir, "sd-card", WORLD_FONT_RELATIVE)
    if not os.path.isfile(world_font_source):
        raise FileNotFoundError(
            "automatic world font is missing; run scripts/build-pocket-fonts.py"
        )
    os.makedirs(os.path.dirname(world_font_output), exist_ok=True)
    shutil.copy2(world_font_source, world_font_output)
    world_font_size = os.path.getsize(world_font_output)
    symbols_source_dir = os.path.join(project_dir, "assets", "fonts", "PocketSymbols")
    symbols_output_dir = os.path.join(staging_dir, "sd-card", SYMBOLS_FONT_DIR_RELATIVE)
    os.makedirs(symbols_output_dir, exist_ok=True)
    for name in SYMBOLS_FONT_FILES:
        source_path = os.path.join(symbols_source_dir, name)
        if not os.path.isfile(source_path):
            raise FileNotFoundError(f"glyph-fallback font file is missing: {source_path}")
        shutil.copy2(source_path, os.path.join(symbols_output_dir, name))
    symbols_font_size = os.path.getsize(os.path.join(symbols_output_dir, SYMBOLS_FONT_FILES[0]))

    # Do not publish a candidate when a required SD asset could not be built.
    publish_update(firmware_bin, versioned_path)
    file_size = os.path.getsize(versioned_path)
    with open(versioned_path, "rb") as image:
        image_sha256 = hashlib.sha256(image.read()).hexdigest()
    publish_update(versioned_path, update_path)
    prune_versioned_copies(staging_dir, prefix)
    manifest_path = os.path.join(staging_dir, "LATEST_BUILD.txt")
    write_manifest(manifest_path, version, env_name, branch, sha, date_str, file_size, versioned_name,
                   learning_pack_size, world_font_size, symbols_font_size, image_sha256)

    extra_dir = get_custom_staging_dir(env)
    extra_msg = ""
    if extra_dir:
        try:
            os.makedirs(extra_dir, exist_ok=True)
            mounted_pack = os.path.join(extra_dir, LEARNING_PACK_RELATIVE)
            os.makedirs(os.path.dirname(mounted_pack), exist_ok=True)
            shutil.copy2(learning_output, mounted_pack)
            mounted_manifest = os.path.splitext(mounted_pack)[0] + ".manifest.json"
            shutil.copy2(learning_manifest, mounted_manifest)
            mounted_font = os.path.join(extra_dir, WORLD_FONT_RELATIVE)
            os.makedirs(os.path.dirname(mounted_font), exist_ok=True)
            shutil.copy2(world_font_output, mounted_font)
            mounted_symbols = os.path.join(extra_dir, SYMBOLS_FONT_DIR_RELATIVE)
            os.makedirs(mounted_symbols, exist_ok=True)
            for name in SYMBOLS_FONT_FILES:
                shutil.copy2(os.path.join(symbols_output_dir, name), os.path.join(mounted_symbols, name))
            publish_update(update_path, os.path.join(extra_dir, "update.bin"))
            extra_msg = f"\n  → also copied to {extra_dir}/"
        except OSError as e:
            print(f"stage_firmware: could not copy to {extra_dir}: {e}", file=sys.stderr)

    print(f"\nStaged firmware → {os.path.relpath(staging_dir, project_dir)}/")
    print(f"  update.bin ({file_size:,} bytes){extra_msg}")
    print(f"  sd-card/{LEARNING_PACK_RELATIVE} ({learning_pack_size:,} bytes)")
    print(f"  sd-card/{WORLD_FONT_RELATIVE} ({world_font_size:,} bytes)")
    print(f"  sd-card/{SYMBOLS_FONT_DIR_RELATIVE}/{SYMBOLS_FONT_FILES[0]} ({symbols_font_size:,} bytes)")
    print(f"  {versioned_name}")


def stage_program(source, target, env):
    """A cached C3 image may follow a build from another environment."""
    image = env.subst("$BUILD_DIR/${PROGNAME}.bin")
    if not any(os.path.abspath(str(node)) == os.path.abspath(image) for node in source):
        raise ValueError("buildprog did not select the expected firmware image")
    stage([], [image], env)


def register_staging(env, targets):
    if env.BoardConfig().get("build.mcu") != "esp32c3":
        return
    if not targets or "buildprog" in targets:
        # Run once per program build, even when SCons reuses the ELF and BIN.
        program = env.Alias("buildprog")
        env.AlwaysBuild(program)
        env.AddPostAction(program, stage_program)
    else:
        # Preserve direct binary and upload targets without staging filesystem builds.
        env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", stage)


# PlatformIO/SCons entry point.
try:
    Import("env")  # noqa: F821  -- provided by PlatformIO at script load
except NameError:
    pass
else:
    from SCons.Script import COMMAND_LINE_TARGETS
    register_staging(env, COMMAND_LINE_TARGETS)
