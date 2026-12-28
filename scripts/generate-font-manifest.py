#!/usr/bin/env python3
"""Generate a fonts.json manifest from a directory of .cpfont files.

Scans the input directory (flat or nested by family) for .cpfont files, reads
their binary headers to extract style metadata, and produces a JSON manifest
suitable for device-initiated font downloads.

Usage:
    python3 scripts/generate-font-manifest.py \
        --input lib/EpdFont/scripts/output \
        --base-url "https://example.com/fonts/" \
        --output dist/fonts.json

The input directory may be flat (all .cpfont files in one dir) or nested
(family subdirectories). Family names are derived from filenames using the
convention <FamilyName>_<size>.cpfont.
"""

from __future__ import annotations

import argparse
import json
import struct
import sys
import zlib
from pathlib import Path
from typing import BinaryIO, NamedTuple

# Import canonical version constants from the shared file in lib/EpdFont/scripts/.
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "lib" / "EpdFont" / "scripts"))
from cpfont_version import CPFONT_VERSION, FONTS_MANIFEST_VERSION
from sd_font_catalog import validate_families, validate_style_counts

# --- .cpfont binary format constants ---
# Global header: 8s magic, H version, H flags, B styleCount, 19x reserved
GLOBAL_HEADER_FORMAT = "<8sHHB19x"
GLOBAL_HEADER_SIZE = struct.calcsize(GLOBAL_HEADER_FORMAT)  # 32 bytes

# cpfont v4, matching SdCardFont::computeStyleFileOffsets.
STYLE_TOC_ENTRY_FORMAT = "<B3xII5xHHBBBII"
STYLE_TOC_ENTRY_SIZE = struct.calcsize(STYLE_TOC_ENTRY_FORMAT)

INTERVAL = struct.Struct("<III")
GLYPH = struct.Struct("<BB6xH2xI")  # width, height, byte count, bitmap offset

# Smoke-test the actual bitmap for each advertised script. A range alone
# may include empty placeholders. Samples cannot prove complete language support.
SCRIPT_SAMPLES = {
    "latin": "A", "hebrew": "א", "arabic": "ا", "greek": "Α", "cyrillic": "Я",
    "hangul": "한", "cjk": "日本語", "georgian": "ა", "armenian": "Ա", "ethiopic": "ሀ",
    "bengali": "ক", "devanagari": "क", "gujarati": "ક", "gurmukhi": "ਕ", "kannada": "ಕ",
    "malayalam": "ക", "oriya": "କ", "sinhala": "ක", "tamil": "க", "telugu": "క",
}

CPFONT_MAGIC = b"CPFONT\x00\x00"

STYLE_NAMES = {0: "regular", 1: "bold", 2: "italic", 3: "bolditalic"}

# Family descriptions and browser groups can be loaded from sd-fonts.yaml via
# --descriptions-from. Missing metadata keeps the existing flat-list fallback.
FAMILY_DESCRIPTIONS: dict[str, str] = {}
FAMILY_SCRIPTS: dict[str, list[str]] = {}
SCRIPT_GROUPS: list[tuple[str, str]] = []


def load_catalog_from_yaml(
    yaml_path: Path,
) -> tuple[dict[str, str], dict[str, list[str]], list[tuple[str, str]]]:
    """Load and validate download-catalog metadata from sd-fonts.yaml."""
    try:
        import yaml
    except ImportError:
        print("WARNING: pyyaml not installed, cannot load family metadata from YAML", file=sys.stderr)
        return {}, {}, []

    with open(yaml_path) as f:
        config = yaml.safe_load(f) or {}

    groups = []
    known_tags = set()
    for group in config.get("scriptGroups", []):
        tag = group.get("tag")
        label = group.get("label")
        if not isinstance(tag, str) or not tag or not isinstance(label, str) or not label:
            raise ValueError("sd-fonts.yaml: scriptGroups entries require non-empty tag and label strings")
        if tag in known_tags:
            raise ValueError(f"sd-fonts.yaml: duplicate script group tag '{tag}'")
        known_tags.add(tag)
        groups.append((tag, label))

    families = config.get("families", [])
    validate_families(families)
    descriptions = {f["name"]: f["description"] for f in families if "description" in f}
    family_scripts = {}
    for family in families:
        scripts = family.get("scripts", [])
        if not isinstance(scripts, list) or not all(isinstance(tag, str) for tag in scripts):
            raise ValueError(f"sd-fonts.yaml: family '{family['name']}' scripts must be a list of tags")
        if len(scripts) != len(set(scripts)):
            raise ValueError(f"sd-fonts.yaml: family '{family['name']}' has duplicate script tags")
        unknown_tags = set(scripts) - known_tags
        if unknown_tags:
            raise ValueError(
                f"sd-fonts.yaml: family '{family['name']}' references unknown script groups: "
                f"{', '.join(sorted(unknown_tags))}"
            )
        family_scripts[family["name"]] = scripts

    return descriptions, family_scripts, groups


class StyleEntry(NamedTuple):
    style_id: int
    intervals: int
    glyphs: int
    left: int
    right: int
    left_classes: int
    right_classes: int
    ligatures: int
    start: int
    shaping: int


def check_samples(f: BinaryIO, label: str, entry: StyleEntry, end: int, scripts: list[str]) -> None:
    glyph_table = entry.start + entry.intervals * INTERVAL.size
    bitmap = (glyph_table + entry.glyphs * GLYPH.size + (entry.left + entry.right) * 3
              + entry.left_classes * entry.right_classes + entry.ligatures * 8)
    if bitmap >= end:
        raise ValueError(f"{label}: no bitmap data inside style")

    f.seek(entry.start)
    ranges = list(INTERVAL.iter_unpack(f.read(entry.intervals * INTERVAL.size)))
    previous = -1
    for low, high, first in ranges:
        if low <= previous or high < low or first + high - low >= entry.glyphs:
            raise ValueError(f"{label}: invalid glyph interval")
        previous = high

    for tag in scripts:
        if tag not in SCRIPT_SAMPLES:
            raise ValueError(f"{label}: no sample for script '{tag}'")
        for char in SCRIPT_SAMPLES[tag]:
            cp = ord(char)
            missing = f"{label}: missing {tag} bitmap for U+{cp:04X}"
            index = next((first + cp - low for low, high, first in ranges if low <= cp <= high), None)
            if index is None:
                raise ValueError(missing)
            f.seek(glyph_table + index * GLYPH.size)
            width, height, length, offset = GLYPH.unpack(f.read(GLYPH.size))
            if not length or length != (width * height + 3) // 4 or bitmap + offset + length > end:
                raise ValueError(missing)
            f.seek(bitmap + offset)
            if not any(f.read(length)):
                raise ValueError(missing)


def read_cpfont_styles(filepath: Path, scripts: list[str] | None = None) -> list[str]:
    """Validate the style table and any advertised scripts before publication."""
    with open(filepath, "rb") as f:
        header_data = f.read(GLOBAL_HEADER_SIZE)
        if len(header_data) != GLOBAL_HEADER_SIZE:
            raise ValueError(f"{filepath.name}: truncated font header")

        magic, version, _flags, style_count = struct.unpack(GLOBAL_HEADER_FORMAT, header_data)
        if magic != CPFONT_MAGIC or version != CPFONT_VERSION:
            raise ValueError(f"{filepath.name}: invalid magic or unsupported version {version}")
        if not 1 <= style_count <= len(STYLE_NAMES):
            raise ValueError(f"{filepath.name}: invalid style count {style_count}")

        styles = []
        entries = []
        for _ in range(style_count):
            toc_data = f.read(STYLE_TOC_ENTRY_SIZE)
            if len(toc_data) != STYLE_TOC_ENTRY_SIZE:
                raise ValueError(f"{filepath.name}: truncated style table")
            entry = StyleEntry(*struct.unpack(STYLE_TOC_ENTRY_FORMAT, toc_data))
            if entry.style_id not in STYLE_NAMES or STYLE_NAMES[entry.style_id] in styles:
                raise ValueError(f"{filepath.name}: invalid or duplicate style {entry.style_id}")
            name = STYLE_NAMES[entry.style_id]
            validate_style_counts(f"{filepath.name} {name}", entry.intervals, entry.glyphs, entry.left, entry.right)
            entries.append(entry)
            styles.append(name)

        if scripts:
            # All style bitmaps precede the optional shaping sections. A
            # sample must never borrow bytes from another style or section.
            header_end = f.tell()
            file_size = f.seek(0, 2)
            starts = sorted(entry.start for entry in entries)
            limit = min([file_size] + [entry.shaping for entry in entries if entry.shaping])
            if starts[0] < header_end or len(set(starts)) != len(starts) or starts[-1] >= limit:
                raise ValueError(f"{filepath.name}: invalid style offsets")
            ends = dict(zip(starts, starts[1:] + [limit]))
            for name, entry in zip(styles, entries):
                check_samples(f, f"{filepath.name} {name}", entry, ends[entry.start], scripts)

        return styles


def parse_filename(filename: str) -> tuple[str, str] | None:
    """Parse '<FamilyName>_<size>.cpfont' into (family, size_str).

    Returns None if the filename doesn't match the expected pattern.
    """
    if not filename.endswith(".cpfont"):
        return None
    stem = filename[: -len(".cpfont")]
    parts = stem.rsplit("_", 1)
    if len(parts) != 2:
        return None
    family, size_str = parts
    if not size_str.isdigit():
        return None
    return family, size_str


def compute_crc32(filepath: Path) -> int:
    """Compute CRC32 of a file, matching esp_rom_crc32_le(0xFFFFFFFF, ...) ^ 0xFFFFFFFF."""
    crc = 0
    with open(filepath, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            crc = zlib.crc32(chunk, crc)
    return crc & 0xFFFFFFFF


def scan_cpfont_files(input_dir: Path) -> dict[str, list[Path]]:
    """Scan input directory for .cpfont files, grouped by family name.

    Handles both flat and nested directory layouts.
    """
    families: dict[str, list[Path]] = {}

    for path in sorted(input_dir.rglob("*.cpfont")):
        if not path.is_file():
            continue
        parsed = parse_filename(path.name)
        if parsed is None:
            print(f"  WARNING: skipping {path.name} (unexpected filename format)", file=sys.stderr)
            continue
        family_name = parsed[0]
        families.setdefault(family_name, []).append(path)

    return families


def build_manifest(
    families: dict[str, list[Path]], base_url: str
) -> dict:
    """Build the manifest dict from discovered font families."""
    manifest_families = []
    used_script_tags: set[str] = set()

    for family_name in sorted(families.keys()):
        files = families[family_name]

        # A single style list applies to all sizes the reader can download.
        scripts = FAMILY_SCRIPTS.get(family_name, [])
        styles = read_cpfont_styles(files[0], scripts)
        for path in files[1:]:
            if set(read_cpfont_styles(path, scripts)) != set(styles):
                raise ValueError(f"{path.name}: styles differ from {files[0].name}")

        # Get description
        description = FAMILY_DESCRIPTIONS.get(family_name)
        if description is None:
            print(
                f"  WARNING: no description for family '{family_name}', "
                f"consider adding one to sd-fonts.yaml (--descriptions-from)",
                file=sys.stderr,
            )
            description = family_name

        used_script_tags.update(scripts)

        file_entries = []
        for filepath in sorted(files, key=lambda p: p.name):
            file_entries.append(
                {
                    "name": filepath.name,
                    "size": filepath.stat().st_size,
                    "crc32": compute_crc32(filepath),
                }
            )

        manifest_families.append(
            {
                "name": family_name,
                "description": description,
                "styles": styles,
                "scripts": scripts,
                "files": file_entries,
            }
        )

    # Top-level script-group display metadata (tag + English label), emitted in
    # catalog order and limited to groups actually used by ≥1 family. The device
    # is fully data-driven from this — it holds no hardcoded script list.
    script_groups = [
        {"tag": tag, "label": label}
        for tag, label in SCRIPT_GROUPS
        if tag in used_script_tags
    ]

    return {
        "version": FONTS_MANIFEST_VERSION,
        "baseUrl": base_url,
        "scriptGroups": script_groups,
        "families": manifest_families,
    }


def main():
    parser = argparse.ArgumentParser(
        description="Generate fonts.json manifest from .cpfont files"
    )
    parser.add_argument(
        "--input",
        required=True,
        help="Directory containing .cpfont files (flat or nested by family)",
    )
    parser.add_argument(
        "--base-url",
        required=True,
        help="URL prefix for font downloads (device concatenates baseUrl + filename)",
    )
    parser.add_argument(
        "--output",
        required=True,
        help="Output path for fonts.json",
    )
    parser.add_argument(
        "--descriptions-from",
        default=None,
        help="Path to sd-fonts.yaml to load family descriptions (default: use family name)",
    )
    args = parser.parse_args()

    input_dir = Path(args.input)
    if not input_dir.is_dir():
        print(f"ERROR: {input_dir} is not a directory", file=sys.stderr)
        sys.exit(1)

    # Ensure base URL ends with /
    base_url = args.base_url
    if not base_url.endswith("/"):
        base_url += "/"

    # Load catalog metadata from YAML config if provided
    global FAMILY_DESCRIPTIONS, FAMILY_SCRIPTS, SCRIPT_GROUPS
    if args.descriptions_from:
        desc_path = Path(args.descriptions_from)
        if desc_path.exists():
            FAMILY_DESCRIPTIONS, FAMILY_SCRIPTS, SCRIPT_GROUPS = load_catalog_from_yaml(desc_path)
            print(
                f"Loaded {len(FAMILY_DESCRIPTIONS)} descriptions, "
                f"{len(FAMILY_SCRIPTS)} script memberships from {desc_path}"
            )
        else:
            print(f"WARNING: {desc_path} not found, using family names as descriptions", file=sys.stderr)

    print(f"Scanning {input_dir} for .cpfont files...")
    families = scan_cpfont_files(input_dir)

    if not families:
        print("ERROR: no .cpfont files found", file=sys.stderr)
        sys.exit(1)

    print(f"Found {len(families)} font families:")
    for name, files in sorted(families.items()):
        print(f"  {name}: {len(files)} files")

    manifest = build_manifest(families, base_url)

    output_path = Path(args.output)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    with open(output_path, "w") as f:
        json.dump(manifest, f, indent=2)
        f.write("\n")

    print(f"Wrote {output_path}")


if __name__ == "__main__":
    try:
        main()
    except ValueError as error:
        sys.exit(f"ERROR: {error}")
