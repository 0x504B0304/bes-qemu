"""SYS CMU WAKEUP_CLK_CFG reports LPU completion so the AP can reach WFI.

The BES sleep entry refuses to sleep while hal_cmu_lpu_busy() holds:
(AUTO_SWITCH26 && !STATUS_26M) || (AUTO_SWITCHPLL && !STATUS_PLL).
Stored as plain RAM, STATUS_26M stayed clear and the AP idle task spun.
"""
import os
import unittest

from tests.test_best1700_peripherals_qtest import QtestMachine

CFG = 0x4000008c
AUTO_SWITCH26, AUTO_SWITCHPLL = 1 << 5, 1 << 6
STATUS_26M, STATUS_PLL = 1 << 7, 1 << 8
TICK_NS = 31250


@unittest.skipUnless(os.environ.get('MIBAND_BEST1700_QEMU'), 'QEMU required')
class Best1700LpuTests(unittest.TestCase):
    def setUp(self):
        self.q = QtestMachine(os.environ['MIBAND_BEST1700_QEMU'])
        self.addCleanup(self.q.close)

    def busy(self, value):
        return bool((value & AUTO_SWITCH26 and not value & STATUS_26M) or
                    (value & AUTO_SWITCHPLL and not value & STATUS_PLL))

    def test_26m_switch_is_complete_and_status_is_read_only(self):
        q = self.q
        q.write32(CFG, AUTO_SWITCH26 | STATUS_PLL)      # firmware rewrites the config
        value = q.read32(CFG)
        self.assertEqual(value, AUTO_SWITCH26 | STATUS_26M)
        self.assertFalse(self.busy(value))
        q.write32(CFG, 0)
        self.assertEqual(q.read32(CFG) & ~STATUS_26M, 0)

    def test_pll_status_follows_the_programmed_wait(self):
        q = self.q
        q.write32(CFG, AUTO_SWITCH26 | AUTO_SWITCHPLL | 5)
        self.assertTrue(self.busy(q.read32(CFG)))
        q.step(5 * TICK_NS - 1000)
        self.assertTrue(self.busy(q.read32(CFG)))
        q.step(2000)
        value = q.read32(CFG)
        self.assertEqual(value & (STATUS_26M | STATUS_PLL), STATUS_26M | STATUS_PLL)
        self.assertFalse(self.busy(value))
        # Rewriting the same configuration keeps the completed switch.
        q.write32(CFG, AUTO_SWITCH26 | AUTO_SWITCHPLL | 5)
        self.assertFalse(self.busy(q.read32(CFG)))
        # Disabling the automatic PLL switch drops its status.
        q.write32(CFG, AUTO_SWITCH26)
        self.assertEqual(q.read32(CFG) & STATUS_PLL, 0)


if __name__ == '__main__':
    unittest.main()
