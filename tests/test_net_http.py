from pathlib import Path
import subprocess
import tempfile
import unittest

TESTS = Path(__file__).resolve().parent


class NetHttpTests(unittest.TestCase):
    def test_detach_cancelled_worker_and_replace(self):
        source = (TESTS.parent / "main/bmc_net_http.c").read_text()
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "http_under_test.h").write_text(
                source[source.index("enum { BODY_LIMIT"):source.index("static int get_response(")]
                + "static int get_response(struct http_request *r) {\n"
                + "    if (request_cancelled(r)) return ECANCELED;\n"
                + "    r->status = 200; return 0;\n}\n"
                + source[source.index("static void request_task("):])
            binary = root / "test"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                            "-I", directory, str(TESTS / "net_http_host.c"), "-o", str(binary)], check=True)
            subprocess.run([binary], check=True)
