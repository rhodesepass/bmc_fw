from pathlib import Path
import sys
import unittest
from unittest.mock import Mock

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


if __name__ == '__main__':
    unittest.main()
