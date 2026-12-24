from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


@unittest.skipUnless(shutil.which("cc"), "host C compiler unavailable")
class HistoryTests(unittest.TestCase):
    def test_uart_backlog_and_retry(self):
        tests = Path(__file__).resolve().parent
        source = (tests.parent / "main/bmc_debug.c").read_text()
        layout = source[source.index("struct history {"):source.index("static struct history bmc_log")]
        append = source[source.index("static void append("):source.index("static int log_output(")]
        send = source[source.index("static void replay("):source.index("void bmc_debug_uart_boot_finished(")]
        ble = (tests.parent / "main/ble_debug.c").read_text()
        room = ble[ble.index("static bool stream_has_room("):ble.index("static esp_err_t publish(")]
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "history_under_test.h").write_text(layout + append + send + room)
            binary = root / "history"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                            "-I", str(root), "-I", str(tests.parent / "main"),
                            str(tests / "bmc_history_host.c"), "-o", str(binary)], check=True)
            for case in ("burst", "retry", "small_mtu", "replay", "stalled", "budget", "coalesce",
                         "grow", "memory", "pressure", "shrink-retry", "shrink-replay"):
                with self.subTest(case=case):
                    subprocess.run([str(binary), case], check=True)


if __name__ == "__main__":
    unittest.main()
