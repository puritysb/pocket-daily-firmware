import hashlib
from pathlib import Path
import struct
import tempfile
import unittest

from package_s3_release import approved_hashes, ota_slot_size, validate_image


class S3ReleaseTests(unittest.TestCase):
    def test_optional_approvals_leave_c3_only_tags_valid(self):
        digest = "a" * 64
        self.assertEqual(approved_hashes(f"Firmware-SHA256: {digest}\n"), {})
        self.assertEqual(
            approved_hashes(f"Firmware-SHA256: {digest}\n\nFirmware-x4c-SHA256: {digest}\n"),
            {"x4c": digest},
        )

    def test_unknown_wrong_case_and_repeated_approvals_fail(self):
        line = f"Firmware-x4pro-SHA256: {'a' * 64}"
        for annotation in (line + "\n" + line, line.replace("x4pro", "x4"),
                           line.replace("a" * 64, "A" * 64)):
            with self.subTest(annotation=annotation), self.assertRaises(ValueError):
                approved_hashes(annotation)

    def test_two_ota_slots_constrain_the_image(self):
        def slot(subtype, start, size):
            return struct.pack("<HBBII16sI", 0x50AA, 0, subtype, start, size, b"app", 0)
        first = slot(0x10, 0x10000, 0x640000)
        second = slot(0x11, 0x650000, 0x600000)
        self.assertEqual(ota_slot_size(first + second), 0x600000)
        with self.assertRaises(ValueError):
            ota_slot_size(first)

    def test_swapped_board_release_version_and_wrong_chip_fail(self):
        data = bytearray(24)
        data[0] = 0xE9
        struct.pack_into("<H", data, 12, 9)
        data += b"CROSSPOINT-BOARD-V1:x4pro;\x00CrossPoint version: 1.3.1\x00"
        with tempfile.TemporaryDirectory() as folder:
            image = Path(folder) / "firmware.bin"
            image.write_bytes(data)
            self.assertEqual(validate_image(image, "x4pro", "1.3.1"),
                             (len(data), hashlib.sha256(data).hexdigest()))
            with self.assertRaises(ValueError):
                validate_image(image, "x4c", "1.3.1")
            with self.assertRaises(ValueError):
                validate_image(image, "x4pro", "1.3.0")
            struct.pack_into("<H", data, 12, 5)
            image.write_bytes(data)
            with self.assertRaises(ValueError):
                validate_image(image, "x4pro", "1.3.1")


if __name__ == "__main__":
    unittest.main()
