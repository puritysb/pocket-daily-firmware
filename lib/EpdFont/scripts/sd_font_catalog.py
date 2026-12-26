"""Checks shared by the SD font builder, converter and download manifest."""


def validate_families(families):
    """A family owns one output directory and one case-insensitive SD path."""
    seen = set()
    for family in families:
        name = family.get("name")
        if not isinstance(name, str) or not name.strip():
            raise ValueError("SD font families need a non-empty name")
        key = name.casefold()
        if key in seen:
            raise ValueError(f"duplicate SD font family '{name}'")
        seen.add(key)
        unknown = set(family.get("fallback", {})) - set(family.get("styles", {}))
        if unknown:
            raise ValueError(f"{name}: fallback without a primary style: {', '.join(sorted(unknown))}")


def validate_style_counts(label, intervals, glyphs, kern_left, kern_right):
    """Match the allocation limits in SdCardFont::load before publishing a file."""
    if not (0 < intervals <= 4096 and 0 < glyphs <= 65536 and kern_left <= 4096 and kern_right <= 4096):
        raise ValueError(
            f"{label}: unsupported SD font counts "
            f"(intervals={intervals}, glyphs={glyphs}, kernLeft={kern_left}, kernRight={kern_right})"
        )
