#!/usr/bin/env python3
"""IMU parts on the BEST1503 AP SPI0 bus (and the QMC6308 magnetometer on I2C5), driven through real controller
registers: chip-select isolation (CR1[10:7]), LSM6DSO ID/FIFO/INT1 and the
BMI220 config handshake, header FIFO and sensortime frame. Host motion is
injected through the QOM "motion" property on a QMP socket.

Usage: test_imu_spi_qtest.py QEMU   (runs on Windows and POSIX)
"""
import argparse
import json
import signal
import socket
import struct
import subprocess
import tempfile
import time
from pathlib import Path

SPI0 = 0x40007000
CR0, CR1, DATA = SPI0, SPI0 + 4, SPI0 + 8
GPIO2 = 0x4008a000                      # pins 64..95
GPIO_COMMON_ENABLE2 = 0x40085080 + 8
G = 9.80665
LSM = ('lsm6dso,id=board-imu,bus=miband-ap-spi0,'
       'irq-target=/machine/gpio,irq-pin=71')


class Machine:
    def __init__(self, qemu, device, accel='qtest'):
        self.dir = tempfile.TemporaryDirectory()
        image = Path(self.dir.name) / 'synthetic-ap.bin'
        image.write_bytes(struct.pack('<II', 0x20010000, 0x0c0c0009) + b'\xfe\xe7' + bytes(4096))
        with socket.socket() as probe:
            probe.bind(('127.0.0.1', 0))
            port = probe.getsockname()[1]
        self.proc = subprocess.Popen(
            [qemu, '-M', 'bes1503', '-kernel', str(image), '-display', 'none',
             '-monitor', 'none', '-accel', accel, '-qtest', 'stdio',
             '-serial', 'none', '-serial', 'none',
             '-qmp', f'tcp:127.0.0.1:{port},server=on,wait=off',
             '-device', device],
            # The qtest protocol log goes to stderr; an unread pipe would block QEMU.
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        if accel == 'qtest':
            self.cmd('clock_step 0')
        else:
            self.read32(CR0)
        self.qmp_sock = socket.create_connection(('127.0.0.1', port), timeout=10)
        self.qmp_file = self.qmp_sock.makefile('rwb')
        json.loads(self.qmp_file.readline())
        self.qmp('qmp_capabilities')

    def cmd(self, line):
        self.proc.stdin.write(line + '\n')
        self.proc.stdin.flush()
        while True:
            reply = self.proc.stdout.readline()
            if not reply:
                raise RuntimeError(f'QEMU exited during {line!r}')
            if not reply.startswith('IRQ'):
                break
        assert reply.startswith('OK'), (line, reply)
        return reply[2:].strip()

    def qmp(self, execute, arguments=None):
        message = {'execute': execute}
        if arguments:
            message['arguments'] = arguments
        self.qmp_file.write(json.dumps(message).encode() + b'\n')
        self.qmp_file.flush()
        while True:
            reply = json.loads(self.qmp_file.readline())
            if 'error' in reply:
                raise RuntimeError(reply['error'])
            if 'return' in reply:
                return reply['return']

    def prop(self, name):
        return self.qmp('qom-get', {'path': '/machine/peripheral/board-imu', 'property': name})

    def motion(self, text):
        self.qmp('qom-set', {'path': '/machine/peripheral/board-imu',
                             'property': 'motion', 'value': text})

    def write32(self, addr, value):
        self.cmd(f'writel {addr:#x} {value:#x}')

    def read32(self, addr):
        return int(self.cmd(f'readl {addr:#x}'), 16)

    def step_ms(self, ms):
        self.cmd(f'clock_step {ms * 1_000_000}')

    def transaction(self, tx, select=0, after_first=None):
        """One CR1-framed transfer on SPI0; returns the received bytes."""
        self.write32(CR0, 0x00070100)                    # 8-bit frames
        self.write32(CR1, 0x02 | (select << 7))
        rx = []
        for byte in tx:
            self.write32(DATA, byte)
            rx.append(self.read32(DATA) & 0xff)
            if len(rx) == 2 and after_first:
                after_first()
        self.write32(CR1, select << 7)
        return rx

    def close(self):
        self.qmp_file.close()
        self.qmp_sock.close()
        self.proc.kill()
        self.proc.wait()
        self.dir.cleanup()


def enable_gpio_irq(m, pin):
    bit = 1 << (pin - 64)
    m.write32(GPIO_COMMON_ENABLE2, bit)
    m.write32(GPIO2 + 0x1c, bit)


def gpio_pending(m, pin):
    return bool(m.read32(GPIO2 + 0x44) & (1 << (pin - 64)))


def test_lsm6dso(qemu):
    m = Machine(qemu, LSM)
    try:
        reg = lambda r: m.transaction([0x80 | r, 0])[1]
        put = lambda r, v: m.transaction([r, v])
        assert reg(0x0f) == 0x6c, 'WHO_AM_I'
        assert reg(0x12) == 0x04, 'CTRL3_C IF_INC default'
        # Select 1 is the PPG on Band 9: idle-high MISO, IMU untouched.
        assert m.transaction([0x8f, 0], select=1) == [0xff, 0xff]
        m.transaction([0x10, 0x55], select=1)
        assert reg(0x10) == 0x00, 'select-1 write must not reach the IMU'

        enable_gpio_irq(m, 71)
        m.motion(f'{0.5 * G} 0 {G} 0 0 0')
        put(0x07, 4)                     # watermark: 4 words
        put(0x0d, 0x08)                  # INT1_FIFO_TH
        put(0x09, 0x04)                  # BDR_XL 104 Hz
        put(0x0a, 0x06)                  # continuous mode
        put(0x10, 0x40)                  # ODR_XL 104 Hz, +-2 g
        assert m.prop('accel-odr-mhz') == 104000
        assert not gpio_pending(m, 71)
        m.step_ms(30)                    # ~3 samples: below watermark
        assert not gpio_pending(m, 71)
        m.step_ms(30)
        status1, status2 = m.transaction([0xba, 0, 0])[1:]
        level = status1 | (status2 & 3) << 8
        assert level >= 4 and status2 & 0x80, (level, hex(status2))
        assert gpio_pending(m, 71), 'FIFO watermark must reach GPIO71'

        # Two words in one burst: Z_H rolls back to the tag register.
        burst = m.transaction([0xf8] + [0] * 14)[1:]
        for word in (burst[:7], burst[7:]):
            tag = word[0]
            assert tag >> 3 == 0x02, hex(tag)            # accelerometer
            assert bin(tag).count('1') % 2 == 1, 'odd tag parity'
            x, y, z = struct.unpack('<hhh', bytes(word[1:]))
            assert (x, y) == (round(500 / 0.061), 0) and z == round(1000 / 0.061), (x, y, z)
        assert (burst[0] >> 1) & 3 != (burst[7] >> 1) & 3, 'TAG_CNT advances'
        out = struct.unpack('<hhh', bytes(m.transaction([0xa8] + [0] * 6)[1:]))
        assert out == (round(500 / 0.061), 0, round(1000 / 0.061)), out

        put(0x10, 0x00)
        assert m.prop('accel-odr-mhz') == 0
        before = m.prop('samples')
        m.step_ms(50)
        assert m.prop('samples') == before, 'sampling stops with ODR 0'
        put(0x12, 0x05)                  # SW_RESET restores defaults
        assert reg(0x07) == 0 and reg(0x12) == 0x04
    finally:
        m.close()


def fifo(m, count):
    data = bytes(m.transaction([0xf8] + [0] * (7 * count))[1:])
    return [data[i:i + 7] for i in range(0, len(data), 7)]


def test_lsm_batch_clock(qemu):
    """One lazy advance vs frequent SPI polling, including motion changes."""
    def run(poll):
        m = Machine(qemu, LSM)
        try:
            m.transaction([0x19, 0x20])           # timestamp on
            m.transaction([0x09, 0x34, 0x46])     # 104 XL + 52 G + timestamp
            m.transaction([0x10, 0x40, 0x30])
            m.motion(f'0 0 {G} 0 0 0')
            for i in range(40):
                m.step_ms(5)
                if poll:
                    m.transaction([0xba, 0, 0])
                if i == 7:
                    m.motion(f'{G} 0 0 0 0 0')
                if i == 22:
                    m.transaction([0x10, 0x40])   # no ODR phase shift
            assert m.prop('samples') == 30
            assert m.prop('fifo-words') == 50
            words = fifo(m, 50)
            assert m.prop('timer-wakeups') == 0
            return words
        finally:
            m.close()

    words = run(False)
    assert words == run(True), 'batch results depend on guest polling'
    data = iter(words)
    x = []
    for i in range(1, 21):
        ts, xl = next(data), next(data)
        assert ts[0] >> 3 == 4 and xl[0] >> 3 == 2
        assert int.from_bytes(ts[1:5], 'little') == i * 40000 // 104
        x.append(struct.unpack_from('<h', xl, 1)[0])
        slot = [ts, xl]
        if i % 2 == 0:
            gyro = next(data)
            assert gyro[0] >> 3 == 1
            slot.append(gyro)
        assert all(w[0] >> 1 & 3 == (i - 1) % 4 for w in slot)
    assert x[:4] == [0] * 4 and 0 < x[4] < x[5] < x[6] < x[7] < x[8]


def test_lsm_snapshots(qemu):
    m = Machine(qemu, LSM)
    try:
        m.transaction([0x19, 0x20])
        m.step_ms(6)                               # timestamp 240 -> 280
        ts = m.transaction([0xc0, 0, 0, 0, 0], after_first=lambda: m.step_ms(1))
        assert ts[1:] == [240, 0, 0, 0], ts
        assert m.transaction([0xc1, 0])[1] == 1   # fresh CS
        m.transaction([0x42, 0xaa])
        assert m.transaction([0xc0, 0, 0])[1:] == [0, 0]
        m.transaction([0x09, 4, 6])
        m.transaction([0x10, 0x40])
        m.step_ms(2461)                           # 255 words
        def cross_tick():
            m.step_ms(1)
            assert m.prop('samples') == 256        # materialize mid-burst
        status = m.transaction([0xba, 0, 0], after_first=cross_tick)
        assert status[1:] == [255, 0]
        assert m.transaction([0xba, 0, 0])[1:] == [0, 1]
        def change_motion():
            m.motion(f'{G} 0 0 0 0 0')
            m.step_ms(10)
            assert m.prop('samples') == 257
        axes = m.transaction([0xa8] + [0] * 6, after_first=change_motion)[1:]
        assert struct.unpack('<hhh', bytes(axes)) == (0, 0, round(1000 / 0.061))
        assert m.transaction([0x9e, 0])[1] & 1, 'lost new DRDY'
        m.transaction([0x0a, 0])
        assert m.transaction([0xba, 0, 0])[1:] == [0, 0]
    finally:
        m.close()


def test_lsm_irq_clock(qemu):
    m = Machine(qemu, LSM)
    try:
        enable_gpio_irq(m, 71)
        m.transaction([0x07, 5, 0, 2, 6])         # Band 10: five 26 Hz words
        m.transaction([0x0d, 8])
        m.transaction([0x10, 0x20])
        m.step_ms(192)
        assert not gpio_pending(m, 71)
        m.step_ms(1)
        assert gpio_pending(m, 71)
        m.step_ms(807)
        assert m.prop('timer-wakeups') == m.prop('int1-assertions') == 1
        assert m.prop('samples') == 26
        fifo(m, 26)
        m.step_ms(193)
        assert m.prop('timer-wakeups') == m.prop('int1-assertions') == 2
        m.transaction([0x12, 5])
        m.step_ms(500)
        assert m.prop('timer-wakeups') == 2
        m.transaction([0x0b, 0x80])                # pulsed DRDY, both sensors
        m.transaction([0x0d, 3])
        m.transaction([0x10, 0x20, 0x20])
        m.step_ms(1000)
        assert m.prop('int1-assertions') == 2 + 26
    finally:
        m.close()


def test_lsm_long_stall(qemu):
    """No interrupt routed: the next read accounts for a minute in one pass."""
    for mode in (1, 6):
        m = Machine(qemu, LSM)
        try:
            m.transaction([0x19, 0x20])
            m.transaction([0x07, 16, 0x80, 0x0a, 0x40 | mode])
            m.transaction([0x10, 0xa0])
            m.step_ms(60000)
            n = 60 * 6667
            assert m.prop('samples') == n
            assert m.prop('timer-wakeups') == 0
            assert m.prop('fifo-overruns') == 2 * n - 16
            assert m.prop('fifo-words') == (16 if mode == 1 else 2 * n)
            assert m.transaction([0xba, 0, 0])[1:] == [16, 0xe8]
            assert m.transaction([0xbb, 0])[1] == 0xa0
            words = fifo(m, 16)
            first = 1 if mode == 1 else n - 7
            for i, word in enumerate(words[::2], first):
                assert word[0] >> 3 == 4 and word[0] >> 1 & 3 == (i - 1) % 4
                assert int.from_bytes(word[1:5], 'little') == i * 40000 // 6667
        finally:
            m.close()


def test_lsm_fractional_batch(qemu):
    """Skipped slots retain slower BDR and timestamp decimation phases."""
    m = Machine(qemu, LSM)
    try:
        m.transaction([0x19, 0x20])
        m.transaction([0x07, 32, 0x80, 0x12, 0x86])
        m.transaction([0x10, 0x20, 0x20])
        m.step_ms(4000)                           # 104 slots; retain 32 words
        expected = []
        for i in range(1, 105):
            if i % 8 == 1:
                expected.append((4, i))
            expected.append((2, i))
            if i * 25 // 52 != (i - 1) * 25 // 52:
                expected.append((1, i))           # 12.5 Hz, not 13 Hz
        assert m.prop('fifo-words') == len(expected) == 167
        assert m.prop('fifo-overruns') == 135
        for w, (tag, tick) in zip(fifo(m, 32), expected[-32:]):
            assert w[0] >> 3 == tag and w[0] >> 1 & 3 == (tick - 1) % 4
            if tag == 4:
                assert int.from_bytes(w[1:5], 'little') == tick * 40000 // 26
        m.transaction([0x0a, 0])                  # bypass, then restart
        m.step_ms(1000)
        m.transaction([0x0a, 0x86])
        m.step_ms(39)
        ts, xl = fifo(m, 2)
        assert ts[0] >> 1 == 4 << 2 and xl[0] >> 1 == 2 << 2
        assert int.from_bytes(ts[1:5], 'little') == 200000 + 40000 // 26
    finally:
        m.close()


def test_lsm_mttcg(qemu):
    """Use a real TCG vCPU and a stopped VM, not qtest virtual clock warping."""
    m = Machine(qemu, LSM, 'tcg,thread=multi')
    try:
        m.qmp('stop')
        m.transaction([0x19, 0x20])
        m.transaction([0x07, 10, 0, 2, 0x46])
        m.transaction([0x0d, 8])
        m.transaction([0x42, 0xaa])
        m.transaction([0x10, 0x20])
        start = m.prop('virtual-ns')
        m.qmp('cont')
        if hasattr(signal, 'SIGSTOP'):
            # Stall the host, not the VM clock, across the first watermark.
            time.sleep(0.02)
            m.proc.send_signal(signal.SIGSTOP)
            try:
                time.sleep(0.46)
            finally:
                m.proc.send_signal(signal.SIGCONT)
            time.sleep(0.07)
        else:
            time.sleep(0.55)
        m.qmp('stop')
        elapsed = m.prop('virtual-ns') - start
        count = elapsed * 26 // 1_000_000_000
        assert 5 <= count <= 256, elapsed
        assert m.prop('samples') == count and m.prop('fifo-words') == 2 * count
        assert m.prop('timer-wakeups') == m.prop('int1-assertions') == 1
        ts = fifo(m, 2 * count)[::2]
        assert [int.from_bytes(w[1:5], 'little') for w in ts] == [
            i * 40000 // 26 for i in range(1, count + 1)]
        assert m.prop('virtual-ns') == start + elapsed
    finally:
        m.close()


def test_bmi220(qemu):
    m = Machine(qemu, 'bmi220,id=board-imu,bus=miband-ap-spi0,'
                      'irq-target=/machine/gpio,irq-pin=72')
    try:
        reg = lambda r: m.transaction([0x80 | r, 0, 0])[2]  # dummy byte
        put = lambda r, *v: m.transaction([r, *v])
        assert reg(0x00) == 0x26, 'BMI220 CHIP_ID'
        put(0x7e, 0xb6)                  # soft reset
        assert reg(0x21) & 0x0f == 0, 'not initialised before config load'
        put(0x7c, 0x00)
        put(0x59, 0x00)
        put(0x5b, 0x00, 0x00)
        put(0x5e, *range(64))            # INIT_DATA does not auto-increment
        put(0x59, 0x01)
        assert reg(0x21) & 0x0f == 0x01, 'INTERNAL_STATUS init_ok'
        assert m.prop('init-bytes') == 64
        assert reg(0x59) == 0x01, 'registers after INIT_DATA untouched'

        enable_gpio_irq(m, 72)
        m.motion(f'{0.5 * G} 0 {G} 0 0 0')
        put(0x41, 0x00)                  # +-2 g
        put(0x40, 0xa8)                  # 100 Hz
        put(0x49, 0x50)                  # header mode, accelerometer
        put(0x46, 28, 0)                 # watermark 28 bytes = 4 frames
        put(0x58, 0x02)                  # fwm -> INT1
        put(0x53, 0x0a)                  # INT1 output, active high
        put(0x7d, 0x04)                  # ACC on
        assert m.prop('accel-odr-mhz') == 100000
        m.step_ms(25)
        assert not gpio_pending(m, 72)
        m.step_ms(30)
        length = m.transaction([0xa4, 0, 0, 0])[2:]
        length = length[0] | length[1] << 8
        assert length >= 28 and length % 7 == 0, length
        assert gpio_pending(m, 72), 'FIFO watermark must reach GPIO72'
        data = m.transaction([0xa6, 0] + [0] * (length + 4))[2:]
        frames = [data[i:i + 7] for i in range(0, length, 7)]
        for frame in frames:
            assert frame[0] == 0x84, hex(frame[0])       # accelerometer frame
            x, y, z = struct.unpack('<hhh', bytes(frame[1:]))
            assert (x, y, z) == (8192, 0, 16384), (x, y, z)
        assert data[length] == 0x44, 'sensortime frame after reading empty'
        assert m.transaction([0xa4, 0, 0, 0])[2:] == [0, 0]
        assert m.transaction([0xa6, 0, 0])[2] == 0x80, 'empty FIFO reads 0x80'
    finally:
        m.close()


def test_qmc6308(qemu):
    """QMC6308 behind the AP I2C5 controller at 0x2c (Band 10 wiring)."""
    base = 0x40063000
    m = Machine(qemu, 'qmc6308,id=board-imu,bus=miband-ap-i2c5,address=0x2c')
    try:
        m.write32(base + 4, 0x2c)                         # IC_TAR
        m.write32(base + 0x6c, 1)                         # IC_ENABLE

        def transfer(*commands):
            for command in commands:
                m.write32(base + 0x10, command)
                m.step_ms(1)
            assert m.read32(base + 0x80) == 0, 'TX abort'

        def read(reg, count):
            transfer(reg, *([0x500] + [0x100] * (count - 2) + [0x300] if count > 1 else [0x700]))
            return [m.read32(base + 0x10) & 0xff for _ in range(count)]

        assert read(0x00, 1) == [0x80], 'CHIP_ID'
        assert read(0x09, 1) == [0], 'suspended part has no data'
        m.qmp('qom-set', {'path': '/machine/peripheral/board-imu', 'property': 'field',
                          'value': '20 -30 -45'})
        transfer(0x0b, 0x208)                            # range +-8 G (3750 LSB/G)
        transfer(0x0a, 0x205)                            # normal mode, 50 Hz
        assert m.prop('odr-mhz') == 50000
        m.step_ms(25)
        status, *data = read(0x09, 1) + read(0x01, 6)
        assert status & 1, 'DRDY after one period'
        assert struct.unpack('<hhh', bytes(data)) == (750, -1125, -1688), data
        assert read(0x09, 1)[0] & 1 == 0, 'reading data clears DRDY'
        transfer(0x0b, 0x280)                            # soft reset
        assert read(0x0a, 1) == [0] and m.prop('odr-mhz') == 0
    finally:
        m.close()


def test_motion_interpolation(qemu):
    """Host updates are interpolated on the guest clock, one interval late."""
    m = Machine(qemu, 'lsm6dso,id=board-imu,bus=miband-ap-spi0')
    try:
        put = lambda r, v: m.transaction([r, v])
        out_x = lambda: struct.unpack('<h', bytes(m.transaction([0xa8, 0, 0])[1:]))[0]
        put(0x10, 0x40)                                   # 104 Hz, +-2 g
        m.motion(f'0 0 {G} 0 0 0')
        m.step_ms(40)
        m.motion(f'{G} 0 {G} 0 0 0')                      # 40 ms after the first
        full = round(1000 / 0.061)
        m.step_ms(20)
        assert 0 < out_x() < full, 'midway between updates'
        m.step_ms(40)
        assert out_x() == full, 'settles on the latest update'
        m.step_ms(500)
        m.motion(f'{-G} 0 {G} 0 0 0')                     # after a >100 ms gap
        m.step_ms(15)
        assert out_x() == -full, 'long gaps are steps, not ramps'
    finally:
        m.close()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('qemu')
    a = p.parse_args()
    for test in (test_lsm6dso, test_lsm_batch_clock, test_lsm_snapshots,
                 test_lsm_irq_clock, test_lsm_long_stall,
                 test_lsm_fractional_batch, test_lsm_mttcg,
                 test_bmi220, test_qmc6308, test_motion_interpolation):
        test(a.qemu)
        print(f'{test.__name__}: ok')


if __name__ == '__main__':
    main()
