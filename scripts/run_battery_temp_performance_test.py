#!/usr/bin/env python3
"""
BLE helper for TEST_BATTERY_TEMPERATURE_PERFORMANCE firmware.

Prerequisites
-------------
1. Flash TEST_BATTERY_TEMPERATURE_PERFORMANCE (custom partitions.csv with SPIFFS).
2. Power the board from the battery under test; connect the heater harness.
3. For a freezer run, leave ``auto_start`` enabled (default). The ESP logs to SPIFFS.
4. After the run, bring the device back in radio range and run ``download``.
5. Reflash production ``toilet_kat_change`` firmware when testing is complete.

Bench checklist (USB serial optional)
-------------------------------------
- Boot banner shows ``TEST_BATTERY_TEMPERATURE_PERFORMANCE``.
- Within one cycle, serial shows ``BATT_TEMP_PERF,...`` and SPIFFS row appended.
- Heater thermistor peak rise stays near ``therm_max_rise_c`` across several cycles.
- ``python run_battery_temp_performance_test.py status`` reports increasing ``cycles``.

Install: pip install bleak
"""

from __future__ import annotations

import argparse
import asyncio
import base64
import re
import sys
import time
from datetime import datetime
from pathlib import Path
from typing import Optional

SERVICE_UUID = "5636340f-afc7-47b1-b0a8-15bc9d7d29a5"
SERIAL_CHARACTERISTIC_UUID = "c327b077-560f-46a1-8f35-b4ab0332fea1"
DEFAULT_NAME = "ESP32 Toilet"
# Must match CSV_CHUNK_SIZE in TEST_BATTERY_TEMPERATURE_PERFORMANCE.ino
CSV_CHUNK_RAW_BYTES = 120


def repo_root() -> Path:
    return Path(__file__).resolve().parent.parent


async def find_device(name: str, address: Optional[str], timeout: float) -> str:
    from bleak import BleakScanner

    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        devices = await BleakScanner.discover(timeout=3.0)
        if address:
            for d in devices:
                if d.address.lower() == address.lower():
                    return d.address
        else:
            for d in devices:
                if d.name and name.lower() in d.name.lower():
                    return d.address
        await asyncio.sleep(1.0)
    raise TimeoutError(f"BLE device not found (name={name!r}, address={address})")


class BattTempPerfClient:
    def __init__(self) -> None:
        self.client = None
        self.lines: asyncio.Queue[str] = asyncio.Queue()
        self._notify_buf = ""

    def _on_notify(self, _handle: int, data: bytearray) -> None:
        text = data.decode("utf-8", errors="replace")
        self._notify_buf += text
        while "\n" in self._notify_buf:
            line, self._notify_buf = self._notify_buf.split("\n", 1)
            line = line.strip("\r")
            if line:
                self.lines.put_nowait(line)

    async def connect(self, address: str) -> None:
        from bleak import BleakClient

        self.client = BleakClient(address)
        await self.client.connect()
        await self.client.start_notify(SERIAL_CHARACTERISTIC_UUID, self._on_notify)

    async def disconnect(self) -> None:
        if self.client and self.client.is_connected:
            await self.client.disconnect()

    async def send_command(self, command: str, timeout_s: float = 8.0) -> str:
        if not self.client or not self.client.is_connected:
            raise RuntimeError("not connected")
        while not self.lines.empty():
            self.lines.get_nowait()
        await self.client.write_gatt_char(
            SERIAL_CHARACTERISTIC_UUID, (command.strip() + "\n").encode("utf-8")
        )
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            try:
                line = await asyncio.wait_for(self.lines.get(), timeout=0.25)
            except asyncio.TimeoutError:
                continue
            if line.startswith("BATT_TEMP_PERF_ACK:") or line.startswith("BATT_TEMP_PERF_ERR:"):
                return line
            if line.startswith("BATT_TEMP_PERF_STATUS:"):
                return line
            if line.startswith("CSV_CHUNK:") or line == "CSV_END" or line.startswith("CSV_ERR:"):
                return line
        raise TimeoutError(f"No response for command {command!r}")

    async def _wait_csv_line(self, timeout_s: float) -> str:
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            try:
                line = await asyncio.wait_for(self.lines.get(), timeout=0.25)
            except asyncio.TimeoutError:
                continue
            if line.startswith("CSV_CHUNK:") or line == "CSV_END" or line.startswith("CSV_ERR:"):
                return line
        raise TimeoutError("Timed out waiting for CSV_CHUNK")

    def _drain_notify_queue(self) -> None:
        while not self.lines.empty():
            self.lines.get_nowait()

    def _decode_csv_chunk_payload(self, raw_len: int, payload: str) -> str:
        """Firmware sends base64 (no embedded newlines). Older builds sent raw bytes."""
        try:
            decoded = base64.b64decode(payload, validate=True)
        except Exception:
            return payload
        if len(decoded) == raw_len:
            return decoded.decode("utf-8")
        return payload

    async def download_csv(
        self, expected_bytes: int | None = None, resume_stream: bool = True
    ) -> str:
        # Live BATT_TEMP_PERF_LIVE notifies share the same GATT line and can splice CSV chunks.
        try:
            await self.send_command("STOP_SERIAL", timeout_s=10.0)
        except TimeoutError:
            pass
        self._drain_notify_queue()
        chunks: list[str] = []
        offset = 0
        try:
            while True:
                cmd = f"GET_CSV:{offset}" if offset > 0 else "GET_CSV"
                await self.client.write_gatt_char(
                    SERIAL_CHARACTERISTIC_UUID, (cmd.strip() + "\n").encode("utf-8")
                )
                line = await self._wait_csv_line(45.0)
                if line == "CSV_END":
                    break
                if line.startswith("CSV_ERR:"):
                    raise RuntimeError(line)
                parts = line.split(":", 3)
                if len(parts) < 4:
                    raise RuntimeError(f"Malformed CSV chunk: {line[:120]!r}")
                off = int(parts[1])
                length = int(parts[2])
                data = self._decode_csv_chunk_payload(length, parts[3])
                if off != offset:
                    raise RuntimeError(f"CSV offset mismatch expected {offset} got {off}")
                chunks.append(data)
                offset += length
                if length < CSV_CHUNK_RAW_BYTES:
                    break
                if expected_bytes is not None and offset >= expected_bytes:
                    break
        finally:
            if resume_stream:
                try:
                    await self.send_command("START_SERIAL", timeout_s=10.0)
                except TimeoutError:
                    pass
        return "".join(chunks)

    async def monitor(self, duration_s: float) -> None:
        deadline = time.monotonic() + duration_s
        while time.monotonic() < deadline:
            try:
                line = await asyncio.wait_for(self.lines.get(), timeout=0.5)
            except asyncio.TimeoutError:
                continue
            print(line)


async def cmd_status(args: argparse.Namespace) -> int:
    address = await find_device(args.name, args.address, args.timeout)
    client = BattTempPerfClient()
    try:
        await client.connect(address)
        line = await client.send_command("STATUS")
        print(line)
        return 0
    finally:
        await client.disconnect()


async def cmd_download(args: argparse.Namespace) -> int:
    address = await find_device(args.name, args.address, args.timeout)
    client = BattTempPerfClient()
    try:
        await client.connect(address)
        status = await client.send_command("STATUS", timeout_s=12.0)
        print(status)
        m = re.search(r"csv_bytes=(\d+)", status)
        expected_bytes = int(m.group(1)) if m else None
        csv_text = await client.download_csv(expected_bytes=expected_bytes)
        out = Path(args.out)
        if args.out == "auto":
            out = repo_root() / "results" / f"batt_temp_perf_{datetime.now():%Y%m%d_%H%M%S}.csv"
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(csv_text, encoding="utf-8")
        print(f"Wrote {len(csv_text)} bytes -> {out}")
        return 0
    finally:
        await client.disconnect()


async def cmd_monitor(args: argparse.Namespace) -> int:
    address = await find_device(args.name, args.address, args.timeout)
    client = BattTempPerfClient()
    try:
        await client.connect(address)
        await client.send_command("START_SERIAL", timeout_s=3.0)
        print(f"Monitoring {args.seconds}s (Ctrl+C to stop)...")
        await client.monitor(args.seconds)
        return 0
    finally:
        await client.disconnect()


async def cmd_send(args: argparse.Namespace) -> int:
    address = await find_device(args.name, args.address, args.timeout)
    client = BattTempPerfClient()
    try:
        await client.connect(address)
        for command in args.command:
            line = await client.send_command(command)
            print(f"{command} -> {line}")
        return 0
    finally:
        await client.disconnect()


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--name", default=DEFAULT_NAME, help="BLE advertised name substring")
    parser.add_argument("--address", default=None, help="BLE MAC / address (skip name scan)")
    parser.add_argument("--timeout", type=float, default=30.0, help="Device discovery timeout (seconds)")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_status = sub.add_parser("status", help="Query test state from firmware")
    p_status.set_defaults(func=cmd_status)

    p_dl = sub.add_parser("download", help="Download SPIFFS CSV over BLE")
    p_dl.add_argument("--out", default="auto", help="Output path or 'auto' under results/")
    p_dl.set_defaults(func=cmd_download)

    p_mon = sub.add_parser("monitor", help="Stream live notify lines")
    p_mon.add_argument("--seconds", type=float, default=120.0)
    p_mon.set_defaults(func=cmd_monitor)

    p_send = sub.add_parser("send", help="Send one or more commands (START, STOP, SET:...)")
    p_send.add_argument("command", nargs="+")
    p_send.set_defaults(func=cmd_send)

    return parser


def main() -> int:
    try:
        import bleak  # noqa: F401
    except ImportError:
        print("ERROR: pip install bleak", file=sys.stderr)
        return 1

    parser = build_parser()
    args = parser.parse_args()
    return asyncio.run(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
