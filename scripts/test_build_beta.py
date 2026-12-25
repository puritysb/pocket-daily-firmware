import hashlib
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch

import build_beta
import check_reader_images


class BetaBuildTests(unittest.TestCase):
    def test_only_beta_of_current_release(self):
        source = (build_beta.ROOT / "platformio.ini").read_text()
        version = source.split("version = ", 1)[1].splitlines()[0]
        tag = "pocket-v" + version
        config = build_beta.beta_config(source, tag + "-beta.4")
        self.assertIn("version = " + version + "-beta.4\n", config)
        self.assertNotRegex(config, r"(?m)^extra_configs\s*=")
        for invalid in (tag, "pocket-v0.0.0-beta.1", tag + "-beta.x", tag + "-beta.4/extra"):
            with self.assertRaises(ValueError):
                build_beta.beta_config(source, invalid)

    def test_packages_only_complete_matching_images(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(build_beta, "ROOT", Path(folder)), \
                patch.object(check_reader_images, "ROOT", Path(folder)), patch.object(build_beta.subprocess, "run"):
            root = Path(folder)
            (root / "platformio.ini").write_text("[crosspoint]\nversion = 1.7.0\n")
            tag = "pocket-v1.7.0-beta.2"
            assets = root / "build/beta" / tag
            for env, (board, _) in build_beta.IMAGES.items():
                output = root / ".pio/build" / env
                output.mkdir(parents=True)
                for extra in ("bootloader.bin", "firmware.elf", "firmware.map"):
                    (output / extra).write_bytes(b"test")
                table = b"".join(struct.pack("<HBBII16sI", 0x50AA, 0, 16 + n, 4096 * n, 4096, b"app", 0)
                                 for n in range(2))
                (output / "partitions.bin").write_bytes(table)
                header = bytearray(24)
                header[0], header[12] = 0xe9, 5 if board == "x4" else 9
                data = header + f"CROSSPOINT-BOARD-V1:{board};\0CrossPoint version: 1.7.0-beta.2\0".encode()
                (output / "firmware.bin").write_bytes(data + hashlib.sha256(data).digest())
            sticky = root / ".pio/build/sticky_release/firmware.bin"
            original = sticky.read_bytes()
            for swapped in (original[:-32].replace(b"beta.2", b"dev-main"),
                            original[:-32].replace(b"sticky", b"x4pro")):
                sticky.write_bytes(swapped + hashlib.sha256(swapped).digest())
                with self.assertRaisesRegex(ValueError, "board or version"):
                    build_beta.build(tag)
                self.assertFalse(assets.exists())
            sticky.write_bytes(original)
            build_beta.build(tag)
            names = {"firmware.bin", "firmware-eego-a4.bin", "firmware-sticky.bin", "firmware-x4c.bin",
                     "firmware-x4pro.bin"}
            self.assertEqual({p.name for p in assets.glob("firmware*.bin")}, names)
            for name in names:
                digest = hashlib.sha256((assets / name).read_bytes()).hexdigest()
                self.assertEqual((assets / (name + ".sha256")).read_text(), f"{digest}  {name}\n")
