"""BEST1502P NOR identification, Q65 writes and P65 compatibility."""
import os
import tempfile
import unittest
from pathlib import Path

from tests.test_best1700_peripherals_qtest import QtestMachine


AP_SPI = 0x40140000
SENSOR_SPI = 0x50160000


@unittest.skipUnless(os.environ.get("MIBAND_BEST1502P_QEMU"), "native QEMU not set")
class Best1502pSpiTest(unittest.TestCase):
    def machine(self, options=""):
        machine = QtestMachine(os.environ["MIBAND_BEST1502P_QEMU"],
                               machine_name="miband-best1502p",
                               machine_options=options,
                               serial_backends=["none", "none"])
        self.addCleanup(machine.close)
        return machine

    @staticmethod
    def read_id(machine, base, mode, nibbles, length):
        machine.write32(base + 0x14, mode)
        machine.write32(base, (nibbles << 12) | 0x19f)
        return bytes(machine.read32(base + 0x10) for _ in range(length))

    def test_p65_crown_spi_samples_keep_direction_on_reversal(self):
        machine = self.machine(",p65-spi-crown=1,display-width=432,display-height=514")
        gpio, ssp = 0x40089000, 0x40007000
        cs = 1 << (53 - 32)
        machine.write32(gpio, cs)
        machine.write32(gpio + 4, cs)
        machine.write32(ssp + 4, 2)

        def transaction(command, data=0):
            machine.write32(gpio + 0x0C, cs)
            machine.write32(ssp + 8, command)
            machine.read32(ssp + 8)
            machine.write32(ssp + 8, data)
            result = machine.read32(ssp + 8)
            machine.write32(gpio, cs)
            return result

        self.assertEqual(transaction(0), 0x35)
        transaction(0x83, 0x1D)
        self.assertEqual(transaction(3), 0x1C)
        machine.write32(ssp + 8, 0)
        self.assertEqual(machine.read32(ssp + 8), 0xFF)

        for steps in (1, -1, 3, -3):
            machine.qmp("qom-set", {"path": "/machine", "property": "crown-steps",
                                    "value": steps})
        for step in (1, -1, 3, -3):
            for _ in range(2 * abs(step)):
                machine.step(30_000_000)
                self.assertEqual(transaction(2), 0x80)
                self.assertEqual((transaction(6), transaction(8)), (0, 0))
                axis = bytes((transaction(7), transaction(9)))
                motion = int.from_bytes(axis, "little", signed=True)
                self.assertTrue(0 < abs(motion) <= 220)
                self.assertEqual(motion > 0, step > 0)
                self.assertEqual(transaction(2), 0)
        self.assertEqual(machine.qmp("qom-get", {"path": "/machine",
                                               "property": "crown-pending"}), 0)

    def test_p65_dual_die_default(self):
        machine = self.machine()
        self.assertEqual(self.read_id(machine, AP_SPI, 0x84000, 12, 6),
                         bytes.fromhex("cc8866001188"))
        self.assertEqual(self.read_id(machine, SENSOR_SPI, 0, 6, 3), bytes(3))

    def test_q65_calibration_and_independent_sensor_flash(self):
        with tempfile.TemporaryDirectory() as scratch:
            sensor = Path(scratch) / "sensor.bin"
            sensor.write_bytes(b"\x1c\xec\x57\xbe")
            machine = self.machine(f",nor-jedec-id=0xc86017,sensor-image={sensor}")
            for delay in range(8):
                with self.subTest(delay=delay):
                    self.assertEqual(self.read_id(machine, AP_SPI,
                                                  0x20000 | (delay << 12), 12, 6),
                                     bytes.fromhex("cc8866001177"))
            self.assertEqual(self.read_id(machine, SENSOR_SPI, 0x84000, 6, 3),
                             bytes.fromhex("c86017"))
            machine.write32(SENSOR_SPI + 0x08, 0)
            machine.write32(SENSOR_SPI, 0x03)
            data = bytes(machine.read32(SENSOR_SPI + 0x10) for _ in range(5))
            self.assertEqual(data, b"\x1c\xec\x57\xbe\xff")
            machine.close()

    @staticmethod
    def program(machine, address, payload, prefill=0):
        machine.write32(AP_SPI + 0x04, len(payload) << 12)
        for byte in payload[:prefill]:
            machine.command(f"writeb {AP_SPI + 0x08:#x} {byte:#x}")
        machine.write32(AP_SPI, 0x06)
        machine.write32(AP_SPI, (address << 8) | 0x32)
        for byte in payload[prefill:]:
            machine.command(f"writeb {AP_SPI + 0x08:#x} {byte:#x}")

    def test_q65_dual_die_write_and_sector_erase(self):
        machine = self.machine(",nor-jedec-id=0xc86017")
        address = 0xfc0000
        aliases = (0x0c000000, 0x28000000, 0x2c000000)
        payload = b"\x12\x34\x56\x78" + bytes(508)
        self.program(machine, address, payload, prefill=4)
        for base in aliases:
            self.assertEqual(machine.read(base + address, 512), payload)
        self.program(machine, address, b"\xff\x00\xff\xff")
        self.assertEqual(machine.read(aliases[0] + address, 4), b"\x12\x00\x56\x78")
        self.program(machine, address + 0x2000, b"\x42")
        machine.write32(AP_SPI, (address << 8) | 0x20)
        self.assertEqual(machine.read(aliases[0] + address, 1), b"\x12")
        machine.write32(AP_SPI, 0x06)
        machine.write32(AP_SPI, ((address + 0x1000) << 8) | 0x20)
        self.assertEqual(machine.read(aliases[0] + address, 512), b"\xff" * 512)
        self.assertEqual(machine.read(aliases[0] + address + 0x2000, 1), b"\x42")

    def test_q65_nor_journal_replays_program_and_erase(self):
        with tempfile.TemporaryDirectory() as scratch:
            directory = Path(scratch)
            resource = directory / "nand.bin"
            resource.write_bytes(b"-rom1fs-" + b"\xff" * 2040)
            journal = directory / "flash.mbs"
            options = (f",nor-jedec-id=0xc86017,resource-image={resource},"
                       f"flash-state={journal},nand-id=0xc8f4c8,nand-page-size=2048,"
                       "nand-spare-size=64,nand-page-count=262144,nand-pages-per-block=64")
            address = 0xfc0000
            xip = 0x0c000000 + address
            machine = self.machine(options)
            self.program(machine, address, b"\x11")
            self.program(machine, address + 0x2000, b"\x42")
            machine.close()

            machine = self.machine(options)
            self.assertEqual(machine.read(xip, 1), b"\x11")
            self.assertEqual(machine.read(xip + 0x2000, 1), b"\x42")
            machine.write32(AP_SPI, 0x06)
            machine.write32(AP_SPI, (address << 8) | 0x20)
            machine.close()

            machine = self.machine(options)
            self.assertEqual(machine.read(xip, 1), b"\xff")
            self.assertEqual(machine.read(xip + 0x2000, 1), b"\x42")
            machine.close()

    def test_p65_keeps_read_only_guest_nor(self):
        machine = self.machine()
        address = 0xfc0000
        self.program(machine, address, b"\x12\x34\x56\x78", prefill=4)
        self.assertEqual(machine.read(0x0c000000 + address, 4), b"\xff" * 4)
