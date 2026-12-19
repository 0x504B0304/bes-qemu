# CW221X-compatible fuel gauge

This limited I2C slave follows the firmware's fuel-gauge transactions. The
board chooses its bus/address and a static battery scenario in millivolts,
integer percent and tenths of a degree Celsius. The Configurable candidate uses
I2C0/address `64h`; the firmware also contains an OM70X0X alternative at `38h`.
Physical part identification is still unconfirmed.

| Register | Implemented behavior |
| --- | --- |
| `00h` | Chip ID `A0h` (CW2217/CW2218); the OS4 `cw2218` driver requires it |
| `02h–03h` | Big-endian voltage; guest converts `raw * 5 / 16` to mV |
| `04h–05h` | Big-endian capacity; `raw / 256` is percent; `FFFFh` while the first estimate is pending |
| `06h` | Temperature; `raw * 5 - 400` is 0.1 C |
| `08h` | Mode `30h` restart, `F0h` sleep, `00h` active; voltage/SOC report only when active |
| `0Ah` | Retained GPIO configuration; pins are not modeled |
| `0Bh` | Retained SOC alert configuration; bit 7 is the host's profile-updated marker (does not gate conversion) |
| `0Ch–0Dh` | Retained TEMP_MAX/TEMP_MIN alert thresholds (simulation default `FFh`); alert pin not modeled |
| `0Eh–0Fh` | Zero current for the static environment |
| `10h–5Fh` | Guest-written battery profile, retained over sleep/active |
| `A4h–A5h` | Cycle count from profile `50h–51h`; guest divides by 16 |
| `A6h` | SOH from profile `52h` |
| `A7h` | Ready bits `0Ch` when active and the first SOC estimate is available |

The one-byte selector is retained across repeated START and STOP, and reads
or writes advance it. On device reset the profile is empty, SOH starts at
100 and mode is sleep. These are explicit simulation defaults, not a claimed
physical reset table. The guest uploads its own profile and starts conversion;
there is no copied firmware battery table in the model. Voltage reports as soon
as the gauge is active. The first SOC estimate after reset or a `30h` restart
becomes available `soc-init-ms` (default 500) of virtual time after the mode
goes active; until then SOC reads `FFFFh` and `A7h` reads `00h`. Sleep and wake
without a restart keep the estimate. The OS4 `cw2218` driver waits for exactly
this pending state (voltage non-zero, SOC `FFh`) within about 6 s and then for
SOC <= 100 within about 7 s; the 3.x driver polls `A7h` for up to 5 s.
Measurements are otherwise fixed; chemistry, aging and alert interrupts are not
modeled.

Unimplemented reads, including the firmware-version byte `ABh`, report a
diagnostic and return `FFh`. Unknown writes
and unsupported mode values NACK. Measurement writes cannot change the
configured environment. Firmware register-dump reads of reserved addresses
also return `FFh` with a diagnostic.

The driver creates `/dev/charge/batt_gauge` itself. Its capacity callback first
opens `/dev/charge/batt_charger`, so the companion charger must also initialize.
The startup low-power guard reads voltage (`BATIOC 0E04h`), capacity (`0E07h`),
temperature (`0E0Ah`) and current (`0E05h`). Capacity greater than 1 percent
permits normal startup. No device nodes, battery cache or return values are
patched by the model.
