#!/usr/bin/env python3
"""reference NAND program and erase survive SIGKILL, with unchanged base images."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import select
import socket
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--qemu', required=True)
    parser.add_argument('--ap', required=True)
    parser.add_argument('--resource', required=True)
    parser.add_argument('--writeback', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='soc-storage-test-') as directory:
        store = Path(directory) / 'flash.journal'
        machine = (f'miband-best1502p,resource-image={args.resource},flash-state={store},'
                   'nand-id=0xc8f4c8,nand-page-size=2048,nand-spare-size=64,'
                   'nand-page-count=262144,nand-pages-per-block=64')
        qmp_path = Path(directory) / 'qmp'
        env = dict(os.environ, MIBAND_NAND_WRITEBACK='1' if args.writeback else '0')
        command = [args.qemu, '-M', machine, '-kernel', args.ap, '-display', 'none',
                   '-monitor', 'none', '-serial', 'none', '-serial', 'none',
                   '-accel', 'qtest', '-qtest', 'stdio',
                   '-qmp', f'unix:{qmp_path},server=on,wait=off']
        with (Path(directory) / 'stderr').open('w+') as error:
            def launch():
                return subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=error, env=env, text=True)
            process = launch()
            def cmd(text):
                process.stdin.write(text + '\n')
                process.stdin.flush()
                assert select.select([process.stdout], [], [], 10)[0], 'QTest timeout'
                answer = process.stdout.readline().strip()
                assert answer.startswith('OK'), (text, answer)
                return answer.split()[1:]
            def write(address, value):
                cmd(f'writel {address:#x} {value:#x}')
            def clean_quit():
                with socket.socket(socket.AF_UNIX) as monitor:
                    monitor.settimeout(10)
                    monitor.connect(str(qmp_path))
                    with monitor.makefile('rwb') as stream:
                        assert 'QMP' in json.loads(stream.readline())
                        for command in ('qmp_capabilities', 'quit'):
                            stream.write(json.dumps({'execute': command}).encode() + b'\n')
                            stream.flush()
                            while True:
                                response = json.loads(stream.readline())
                                if 'event' in response:
                                    continue
                                assert 'return' in response, response
                                break
                assert process.wait(timeout=10) == 0

            row = 200000

            def program(row, value):
                write(0x40500018, 2)
                write(0x40500008, value)
                write(0x40500000, 0x32)
                write(0x40500000, (row << 8) | 0x10)

            def read(row):
                write(0x40500000, (row << 8) | 0x13)
                return int(cmd('readl 0x30000000')[0], 0)

            try:
                initial = read(row)
                original = store.read_bytes()
                program(row, 0x88776655)
                assert read(row) == initial & 0x88776655
                if args.writeback:
                    assert store.read_bytes() == original
                    process.kill(); process.wait()
                    process = launch()
                    assert read(row) == initial
                    write(0x40500000, (row << 8) | 0xd8)
                    program(row + 1, 0x11223344)
                    write(0x40500000, (row << 8) | 0xd8)
                    program(row, 0x88776655)
                    program(row, 0x00006655)
                    assert read(row) == 0x00006655 and read(row + 1) == 0xffffffff
                    assert store.read_bytes() == original
                    clean_quit()
                    assert len(store.read_bytes()) == len(original) + 16 + 16 + 2112
                    process = launch()
                    assert read(row) == 0x00006655 and read(row + 1) == 0xffffffff
                    committed = store.read_bytes()
                    write(0x40500000, (row << 8) | 0xd8)
                    assert read(row) == 0xffffffff
                    process.kill(); process.wait()
                    assert store.read_bytes() == committed
                    print('PASS NAND writeback: live reads, SIGKILL discard, clean quit and replay')
                else:
                    process.kill(); process.wait()
                    digest = hashlib.sha256(store.read_bytes()).hexdigest()
                    process = launch()
                    assert read(row) == 0x88776655
                    assert hashlib.sha256(store.read_bytes()).hexdigest() == digest
                    write(0x40500000, (row << 8) | 0xd8)
                    process.kill(); process.wait()
                    process = launch()
                    assert read(row) == 0xffffffff
                    print('PASS reference NAND program/replay/erase across SIGKILL and restart')
            finally:
                if process.poll() is None:
                    process.kill(); process.wait()


if __name__ == '__main__':
    main()
