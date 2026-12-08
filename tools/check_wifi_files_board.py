#!/usr/bin/env python3
"""验证真实设备的无线文件原语，并输出文件哈希和端到端吞吐。"""
import argparse
import errno
import hashlib
import json
import os
from pathlib import Path
import tempfile
import time
import sys

from wifi_files import Client, MKDIR, READ, REMOVE, RENAME, TRUNCATE, WRITE


def check(client, remote, sizes):
    client.call(MKDIR, remote)
    results = []
    with tempfile.TemporaryDirectory(prefix='epn-wifi-files-') as directory:
        local, downloaded = Path(directory) / 'source', Path(directory) / 'received'
        for size in sizes:
            data = os.urandom(size)
            local.write_bytes(data)
            target = remote + f'/中文-{size}.bin'
            start = time.monotonic()
            assert client.put(local, target) == size
            uploaded = time.monotonic() - start
            print(f'{size} bytes upload: {size / 1024 / uploaded:.2f} KiB/s', file=sys.stderr, flush=True)
            assert client.stat(target)['size'] == size
            start = time.monotonic()
            assert client.get(target, downloaded) == size
            received = time.monotonic() - start
            print(f'{size} bytes download: {size / 1024 / received:.2f} KiB/s', file=sys.stderr, flush=True)
            assert downloaded.read_bytes() == data
            results.append(dict(path=target, bytes=size, sha256=hashlib.sha256(data).hexdigest(),
                                upload_seconds=round(uploaded, 3), download_seconds=round(received, 3),
                                upload_KiB_s=round(size / 1024 / uploaded, 2),
                                download_KiB_s=round(size / 1024 / received, 2)))
        assert set(client.list(remote)) == {f'中文-{size}.bin' for size in sizes}
        target = remote + '/offset.bin'
        client.call(WRITE, target, offset=19, count=7, data=b'\0\xffhello')
        data, offset, count = client.call(READ, target, count=100)
        assert (data, offset, count) == (b'\0' * 19 + b'\0\xffhello', 26, 26)
        client.call(TRUNCATE, target, 3)
        assert client.stat(target)['size'] == 3
        renamed = os.fsencode(remote + '/renamed.bin')
        client.call(RENAME, target, count=len(renamed), data=renamed)
        client.call(REMOVE, os.fsdecode(renamed))
        try:
            client.stat(target)
        except OSError as error:
            assert error.errno == errno.ENOENT
        else:
            raise AssertionError('缺失文件没有返回 ENOENT')
        nested = remote + '/empty-directory'
        client.call(MKDIR, nested)
        client.call(REMOVE, nested)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--url', required=True)
    parser.add_argument('--token', default=os.environ.get('EPASS_WIFI_TOKEN'))
    parser.add_argument('--remote', default='/tmp/wifi-files-' + str(int(time.time())))
    parser.add_argument('--keep', action='store_true', help='保留样本，便于 USB 独立校验')
    parser.add_argument('--sizes', nargs='+', type=int, default=[0, 17, 65537])
    args = parser.parse_args()
    if not args.token:
        parser.error('需要 --token 或 EPASS_WIFI_TOKEN')
    if len(set(args.sizes)) != len(args.sizes) or any(size < 0 for size in args.sizes):
        parser.error('样本长度应非负且不能重复')
    client = Client(args.url, args.token)
    try:
        results = check(client, args.remote, args.sizes)
        if not args.keep:
            for item in results:
                client.call(REMOVE, item['path'])
            client.call(REMOVE, args.remote)
        print(json.dumps(dict(result='passed', remote=args.remote, samples=results,
                              kept=args.keep), ensure_ascii=False, indent=2), flush=True)
    finally:
        client.close()


if __name__ == '__main__':
    main()
