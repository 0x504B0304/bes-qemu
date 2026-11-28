#!/usr/bin/env python3
"""Check the external SysTick period on the qualified BEST1503 boards."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile


BOARDS = ("band9-n66tc", "band9pro-n67", "band10-o66tc")
CTRL, LOAD, VAL = 0xe000e010, 0xe000e014, 0xe000e018
COUNTFLAG = 1 << 16


def check_board(qemu_path, board, ap_image, config_path):
    with subprocess.Popen(
        [qemu_path, "-M", f"bes1503,hardware-config={config_path}",
         "-kernel", ap_image, "-display", "none", "-monitor", "none",
         "-serial", "none", "-serial", "none", "-accel", "qtest",
         "-qtest", "stdio", "-qtest-log", "none"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
    ) as qemu:
        def command(line):
            qemu.stdin.write(line + "\n")
            qemu.stdin.flush()
            reply = qemu.stdout.readline().split()
            if not reply or reply[0] != "OK":
                raise RuntimeError(f"{board}: {line}: unexpected reply {reply!r}")
            return int(reply[1], 0) if len(reply) > 1 else None

        try:
            command(f"writel {LOAD:#x} 15")
            command(f"writel {VAL:#x} 0")
            command(f"writel {CTRL:#x} 1")  # Enable with CLKSOURCE=0.
            command("clock_step 500000")
            assert not command(f"readl {CTRL:#x}") & COUNTFLAG, board
            command("clock_step 510000")
            assert command(f"readl {CTRL:#x}") & COUNTFLAG, board
            print(f"PASS {board}: SysTick REFCLK 16 kHz")
        finally:
            if qemu.poll() is None:
                qemu.terminate()
                try:
                    qemu.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    qemu.kill()
                    qemu.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("qemu", help="path to qemu-system-arm")
    parser.add_argument("ap_image", help="raw BEST1503 vela_ap.bin (not executed)")
    parser.add_argument("profiles", nargs=len(BOARDS), type=Path,
                        help="Studio runtime profile.json for each board")
    args = parser.parse_args()
    configs = {}
    for profile in args.profiles:
        hardware = json.loads(profile.read_text(encoding="utf-8"))["hardware"]
        board = hardware["board"]
        configs[board["id"]] = {"abi": hardware["abi"], "board": board}
    if set(configs) != set(BOARDS):
        parser.error(f"expected board profiles for {', '.join(BOARDS)}")

    with tempfile.TemporaryDirectory() as temp:
        for board in BOARDS:
            config_path = Path(temp) / f"{board}.json"
            config_path.write_text(json.dumps(configs[board]), encoding="utf-8")
            check_board(args.qemu, board, args.ap_image, config_path)


if __name__ == "__main__":
    main()
