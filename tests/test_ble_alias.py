from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


@unittest.skipUnless(shutil.which("cc"), "host C compiler unavailable")
class BleAliasTests(unittest.TestCase):
    def test_publish_only_after_storage_success(self):
        tests = Path(__file__).resolve().parent
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "freertos").mkdir()
            for header in ("esp_err.h", "freertos/FreeRTOS.h", "freertos/semphr.h", "nvs.h"):
                (root / header).touch()
            binary = root / "alias"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                            "-I", directory, str(tests / "ble_alias_host.c"),
                            str(tests.parent / "main/ble_crypto.c"), "-lcrypto", "-o", binary], check=True)
            subprocess.run([binary], check=True)


if __name__ == "__main__":
    unittest.main()
