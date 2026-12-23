#!/usr/bin/env python3
"""验证真实设备的无线文件原语，并输出文件哈希和端到端吞吐。"""
import argparse
import errno
import hashlib
import json
import os
from pathlib import Path
import secrets
import tempfile
import time
import sys

from wifi_files import Client, MKDIR, READ, REMOVE, RENAME, TRUNCATE, WRITE


def require(condition, detail):
    if not condition:
        raise RuntimeError(detail)


def check(client, remote, sizes, *, keep=False):
    # Never clean a directory unless our own exclusive mkdir was acknowledged.
    client.call(MKDIR, remote)
    paths = []
    completed = False
    try:
        results = exercise(client, remote, sizes, paths)
        completed = True
        return results
    finally:
        if not keep:
            cleanup(client, remote, paths, completed)


def cleanup(client, remote, paths, completed):
    # An interrupt can leave an HTTP reply unread. Reconnect for the next
    # path without repeating a mutation whose outcome is unknown.
    if not completed:
        client.close()
    failures = []
    interrupted = None
    for name in [*reversed(paths), remote]:
        try:
            client.call(REMOVE, name)
        except (Exception, KeyboardInterrupt) as error:
            if isinstance(error, OSError) and error.errno == errno.ENOENT:
                continue
            if isinstance(error, KeyboardInterrupt):
                interrupted = interrupted or error
                client.close()
            failures.append(name)
            print(f'未能确认已删除 {name!r}，{str(error) or type(error).__name__}', file=sys.stderr)
    if completed and interrupted is not None:
        raise interrupted
    if completed and failures:
        raise OSError(f'未完成远端清理 {failures!r}')


def exercise(client, remote, sizes, paths):
    results = []
    with tempfile.TemporaryDirectory(prefix='epn-wifi-files-') as directory:
        local, downloaded = Path(directory) / 'source', Path(directory) / 'received'
        for size in sizes:
            data = os.urandom(size)
            local.write_bytes(data)
            target = remote + f'/中文-{size}.bin'
            paths.append(target)
            start = time.monotonic()
            require(client.put(local, target) == size, '上传长度不匹配')
            uploaded = time.monotonic() - start
            print(f'{size} bytes upload: {size / 1024 / uploaded:.2f} KiB/s', file=sys.stderr, flush=True)
            require(client.stat(target)['size'] == size, '远端文件大小不匹配')
            start = time.monotonic()
            require(client.get(target, downloaded) == size, '下载长度不匹配')
            received = time.monotonic() - start
            print(f'{size} bytes download: {size / 1024 / received:.2f} KiB/s', file=sys.stderr, flush=True)
            require(downloaded.read_bytes() == data, '下载内容不匹配')
            results.append(dict(path=target, bytes=size, sha256=hashlib.sha256(data).hexdigest(),
                                upload_seconds=round(uploaded, 3), download_seconds=round(received, 3),
                                upload_KiB_s=round(size / 1024 / uploaded, 2),
                                download_KiB_s=round(size / 1024 / received, 2)))
        require(set(client.list(remote)) == {f'中文-{size}.bin' for size in sizes}, '目录列表不匹配')
        target = remote + '/offset.bin'
        paths.append(target)
        client.call(WRITE, target, offset=19, count=7, data=b'\0\xffhello')
        data, offset, count = client.call(READ, target, count=100)
        require((data, offset, count) == (b'\0' * 19 + b'\0\xffhello', 26, 26), '偏移读写不匹配')
        client.call(TRUNCATE, target, 3)
        require(client.stat(target)['size'] == 3, '截断长度不匹配')
        renamed = os.fsencode(remote + '/renamed.bin')
        paths.append(os.fsdecode(renamed))
        client.call(RENAME, target, count=len(renamed), data=renamed)
        client.call(REMOVE, os.fsdecode(renamed))
        paths.pop()
        paths.pop()
        try:
            client.stat(target)
        except OSError as error:
            require(error.errno == errno.ENOENT, '缺失文件错误码不匹配')
        else:
            raise RuntimeError('缺失文件没有返回 ENOENT')
        nested = remote + '/empty-directory'
        paths.append(nested)
        client.call(MKDIR, nested)
        client.call(REMOVE, nested)
        paths.pop()
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--url', required=True)
    parser.add_argument('--token', default=os.environ.get('EPASS_WIFI_TOKEN'))
    parser.add_argument('--remote', default='/tmp/wifi-files-' + secrets.token_hex(8))
    parser.add_argument('--keep', action='store_true', help='保留样本，便于 USB 独立校验')
    parser.add_argument('--sizes', nargs='+', type=int, default=[0, 17, 65537])
    parser.add_argument('--direct', type=int, default=0, metavar='N',
                        help='先做 N 次 128 KiB C3 直收校验，绕过 SPI 和文件系统')
    args = parser.parse_args()
    if not args.token:
        parser.error('需要 --token 或 EPASS_WIFI_TOKEN')
    if args.direct < 0:
        parser.error('直收次数不能为负数')
    if len(set(args.sizes)) != len(args.sizes) or any(size < 0 for size in args.sizes):
        parser.error('样本长度应非负且不能重复')
    client = Client(args.url, args.token)
    try:
        rates = []
        for _ in range(args.direct):
            data = os.urandom(128 * 1024)
            start = time.monotonic()
            client.benchmark(data)
            rates.append(round(len(data) * 8e-6 / (time.monotonic() - start), 3))
            print(f'C3 直收 {rates[-1]} Mbit/s', file=sys.stderr, flush=True)
        results = check(client, args.remote, args.sizes, keep=args.keep)
        print(json.dumps(dict(result='passed', remote=args.remote, samples=results,
                              direct_mbps=rates, kept=args.keep), ensure_ascii=False, indent=2), flush=True)
    finally:
        client.close()


if __name__ == '__main__':
    main()
