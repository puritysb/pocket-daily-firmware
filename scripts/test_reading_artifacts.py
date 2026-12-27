import importlib.util
import os
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from simulator import check_global_reading as reading


class ReadingArtifactsTests(unittest.TestCase):
    def setUp(self):
        output = tempfile.TemporaryDirectory()
        self.addCleanup(output.cleanup)
        self.root = Path(output.name).resolve()

    def test_independent_copies_and_fallback(self):
        source = self.root / "font.cpfont"
        data = os.urandom(256 * 1024)
        source.write_bytes(data)
        duplicate = self.root / "first.cpfont"
        fallback = self.root / "second.cpfont"
        reading.copy_fixture(source, duplicate)
        with patch.object(reading.sys, "platform", "linux"):
            reading.copy_fixture(source, fallback)
        self.assertEqual(len({f.stat().st_ino for f in (source, duplicate, fallback)}), 3)
        self.assertEqual(duplicate.read_bytes(), data)
        duplicate.write_bytes(b"local change")
        self.assertEqual(source.read_bytes(), data)
        self.assertEqual(fallback.read_bytes(), data)
        with self.assertRaises(FileExistsError):
            reading.copy_fixture(source, duplicate)
        self.assertEqual(duplicate.read_bytes(), b"local change")

    def test_never_overwrite_destination_link(self):
        original = self.root / "source.cpfont"
        other = self.root / "existing"
        link = self.root / "linked.cpfont"
        original.write_bytes(b"font")
        other.write_bytes(b"local")
        link.symlink_to(other)
        with self.assertRaises(FileExistsError):
            reading.copy_fixture(original, link)
        self.assertEqual(other.read_bytes(), b"local")

    @unittest.skipUnless(sys.platform == "darwin", "APFS clones")
    def test_share_only_identical_starter_fonts_after_boot(self):
        rows = [{"model": "x3", "language": tag} for tag in ("ko", "en", "de")]
        paths = []
        for row in rows:
            card = self.root / "x3" / row["language"] / "sd/.fonts/PocketHangul"
            card.mkdir(parents=True)
            path = card / "PocketHangul_12.cpfont"
            path.write_bytes(b"different" if row["language"] == "de" else b"same")
            paths.append(path)
        a, b, c = paths
        original = [p.stat().st_ino for p in paths]
        b.chmod(0o600)
        before = b.stat()
        with patch.object(reading, "attributes", return_value=None):
            self.assertEqual(reading.share_starter_fonts(self.root, rows), 0)
        self.assertEqual([p.stat().st_ino for p in paths], original)
        self.assertEqual(reading.share_starter_fonts(self.root, rows), 1)
        self.assertNotEqual(a.stat().st_ino, b.stat().st_ino)
        self.assertEqual(c.stat().st_ino, original[2])
        self.assertEqual((b.stat().st_mode, b.stat().st_mtime_ns), (before.st_mode, before.st_mtime_ns))
        a.write_bytes(b"reader-local data")
        self.assertEqual(b.read_bytes(), b"same")
        self.assertEqual(c.read_bytes(), b"different")

    def test_preserves_existing_case_directory(self):
        folder = self.root / "x4/en"
        folder.mkdir(parents=True)
        original = folder / "first.bmp"
        original.write_bytes(b"prior")
        with self.assertRaises(FileExistsError):
            reading.run(SimpleNamespace(out=self.root), "x4", "en")
        self.assertEqual(original.read_bytes(), b"prior")


@unittest.skipUnless(importlib.util.find_spec("PIL"), "Multilingual gallery requires Pillow")
class GalleryTests(unittest.TestCase):
    def setUp(self):
        from PIL import Image

        output = tempfile.TemporaryDirectory()
        self.addCleanup(output.cleanup)
        self.root = Path(output.name).resolve()
        self.rows = [{"model": "x4", "language": "en"}, {"model": "x3", "language": "ar"}]
        self.frames = []
        for row in self.rows:
            directory = self.root / row["model"] / row["language"]
            directory.mkdir(parents=True)
            names = ["first", "next", "return"]
            if row["language"] in reading.SCRIPT_BOOKS:
                names.append("before")
            for index, name in enumerate(names):
                image = Image.new("RGB", (7, 9), "white")
                image.putpixel((index, 2), (1, 11, 111))
                frame = directory / (name + ".bmp")
                image.save(frame)
                image.save(frame.with_suffix(".png"))
                self.frames.append(frame)

    def test_remove_only_losslessly_converted_frames(self):
        extra = self.frames[0].with_name("legacy.bmp")
        extra.write_bytes(b"no png")
        reading.compact_frames(self.root, self.rows, True)
        self.assertTrue(all(f.with_suffix(".png").exists() for f in self.frames))
        self.assertFalse(any(f.exists() for f in self.frames))
        self.assertEqual(extra.read_bytes(), b"no png")

    def test_one_wrong_pixel_keeps_all_raw_frames(self):
        from PIL import Image

        last = self.frames[-1].with_suffix(".png")
        with Image.open(last) as saved:
            corrupted = saved.copy()
        corrupted.putpixel((6, 8), (255, 254, 255))
        corrupted.save(last)
        with self.assertRaisesRegex(ValueError, "PNG verification failed"):
            reading.compact_frames(self.root, self.rows, True)
        self.assertTrue(all(f.exists() for f in self.frames))

    def test_invalid_or_redirected_frame_preserves_all_raw_frames(self):
        png = self.frames[-1].with_suffix(".png")
        png.unlink()
        png.symlink_to(self.frames[0].with_suffix(".png"))
        with self.assertRaisesRegex(ValueError, "Expected a fresh frame"):
            reading.compact_frames(self.root, self.rows, True)
        self.assertTrue(all(f.exists() for f in self.frames))


if __name__ == "__main__":
    unittest.main()
