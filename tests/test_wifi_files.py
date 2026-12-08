import errno
import json
import importlib.util
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
import os
import shutil
import struct
import subprocess
import tempfile
import threading
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('wifi_files', ROOT / 'epass_bmc/tools/wifi_files.py')
files = importlib.util.module_from_spec(spec)
spec.loader.exec_module(files)


@unittest.skipUnless(shutil.which('cc'), 'host compiler unavailable')
class FileTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.build.name) / 'epnfiles'
        cls.reload_log = Path(cls.build.name) / 'reload.log'
        cls.reload_command = Path(cls.build.name) / 'epassctl'
        cls.reload_command.write_text('#!/bin/sh\nprintf "%s\\n" "$*" >> "' + str(cls.reload_log) + '"\n')
        cls.reload_command.chmod(0o755)
        cls.app_command = Path(cls.build.name) / 'app_360'
        cls.app_command.write_text('#!/bin/sh\n[ "$1" = version ] || exit 2\nprintf \'APP_VERSION=test"version\\nCOMPILE_TIME=test\\\\date\\n\'\n')
        cls.app_command.chmod(0o755)
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined',
                        '-DEPASSCTL_PATH="' + str(cls.reload_command) + '"',
                        '-DEPASS_APP_PATH="' + str(cls.app_command) + '"',
                        str(ROOT / 'buildroot-next/board/rhodesisland/epass-next/src/epnfiles.c'),
                        '-o', str(cls.binary)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.build.cleanup()

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.process = subprocess.Popen([str(self.binary), '--stdio'], stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.serial = 0

    def tearDown(self):
        self.process.stdin.close()
        self.assertEqual(self.process.wait(timeout=5), 0)
        self.assertEqual(self.process.stderr.read(), b'')
        self.process.stdout.close()
        self.process.stderr.close()
        self.temp.cleanup()

    def exchange(self, packet, serial=None, epoch=123):
        if serial is None:
            self.serial += 1
            serial = self.serial
        envelope = struct.pack('<II', epoch, serial)
        body = envelope + packet
        self.process.stdin.write(struct.pack('<I', len(body)) + body)
        self.process.stdin.flush()
        prefix = self.process.stdout.read(4)
        self.assertEqual(len(prefix), 4)
        length, = struct.unpack('<I', prefix)
        reply = self.process.stdout.read(length)
        self.assertEqual(reply[:8], envelope)
        return reply[8:]

    def request(self, operation, path, offset=0, count=0, data=b''):
        path = os.fsencode(path)
        return files.HEADER.pack(files.MAGIC, 1, operation, 1, 0, offset, count, len(path)) + path + data

    def result(self, packet):
        body = self.exchange(packet)
        return files.HEADER.unpack_from(body), body[32:]

    def test_offset_io_errors_and_sparse_file(self):
        path = self.root / '中文.bin'
        data = bytes(range(256)) * 5
        info, _ = self.result(self.request(files.WRITE, path, 17, len(data), data))
        self.assertEqual((info[4], info[5], info[6]), (0, 17 + len(data), len(data)))
        self.assertEqual(path.read_bytes(), b'\0' * 17 + data)
        info, actual = self.result(self.request(files.READ, path, 10, 1900))
        self.assertEqual(info[4], 0)
        self.assertEqual(actual, b'\0' * 7 + data)
        info, data = self.result(self.request(files.READ, path, 9999, 100))
        self.assertEqual((info[4], data), (0, b''))
        info, _ = self.result(self.request(files.READ, self.root / 'missing', count=1))
        self.assertEqual(info[4], errno.ENOENT)
        info, _ = self.result(self.request(files.TRUNCATE, path, (1 << 32) + 9))
        self.assertEqual(info[4], 0)
        self.assertEqual(path.stat().st_size, (1 << 32) + 9)
        self.result(self.request(files.TRUNCATE, path, 0))
        self.assertEqual(path.stat().st_size, 0)

    def test_live_device_info_and_fixed_reload(self):
        info, body = self.result(self.request(9, '/'))
        self.assertEqual(info[4], 0)
        self.assertEqual(info[6], len(body))
        values = json.loads(body)
        self.assertTrue(all(isinstance(value, str) for value in values.values()))
        self.assertEqual(values['kernel'], os.uname().release)
        self.assertEqual(values['rootfs'], Path('/etc/os-release').read_text())
        self.assertEqual(values['app'], 'APP_VERSION=test"version\nCOMPILE_TIME=test\\date')
        self.assertGreater(int(values['nand_total_bytes']), 0)
        self.assertLessEqual(len(body), 1916)
        before = self.reload_log.read_text() if self.reload_log.exists() else ''
        request = self.request(10, '/')
        first = self.exchange(request, serial=99)
        self.assertEqual(files.HEADER.unpack_from(first)[4], 0)
        self.assertEqual(first[32:], b'')
        self.assertEqual(first, self.exchange(request, serial=99))
        self.assertEqual(self.reload_log.read_text(), before + 'prts reload_assets\n')
        for op in (9, 10):
            for packet in (self.request(op, '/bad'), self.request(op, '/', offset=1),
                           self.request(op, '/', count=1), self.request(op, '/', data=b'bad')):
                result, _ = self.result(packet)
                self.assertEqual(result[4], errno.EINVAL)
        self.assertEqual(self.reload_log.read_text(), before + 'prts reload_assets\n')

    def test_command_output_bounds_timeout_and_failure(self):
        original_app = self.app_command.read_text()
        original_reload = self.reload_command.read_text()
        try:
            self.app_command.write_text('#!/bin/sh\nprintf "%0300d" 0\n')
            info, body = self.result(self.request(9, '/'))
            self.assertEqual((info[4], body), (errno.EMSGSIZE, b''))
            self.app_command.write_text('#!/bin/sh\nexec sleep 30\n')
            info, body = self.result(self.request(9, '/'))
            self.assertEqual(info[4], 0)
            self.assertEqual(json.loads(body)['app'], '')
            self.reload_command.write_text('#!/bin/sh\nexit 7\n')
            info, body = self.result(self.request(10, '/'))
            self.assertEqual((info[4], body), (errno.EIO, b''))
        finally:
            self.app_command.write_text(original_app)
            self.reload_command.write_text(original_reload)

    def test_rename_duplicate_and_epoch(self):
        source, target = self.root / 'a', self.root / 'b'
        source.write_bytes(b'x')
        target_bytes = os.fsencode(target)
        packet = self.request(files.RENAME, source, count=len(target_bytes), data=target_bytes)
        first = self.exchange(packet, serial=9)
        second = self.exchange(packet, serial=9)
        self.assertEqual(first, second)
        self.assertEqual(files.HEADER.unpack_from(first)[4], 0)
        self.assertEqual(target.read_bytes(), b'x')
        third = self.exchange(packet, serial=9, epoch=124)
        self.assertEqual(files.HEADER.unpack_from(third)[4], errno.ENOENT)
        remove = self.request(files.REMOVE, target)
        first = self.exchange(remove, serial=10)
        self.assertEqual(first, self.exchange(remove, serial=10))
        self.assertFalse(target.exists())

    def test_malformed_frames_do_not_write(self):
        path = self.root / 'invalid'
        packet = self.request(files.WRITE, path, count=3, data=b'ab')
        info, _ = self.result(packet)
        self.assertEqual(info[4], errno.EINVAL)
        self.assertFalse(path.exists())
        packet = self.request(files.WRITE, path, count=1, data=b'a')
        for invalid in (b'bad', b'XXXX' + packet[4:], packet[:16] + struct.pack('<Q', 1 << 63) + packet[24:]):
            info, _ = self.result(invalid)
            self.assertEqual(info[4], errno.EINVAL)
        self.assertFalse(path.exists())
        info, _ = self.result(self.request(files.READ, self.root, count=10))
        self.assertEqual(info[4], errno.EINVAL)

    def test_http_client_roundtrip_and_directory_pagination(self):
        test = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'

            def do_POST(self):
                test.assertIn(self.path, ('/v1/files', '/v1/files/batch'))
                test.assertEqual(self.headers.get('Authorization'), 'Bearer test')
                body = self.rfile.read(int(self.headers['Content-Length']))
                if self.path.endswith('/batch'):
                    frames, = struct.unpack_from('<H', body)
                    lengths = struct.unpack_from('<' + 'H' * frames, body, 2)
                    reply, position = b'', 2 + frames * 2
                    for length in lengths:
                        result = test.exchange(body[position:position + length])
                        reply += struct.pack('<H', len(result)) + result
                        position += length
                        if files.HEADER.unpack_from(result)[4]:
                            break
                else:
                    reply = test.exchange(body)
                self.send_response(200)
                self.send_header('Content-Length', str(len(reply)))
                self.end_headers()
                self.wfile.write(reply)

            def log_message(self, *_):
                pass

        server = HTTPServer(('127.0.0.1', 0), Handler)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        client = files.Client(f'http://127.0.0.1:{server.server_port}', 'test')
        try:
            folder = self.root / '远端'
            client.call(files.MKDIR, folder)
            data = os.urandom(20007)
            local, remote, downloaded = self.root / 'local', folder / 'data.bin', self.root / 'download'
            local.write_bytes(data)
            self.assertEqual(client.put(local, remote), len(data))
            self.assertEqual(client.stat(remote)['size'], len(data))
            self.assertEqual(client.get(remote, downloaded), len(data))
            self.assertEqual(downloaded.read_bytes(), data)
            self.assertEqual(remote.read_bytes(), data)
            local.write_bytes(b'short')
            client.put(local, remote)
            self.assertEqual(remote.read_bytes(), b'short')
            for i in range(140):
                (folder / (str(i) + '-abcdefghijklmnopqrstuvwxyz')).touch()
            self.assertEqual(set(client.list(folder)), {p.name for p in folder.iterdir()})
            empty = self.root / 'empty'
            empty.touch()
            client.put(empty, remote)
            self.assertEqual(remote.stat().st_size, 0)
            client.call(files.REMOVE, remote)
            with self.assertRaises(FileNotFoundError):
                client.stat(remote)
            with self.assertRaises(FileNotFoundError):
                client.batch([(files.WRITE, folder / 'missing-parent/file', 0, 1, b'a'),
                              (files.WRITE, folder / 'must-not-exist', 0, 1, b'a')])
            self.assertFalse((folder / 'must-not-exist').exists())
        finally:
            client.close()
            server.shutdown()
            thread.join(timeout=5)
            server.server_close()

    def test_batch_reply_faults_and_request_boundaries(self):
        client = files.Client('http://127.0.0.1:1', 'test')

        def first_reply(_endpoint, body, _limit):
            frames, length = struct.unpack_from('<HH', body)
            fields = list(files.HEADER.unpack_from(body, 2 + frames * 2))
            self.assertGreaterEqual(length, 32)
            fields[5], fields[6], fields[7] = 3, 3, 0
            result = files.HEADER.pack(*fields) + b'abc'
            return struct.pack('<H', len(result)) + result

        requests = [(files.READ, '/a', 0, 3), (files.READ, '/b', 0, 3)]
        try:
            with patch.object(client, '_request', side_effect=first_reply):
                with self.assertRaisesRegex(RuntimeError, '回复缺失'):
                    client.batch(requests)
            with patch.object(client, '_request', side_effect=lambda *args: first_reply(*args) + b'\0\0'):
                with self.assertRaisesRegex(RuntimeError, '结果可能未知'):
                    client.batch(requests)
            with patch.object(client, '_request', return_value=b'\xff\x7f'):
                with self.assertRaisesRegex(RuntimeError, '长度错误'):
                    client.batch(requests)
            with patch.object(client, '_request') as network:
                with self.assertRaises(ValueError):
                    client.batch([(files.READ, '/' + 'a' * 600, 0, 3)] * 7)
                with self.assertRaises(ValueError):
                    client.batch([(files.READ, '/' + 'a' * 1916, 0, 3)])
                network.assert_not_called()
            with self.assertRaises(ValueError):
                client.batch([])
            with self.assertRaises(ValueError):
                client.batch(requests * 9)
        finally:
            client.close()

    def test_http_headers_and_body_share_one_send(self):
        connection = files._Connection('127.0.0.1', 1)
        connection.sock = Mock()
        connection.request('POST', '/v1/files/batch', b'binary\0data', {'Authorization': 'Bearer test'})
        connection.sock.sendall.assert_called_once()
        packet = connection.sock.sendall.call_args.args[0]
        self.assertIn(b'Content-Length: 11\r\n', packet)
        self.assertTrue(packet.endswith(b'\r\n\r\nbinary\0data'))
        connection.close()


if __name__ == '__main__':
    unittest.main()
