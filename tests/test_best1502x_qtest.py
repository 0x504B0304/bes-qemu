#!/usr/bin/env python3
"""Exercise the opt-in X timer pair and ISPI identity without vendor images."""
import argparse
from pathlib import Path
import queue
import subprocess
import tempfile
import threading


def check(qemu, kernel, variant):
    machine = 'miband-best1502p' + (',best1502x=on' if variant else '')
    command = [qemu, '-M', machine, '-kernel', str(kernel), '-display', 'none',
               '-monitor', 'none', '-serial', 'none', '-serial', 'none',
               '-accel', 'qtest', '-qtest', 'stdio']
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
        for variant in (False, True):
            check(args.qemu, kernel, variant)
    print('PASS P/X PMU, calibration, X TIMER2 IRQ12/13, clear and rearm')
