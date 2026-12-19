"""Two H4 hosts, using a real QEMU mailbox and an ephemeral loopback socket."""
import json
import os
import socket
import struct
import time
import unittest

from tests.test_best1700_peripherals_qtest import QtestMachine

PATH = '/chardevs/bes-virtual-h4'


@unittest.skipUnless(os.environ.get('MIBAND_BEST1502P_QEMU'), 'native QEMU required')
class ConsoleWakeTests(unittest.TestCase):
    def test_o65_wakes_only_virtual_console_rx(self):
        for variant, backend, wake in [('on', 'virtual-h4:02:11:22:33:44:55', True),
                                       ('off', 'virtual-h4:02:11:22:33:44:55', False),
                                       ('on', 'synthetic', False)]:
            with self.subTest(variant=variant, backend=backend), socket.socket() as listener:
                listener.bind(('127.0.0.1', 0))
                listener.settimeout(5)
                listener.listen()
                machine = QtestMachine(os.environ['MIBAND_BEST1502P_QEMU'],
                    machine_name='miband-best1502p',
                    machine_options=f',best1502x={variant},bt-backend={backend}',
                    serial_backends=[f'tcp:127.0.0.1:{listener.getsockname()[1]}', 'none'])
                try:
                    uart = 0x4000c000
                    with listener.accept()[0] as console:
                        machine.write32(uart + 0x30, 0x301)
                        for mask in (0, 0x200):
                            machine.write32(uart + 0x38, mask)
                            self.assertEqual(machine.read32(uart + 0x38), mask)
                            console.sendall(b'x')
                            deadline = time.monotonic() + 3
                            while machine.read32(uart + 0x18) & 0x10:
                                self.assertLess(time.monotonic(), deadline)
                            self.assertEqual(machine.read32(uart + 0x40),
                                             0x10 if wake and mask else 0)
                            self.assertEqual(machine.read32(uart), ord('x'))
                            self.assertEqual(machine.read32(uart + 0x40), 0)
                finally:
                    machine.close()


@unittest.skipUnless(os.environ.get('MIBAND_BEST1700_QEMU'), 'native QEMU required')
class VirtualH4Tests(unittest.TestCase):
    def machine(self, mac):
        q = QtestMachine(os.environ['MIBAND_BEST1700_QEMU'],
            machine_options=(',cp-real-boot=on,bth-real-boot=on,btc-real-boot=on'
                ',bt-mailbox=68004000:68018000:fc77:1001,bt-backend=virtual-h4:' + mac),
            extra_args=['-smp', '4', '-S'])
        self.addCleanup(q.close)
        addr = q.qmp('qom-get', {'path': PATH, 'property': 'addr'})
        self.assertEqual(addr['host'], '127.0.0.1')
        self.assertGreater(int(addr['port']), 0)
        return q, (addr['host'], int(addr['port']))

    def setUp(self):
        self.q, self.addr = self.machine('02:11:22:33:44:55')
        self.q.write32(0x40000140, (1 << 8) | (1 << 12))
        self.q.write32(0x68004000, 0x68008000)
        self.q.write32(0x68004004, 0x68008100)
        self.q.write32(0x68008100, 0x68008200)
        self.connect()

    def connect(self):
        self.sock = socket.create_connection(self.addr, timeout=3)
        self.addCleanup(self.sock.close)
        self.stream = self.sock.makefile('rb')
        self.addCleanup(self.stream.close)

    def send(self, packet):
        self.q.write(0x68008200, struct.pack('<IIII', 0, 0, len(packet), 0x68008300))
        self.q.write(0x68008300, packet)
        self.q.write32(0x40000140, 1 << 4)

    def band(self):
        deadline = time.monotonic() + 3
        while not json.loads(self.q.qmp('qom-get', {'path': '/machine', 'property': 'bt-status'}))['pending']:
            self.assertLess(time.monotonic(), deadline)
            self.q.command('clock_step 1000000')
        packet = self.q.read(0x68018010, self.q.read32(0x68018008))
        self.q.write32(0x6e030054, 1 << 18)
        self.q.command('clock_step 1000000')
        return packet

    def event(self, code):
        header = self.stream.read(3)
        self.assertEqual(header[:2], bytes([4, code]))
        return self.stream.read(header[2])

    def test_reconnect(self):
        for end in ('invalid', 'disconnect', 'oversize'):
            self.sock.sendall(b'\x01')
            self.sock.sendall(bytes.fromhex('030c00 01091000'))
            self.assertEqual(self.event(14), bytes.fromhex('01030c00'))
            self.assertEqual(self.event(14), bytes.fromhex('01091000 010000eeffc0'))
            self.assertTrue(self.q.qmp('qom-get', {'path': PATH, 'property': 'connected'}))
            if end == 'disconnect':
                self.q.qmp('qom-set', {'path': PATH, 'property': 'disconnect-peer', 'value': True})
            else:
                self.sock.sendall(b'\xff' if end == 'invalid' else bytes.fromhex('020000ffff'))
            self.assertEqual(self.stream.read(1), b'')
            self.assertFalse(self.q.qmp('qom-get', {'path': PATH, 'property': 'connected'}))
            if end != 'oversize':
                self.connect()

    def test_isolation(self):
        other, addr = self.machine('02:11:22:33:44:56')
        self.assertNotEqual(self.addr, addr)
        self.send(bytes.fromhex('01091000'))
        self.assertEqual(self.band(), bytes.fromhex('040e0a01091000 554433221102'))
        self.assertFalse(other.qmp('qom-get', {'path': PATH, 'property': 'connected'}))

    def establish_link(self):
        self.send(bytes.fromhex('011a0c0103'))
        self.assertEqual(self.band(), bytes.fromhex('040e04011a0c00'))
        self.sock.sendall(bytes.fromhex('01010405338b9e0101'))
        self.assertEqual(self.event(15)[0], 0)
        self.assertEqual(self.event(2)[1:7], bytes.fromhex('554433221102'))
        self.assertEqual(self.event(1), b'\0')
        self.sock.sendall(bytes.fromhex('0105040d 554433221102 18cc0100000001'))
        self.assertEqual(self.event(15)[0], 0)
        request = self.band()
        self.assertEqual(request[:3], bytes.fromhex('04040a'))
        self.send(bytes.fromhex('01090407') + request[3:9] + b'\x01')
        self.assertEqual(self.band()[1], 15)
        connected = self.event(3)
        self.assertEqual(connected[0], 0)
        self.assertEqual(self.band()[1], 3)
        handle = int.from_bytes(connected[1:3], 'little')
        return handle

    def test_fragmentation_and_flow_control(self):
        handle = self.establish_link()
        # HCI Host Buffer Size, one byte of ACL per fragment.
        self.send(bytes.fromhex('01330c07 01000020000000'))
        self.assertEqual(self.band(), bytes.fromhex('040e0401330c00'))
        data = bytes(range(80))
        frame = struct.pack('<BHH', 2, handle | 0x2000, len(data)) + data
        self.sock.sendall(frame * 2)
        for _ in range(2):
            for n in data:
                flags = 0x1000 if n else 0x2000
                self.assertEqual(self.band(), struct.pack('<BHHB', 2, handle | flags, 1, n))
            self.event(19)
        self.sock.sendall(struct.pack('<BHH', 2, handle | 0x2000, 129) + bytes(129))
        self.assertEqual(self.stream.read(1), b'')
        self.assertEqual(self.band()[1], 5)

    def test_discovery_and_acl(self):
        handle = self.establish_link()
        acl = struct.pack('<BHH', 2, handle | 0x2000, 4)
        self.sock.sendall(acl + b'ping')
        self.assertEqual(self.band(), acl + b'ping')
        self.event(19)
        self.send(acl + b'pong')
        self.assertEqual(self.stream.read(9), acl + b'pong')
        self.assertEqual(self.band()[1], 19)
        self.stream.close()
        self.sock.close()
        self.assertEqual(self.band()[1], 5)


@unittest.skipUnless(os.environ.get('MIBAND_BEST1700_QEMU'), 'native QEMU required')
class ListenAddressTests(unittest.TestCase):
    MAC = '02:11:22:33:44:55'

    def machine(self, suffix):
        q = QtestMachine(os.environ['MIBAND_BEST1700_QEMU'],
            machine_options=(',cp-real-boot=on,bth-real-boot=on,btc-real-boot=on'
                ',bt-mailbox=68004000:68018000:fc77:1001,bt-backend=virtual-h4:'
                + self.MAC + suffix), extra_args=['-smp', '4', '-S'])
        self.addCleanup(q.close)
        return q, q.qmp('qom-get', {'path': PATH, 'property': 'addr'})

    def reset(self, family, addr):
        with socket.socket(family) as sock:
            sock.settimeout(3)
            sock.connect(addr)
            sock.sendall(bytes.fromhex('01030c00'))
            self.assertEqual(sock.recv(7), bytes.fromhex('040e0401030c00'))

    def free_port(self):
        with socket.socket() as reservation:
            reservation.bind(('127.0.0.1', 0))
            return reservation.getsockname()[1]

    def test_wildcard_with_fixed_port(self):
        port = self.free_port()
        _, addr = self.machine(f'@0.0.0.0:{port}')
        self.assertEqual((addr['host'], addr['port']), ('0.0.0.0', str(port)))
        self.reset(socket.AF_INET, ('127.0.0.1', port))

    def test_ipv6_with_assigned_port(self):
        if not socket.has_ipv6:
            self.skipTest('no IPv6')
        _, addr = self.machine('@[::1]:0')
        self.assertEqual(addr['host'], '::1')
        self.assertGreater(int(addr['port']), 0)
        self.reset(socket.AF_INET6, ('::1', int(addr['port'])))

    def test_port_in_use_fails_startup(self):
        with socket.socket() as taken:
            taken.bind(('127.0.0.1', 0))
            taken.listen()
            with self.assertRaisesRegex(RuntimeError, 'virtual H4 listener 127.0.0.1:'):
                self.machine(f'@127.0.0.1:{taken.getsockname()[1]}')

    def test_rejects_invalid_listen_addresses(self):
        for suffix in ('@', '@localhost:1', '@0.0.0.0', '@0.0.0.0:', '@0.0.0.0:65536',
                       '@0.0.0.0:01', '@0.0.0.0:0x10', '@::1:5', '@[1.2.3.4]:5',
                       '@[::1]5', '@[fe80::1%1]:5', '@1.2.3.4:x', '@1.2.3:5'):
            with self.subTest(suffix=suffix), \
                    self.assertRaisesRegex(RuntimeError, 'invalid virtual H4 listen address'):
                self.machine(suffix)
