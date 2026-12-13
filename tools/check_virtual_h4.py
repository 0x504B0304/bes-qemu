#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Smoke-test the local BES virtual H4 endpoint against a running guest."""
import argparse
import socket
import struct
import time


def check(port, mac):
    address = bytes.fromhex(mac.replace(':', ''))[::-1]
    if len(address) != 6 or address[-1] != 2:
        raise ValueError('expected the Studio virtual MAC (02:xx:xx:xx:xx:xx)')
    with socket.create_connection(('127.0.0.1', port), timeout=5) as sock:
        deadline = time.monotonic() + 30

        def read(size):
            data = bytearray()
            while len(data) < size:
                sock.settimeout(max(0.01, deadline - time.monotonic()))
                chunk = sock.recv(size - len(data))
                if not chunk:
                    raise EOFError('virtual H4 endpoint closed')
                data.extend(chunk)
            return bytes(data)

        def packet():
            kind = read(1)[0]
            if kind == 4:
                code, size = read(2)
                return code, read(size)
            if kind == 2:
                flags, size = struct.unpack('<HH', read(4))
                if flags & 0x3000 == 0x1000:
                    raise RuntimeError('unexpected ACL continuation')
                return None, read(size)
            raise RuntimeError('unexpected H4 packet type')

        def event(expected):
            code, data = packet()
            if code != expected:
                raise RuntimeError(f'expected event {expected}, received {code}')
            return data

        sock.sendall(bytes.fromhex('01030c00 01091000'))  # Reset and Read BD_ADDR
        if event(14) != bytes.fromhex('01030c00') or event(14) != bytes.fromhex('01091000 010000eeffc0'):
            raise RuntimeError('expected the BES virtual peer controller')
        sock.sendall(bytes.fromhex('0105040d') + address + bytes.fromhex('18cc0100000001'))
        if event(15)[0]:
            raise RuntimeError('Create Connection rejected')
        conn = event(3)
        if conn[0] or conn[3:9] != address:
            raise RuntimeError(f'guest unavailable (status {conn[0]}), check MAC and wait for startup')
        print('HCI connection established')
        handle = int.from_bytes(conn[1:3], 'little')

        def acl(cid, data):
            sock.sendall(struct.pack('<BHHHH', 2, handle | 0x2000, len(data) + 4, len(data), cid) + data)

        def signal(code, ident, data):
            acl(1, struct.pack('<BBH', code, ident, len(data)) + data)

        local = 0x44
        remote = None
        configured = acknowledged = queried = False
        signal(2, 1, struct.pack('<HH', 1, local))  # SDP PSM
        while time.monotonic() < deadline:
            code, data = packet()
            if code == 5:
                raise RuntimeError('guest disconnected')
            if code is not None:
                continue
            size, cid = struct.unpack_from('<HH', data)
            data = data[4:]
            if len(data) != size:
                raise RuntimeError('diagnostic expects an unfragmented L2CAP response')
            if cid == local and queried:
                if len(data) < 10 or data[:3] != bytes.fromhex('030001'):
                    raise RuntimeError('expected SDP ServiceSearchResponse')
                records = int.from_bytes(data[5:7], 'big')
                if not records:
                    raise RuntimeError('no SPP service records')
                print(f'SDP returned {records} Serial Port service record(s)')
                return
            if cid != 1:
                continue
            while data:
                op, ident, length = struct.unpack_from('<BBH', data)
                body, data = data[4:4 + length], data[4 + length:]
                if op == 10:  # Information Request
                    info = struct.pack('<HHI', 2, 0, 0) if body == b'\x02\x00' else body + b'\x01\x00'
                    signal(11, ident, info)
                elif op == 3:
                    remote, src, result, _ = struct.unpack('<HHHH', body)
                    if src != local or result not in (0, 1):
                        raise RuntimeError(f'L2CAP PSM 1 rejected (result {result})')
                    if result == 0:
                        signal(4, 2, struct.pack('<HH', remote, 0))
                elif op == 4 and remote and int.from_bytes(body[:2], 'little') == local:
                    signal(5, ident, struct.pack('<HHH', remote, 0, 0))
                    configured = True
                elif op == 5 and ident == 2:
                    acknowledged = body[:6] == struct.pack('<HHH', local, 0, 0)
            if configured and acknowledged and not queried:
                print('L2CAP SDP channel ready')
                acl(remote, bytes.fromhex('0200010008 3503191101 0010 00'))  # UUID 0x1101
                queried = True
        raise TimeoutError('timed out waiting for SDP')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('port', type=int, help='port of an idle Studio virtual H4 endpoint')
    parser.add_argument('mac', help='virtual device address shown in Studio')
    args = parser.parse_args()
    try:
        check(args.port, args.mac)
    except (OSError, ValueError, EOFError, RuntimeError, struct.error, IndexError, OverflowError) as exc:
        parser.exit(1, f'Virtual H4 check failed: {exc}\n')
