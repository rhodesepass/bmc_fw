from contextlib import redirect_stderr
import errno
from io import StringIO
from pathlib import Path
import sys
import unittest
from unittest.mock import Mock, call, patch

TOOLS = Path(__file__).resolve().parents[1] / 'tools'
sys.path.insert(0, str(TOOLS))
import check_wifi_files_board as board


class TransferTests(unittest.TestCase):
    def test_optimized_python_still_checks_the_download(self):
        # Compile only the tool with -O semantics, leaving the test runner alone.
        source = TOOLS / 'check_wifi_files_board.py'
        namespace = {'__name__': 'optimized_board_check'}
        exec(compile(source.read_bytes(), str(source), 'exec', optimize=1), namespace)
        client = Mock(spec=board.Client)
        client.put.return_value = 17
        client.stat.return_value = {'size': 17}

        def corrupt(remote, local):
            content = bytearray(client.put.call_args.args[0].read_bytes())
            content[0] ^= 1
            local.write_bytes(content)
            return len(content)

        client.get.side_effect = corrupt
        with self.assertRaisesRegex(RuntimeError, '下载内容不匹配'):
            namespace['check'](client, '/tmp/check', [17])
        client.put.assert_called_once()
        client.get.assert_called_once()
        client.stat.assert_called_once_with('/tmp/check/中文-17.bin')

    def test_existing_directory_is_never_cleaned(self):
        client = Mock(spec=board.Client)
        client.call.side_effect = FileExistsError()
        with self.assertRaises(FileExistsError):
            board.check(client, '/tmp/check', [17])
        client.call.assert_called_once_with(board.MKDIR, '/tmp/check')

    def test_interrupted_put_is_registered_before_transfer(self):
        for keep in (False, True):
            with self.subTest(keep=keep):
                client = Mock(spec=board.Client)
                client.put.side_effect = KeyboardInterrupt
                with self.assertRaises(KeyboardInterrupt):
                    board.check(client, '/tmp/check', [17], keep=keep)
                expected = [call(board.MKDIR, '/tmp/check')]
                if not keep:
                    expected.extend([call(board.REMOVE, '/tmp/check/中文-17.bin'),
                                     call(board.REMOVE, '/tmp/check')])
                self.assertEqual(client.call.call_args_list, expected)

    def test_cleanup_continues_and_preserves_the_original_exception(self):
        def exercise(client, remote, sizes, paths):
            paths.extend([remote + '/first', remote + '/missing', remote + '/busy'])
            if interrupted:
                raise KeyboardInterrupt
            return []

        for interrupted in (False, True):
            with self.subTest(interrupted=interrupted):
                client = Mock(spec=board.Client)
                client.call.side_effect = [None, OSError(errno.EBUSY, 'busy'),
                                           FileNotFoundError(errno.ENOENT, 'missing'),
                                           None, OSError(errno.ENOTEMPTY, 'not empty')]
                log = StringIO()
                with patch.object(board, 'exercise', exercise), redirect_stderr(log):
                    with self.assertRaises(KeyboardInterrupt if interrupted else OSError):
                        board.check(client, '/tmp/check', [17])
                self.assertEqual(client.call.call_args_list, [
                    call(board.MKDIR, '/tmp/check'), call(board.REMOVE, '/tmp/check/busy'),
                    call(board.REMOVE, '/tmp/check/missing'), call(board.REMOVE, '/tmp/check/first'),
                    call(board.REMOVE, '/tmp/check')])
                self.assertIn('/tmp/check/busy', log.getvalue())
                self.assertNotIn('/tmp/check/missing', log.getvalue())
                self.assertIn("'/tmp/check'", log.getvalue())

    def test_interrupt_waiting_for_remove_does_not_skip_other_paths(self):
        def exercise(client, remote, sizes, paths):
            paths.extend([remote + '/first', remote + '/second'])
            if failed:
                raise RuntimeError('original')
            return []

        for failed in (False, True):
            with self.subTest(failed=failed):
                client = Mock(spec=board.Client)
                interrupt = KeyboardInterrupt()
                client.call.side_effect = [None, interrupt, None, None]
                log = StringIO()
                with patch.object(board, 'exercise', exercise), redirect_stderr(log):
                    with self.assertRaises(RuntimeError if failed else KeyboardInterrupt) as err:
                        board.check(client, '/tmp/check', [17])
                if failed:
                    self.assertEqual(str(err.exception), 'original')
                else:
                    self.assertIs(err.exception, interrupt)
                self.assertEqual(client.call.call_args_list[1:], [
                    call(board.REMOVE, '/tmp/check/second'), call(board.REMOVE, '/tmp/check/first'),
                    call(board.REMOVE, '/tmp/check')])
                self.assertIn('/tmp/check/second', log.getvalue())
                client.close.assert_called()


if __name__ == '__main__':
    unittest.main()
