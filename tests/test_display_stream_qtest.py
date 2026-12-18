#!/usr/bin/env python3
"""Direct display stream: admission, full first frame, acknowledged pacing, row bands."""
import argparse
import json
import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import time

WIDTH, HEIGHT = 212, 520
LCDC = 0x40200000
DONE = (1 << 21) | (1 << 27)
ADDRESS = 0x20000000
HEADER = struct.Struct('<4sBBHHHHH')
RED, BLUE = b'\x00\xf8', b'\x1f\x00'
RED_RGBA, BLUE_RGBA = b'\xff\x00\x00\xff', b'\x00\x00\xff\xff'


def free_port():
    with socket.socket() as reserve:
        reserve.bind(('127.0.0.1', 0))
        return reserve.getsockname()[1]


def receive(sock, size):
    data = bytearray()
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        assert chunk, 'display stream closed'
        data += chunk
    return bytes(data)


def frame(sock):
    magic, version, kind, _, width, height, first, rows = HEADER.unpack(receive(sock, HEADER.size))
    assert (magic, version, kind, width, height) == (b'MBDS', 1, 1, WIDTH, HEIGHT)
    return first, rows, receive(sock, rows * WIDTH * 4)


def silent(sock, seconds=.25):
    sock.settimeout(seconds)
    try:
        data = sock.recv(1)
    except socket.timeout:
        return True
    finally:
        sock.settimeout(5)
    raise AssertionError(f'unexpected stream data {data!r}')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('qemu')
    parser.add_argument('ap')
    parser.add_argument('run', type=Path)
    args = parser.parse_args()
    args.run.mkdir(parents=True, exist_ok=False)
    if hasattr(signal, 'SIGALRM'):
        def timeout(*_):
            raise TimeoutError('display stream regression stalled')
        signal.signal(signal.SIGALRM, timeout)
        signal.alarm(60)
    port, qmp_port = free_port(), free_port()
    with (args.run / 'stderr.log').open('w') as log:
        q = subprocess.Popen([args.qemu, '-M',
            'bes1503,display-width=212,display-height=520,'
            'framebuffer-bpp=16,lcdc-worker=off,gpu-scanout-bridge=off',
            '-kernel', args.ap, '-display', 'none', '-monitor', 'none',
            '-serial', 'none', '-serial', 'none', '-accel', 'qtest', '-qtest', 'stdio',
            '-qmp', f'tcp:127.0.0.1:{qmp_port},server=on,wait=off',
            '-chardev', f'socket,id=miband-display,host=127.0.0.1,port={port},server=on,wait=off'],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log, text=True,
            env=dict(os.environ))

        def command(line):
            q.stdin.write(line + '\n')
            q.stdin.flush()
            reply = q.stdout.readline().strip()
            assert reply.startswith('OK'), (line[:80], reply)
            return reply.split()[-1]

        def write(offset, value):
            command(f'writel {LCDC + offset:#x} {value:#x}')

        def present(rows):
            """rows: list of RGB565 wire rows, each WIDTH * 2 bytes."""
            source = b''.join(rows)
            command(f'write {ADDRESS:#x} {len(source)} 0x{source.hex()}')
            write(0x104, (HEIGHT << 16) | WIDTH)
            write(0xfc, WIDTH * 2)
            write(0x264, 1)
            write(0xf4, ADDRESS)
            write(0x1c4, 0)
            write(0x224, 1)
            command('clock_step 20000000')
            deadline = time.monotonic() + 3
            while int(command(f'readl {LCDC + 0x1c4:#x}'), 16) & DONE != DONE:
                assert time.monotonic() < deadline, 'missing scanout completion'
                time.sleep(.002)

        def closed(sock):
            deadline = time.monotonic() + 3
            while True:
                command('clock_step 1000000')
                try:
                    sock.settimeout(.1)
                    if sock.recv(1) == b'':
                        return True
                except socket.timeout:
                    pass
                except OSError:
                    return True
                assert time.monotonic() < deadline, 'client was not dropped'

        def connect(target=None):
            for _ in range(100):
                try:
                    sock = socket.create_connection(('127.0.0.1', target or port), .2)
                    sock.settimeout(5)
                    return sock
                except OSError:
                    assert q.poll() is None, (args.run / 'stderr.log').read_text()
                    time.sleep(.02)
            raise TimeoutError('display stream listener')

        try:
            control = connect(qmp_port)
            stream = control.makefile('rwb')
            assert 'QMP' in json.loads(stream.readline())

            def qmp(name, arguments=None):
                stream.write((json.dumps({'execute': name, 'arguments': arguments or {}}) + '\n').encode())
                stream.flush()
                while True:
                    reply = json.loads(stream.readline())
                    assert 'error' not in reply, reply
                    if 'return' in reply:
                        return reply['return']

            def enable(value):
                qmp('qom-set', {'path': '/machine', 'property': 'display-stream-enabled', 'value': value})

            qmp('qmp_capabilities')
            red_row, blue_row = RED * WIDTH, BLUE * WIDTH
            present([red_row] * HEIGHT)
            # Until the QMP owner admits a viewer, a client gets no frame and
            # is disconnected.
            assert qmp('qom-get', {'path': '/machine', 'property': 'display-stream-enabled'}) is False
            with connect() as sock:
                assert closed(sock)
            enable(True)
            with connect() as sock:
                # A new client first receives the whole current surface.
                command('clock_step 1000000')
                assert frame(sock) == (0, HEIGHT, RED_RGBA * WIDTH * HEIGHT)
                # Nothing more is sent until that frame is acknowledged, and
                # the rows changed meanwhile are merged into one band.
                present([red_row] * 100 + [blue_row] * 3 + [red_row] * (HEIGHT - 103))
                present([red_row] * 100 + [blue_row] * 3 + [red_row] * 297 +
                        [blue_row] * 2 + [red_row] * (HEIGHT - 402))
                command('clock_step 1000000')
                assert silent(sock)
                sock.sendall(b'\x01')
                command('clock_step 1000000')
                first, rows, pixels = frame(sock)
                assert (first, rows) == (100, 302), (first, rows)
                assert pixels[:WIDTH * 4 * 3] == BLUE_RGBA * WIDTH * 3
                assert pixels[WIDTH * 4 * 3:WIDTH * 4 * 4] == RED_RGBA * WIDTH
                assert pixels[-WIDTH * 4 * 2:] == BLUE_RGBA * WIDTH * 2
                # An unchanged frame produces no traffic even when acknowledged.
                sock.sendall(b'\x01')
                present([red_row] * 100 + [blue_row] * 3 + [red_row] * 297 +
                        [blue_row] * 2 + [red_row] * (HEIGHT - 402))
                command('clock_step 1000000')
                assert silent(sock)
                # Touch and key messages are accepted on the same connection;
                # a pressed contact is released when the client goes away.
                sock.sendall(b'\x05\x01' + struct.pack('>HH', 106, 260))
                sock.sendall(b'\x04\x01\x00\x00' + struct.pack('>I', 0xff50))
                sock.sendall(b'\x04\x00\x00\x00' + struct.pack('>I', 0xff50))
                command('clock_step 1000000')
            command('clock_step 1000000')
            # A reconnect starts from a complete frame again.
            with connect() as sock:
                command('clock_step 1000000')
                first, rows, pixels = frame(sock)
                assert (first, rows) == (0, HEIGHT)
                assert pixels[100 * WIDTH * 4:101 * WIDTH * 4] == BLUE_RGBA * WIDTH
                # Bytes of another protocol end the connection instead of
                # being interpreted as input.
                sock.sendall(b'RFB 003.008\n')
                assert closed(sock)
            # Withdrawing admission drops a served client while it holds a
            # contact, and the next client is refused again.
            with connect() as sock:
                command('clock_step 1000000')
                assert frame(sock)[:2] == (0, HEIGHT)
                sock.sendall(b'\x05\x01' + struct.pack('>HH', 10, 10))
                command('clock_step 1000000')
                enable(False)
                assert closed(sock)
            with connect() as sock:
                assert closed(sock)
            enable(True)
            with connect() as sock:
                command('clock_step 1000000')
                assert frame(sock)[:2] == (0, HEIGHT)
            stream.close()
            control.close()
            assert q.poll() is None, 'QEMU exited'
            print('DISPLAY_STREAM_ADMISSION_FULL_ACK_BAND_INPUT_RECONNECT_OK', flush=True)
        finally:
            q.terminate()
            try:
                q.wait(timeout=5)
            except subprocess.TimeoutExpired:
                q.kill()
                q.wait()
            q.stdin.close()
            q.stdout.close()


if __name__ == '__main__':
    main()
