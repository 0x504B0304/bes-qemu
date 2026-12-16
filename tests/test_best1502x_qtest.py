#!/usr/bin/env python3
"""Exercise the opt-in X timer pair, media transport and ISPI identity without vendor images."""
import argparse
import json
from pathlib import Path
import queue
import socket
import struct
import subprocess
import tempfile
import threading


def check_media(cmd, irqs, listener):
    resource, rx, tx = 0x201a9400, 0x201a94d0, 0x201a95b0
    # Deliberately use buffers whose pool index differs from their descriptor.
    rxbuf, txbuf = 0x201a9690 + 1024, 0x201ab690 + 2048

    def write(address, data):
        cmd(f'write {address:#x} {len(data)} 0x{data.hex()}')

    def step():
        cmd('clock_step 2000000')

    with listener.accept()[0] as stream:
        stream.settimeout(3)
        def receive(n):
            data = bytearray()
            while len(data) < n:
                part = stream.recv(n - len(data))
                assert part
                data.extend(part)
            return bytes(data)

        step()
        tag, size, src, dst = struct.unpack('<4I', receive(16))
        assert (tag & 255, size, src, dst) == (2, 0, 0, 0)
        for off, value in {0: 1, 4: 1, 16: 0x48, 0x48: 3, 0x4c: 7, 0x64: rx,
                           0x78: tx, 0x68: 8, 0x7c: 8, 0x6c: 8, 0x80: 8,
                           0x8c: 1024, 0x90: 1024}.items():
            cmd(f'writel {resource + off:#x} {value:#x}')
        for ring, buf, flags in [(rx, rxbuf, 2), (tx, txbuf, 0)]:
            write(ring, struct.pack('<QIHH', buf, 1024, flags, 0))
            write(ring + 0x80, struct.pack('<3H', 0, 1, 0))
        write(txbuf, struct.pack('<4I', 1024, 53, 0, 4) + b'test')
        step()
        assert cmd(f'readw {tx + 0x9a:#x}') == 0
        cmd(f'writew {resource + 0x60:#x} 0x204')
        step()
        assert receive(20) == struct.pack('<4I', tag - 1, 4, 1024, 53) + b'test'
        assert cmd(f'readw {tx + 0x9a:#x}') == 1
        assert cmd('readl 0x40000098') == 0
        frame = struct.pack('<4I', tag - 1, 4, 53, 1024) + b'pong'
        stream.sendall(struct.pack('<4I', tag + 255, 0, 0, 0) + frame[:11])
        step()
        assert cmd(f'readw {rx + 0x9a:#x}') == 0
        stream.sendall(frame[11:])
        for _ in range(200):
            step()
            if cmd('readl 0x40000098') == 0x10:
                break
        assert irqs.get(36)
        assert cmd(f'readw {rx + 0x9a:#x}') == 1
        assert cmd(f'readl {rxbuf + 16:#x}') == int.from_bytes(b'pong', 'little')
        cmd('writel 0x4000009c 0x10')
        assert cmd('readl 0x40000098') == 0 and not irqs[36]
        # An AP descriptor outside its TX pool must never be forwarded.
        write(tx, struct.pack('<QIHH', rxbuf, 1024, 0, 0))
        cmd(f'writew {tx + 0x82:#x} 2')
        step()
        assert cmd(f'readw {tx + 0x9a:#x}') == 1


def check_o65(qemu, kernel):
    machine = ('miband-best1502p,best1502x=on,o65-crown=on,o65-virtual-gauge=on,'
               'display-width=432,display-height=514,charger-model=on,charger-i2c-bus=1,charger-probe-revision=1')
    command = [qemu, '-M', machine, '-kernel', str(kernel), '-display', 'none', '-S',
               '-monitor', 'none', '-serial', 'none', '-serial', 'none', '-qmp', 'stdio']
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as proc:
        def call(action, **arguments):
            print(json.dumps(dict(execute=action, arguments=arguments)), file=proc.stdin, flush=True)
            while True:
                reply = json.loads(proc.stdout.readline())
                if 'event' not in reply:
                    return reply

        def get(name):
            return call('qom-get', path='/machine', property=name)['return']

        def put(name, value):
            return call('qom-set', path='/machine', property=name, value=value)

        try:
            assert 'QMP' in json.loads(proc.stdout.readline())
            assert 'return' in call('qmp_capabilities')
            assert get('crown-pending') == 0
            for invalid in (-9, 0, 9):
                assert 'error' in put('crown-steps', invalid)
            for n in (8, -8, -8, 8):
                assert 'return' in put('crown-steps', n)
            assert 'error' in put('crown-steps', 1)
            assert get('crown-pending') == 32
            assert 'return' in put('charger-state', dict(level=42, charging=True))
            assert 'error' in put('charger-state', dict(level=101, charging=False))
            assert get('charger-state') == {'level': 42, 'charging': True, 'level-adjustable': True}
        finally:
            proc.terminate()
            proc.wait(timeout=5)


def check(qemu, kernel, variant, listener=None):
    machine = 'miband-best1502p' + (',best1502x=on' if variant else '')
    command = [qemu, '-M', machine, '-kernel', str(kernel), '-display', 'none',
               '-monitor', 'none', '-serial', 'none', '-serial', 'none',
               '-accel', 'qtest', '-qtest', 'stdio']
    if listener:
        command[2] += ',media-chardev=studio-media'
        command += ['-chardev', f'socket,id=studio-media,host=127.0.0.1,port={listener.getsockname()[1]}']
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.DEVNULL, text=True) as proc:
        replies = queue.Queue()
        irqs = {}

        def reader():
            for line in proc.stdout:
                replies.put(line.strip())
            replies.put('EOF')

        def cmd(line):
            print(line, file=proc.stdin, flush=True)
            reply = replies.get(timeout=5)
            while reply.startswith('IRQ '):
                _, state, irq = reply.split()
                irqs[int(irq)] = state == 'raise'
                reply = replies.get(timeout=5)
            assert reply.startswith('OK'), (line, reply)
            if len(reply.split()) > 1:
                return int(reply.split()[1], 0)

        def ispi(reg, data=None):
            value = (reg << 18) | ((1 << 26) if data is None else data << 2)
            cmd(f'writel 0x40009008 {value:#x}')
            return cmd('readl 0x40009008') >> 2

        worker = threading.Thread(target=reader, daemon=True)
        worker.start()
        try:
            cmd('writel 0x40009004 0x180')
            assert ispi(0) == (0x1520 if variant else 0xc0d0)
            cmd('writel 0x40009004 0x80')
            ispi(0x81, 3)
            assert bool(ispi(0x84) & 4) == variant
            ispi(0x81, 0)
            assert not (ispi(0x84) & 4)
            if not variant:
                return
            cmd('irq_intercept_in /machine/armv7m')
            if listener:
                return check_media(cmd, irqs, listener)
            for ch in range(2):
                base = 0x40002000 + 0x20 * ch
                irq = 12 + ch
                for _ in range(2):
                    cmd(f'writel {base:#x} 9000')
                    cmd(f'writel {base + 8:#x} 0xa3')
                    cmd('clock_step 1400000')
                    assert cmd(f'readl {base + 0x14:#x}') == 0
                    cmd('clock_step 110000')
                    assert cmd(f'readl {base + 0x14:#x}') == 1
                    assert irqs.get(irq) and not irqs.get(irq ^ 1)
                    cmd(f'writel {base + 12:#x} 1')
                    assert cmd(f'readl {base + 0x14:#x}') == 0
                    assert not irqs[irq]
        finally:
            proc.terminate()
            proc.wait(timeout=5)
            worker.join(timeout=2)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        kernel = Path(tmp) / 'ap.bin'
        kernel.write_bytes(bytes(256))
        check_o65(args.qemu, kernel)
        for variant in (False, True):
            check(args.qemu, kernel, variant)
        with socket.socket() as listener:
            listener.bind(('127.0.0.1', 0))
            listener.listen(1)
            listener.settimeout(5)
            check(args.qemu, kernel, True, listener)
    print('PASS O65 crown and gauge, P/X PMU, calibration, X TIMER2 IRQ12/13, media rings and IRQ36')
