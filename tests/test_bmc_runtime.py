from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

TESTS = Path(__file__).resolve().parent


@unittest.skipUnless(shutil.which("cc"), "host C compiler unavailable")
class RuntimeHostTests(unittest.TestCase):
    def test_file_bench_against_linux_file_service(self):
        workspace = TESTS.parents[1]
        if workspace.name == "packages":
            workspace = workspace.parent
        service = workspace / "buildroot-next/board/rhodesisland/epass-next/src"
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "freertos").mkdir()
            for name in ("esp_err.h", "esp_random.h", "esp_timer.h", "esp_rom_crc.h",
                         "freertos/FreeRTOS.h", "freertos/task.h"):
                (root / name).touch()
            binary = root / "bench"
            subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=undefined", "-I", str(root), "-I", str(service),
                            str(TESTS / "bmc_file_bench_host.c"), "-lz", "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_actual_runtime_and_lifecycle(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            ble = (TESTS.parent / "main/ble_debug.c").read_text()
            (root / "takeover_under_test.h").write_text(
                ble[ble.index("static struct ble_npl_event hci_pause"):
                    ble.index("static bool reserve_hci_events(")])
            for name in ("esp_err.h", "esp_attr.h", "esp_app_desc.h", "esp_log.h", "esp_bt.h",
                         "esp_random.h", "esp_rom_crc.h", "esp_timer.h", "esp_memory_utils.h", "sdkconfig.h",
                         "driver/gpio.h", "driver/spi_common.h", "driver/uart.h",
                         "soc/spi_periph.h", "esp_rom_gpio.h",
                         "freertos/FreeRTOS.h", "freertos/queue.h", "freertos/task.h", "freertos/semphr.h"):
                target = root / name
                target.parent.mkdir(parents=True, exist_ok=True)
                target.symlink_to(TESTS / "bmc_runtime_stub.h")
            binary = root / "runtime"
            for fast in (0, 1):
                subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                                "-fsanitize=undefined", f"-DCONFIG_BMC_FAST_SPI_SLAVE={fast}",
                                "-I", str(root), "-I", str(TESTS),
                                str(TESTS / "bmc_runtime_host.c"), "-o", str(binary)], check=True)
                subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
