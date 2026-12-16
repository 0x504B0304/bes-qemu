#!/usr/bin/env python3
"""AON global reset vs latch-only peer bits, CLR, and host system_reset."""
import argparse
import json
from pathlib import Path
import select
import socket
import subprocess
import tempfile
import time

p = argparse.ArgumentParser()
p.add_argument('qemu')
p.add_argument('ap_image')
p.add_argument('--synthetic-hci', action='store_true')
p.add_argument('--q65-buttons', action='store_true')
a = p.parse_args()

machine = 'miband-best1502p' + (',bt-backend=synthetic' if a.synthetic_hci else '')

if a.q65_buttons:
    machine += ',q65-buttons=1,display-width=432,display-height=514,panel-id=0x450120'

with tempfile.TemporaryDirectory(prefix='soc-reset-') as temp:
    address = str(Path(temp) / 'qmp')
    q = subprocess.Popen([a.qemu, '-M', machine, '-kernel', a.ap_image,
        '-display', 'none', '-monitor', 'none', '-serial', 'none', '-serial', 'none',
        '-accel', 'qtest', '-qtest', 'stdio', '-qmp', f'unix:{address},server=on,wait=off'],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    events = []
    try:
        deadline = time.monotonic() + 5
        while True:
            try:
                s.connect(address)
                break
            except (FileNotFoundError, ConnectionRefusedError):
                assert time.monotonic() < deadline, 'QEMU did not listen'
                time.sleep(.01)
        s.settimeout(5)
        stream = s.makefile('rwb', buffering=0)
        json.loads(stream.readline())

        def qmp(command, **arguments):
            stream.write(json.dumps({'execute': command, 'arguments': arguments}).encode() + b'\n')
            while True:
                reply = json.loads(stream.readline())
                if 'event' in reply:
                    events.append(reply)
                else:
                    assert 'return' in reply, reply
                    return reply['return']

        def cmd(line):
            q.stdin.write(line + '\n'); q.stdin.flush()
            assert select.select([q.stdout], [], [], 5)[0], 'QTest timeout'
            reply = q.stdout.readline().strip()
            assert reply.startswith('OK'), (line, reply)
            return int(reply.split()[1], 0) if len(reply.split()) > 1 else None

        qmp('qmp_capabilities')
        # Unmodeled peer-domain bits store state only; never reset the AP.
        cmd('writel 0x400800c8 1')
        assert cmd('readl 0x400800c8') == 1
        cmd('writel 0x400800cc 0x80')
        cmd('writel 0x400800c4 0')
        qmp('query-status')
        assert not events
        cmd('writel 0x400800cc 1')
        assert cmd('readl 0x400800c8') == 0

        if a.q65_buttons:
            def key(name, down):
                qmp('input-send-event', events=[{'type': 'key', 'data': {
                    'down': down, 'key': {'type': 'qcode', 'data': name}}}])

            def pmu_status():
                cmd('writel 0x40009004 0x180')  # PMU CS3, page 0
                cmd('writel 0x40009008 0x05780000')
                return cmd('readl 0x40009008') >> 2

            assert cmd('readl 0x40089050') & (1 << 27)
            assert not cmd('readl 0x40086040') & (1 << 31)
            key('home', True)
            assert not cmd('readl 0x40089050') & (1 << 27)
            assert pmu_status() == 0
            key('home', False)
            assert cmd('readl 0x40089050') & (1 << 27)
            key('end', True)
            assert cmd('readl 0x40086040') & (1 << 31)
            assert pmu_status() == 0x4000
            cmd('writel 0x40009008 0x01790000')
            assert pmu_status() == 0
            assert cmd('readl 0x40086040') & (1 << 31)
            key('end', False)
            assert not cmd('readl 0x40086040') & (1 << 31)
            assert pmu_status() == 0x8000
            key('end', True)
            key('home', True)

        for port in (0x400800c8, 0x400800c4, None):
            events.clear()
            cmd('writel 0x20001000 0xdeadbeef')
            cmd('writel 0x4000c038 0x10')
            if a.synthetic_hci:
                cmd('writel 0x400000a0 0x2000')
                assert cmd('readl 0x400000a0') & 0x2000
            if port is None:
                qmp('system_reset')
            else:
                cmd(f'writel {port:#x} 0x80')
            deadline = time.monotonic() + 5
            while not any(e['event'] == 'RESET' for e in events):
                assert time.monotonic() < deadline, 'missing QMP RESET event'
                qmp('query-status')
            event = next(e for e in events if e['event'] == 'RESET')
            assert event['data']['guest'] == (port is not None), event
            assert cmd('readl 0x400800c8') == 0, 'reset latch not cleared'
            assert cmd('readl 0x4000c038') == 0, 'UART runtime state not reset'
            assert cmd('readl 0x20001000') == 0xdeadbeef, 'reset must not erase RAM'
            if a.synthetic_hci:
                assert cmd('readl 0x400000a0') == 0, 'HCI mailbox state survived reset'
                assert not any(e['event'] == 'SHUTDOWN' for e in events)
        if a.q65_buttons:
            assert cmd('readl 0x40089050') & (1 << 27)
            assert not cmd('readl 0x40086040') & (1 << 31)
            assert pmu_status() == 0
            print('PASS Q65 GPIO and PMU key levels, status acknowledgements and reset release')
        print('PASS reference AON SET/PULSE reset, CLR/no-op, UART reset and RAM retention')
        stream.close()
    finally:
        s.close()
        q.terminate(); q.wait(timeout=5)
        q.stdin.close(); q.stdout.close()
