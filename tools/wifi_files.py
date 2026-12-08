#!/usr/bin/env python3
"""Wi-Fi 文件原语客户端；传输失败不自动重试修改操作。"""
import argparse
import http.client
import json
import os
from pathlib import Path
import secrets
import struct
from urllib.parse import urlsplit

MAGIC = 0x31534645
HEADER = struct.Struct('<IHHIIQII')
FRAME_SIZE = 1948
DATA_SIZE = FRAME_SIZE - HEADER.size
STAT, READ, WRITE, LIST, MKDIR, REMOVE, RENAME, TRUNCATE, DEVINFO, RELOAD_ASSETS = range(1, 11)


class _Connection(http.client.HTTPConnection):
    def request(self, method, url, body=None, headers=None, *, encode_chunked=False):
        self._packet_parts = []
        try:
            super().request(method, url, body, headers or {}, encode_chunked=encode_chunked)
            packet = b''.join(self._packet_parts)
        finally:
            self._packet_parts = None
        super().send(packet)

    def send(self, data):
        parts = getattr(self, '_packet_parts', None)
        if parts is None:
            return super().send(data)
        parts.append(data)


class Client:
    def __init__(self, url, token):
        parsed = urlsplit(url)
        if parsed.scheme != 'http' or not parsed.hostname or parsed.path not in ('', '/'):
            raise ValueError('URL 应为 http://设备IP[:端口]')
        self.connection = _Connection(parsed.hostname, parsed.port, timeout=15)
        self.token = token
        self.sequence = secrets.randbelow(0xfffffffe) + 1

    def close(self):
        self.connection.close()

    def _packet(self, op, path, offset=0, count=0, data=b''):
        path = os.fsencode(path)
        if not path or b'\0' in path or len(path) + len(data) > DATA_SIZE:
            raise ValueError('路径或数据超出单帧容量')
        self.sequence = self.sequence % 0xffffffff + 1
        return HEADER.pack(MAGIC, 1, op, self.sequence, 0, offset, count, len(path)) + path + data

    def _request(self, endpoint, packet, limit):
        try:
            self.connection.request('POST', endpoint, packet, {
                'Authorization': 'Bearer ' + self.token,
                'Content-Type': 'application/octet-stream',
            })
            response = self.connection.getresponse()
            body = response.read(limit + 1)
        except (OSError, http.client.HTTPException) as error:
            self.close()
            raise RuntimeError(f'文件回复中断（{type(error).__name__}: {error}），操作结果可能未知，未自动重试') from None
        if response.status != 200:
            self.close()
            raise RuntimeError(f'HTTP {response.status}: {body.decode(errors="replace")}；操作结果可能未知，未自动重试')
        if len(body) > limit:
            self.close()
            raise RuntimeError('文件回复超过容量')
        return body

    def _decode(self, packet, body):
        _, _, op, request_id, _, offset, count, path_length = HEADER.unpack_from(packet)
        path = packet[HEADER.size:HEADER.size + path_length]
        if not HEADER.size <= len(body) <= FRAME_SIZE:
            raise RuntimeError('文件回复长度错误')
        magic, version, operation, sequence, error, next_offset, amount, path_size = HEADER.unpack_from(body)
        if (magic, version, operation, sequence, path_size) != (MAGIC, 1, op, request_id, 0):
            raise RuntimeError('文件回复与请求不匹配')
        if error:
            raise OSError(error, os.strerror(error), os.fsdecode(path))
        payload = body[HEADER.size:]
        if op in (STAT, READ, LIST, DEVINFO) and amount != len(payload):
            raise RuntimeError('文件回复数据量不符')
        if op not in (STAT, READ, LIST, DEVINFO) and payload:
            raise RuntimeError('文件回复包含意外数据')
        if op == READ and (amount > count or next_offset != offset + amount):
            raise RuntimeError('读取偏移或长度不符')
        if op == WRITE and (amount != count or next_offset != offset + amount):
            raise RuntimeError('写入未完整完成')
        return payload, next_offset, amount

    def call(self, op, path, offset=0, count=0, data=b''):
        packet = self._packet(op, path, offset, count, data)
        return self._decode(packet, self._request('/v1/files', packet, FRAME_SIZE))

    def batch(self, requests):
        if not 1 <= len(requests) <= 16:
            raise ValueError('每批需要 1..16 个请求')
        if requests[0][0] not in (READ, WRITE) or any(r[0] != requests[0][0] for r in requests):
            raise ValueError('每批只接受同一种 read 或 write 操作')
        packets = [self._packet(*request) for request in requests]
        body = struct.pack('<' + 'H' * (len(packets) + 1), len(packets),
                           *(len(packet) for packet in packets)) + b''.join(packets)
        if requests[0][0] == READ and len(body) > 4096:
            raise ValueError('读取请求头超过 4096 字节')
        body = self._request('/v1/files/batch', body, 16 * (FRAME_SIZE + 2))
        results, position = [], 0
        try:
            for packet in packets:
                if len(body) - position < 2:
                    raise RuntimeError('批量回复缺失，操作结果可能未知，未自动重试')
                length, = struct.unpack_from('<H', body, position)
                position += 2
                if not length:
                    raise RuntimeError('批量操作结果可能未知，未自动重试')
                if length > FRAME_SIZE or length > len(body) - position:
                    raise RuntimeError('批量回复长度错误')
                results.append(self._decode(packet, body[position:position + length]))
                position += length
            if position != len(body):
                raise RuntimeError('批量回复包含额外记录')
        except (OSError, RuntimeError):
            self.close()
            raise
        return results

    def stat(self, path):
        data, _, _ = self.call(STAT, path)
        if len(data) != 20:
            raise RuntimeError('stat 回复长度错误')
        size, mtime, mode = struct.unpack('<QQI', data)
        return dict(size=size, mtime=mtime, mode=oct(mode))

    def list(self, path):
        offset = 0
        while True:
            data, next_offset, _ = self.call(LIST, path, offset, DATA_SIZE)
            if not data:
                return
            if next_offset <= offset:
                raise RuntimeError('目录分页没有前进')
            position = 0
            while position < len(data):
                if position + 2 > len(data):
                    raise RuntimeError('目录记录被截断')
                length, = struct.unpack_from('<H', data, position)
                position += 2
                if not length or position + length > len(data):
                    raise RuntimeError('目录名称长度错误')
                yield os.fsdecode(data[position:position + length])
                position += length
            offset = next_offset

    def put(self, local, remote):
        chunk_size = DATA_SIZE - len(os.fsencode(remote))
        if chunk_size <= 0:
            raise ValueError('路径过长，无法写入数据')
        with open(local, 'rb') as source:
            self.call(TRUNCATE, remote, 0)
            offset = 0
            while True:
                requests, position = [], offset
                for _ in range(16):
                    data = source.read(chunk_size)
                    if not data:
                        break
                    requests.append((WRITE, remote, position, len(data), data))
                    position += len(data)
                if not requests:
                    break
                for _, offset, _ in self.batch(requests):
                    pass
        return offset

    def get(self, remote, local):
        offset, size = 0, self.stat(remote)['size']
        batch_size = min(16, 4094 // (HEADER.size + 2 + len(os.fsencode(remote))))
        with open(local, 'wb') as target:
            while offset < size:
                requests, position = [], offset
                for _ in range(batch_size):
                    count = min(DATA_SIZE, size - position)
                    if not count:
                        break
                    requests.append((READ, remote, position, count))
                    position += count
                for request, (data, offset, amount) in zip(requests, self.batch(requests)):
                    if amount != request[3]:
                        raise RuntimeError('下载期间文件长度改变')
                    target.write(data)
        return offset


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--url', required=True)
    parser.add_argument('--token', default=os.environ.get('EPASS_WIFI_TOKEN'))
    commands = parser.add_subparsers(dest='command', required=True)
    for name in ('stat', 'ls', 'mkdir', 'rm'):
        commands.add_parser(name).add_argument('path')
    for name, fields in (('put', ('local', 'remote')), ('get', ('remote', 'local')), ('mv', ('path', 'target'))):
        command = commands.add_parser(name)
        for field in fields:
            command.add_argument(field)
    truncate = commands.add_parser('truncate')
    truncate.add_argument('path')
    truncate.add_argument('size', type=int)
    args = parser.parse_args()
    if not args.token:
        parser.error('需要 --token 或 EPASS_WIFI_TOKEN')
    client = Client(args.url, args.token)
    try:
        if args.command == 'stat':
            print(json.dumps(client.stat(args.path), ensure_ascii=False))
        elif args.command == 'ls':
            for name in client.list(args.path):
                print(name)
        elif args.command == 'put':
            print(f'已上传 {client.put(args.local, args.remote)} 字节')
        elif args.command == 'get':
            print(f'已下载 {client.get(args.remote, args.local)} 字节')
        elif args.command == 'mv':
            target = os.fsencode(args.target)
            client.call(RENAME, args.path, count=len(target), data=target)
        elif args.command == 'truncate':
            client.call(TRUNCATE, args.path, args.size)
        else:
            client.call({'mkdir': MKDIR, 'rm': REMOVE}[args.command], args.path)
    except (OSError, ValueError, RuntimeError, http.client.HTTPException) as error:
        parser.exit(1, f'{error}\n')
    finally:
        client.close()


if __name__ == '__main__':
    main()
