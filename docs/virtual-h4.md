# Virtual H4 controller pair

The `virtual-h4` backend connects a guest Bluetooth host and a local host stack in software. It needs no ESP32, Bluetooth adapter, serial broker or host driver changes. The default backend is unchanged.

## Configuration

Add `bt-backend=virtual-h4:02:11:22:33:44:55` to the machine properties. Supply a distinct device MAC per instance. Use the existing guest HCI mailbox and firmware startup settings for the board. BEST1700 additionally needs its firmware-specific `bt-mailbox` routing. On BEST1502X only, this backend provides register storage at `0xd0340000` for the auxiliary BT bank. Physical RF power-up and calibration are outside the model.

QEMU opens one TCP listener on `127.0.0.1` with an OS-assigned port. To listen elsewhere, append `@<host>:<port>` to the MAC, for example `virtual-h4:02:11:22:33:44:55@0.0.0.0:4950` or `virtual-h4:02:11:22:33:44:55@[::]:0`. The host must be a numeric IPv4 address or a bracketed IPv6 address without a zone. Port `0` lets the OS choose. `::` also accepts IPv4 where the host allows dual-stack sockets. An invalid address stops QEMU at startup. A port that is already in use stops QEMU with `virtual H4 listener <host>:<port>: ...` on stderr. Use QMP after startup to query the chardev and to disconnect the current peer without terminating QEMU. `addr` reports the bound host and the actual port.

```json
{"execute":"qom-get","arguments":{"path":"/chardevs/bes-virtual-h4","property":"addr"}}
{"execute":"qom-get","arguments":{"path":"/chardevs/bes-virtual-h4","property":"connected"}}
{"execute":"qom-set","arguments":{"path":"/chardevs/bes-virtual-h4","property":"disconnect-peer","value":true}}
```

The external host exchanges raw H4 command and ACL packets and receives H4 events and ACL. The host supplies L2CAP, SDP, RFCOMM and any application protocol. The `connected` flag reports only TCP attachment. A reconnect resets the peer host. Invalid packet types, oversized frames and incomplete socket writes close the peer. Backpressure on the guest mailbox pauses fragment delivery until the guest drains it.

Use only on a trusted host and network. Other local processes can access the unauthenticated listener, and with a non-loopback listen address so can every host that reaches the port. The model implements BR/EDR inquiry, paging, pairing events, ACL forwarding and a subset of LE advertising. Link encryption is simulated with state flags. ACL data travels unchanged over TCP. Do not expose the port to untrusted networks or use production credentials.

## Build and test

Use the normal QEMU 8.2 integration and ARM build from the repository README. `qemu/machine/sources.json` lists the sources installed by `tools/integrate_qemu.py`. Set `MIBAND_BEST1700_QEMU` to the resulting `qemu-system-arm` binary and run `python -m unittest tests.test_virtual_h4_qtest tests.test_best1700_hci_router_qtest`. The tests use a mailbox and real loopback sockets, including fragmented input, per-instance isolation, discovery, bidirectional ACL, backpressure and reconnection. They also cover listen-address parsing, a wildcard listener with a fixed port, IPv6 loopback and a port that is already in use. No retail firmware is needed for these tests.

For a running Studio guest, wait until startup completes and the H4 endpoint is idle. Use the port and virtual MAC displayed by Studio, for example `python tools/check_virtual_h4.py 54321 02:11:22:33:44:55`. This opt-in diagnostic connects only to loopback, checks the peer controller identity, opens a BR/EDR link and L2CAP PSM 1, queries SDP for UUID 0x1101, then closes the socket. It expects short, unfragmented SDP replies. No AuthKey is needed. It does not exercise application authentication or file transfer.

## Source and license

`qemu/bridges/bluetooth/virtual/` includes adaptations of [AstralSightStudios/qemu-miwear at ceac001066440c7ed1a4ff71b6e0923bc352cfbd](https://github.com/AstralSightStudios/qemu-miwear/tree/ceac001066440c7ed1a4ff71b6e0923bc352cfbd) under GPL-2.0-or-later.

| Local file | Origin and modifications |
| --- | --- |
| `bes_btss_link.c` | `hw/misc/bes_btss_link.c`, adapted for QEMU 8.2 chardev I/O, queue limits and teardown |
| `bes_btss_hci.c` | Controller subset of `hw/misc/bes_btss.c`, with BES wake command handling |
| `bes_btss_int.h` | `hw/misc/bes_btss_int.h` and `include/hw/misc/bes_btss.h`, with local state and transport interfaces |
| `bes_radio.c` | New adapter for the existing BES mailbox bridge, timers, QOM and per-process socket |

Keep the upstream notices and modification notices with these files. When distributing QEMU binaries, include the applicable GPL terms and provide corresponding source including this integration, the selected QEMU base, patches, headers, generators and build scripts. See [licensing boundaries](LICENSING_BOUNDARIES.md). No external companion application is linked into this controller.
