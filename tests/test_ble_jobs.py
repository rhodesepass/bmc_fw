from pathlib import Path
import subprocess
import tempfile
import unittest

TESTS = Path(__file__).resolve().parent


class BleJobTests(unittest.TestCase):
    def test_queued_work_belongs_to_the_connection(self):
        source = (TESTS.parent / 'main/ble_debug.c').read_text()
        debug = (TESTS.parent / 'main/bmc_debug.c').read_text()
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'jobs.h').write_text(
                source[source.index('typedef struct {\n    uint32_t id;'):source.index('static int gap_event(')]
                + source[source.index('static void reset_state('):source.index('static void send_auth_notify(')]
                + source[source.index('static void run_file_job('):source.index('static const uint8_t hid_map')]
                + debug[debug.index('static esp_err_t uart_input('):debug.index('static bool escape_identity(')]
                + 'static void consume(debug_job_t job) { do {\n'
                + source[source.index('        if (job.file)'):source.index('        char result[BLE_SEC_CONTROL_PLAIN_MAX')]
                + '} while (0); }\n')
            binary = root / 'jobs'
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined',
                            '-I', directory, str(TESTS / 'ble_jobs_host.c'), '-o', str(binary)], check=True)
            subprocess.run([binary], check=True)
