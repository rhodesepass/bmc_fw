from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest


TESTS = Path(__file__).resolve().parent
HEADERS = (
    "esp_err.h", "esp_rom_crc.h", "driver/gpio.h", "sdkconfig.h", "driver/spi_slave.h",
    "esp_private/spi_slave_internal.h", "esp_attr.h", "esp_heap_caps.h", "esp_app_desc.h", "esp_mac.h", "nvs.h",
    "esp_intr_alloc.h", "esp_log.h", "esp_partition.h", "hal/dma_types.h", "freertos/FreeRTOS.h",
    "freertos/task.h", "freertos/semphr.h", "esp_check.h", "esp_cpu.h", "esp_timer.h",
)


@unittest.skipUnless(shutil.which("cc"), "host C compiler unavailable")
class SplNandHostTests(unittest.TestCase):
    @staticmethod
    def image(unified=False):
        image = os.getenv("EPASS_SRGNBOOT_IMAGE")
        if image and (Path(image).read_bytes()[48:52] == b"SC8S") == unified:
            return image

    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temporary.cleanup)
        root = Path(cls.temporary.name)
        for name in HEADERS:
            header = root / name
            header.parent.mkdir(parents=True, exist_ok=True)
            header.write_text('#include "esp_idf_stub.h"\n')
        debug = (TESTS.parent / "main/bmc_debug.c").read_text()
        (root / "manual_boot.h").write_text(
            debug[debug.index('        bool fel = !strcmp(request, "fel")'):
                  debug.index('    }\n#ifdef EPASS_DISPLAY_RESCUE\n    else if (!strcmp(request, "rescue-bridge")')])
        cls.binary = root / "spl_nand_host"
        result = subprocess.run([
            "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-I", str(root), "-I", str(TESTS), str(TESTS / "spl_nand_host.c"),
            "-lz", "-o", str(cls.binary),
        ], capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stderr)

    def test_fast_spi_callbacks(self):
        root = Path(self.temporary.name)
        binary = root / "spl_nand_fast_host"
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                        "-DCONFIG_BMC_FAST_SPI_SLAVE=1", "-I", str(root), "-I", str(TESTS),
                        str(TESTS / "spl_nand_host.c"), "-lz", "-o", str(binary)], check=True)
        for mode in ([], ["52-pages"], ["bad-checksum"], ["bad-size"], ["runtime-wide"], ["trace"], ["logo"], ["initial-reset"], ["rescue-nvs"], ["manual-failure"]):
            subprocess.run([str(binary), *mode], check=True)
        if image := self.image():
            subprocess.run([binary, "logo", image], check=True)

    def test_streamed_logo_with_unified_spl(self):
        root = Path(self.temporary.name)
        for fast in (0, 1):
            binary = root / f"unified_{fast}"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                            f"-DCONFIG_BMC_FAST_SPI_SLAVE={fast}", "-DEPASS_UNIFIED_SPL=1",
                            "-I", str(root), "-I", str(TESTS), str(TESTS / "spl_nand_host.c"),
                            "-lz", "-o", str(binary)], check=True)
            for mode in ("stream", "bad-checksum", "rescue-nvs"):
                subprocess.run([binary, mode], check=True)
            if image := self.image(unified=True):
                subprocess.run([binary, "stream", image], check=True)

    def test_reuse_asserted_reset_only_on_first_normal_boot(self):
        subprocess.run([str(self.binary), "initial-reset"], check=True)

    def test_rescue_after_failure(self):
        for mode in ("rescue-nvs", "manual-failure"):
            subprocess.run([self.binary, mode], check=True)

    def test_trace_is_allocated_on_demand(self):
        subprocess.run([str(self.binary), "trace"], check=True)

    def test_rom_logo_stock_and_one_shot_charge(self):
        subprocess.run([str(self.binary), "logo"], check=True)
        if image := self.image():
            subprocess.run([self.binary, "logo", image], check=True)

    def test_real_spl_page_sequence(self):
        subprocess.run([str(self.binary), "52-pages"], check=True)

    def test_bootinfo_verbosity_and_checksum(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in ("esp_err.h", "esp_app_desc.h", "esp_mac.h", "nvs.h", "sdkconfig.h"):
                (root / name).touch()
            binary = root / "bootinfo_host"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", tmp,
                            str(TESTS / "bootinfo_host.c"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_image_size_boundaries(self):
        subprocess.run([str(self.binary), "bad-size"], check=True)

    def test_actual_firmware_callbacks(self):
        result = subprocess.run([str(self.binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("bounded cache", result.stdout)

    def test_corrupt_partition_never_releases_d1s(self):
        result = subprocess.run([str(self.binary), "bad-checksum"], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("reset asserted", result.stdout)


if __name__ == "__main__":
    unittest.main()
