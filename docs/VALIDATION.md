# Validation scope

The core builds without Studio or product data. `tools/check_project.py` runs
unittest-based offline cases and the runtime ABI tests when `--qemu` is supplied.
Some legacy native/script tests have their own command-line interfaces and are
not counted by that entry point. A skip is not a pass of the skipped behavior.

ABI regression uses an independently generated synthetic guest and board. It
checks real QEMU boot setup, startup immutability, invalid ranges/types, unknown
fields, mismatched bindings and array lengths. UART/DMA/timer/eMMC regressions
use synthetic programs and temporary storage, without commercial firmware.

`tests/guest/config_perf.S` is the deterministic performance workload: 12 million
SRAM read/write and timer MMIO iterations, followed by a real guest semihosting
exit. The before/after comparison uses the same board data, binary guest, TCG
mode, virtual RTC and alternating trials. Product-bearing invocation details
and hashes belong to Studio's validation report rather than this core tree.

Performance evidence currently covers that CPU/memory/MMIO workload. Unchanged
native GPU and storage algorithms are corroborating source evidence, not proof
that every end-to-end workload or supported host has identical performance.

## LSM6DSO virtual time and MTTCG

Run `python3 tests/test_imu_spi_qtest.py /path/to/qemu-system-arm` with an
ARM system build supporting qtest and TCG. The SPI and GPIO accesses go
through the AP controllers. No firmware or Bluetooth hardware is required.

The `lsm6dso` SPI peripheral uses `QEMU_CLOCK_VIRTUAL` for both output data
and FIFO slots. Neither a late timer nor a slow SPI reader resets the sample
phase. The fastest active batching rate sets the slot grid. A slower stream
is quantized to that grid with fractional carry. Slots share one tag counter
and optional timestamp. Changing the grid rate starts a new slot epoch.
The model does not reconstruct host motion that was never delivered.

SPI accesses, changes to host motion and reads of sample counters materialize
elapsed conversions. Only pending INT1 sources need a wakeup. A held watermark
is not pulsed again; reading below it rearms the timer. `timer-wakeups` counts
callbacks, `int1-assertions` counts assertions including pulsed data-ready,
and `samples` counts conversions across both axes groups. These cumulative
QOM counters are not reset by guest register reset. FIFO processing is bounded
by its capacity: stop mode keeps the oldest words, continuous mode the newest.

The MTTCG test runs a synthetic guest with `-accel tcg,thread=multi`. On
POSIX it suspends only the child process across a watermark, then checks the
FIFO against elapsed VM time. QMP stop, unlike a delayed host callback, must
freeze the sample clocks. This tests device timing, not guest OS watchdog
queue integrity or end-to-end operation on an Android device.
