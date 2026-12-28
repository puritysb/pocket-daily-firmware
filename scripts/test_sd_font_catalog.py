"""Exercise the SD catalog checks without a network, FreeType or PyYAML."""
from contextlib import redirect_stderr, redirect_stdout
import importlib.util
import io
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

SCRIPTS = Path(__file__).resolve().parent
TOOLS = SCRIPTS.parent / "lib/EpdFont/scripts"


def load(path):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# JSON is a YAML subset. Keep the host tests independent of the build venv.
YAML = {"yaml": SimpleNamespace(safe_load=json.load)}
with patch.object(sys, "path", [str(TOOLS), *sys.path]), patch.dict(sys.modules, YAML):
    builder = load(TOOLS / "build-sd-fonts.py")
    converter = load(TOOLS / "fontconvert_sdcard.py")
    manifest = load(SCRIPTS / "generate-font-manifest.py")


def toc(style, intervals=2, glyphs=5, left=3, right=4):
    return struct.pack("<B3xIIBhhHHBBBII", style, intervals, glyphs, 17, 14, -3, left, right, 1, 2, 0, 96, 0)


def header(*entries):
    return struct.pack("<8sHHB19x", b"CPFONT\0\0", manifest.CPFONT_VERSION, 1, len(entries)) + b"".join(entries)


def tagged_font(*, codepoint="A", glyph=0, width=1, length=1, offset=0, bitmap=b"\xc0", start=125, shaping=0):
    """A Latin regular and a configurable bold style in the v4 layout."""
    def entry(style, base):
        return struct.pack("<B3xIIBhhHHBBBII", style, 1, 1, 17, 14, -3, 0, 0, 0, 0, 0, base, shaping if style else 0)

    def record(char, index, width, length, offset):
        return struct.pack("<III", ord(char), ord(char), index) + struct.pack("<BBHhhH2xI", width, 1, 16, 0, 1, length, offset)

    regular = record("A", 0, 1, 1, 0) + b"\xc0"
    return header(entry(0, 96), entry(1, start)) + regular + record(codepoint, glyph, width, length, offset) + bitmap


class SdCatalogTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.config = self.root / "config.yaml"
        self.out = self.root / "out"
        self.out.mkdir()

    def test_conflicts_stop_both_readers_before_clean_or_filter(self):
        sentinel = self.out / "existing"
        sentinel.write_bytes(b"original")
        argv = ["build", "--clean", "--only", "Other", "--config", str(self.config), "--output-dir", str(self.out)]
        with patch.dict(sys.modules, YAML), patch.object(sys, "argv", argv):
            for invalid, reason in [
                ({"name": "Reader"}, "duplicate"),
                ({"name": "reader"}, "duplicate"),
                ({"name": "   "}, "non-empty"),
                ({"name": "Missing", "fallback": {"bold": {}}}, "fallback"),
            ]:
                with self.subTest(invalid=invalid):
                    self.config.write_text(json.dumps({"families": [{"name": "Reader"}, invalid]}))
                    with self.assertRaisesRegex(SystemExit, reason):
                        builder.main()
                    with self.assertRaisesRegex(ValueError, reason):
                        manifest.load_catalog_from_yaml(self.config)
                    self.assertEqual(sentinel.read_bytes(), b"original")

    def test_fallback_is_specific_to_style_and_precedes_default(self):
        family = dict(name="Reader", sizes=[12], intervals="reading", styles={"regular": {}, "bold": {}},
                      fallback={"bold": {}})
        paths = ({"regular": "r", "bold": "b"}, {"bold": "extra"})
        with patch.object(builder, "resolve_family", return_value=paths), patch.object(subprocess, "run") as run:
            run.return_value.returncode = 0
            self.assertTrue(builder.build_family(family, self.out)[1])
            cmd = run.call_args.args[0]
            for style, sources in [("regular", []), ("bold", ["extra"])]:
                actual = [cmd[i + 1] for i, flag in enumerate(cmd) if flag == f"--fallback-{style}"]
                self.assertEqual(actual, [*sources, str(builder.DEFAULT_FALLBACK_FONT)])

    def test_reject_bad_second_size_and_second_style(self):
        first = self.out / "Reader_12.cpfont"
        second = self.out / "Reader_14.cpfont"
        first.write_bytes(header(toc(0), toc(1, 4096, 65536, 4096, 4096)))
        self.assertEqual(manifest.read_cpfont_styles(first), ["regular", "bold"])
        for data in [
            header(), header(toc(0)), header(toc(0), toc(1))[:-1], header(toc(0), toc(0)), header(toc(0), toc(4)),
            *(header(toc(0), toc(1, **over)) for over in [
                dict(intervals=4097), dict(glyphs=65537), dict(left=4097), dict(right=4097), dict(glyphs=0),
            ]),
        ]:
            second.write_bytes(data)
            with self.assertRaisesRegex(ValueError, "Reader_14"):
                manifest.build_manifest({"Reader": [first, second]}, "https://example.invalid/")

    def test_each_advertised_script_needs_ink_in_every_size_and_style(self):
        first = self.out / "Reader_12.cpfont"
        second = self.out / "Reader_14.cpfont"
        first.write_bytes(tagged_font())
        second.write_bytes(tagged_font())
        with patch.dict(manifest.FAMILY_SCRIPTS, {"Reader": ["latin"]}), redirect_stderr(io.StringIO()):
            def build():
                return manifest.build_manifest({"Reader": [first, second]}, "https://example.invalid/")

            self.assertEqual(build()["families"][0]["scripts"], ["latin"])
            for change in (dict(codepoint="B"), dict(glyph=1), dict(width=0), dict(length=0), dict(width=5),
                           dict(offset=1), dict(bitmap=b""), dict(bitmap=b"\0"), dict(start=96), dict(shaping=153)):
                with self.subTest(change=change):
                    second.write_bytes(tagged_font(**change))
                    with self.assertRaisesRegex(ValueError, "Reader_14.cpfont"):
                        build()

    def test_missing_script_or_unchecked_tag_cannot_be_published(self):
        font = self.out / "Reader_12.cpfont"
        font.write_bytes(tagged_font())
        for tag in ("georgian", "armenian", "ethiopic", "new-script"):
            with self.subTest(tag=tag), patch.dict(manifest.FAMILY_SCRIPTS, {"Reader": ["latin", tag]}):
                with self.assertRaisesRegex(ValueError, tag):
                    manifest.build_manifest({"Reader": [font]}, "https://example.invalid/")

    def test_manifest_failure_fails_build(self):
        failure = subprocess.CompletedProcess([], 1, "", "invalid font")
        with patch.object(subprocess, "run", return_value=failure), self.assertRaisesRegex(SystemExit, "invalid font"):
            builder.generate_manifest(self.config, self.out, "https://example.invalid", self.out / "fonts.json")

    def test_timeout_keeps_binary_diagnostics_and_verbose_readers_close_pipes(self):
        pipe = io.StringIO("first\nsecond\n")
        lines = []
        with redirect_stdout(io.StringIO()):
            builder._stream_pipe(pipe, "test", lines)
        self.assertTrue(pipe.closed)
        self.assertEqual(lines, ["first\n", "second\n"])
        family = dict(name="Reader", sizes=[12], intervals="reading", styles={"regular": {}})
        timeout = subprocess.TimeoutExpired("test", 1, stderr=b"last diagnostic\xff")
        with patch.object(builder, "resolve_family", return_value=({"regular": "r"}, {})), \
                patch.object(subprocess, "run", side_effect=timeout):
            _, ok, message = builder.build_family(family, self.out)
        self.assertFalse(ok)
        self.assertIn("last diagnostic", message)

    def test_arabic_preset_keeps_letters_and_leaves_font_local_slots_available(self):
        ranges = converter.resolve_intervals("arabic,latin-ext")
        for cp in (0xFDCF, 0xFDF0, 0xFDF9, 0xFE8E):
            self.assertTrue(any(first <= cp <= last for first, last in ranges))
        with redirect_stderr(io.StringIO()) as errors:
            slots = converter.assign_ligature_slots({(102, 98): 3, (102, 102, 98): 7}, ranges, {})
        self.assertEqual(slots, {(102, 98): 0xFDD0, (102, 102, 98): 0xFDD1})
        self.assertEqual(errors.getvalue(), "")

    def test_chains_use_the_prefix_glyph_and_never_rejoin_arabic_forms(self):
        f, t = ord("f"), ord("t")
        sequences = {(f, f, t): 3, (0xFEDF, 0xFE8E): 5, (0x0061, 0xFDF0): 6}
        ranges = [(0x0061, 0x007A), (0xFB00, 0xFB06), (0xFDF0, 0xFEFF)]
        slots = converter.assign_ligature_slots(sequences, ranges, {})
        self.assertEqual(slots, {(f, f, t): 0xFDD0})
        rules = {(f, f): 0xFB00, (0xFEDF, 0xFE8E): 0xFEFB, **slots}
        pairs = converter.build_ligature_pairs(rules, {f, t, 0xFB00, 0xFDD0, 0xFEDF, 0xFE8E, 0xFEFB})
        self.assertEqual(pairs, [(f << 16 | f, 0xFB00), (0xFB00 << 16 | t, 0xFDD0)])

    def test_unencoded_substitutions_keep_distinct_bitmaps_and_respect_coverage(self):
        a, b, mark = 0x304B, 0x304D, 0x309A
        cmap = {a: "ka", b: "ki", mark: "mark", 0x304F: "ku", 0xFDD0: "occupied", 102: "f", 105: "i"}
        order = [".notdef", "ki_mark", "fi", "ku_mark", "ka_mark"]
        table = SimpleNamespace(ligatures={
            key: [SimpleNamespace(Component=[suffix], LigGlyph=target)]
            for key, suffix, target in [
                ("ka", "mark", "ka_mark"), ("ki", "mark", "ki_mark"),
                ("ku", "mark", "ku_mark"), ("f", "i", "fi"),
            ]
        })
        feature = SimpleNamespace(FeatureTag="liga", Feature=SimpleNamespace(LookupListIndex=[0]))
        lookup = SimpleNamespace(LookupType=4, SubTable=[table])
        gsub = SimpleNamespace(FeatureList=SimpleNamespace(FeatureRecord=[feature]),
                               LookupList=SimpleNamespace(Lookup=[lookup]))

        class Font(dict):
            def getBestCmap(self):
                return cmap

            def getGlyphOrder(self):
                return order

            def close(self):
                pass

        ttlib = SimpleNamespace(TTFont=lambda _: Font(GSUB=SimpleNamespace(table=gsub)))
        intervals = [(a, b), (mark, mark), (102, 105), (0xFDD1, 0xFDD1), (0xFB01, 0xFB01)]
        with patch.dict(sys.modules, {"fontTools.ttLib": ttlib}), redirect_stderr(io.StringIO()) as errors:
            rules, indices, slots = converter.extract_ligatures_fonttools("test", intervals)
        self.assertEqual(errors.getvalue(), "")
        self.assertEqual(set(slots), {0xFDD2, 0xFDD3})
        self.assertEqual(indices, {0xFDD2: 4, 0xFDD3: 1, 0xFB01: 2})
        pairs = converter.build_ligature_pairs(rules, [*cmap, *slots, 0xFB01])
        self.assertEqual(pairs, [(102 << 16 | 105, 0xFB01), (a << 16 | mark, 0xFDD2), (b << 16 | mark, 0xFDD3)])


if __name__ == "__main__":
    unittest.main()
