"""The staged image name and manifest must match its embedded version."""
import tempfile
import unittest
from pathlib import Path

from unittest.mock import Mock, patch

import stage_firmware as staging
from stage_firmware import get_embedded_version, publish_update, register_staging, stage, stage_program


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

    def test_c3_program_is_staged_even_if_scons_reuses_the_binary(self):
        for targets in ([], ["buildprog"]):
            env = Mock()
            env.BoardConfig.return_value = {"build.mcu": "esp32c3"}
            register_staging(env, targets)
            env.Alias.assert_called_once_with("buildprog")
            env.AlwaysBuild.assert_called_once_with(env.Alias.return_value)
            env.AddPostAction.assert_called_once_with(env.Alias.return_value, stage_program)
            selected = self.image(b"CrossPoint version: 1.7.0\0")
            env.subst.return_value = str(selected)
            with patch("stage_firmware.stage") as copy:
                stage_program([selected], [], env)
                copy.assert_called_once_with([], [str(selected)], env)
                with self.assertRaises(ValueError):
                    stage_program([selected.with_name("filesystem.bin")], [], env)
                self.assertEqual(copy.call_count, 1)

    def test_preserve_direct_upload_and_leave_s3_staging_alone(self):
        env = Mock()
        env.BoardConfig.return_value = {"build.mcu": "esp32c3"}
        register_staging(env, ["upload"])
        env.AlwaysBuild.assert_not_called()
        env.AddPostAction.assert_called_once_with("$BUILD_DIR/${PROGNAME}.bin", stage)
        other = Mock()
        other.BoardConfig.return_value = {"build.mcu": "esp32s3"}
        register_staging(other, [])
        other.AddPostAction.assert_not_called()
        other.AlwaysBuild.assert_not_called()

    def test_first_stage_and_switch_use_selected_image_bytes_for_the_manifest(self):
        import hashlib
        root = self.image(b"").parent
        pack = root / "assets/fonts/PocketWorld/PocketSansWorld_12.cpfont"
        pack.parent.mkdir(parents=True)
        pack.write_bytes(b"world")
        symbols = root / "assets/fonts/PocketSymbols"
        symbols.mkdir()
        for name in staging.SYMBOLS_FONT_FILES:
            (symbols / name).write_bytes(b"symbols")

        class Environment(dict):
            def BoardConfig(self):
                return {"build.mcu": "esp32c3"}

        def learning(command, **kwargs):
            Path(command[-1]).write_bytes(b"learning")

        for env_name, version in [("default", "1.7.0-dev-main-test"), ("gh_release", "1.7.0")]:
            candidate = root / "firmware.bin"
            data = b"CrossPoint version: " + version.encode() + b"\0"
            candidate.write_bytes(data)
            env = Environment(PROJECT_DIR=str(root), PIOENV=env_name)
            with patch("stage_firmware.get_git_info", return_value=("main", "123abcd")), \
                 patch("stage_firmware.get_custom_staging_dir", return_value=None), \
                 patch("stage_firmware.subprocess.run", side_effect=learning), patch("builtins.print"):
                stage([], [candidate], env)
            self.assertEqual((root / "firmware/update.bin").read_bytes(), data)
            receipt = (root / "firmware/LATEST_BUILD.txt").read_text()
            self.assertIn(f"Version:      {version}\n", receipt)
            self.assertIn(f"Environment:  {env_name}\n", receipt)
            self.assertIn(f"File size:    {len(data)} bytes ", receipt)
            self.assertIn(f"SHA-256:      {hashlib.sha256(data).hexdigest()}\n", receipt)

    def test_failed_replacement_preserves_complete_prior_image(self):
        src = self.image(b"new")
        dest = src.parent / "update.bin"
        dest.write_bytes(b"old")

        def interrupted(_, temp):
            Path(temp).write_bytes(b"n")
            raise OSError("volume full")

        with patch("stage_firmware.shutil.copy2", side_effect=interrupted), self.assertRaises(OSError):
            publish_update(src, dest)
        self.assertEqual(dest.read_bytes(), b"old")
        self.assertEqual(set(src.parent.iterdir()), {src, dest})
        publish_update(src, dest)
        self.assertEqual(dest.read_bytes(), b"new")
        self.assertEqual(set(src.parent.iterdir()), {src, dest})

    def test_missing_or_conflicting_identity_fails(self):
        with self.assertRaises(ValueError):
            get_embedded_version(self.image(b"no version"))
        with self.assertRaises(ValueError):
            get_embedded_version(self.image(
                b"CrossPoint version: 1.0.0\0CrossPoint version: 1.0.1\0"))


if __name__ == "__main__":
    unittest.main()
