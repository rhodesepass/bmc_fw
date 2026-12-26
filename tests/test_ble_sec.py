from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


@unittest.skipUnless(shutil.which("cc"), "host C compiler unavailable")
class BleSecHostTests(unittest.TestCase):
    def check_storage_failures(self, name):
        tests = Path(__file__).resolve().parent
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "freertos").mkdir()
            for header in ("esp_err.h", "freertos/FreeRTOS.h", "freertos/semphr.h", "nvs.h"):
                (root / header).touch()
            binary = root / name
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                            "-I", directory, str(tests / f"ble_{name}_host.c"),
                            str(tests.parent / "main/ble_crypto.c"), "-lcrypto", "-o", binary], check=True)
            subprocess.run([binary], check=True)

    def test_unpair_storage_failures(self):
        self.check_storage_failures("unpair")

    def test_pair_save_storage_failures(self):
        self.check_storage_failures("pair_save")

    def test_ble_sec_protocol_and_crypto(self):
        tests = Path(__file__).resolve().parent
        main = tests.parent / "main"
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / "ble_sec_host"
            subprocess.run(
                [
                    "cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(tests / "ble_sec_host.c"),
                    str(main / "ble_sec.c"),
                    str(main / "ble_crypto.c"),
                    "-lcrypto",
                    "-o", str(binary),
                ],
                check=True,
            )
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
