"""The staged image name and manifest must match its embedded version."""
import tempfile
import unittest
from pathlib import Path

from stage_firmware import get_embedded_version, stage


class EmbeddedVersionTest(unittest.TestCase):
    def image(self, payload):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        path = Path(folder.name) / "firmware.bin"
        path.write_bytes(payload)
        return path

    def test_beta_and_development_suffixes_are_preserved(self):
        beta = self.image(b"x\0CrossPoint version: 1.0.0-beta.1\0")
        self.assertEqual(get_embedded_version(beta), "1.0.0-beta.1")
        dev = self.image(b"CrossPoint version: 1.0.0-dev-main-abcd-w123\0")
        self.assertEqual(get_embedded_version(dev), "1.0.0-dev-main-abcd-w123")

    def test_version_limit_matches_reader_and_companion(self):
        version = b"1.7.0-dev-" + b"a" * 150
        accepted = self.image(b"CrossPoint version: " + version + b"\0")
        self.assertEqual(get_embedded_version(accepted), version.decode("ascii"))
        rejected = self.image(b"CrossPoint version: " + version + b"b\0")
        with self.assertRaises(ValueError):
            get_embedded_version(rejected)

    def test_s3_image_does_not_replace_the_universal_staged_update(self):
        candidate = self.image(b"CrossPoint version: 1.3.1\0")
        staging = candidate.parent / "firmware"
        staging.mkdir()
        update = staging / "update.bin"
        update.write_bytes(b"universal image")

        class A4Environment(dict):
            def BoardConfig(self):
                return {"build.mcu": "esp32s3"}

        env = A4Environment(PROJECT_DIR=str(candidate.parent), PIOENV="eego_a4_release")
        stage([], [candidate], env)
        self.assertEqual(update.read_bytes(), b"universal image")
        self.assertEqual(list(staging.iterdir()), [update])

    def test_missing_or_conflicting_identity_fails(self):
        with self.assertRaises(ValueError):
            get_embedded_version(self.image(b"no version"))
        with self.assertRaises(ValueError):
            get_embedded_version(self.image(
                b"CrossPoint version: 1.0.0\0CrossPoint version: 1.0.1\0"))


if __name__ == "__main__":
    unittest.main()
