import gzip
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest


class BootLogoTests(unittest.TestCase):
    def test_flash(self):
        tests = Path(__file__).resolve().parent
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp)
            for name in ("esp_err.h", "esp_app_desc.h", "esp_partition.h", "esp_rom_crc.h",
                         "freertos/FreeRTOS.h", "freertos/semphr.h"):
                header = work / name
                header.parent.mkdir(exist_ok=True)
                header.write_text('#include "boot_logo_stub.h"\n')
            raw = bytes([0, 0, 0, 255])*256 + bytes(480*480)
            data = bytearray(gzip.compress(raw, mtime=0))
            extra = 65536-len(data)-2
            data[3] |= 4
            data[10:10] = struct.pack("<H", extra) + bytes(extra)
            self.assertEqual(gzip.decompress(data), raw)
            (work / "data.gz").write_bytes(data)
            exe = work / "test"
            wrong = bytearray(gzip.compress(bytes(1024 + 720 * 1280), mtime=0))
            wrong[-4:] = struct.pack("<I", len(raw))
            (work / "wrong.gz").write_bytes(wrong)
            for options in ([], ["-DEPASS_UNIFIED_SPL=1"]):
                subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", work, "-I", tests,
                                *options, tests / "boot_logo_host.c", tests.parent / "main/puff/puff.c",
                                "-lz", "-o", exe], check=True)
                subprocess.run([exe, work / "data.gz", work / "wrong.gz"], check=True)
