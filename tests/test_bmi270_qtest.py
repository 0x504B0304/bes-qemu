"""Exercise the BEST1503 GPIO-selected BMI270 at its guest MMIO boundary."""
import os
import struct
import unittest

from tests.test_best1700_peripherals_qtest import QtestMachine


@unittest.skipUnless(os.environ.get('MIBAND_BEST1502P_QEMU'), 'native QEMU not set')
class Bmi270Test(unittest.TestCase):
    def test_gpio_selection_streaming_and_motion(self):
        qemu = QtestMachine(
            os.environ['MIBAND_BEST1502P_QEMU'],
            machine_name='bes1503', machine_options=',bmi270-cs-gpio=53',
            image_payload=struct.pack('<II', 0x20010000, 0x0c0c0009) + b'\xfe\xe7' + bytes(4096),
            serial_backends=['none', 'none'],
        )
        self.addCleanup(qemu.close)
        gpio, pin = 0x40089000, 1 << 21
        spi = 0x40007000
        qemu.write32(spi, 7 << 16)
        qemu.write32(spi + 4, 2)
        qemu.write32(gpio, pin)
        qemu.write32(gpio + 4, pin)

        def transfer(*data):
            result = bytearray()
            for value in data:
                qemu.write32(spi + 8, value)
                result.append(qemu.read32(spi + 8))
            return bytes(result)

        def transaction(*data):
            qemu.write32(gpio + 0xc, pin)
            try:
                return transfer(*data)
            finally:
                qemu.write32(gpio, pin)

        def read(register, count=1):
            return transaction(register | 0x80, 0, *([0] * count))[2:]

        def motion(mask, *values):
            qemu.qmp('qom-set', {'path': '/machine', 'property': 'imu-motion',
                                  'value': ','.join(str(val) for val in (mask, *values))})

        self.assertEqual(transfer(0x80, 0, 0), b'\xff' * 3)
        self.assertEqual(read(0), b'\x24')
        qemu.write32(spi + 4, 0x82)
        self.assertEqual(transaction(0x80, 0, 0), b'\xff' * 3)
        qemu.write32(spi + 4, 2)

        transaction(0x41, 0)  # accel +/-2 g
        transaction(0x43, 3)  # gyro +/-250 degree/s
        transaction(0x7d, 6)  # enable both channels
        motion(3, 1000, -500, 0, 125000, 0, -62500)
        self.assertEqual(read(3), b'\xd0')
        self.assertEqual(struct.unpack('<6h', read(0x0c, 12)),
                         (16384, -8192, 0, 16384, 0, -8192))
        motion(1, 0, 0, 1000, 125000, 0, -62500)
        self.assertEqual(read(3), b'\x90')
        self.assertEqual(struct.unpack('<6h', read(0x0c, 12)), (0, 0, 16384, 0, 0, 0))
        # Header mode must retain a partly read frame and replay it on the
        # next transfer. The sensor time footer is outside the FIFO length.
        transaction(0x48, 2, 0xd0)
        motion(3, 0, 0, 1000, 125000, 0, -62500)
        qemu.step(40_000_000)
        frame = bytes([0x8c]) + struct.pack('<6h', 16384, 0, -8192, 0, 0, 16384)
        self.assertEqual(read(0x24, 2), bytes([len(frame), 0]))
        self.assertEqual(read(0x26, 4), frame[:4])
        self.assertEqual(read(0x24, 2), bytes([len(frame), 0]))
        sensor_time = read(0x18, 3)
        self.assertEqual(read(0x26, len(frame) + 5), frame + b'\x44' + sensor_time + b'\x80')
        self.assertEqual(read(0x24, 2), bytes(2))
        transaction(0x48, 0, 0xc0)
        self.assertEqual(read(0x26, 3), b'\x00\x80\x00')
        transaction(0x7e, 0xb6)
        self.assertEqual(read(3), b'\x10')
        self.assertEqual(read(0x0c, 12), bytes(12))

    def test_lsm6dso_direct_data_fifo_and_reset(self):
        qemu = QtestMachine(
            os.environ['MIBAND_BEST1502P_QEMU'],
            machine_name='bes1503', machine_options=',imu-model=lsm6dso,imu-cs-gpio=53',
            image_payload=struct.pack('<II', 0x20010000, 0x0c0c0009) + b'\xfe\xe7' + bytes(4096),
            serial_backends=['none', 'none'],
        )
        self.addCleanup(qemu.close)
        gpio, pin, spi = 0x40089000, 1 << 21, 0x40007000
        qemu.write32(spi, 7 << 16)
        qemu.write32(spi + 4, 2)
        qemu.write32(gpio, pin)
        qemu.write32(gpio + 4, pin)

        def transaction(*data):
            qemu.write32(gpio + 0xc, pin)
            rx = bytearray()
            for byte in data:
                qemu.write32(spi + 8, byte)
                rx.append(qemu.read32(spi + 8))
            qemu.write32(gpio, pin)
            return bytes(rx[1:])

        def read(reg, count):
            return transaction(reg | 0x80, *([0] * count))

        self.assertEqual(read(0x0f, 1), b'\x6c')
        transaction(0x10, 0x40, 0x40)
        transaction(0x07, 2, 0, 0x44, 6)
        qemu.qmp('qom-set', {'path': '/machine', 'property': 'imu-motion',
                              'value': '3,610,-305,0,87500,0,-43750'})
        qemu.step(10_000_000)
        accel = struct.pack('<3h', 10000, -5000, 0)
        gyro = struct.pack('<3h', 10000, 0, -5000)
        self.assertEqual(read(0x1e, 1), b'\x03')
        self.assertEqual(read(0x22, 12), gyro + accel)
        self.assertEqual(read(0x3a, 2), b'\x02\x80')
        self.assertEqual(read(0x78, 14), b'\x10' + accel + b'\x08' + gyro)
        qemu.qmp('qom-set', {'path': '/machine', 'property': 'imu-motion',
                              'value': '1,-610,305,0,87500,0,-43750'})
        qemu.step(10_000_000)
        self.assertEqual(read(0x1e, 1), b'\x01')
        self.assertEqual(read(0x22, 12), bytes(6) + struct.pack('<3h', -10000, 5000, 0))
        transaction(0x12, 1)
        self.assertEqual(read(0x0f, 1), b'\x6c')
        self.assertEqual(read(0x3a, 2), bytes(2))
