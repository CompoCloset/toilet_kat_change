#!/usr/bin/env python3
"""Prove a large BLE log export is not cut off while the app is still talking.

The support export that stopped at 30150 bytes is 67 full 450-byte GET_LOGS
chunks with no LOGS_END. This script flashes the newest toilet firmware, reads
the whole log the way the app does (1.5s match window, 3 attempts, ignore a
reply that belongs to a different command), and while that runs it issues the
same calls the app makes — including calls that fail.

Pass means the chatter download reaches LOGS_END, is past that 30150-byte cut,
and matches a quiet download of the same file.

Usage (from the firmware repo, phone app disconnected):

    python scripts/run_ble_log_export_test.py --port COM4
    python scripts/run_ble_log_export_test.py --port COM4 --skip-flash
"""

from __future__ import annotations

import argparse
import asyncio
import sys
import time
from dataclasses import dataclass, field
from datetime import datetime
from pathlib import Path

import serial
from bleak import BleakClient, BleakError

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPTS_DIR = REPO_ROOT / "scripts"
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from get_ota_diag import find_device  # noqa: E402
from toilet_bluetooth_interface import (  # noqa: E402
    COMMAND_CHARACTERISTIC_UUID,
    PARAM_READ_CHARACTERISTIC_UUID,
    RESPONSE_CHARACTERISTIC_UUID,
    SERIAL_CHARACTERISTIC_UUID,
)

LOG_CHUNK_SIZE = 450
# App lib/bleDiagnostics.ts: COMMAND_RESPONSE_TIMEOUT_MS / poll / attempts.
COMMAND_RESPONSE_TIMEOUT_S = 1.5
COMMAND_RESPONSE_POLL_S = 0.1
CHUNK_COMMAND_ATTEMPTS = 3
# The truncated support file stopped on this exact boundary.
KNOWN_TRUNCATION_BYTES = 30150
MIN_LARGE_BYTES = 32 * 1024
# Stay under firmware MAX_LOG_SIZE (76800) so the filler itself is not trimmed.
FILL_TARGET_BYTES = 60000
CHATTER_INTERVAL_S = 2.5
VERSION_CHARACTERISTIC_UUID = "c327b077-560f-46a1-8f35-b4ab0332fea2"
BATTERY_LEVEL_UUID = "00002a19-0000-1000-8000-00805f9b34fb"

# Commands the connected app actually sends, plus calls that come back as errors.
# None of these start OTA, roll back, or change a saved mode.
APP_CALLS: list[tuple[str, str]] = [
    ("GET_BATTERY", "ok"),
    ("GET_ERRORS", "ok"),
    ("GET_FLUSH_COUNT", "ok"),
    ("GET_DEV_MODE", "ok"),
    ("GET_BATTERY_DEBUG", "ok"),
    ("GET_BOOT_INFO", "ok"),
    ("GET_OTA_DIAG", "ok"),
    ("GET_FAN_DUTY", "ok"),
    ("GET_ACTIVE_PARTITION", "ok"),
    ("GET_TASK_WDT", "ok"),
    ("TRUST_STATUS", "ok"),
    ("GET_HW_COMPONENT:CONTROL_PANEL", "ok"),
    ("GET_HW_COMPONENT:SOFTWARE_VERSION_NUMBER", "ok"),
    ("GET_HW_COMPONENT:NO_SUCH_PART", "fail"),
    ("SET_DEV_MODE:no", "fail"),
    ("SET_FAN_DUTY:15", "fail"),
    ("NOT_A_REAL_COMMAND", "fail"),
    ("DISABLE_TASK_WDT", "fail"),
    ("ENABLE_TASK_WDT", "fail"),
]


@dataclass
class LogChunk:
    offset: int
    length: int
    data: str


@dataclass
class Download:
    text: str
    complete: bool
    chunks: int
    stopped_at: str


@dataclass
class ChatterStats:
    ok: int = 0
    failed: int = 0
    ignored_foreign: int = 0
    samples: list[str] = field(default_factory=list)

    def note(self, command: str, reply: str, failed: bool) -> None:
        if failed:
            self.failed += 1
        else:
            self.ok += 1
        if len(self.samples) < 12:
            self.samples.append(f"{command} -> {reply[:80]!r}")


def newest_firmware_bin() -> Path:
    candidates = [
        path
        for path in REPO_ROOT.rglob("toilet_kat_change.ino.bin")
        if "TEST_" not in path.as_posix() and "node_modules" not in path.parts
    ]
    if not candidates:
        raise SystemExit("no toilet_kat_change.ino.bin under the repo")
    return max(candidates, key=lambda path: path.stat().st_mtime)


def flash_firmware(port: str, app_bin: Path) -> None:
    import subprocess

    script = SCRIPTS_DIR / "flash-factory-app.ps1"
    print(f"Flashing {app_bin} to {port}...", flush=True)
    subprocess.run(
        [
            "powershell",
            "-NoProfile",
            "-ExecutionPolicy",
            "Bypass",
            "-File",
            str(script),
            "-Port",
            port,
            "-AppBin",
            str(app_bin),
            "-BootSlot",
            "ota_0",
        ],
        check=True,
        cwd=str(REPO_ROOT),
    )


def boot_application(port: str) -> None:
    """USB-JTAG hard reset on this board stays in download mode. Watchdog reset runs the app."""
    import subprocess

    print(f"Booting the application on {port}...", flush=True)
    subprocess.run(
        [
            sys.executable,
            "-m",
            "esptool",
            "--chip",
            "esp32s3",
            "--port",
            port,
            "--after",
            "watchdog-reset",
            "chip-id",
        ],
        check=True,
    )


def wait_for_port(port: str, timeout_s: float) -> None:
    deadline = time.monotonic() + timeout_s
    last_error = ""
    while time.monotonic() < deadline:
        try:
            probe = serial.Serial()
            probe.port = port
            probe.baudrate = 115200
            probe.timeout = 0.2
            probe.dtr = False
            probe.rts = False
            probe.open()
            probe.dtr = False
            probe.rts = False
            probe.close()
            return
        except serial.SerialException as exc:
            last_error = str(exc)
            time.sleep(1.0)
    raise SystemExit(f"{port} did not come back after flash: {last_error}")


class SerialCapture:
    def __init__(self, port: str):
        self._ser = serial.Serial()
        self._ser.port = port
        self._ser.baudrate = 115200
        self._ser.timeout = 0.2
        # DTR marks the USB console open. Leaving it low drops Serial output on this board.
        self._ser.dtr = True
        self._ser.rts = False
        self._ser.open()
        self._ser.dtr = True
        self._ser.rts = False
        self._lines: list[str] = []
        self._buffer = ""
        self._stop = asyncio.Event()
        self._thread_stop = __import__("threading").Event()
        self._lock = __import__("threading").Lock()
        self._thread = __import__("threading").Thread(target=self._run, name="log-export-serial", daemon=True)
        self._thread.start()

    def mark(self) -> int:
        with self._lock:
            return len(self._lines)

    def lines_since(self, mark: int) -> list[str]:
        with self._lock:
            return list(self._lines[mark:])

    def write_line(self, line: str) -> None:
        self._ser.write((line + "\n").encode("ascii"))
        self._ser.flush()

    def wait_line(self, mark: int, prefixes: tuple[str, ...], timeout_s: float) -> str:
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            for entry in self.lines_since(mark):
                if entry.startswith(prefixes):
                    return entry
            time.sleep(0.05)
        raise TimeoutError(f"no serial reply starting with {prefixes}")

    def close(self) -> None:
        self._thread_stop.set()
        self._thread.join(timeout=2.0)
        self._ser.close()

    def _run(self) -> None:
        while not self._thread_stop.is_set():
            chunk = self._ser.read(4096)
            if not chunk:
                continue
            text = chunk.decode("utf-8", errors="replace")
            with self._lock:
                self._buffer += text
                while "\n" in self._buffer:
                    line, self._buffer = self._buffer.split("\n", 1)
                    self._lines.append(line.rstrip("\r"))


def parse_log_chunk(response: str) -> LogChunk | None:
    if not response.startswith("LOGS:"):
        return None
    parts = response.split(":", 3)
    if len(parts) < 4:
        return None
    try:
        offset = int(parts[1])
        length = int(parts[2])
    except ValueError:
        return None
    data = parts[3]
    if offset < 0 or length < 0 or len(data) != length:
        return None
    return LogChunk(offset=offset, length=length, data=data)


def requested_offset(command: str) -> int:
    if not command.startswith("GET_LOGS:"):
        return 0
    try:
        return int(command.split(":", 1)[1])
    except ValueError:
        return 0


def log_chunk_matches(response: str, command: str) -> bool:
    if response == "LOGS_END" or response.startswith("LOGS_ERR:"):
        return True
    chunk = parse_log_chunk(response)
    if chunk is None:
        return False
    return chunk.offset == requested_offset(command) and chunk.length == len(chunk.data)


def reply_is_failure(reply: str) -> bool:
    if not reply:
        return True
    if reply.startswith("UNKNOWN_COMMAND:") or reply == "AUTH_REQUIRED":
        return True
    return "ERR:" in reply


class Link:
    def __init__(self, client: BleakClient):
        self.client = client
        self.gatt = asyncio.Lock()
        self.stats = ChatterStats()
        self.serial_notes = 0

    async def write_command(self, command: str) -> None:
        await self.client.write_gatt_char(
            COMMAND_CHARACTERISTIC_UUID,
            command.encode("utf-8"),
            response=True,
        )

    async def read_response(self) -> str:
        data = await self.client.read_gatt_char(RESPONSE_CHARACTERISTIC_UUID)
        text = bytes(data).decode("utf-8", errors="replace")
        if text.startswith("LOGS:") or text.startswith("CORE:"):
            return text
        return text.strip()

    def _record(self, command: str, reply: str) -> None:
        self.stats.note(command, reply, reply_is_failure(reply))

    async def exchange(self, command: str) -> str:
        async with self.gatt:
            await self.write_command(command)
            reply = ""
            for _ in range(5):
                await asyncio.sleep(0.12)
                reply = await self.read_response()
                if reply:
                    break
        self._record(command, reply)
        return reply

    async def read_matching(
        self,
        command: str,
        steal: str | None,
    ) -> str | None:
        """App reader: poll fea4 until the reply belongs to this command.

        `steal` is an in-flight app call written after GET_LOGS and before the
        first read, which is how a battery/dev-mode poll overwrites the chunk.
        """
        last = ""
        for attempt in range(CHUNK_COMMAND_ATTEMPTS):
            async with self.gatt:
                await self.write_command(command)
                if steal and attempt == 0:
                    await asyncio.sleep(0.05)
                    await self.write_command(steal)
                    await asyncio.sleep(0.08)
                    stolen = await self.read_response()
                    self._record(steal, stolen)
                    if log_chunk_matches(stolen, command):
                        return stolen
                    self.stats.ignored_foreign += 1
                deadline = time.monotonic() + COMMAND_RESPONSE_TIMEOUT_S
                stable_foreign = 0
                while time.monotonic() < deadline:
                    await asyncio.sleep(COMMAND_RESPONSE_POLL_S)
                    last = await self.read_response()
                    if log_chunk_matches(last, command):
                        return last
                    if not last:
                        stable_foreign = 0
                        continue
                    self.stats.ignored_foreign += 1
                    stable_foreign += 1
                    # The app waits out the whole window, then resends. A stable
                    # foreign reply will not change until we resend, so resend now.
                    if stable_foreign >= 2:
                        break
        return None

    async def side_reads(self) -> None:
        """Reads the app does on other characteristics. Failures are expected."""
        async with self.gatt:
            try:
                payload = bytes(await self.client.read_gatt_char(PARAM_READ_CHARACTERISTIC_UUID))
                text = payload.decode("utf-8", errors="replace").strip()
                self._record("PARAM_READ", text[:80])
            except (BleakError, OSError, TimeoutError) as exc:
                self._record("PARAM_READ", f"ERR:{exc}")
            try:
                await self.client.read_gatt_char(BATTERY_LEVEL_UUID)
                self._record("BLE_BATTERY_LEVEL", "ok")
            except (BleakError, OSError, TimeoutError) as exc:
                self._record("BLE_BATTERY_LEVEL", f"ERR:{exc}")
            try:
                await self.client.write_gatt_char(
                    SERIAL_CHARACTERISTIC_UUID,
                    b"START_SERIAL",
                    response=True,
                )
                await asyncio.sleep(0.08)
                reply = await self.read_response()
                self._record("START_SERIAL", reply)
            except (BleakError, OSError, TimeoutError) as exc:
                self._record("START_SERIAL", f"ERR:{exc}")


def log_command(offset: int) -> str:
    return "GET_LOGS" if offset == 0 else f"GET_LOGS:{offset}"


async def download_logs(link: Link, interrupt: bool) -> Download:
    parts: list[str] = []
    offset = 0
    chunks = 0
    call_index = 0
    while True:
        command = log_command(offset)
        steal = None
        if interrupt:
            steal = APP_CALLS[call_index % len(APP_CALLS)][0]
            call_index += 1
        response = await link.read_matching(command, steal)
        if response is None:
            return Download("".join(parts), False, chunks, f"timeout at offset {offset}")
        if response.startswith("LOGS_ERR:"):
            return Download("".join(parts), False, chunks, response)
        if response == "LOGS_END":
            return Download("".join(parts), True, chunks, "LOGS_END")
        chunk = parse_log_chunk(response)
        if chunk is None or chunk.offset != offset:
            shown = (response or "")[:80]
            return Download("".join(parts), False, chunks, f"bad chunk at {offset}: {shown!r}")
        parts.append(chunk.data)
        chunks += 1
        offset += chunk.length
        if chunks % 10 == 0:
            print(f"  GET_LOGS {offset} bytes ({chunks} chunks)", flush=True)
        if chunk.length < LOG_CHUNK_SIZE:
            end = await link.read_matching(log_command(offset), None)
            if end != "LOGS_END":
                shown = (end or "")[:80]
                return Download(
                    "".join(parts),
                    False,
                    chunks,
                    f"short chunk but no LOGS_END at {offset}: {shown!r}",
                )
            return Download("".join(parts), True, chunks, "LOGS_END")


async def chatter_loop(link: Link, stop: asyncio.Event) -> None:
    index = 0
    while not stop.is_set():
        command = APP_CALLS[index % len(APP_CALLS)][0]
        index += 1
        try:
            await link.exchange(command)
        except (BleakError, OSError, TimeoutError) as exc:
            link.stats.note(command, f"ERR:{exc}", True)
        if index % 4 == 0:
            try:
                await link.side_reads()
            except (BleakError, OSError, TimeoutError) as exc:
                link.stats.note("side_read", f"ERR:{exc}", True)
        try:
            await asyncio.wait_for(stop.wait(), timeout=CHATTER_INTERVAL_S)
        except asyncio.TimeoutError:
            continue


def _on_serial_notify(_handle: int, data: bytearray) -> None:
    del _handle, data


async def connect_ble(address: str | None) -> BleakClient:
    target = address
    deadline = time.monotonic() + 90.0
    last_error: Exception | None = None
    while time.monotonic() < deadline:
        if not target:
            target = await find_device(8.0)
        if not target:
            print("BLE scan found nothing yet; the board may still be booting.", flush=True)
            await asyncio.sleep(2.0)
            continue
        client = BleakClient(target, timeout=30.0)
        try:
            print(f"BLE connect {target}...", flush=True)
            await client.connect()
            if not client.is_connected:
                raise RuntimeError("connection dropped immediately")
            try:
                await client.exchange_mtu(512)
            except Exception as exc:
                print(f"MTU exchange skipped: {exc}", flush=True)
            return client
        except (BleakError, TimeoutError, OSError, RuntimeError) as exc:
            last_error = exc
            print(f"BLE connect failed: {exc}", flush=True)
            try:
                if client.is_connected:
                    await client.disconnect()
            except Exception:
                pass
            target = None if address is None else address
            await asyncio.sleep(2.0)
    raise SystemExit(f"BLE connect failed: {last_error}. Disconnect the phone app and retry.")


def assert_export(before: Download, during: Download, after: Download, stats: ChatterStats) -> list[str]:
    errors: list[str] = []
    if not before.complete:
        errors.append(f"quiet download did not finish: {before.stopped_at} ({len(before.text)} bytes)")
    if not during.complete:
        errors.append(
            f"export under chatter stopped early: {during.stopped_at} "
            f"({len(during.text)} bytes, {during.chunks} chunks)"
        )
    if not after.complete:
        errors.append(f"quiet re-read did not finish: {after.stopped_at} ({len(after.text)} bytes)")
    if before.complete and len(before.text) <= KNOWN_TRUNCATION_BYTES:
        errors.append(
            f"device log is {len(before.text)} bytes. This check needs a file larger than "
            f"{KNOWN_TRUNCATION_BYTES} bytes (the truncated export). "
            "Leave the existing log in place or grow /errors.txt past 32 KB."
        )
    elif before.complete and len(before.text) < MIN_LARGE_BYTES:
        errors.append(
            f"device log is {len(before.text)} bytes, under the {MIN_LARGE_BYTES}-byte large-file floor"
        )
    if during.complete and before.complete and len(during.text) <= KNOWN_TRUNCATION_BYTES:
        errors.append(
            f"chatter export is {len(during.text)} bytes, still at or under the {KNOWN_TRUNCATION_BYTES}-byte cut"
        )
    if before.complete and during.complete and after.complete:
        if not during.text.startswith(before.text):
            errors.append(
                "chatter export is not the quiet file plus a possible tail append "
                f"({len(before.text)} quiet bytes, {len(during.text)} chatter bytes)"
            )
        elif not after.text.startswith(during.text):
            errors.append(
                "quiet re-read dropped bytes that the chatter export had already received "
                f"({len(during.text)} chatter bytes, {len(after.text)} re-read bytes)"
            )
    if stats.ignored_foreign < 1:
        errors.append("no foreign fea4 reply was ignored; chatter never overlapped the transfer")
    if stats.failed < 1:
        errors.append("no app call failed during the transfer")
    if stats.ok < 1:
        errors.append("no app call succeeded during the transfer")
    return errors


async def run(port: str, address: str | None, app_bin: Path, skip_flash: bool) -> int:
    if not skip_flash:
        flash_firmware(port, app_bin)
        boot_application(port)
        print("Waiting for the USB port to reappear...", flush=True)
        wait_for_port(port, 40.0)

    capture = SerialCapture(port)
    boot_mark = capture.mark()
    boot_timeout = 30.0 if not skip_flash else 3.0
    try:
        capture.wait_line(
            boot_mark,
            ("Advertising started", "boot_complete"),
            boot_timeout,
        )
    except TimeoutError:
        print("Boot banner not seen yet; continuing.", flush=True)
    try:
        mode_mark = capture.mark()
        capture.write_line("TEST_MODE:1")
        mode = capture.wait_line(mode_mark, ("TEST_MODE:", "USB_CMD_ERR:"), 5.0)
        print(f"USB {mode}", flush=True)
        if mode == "TEST_MODE:1":
            fill_mark = capture.mark()
            capture.write_line(f"LOG_FILL:{FILL_TARGET_BYTES}")
            filled = capture.wait_line(
                fill_mark,
                ("LOG_FILL:", "USB_CMD_ERR:", "TEST_MODE_REQUIRED"),
                90.0,
            )
            print(f"USB {filled}", flush=True)
    except TimeoutError as exc:
        print(f"USB log fill skipped: {exc}", flush=True)
    client: BleakClient | None = None
    try:
        client = await connect_ble(address)
        link = Link(client)
        try:
            await client.start_notify(SERIAL_CHARACTERISTIC_UUID, _on_serial_notify)
        except (BleakError, OSError) as exc:
            print(f"Serial notify subscribe skipped: {exc}", flush=True)

        version = await link.exchange("GET_HW_COMPONENT:SOFTWARE_VERSION_NUMBER")
        print(f"Firmware: {version}", flush=True)
        dev_mode = await link.exchange("GET_DEV_MODE")
        print(f"Dev mode: {dev_mode}", flush=True)
        if dev_mode.startswith("DEV_MODE:1"):
            # Those two succeed in dev mode and would change watchdog state.
            APP_CALLS[:] = [
                item
                for item in APP_CALLS
                if item[0] not in {"DISABLE_TASK_WDT", "ENABLE_TASK_WDT"}
            ]
        await link.exchange("GET_BATTERY")

        print("Quiet download (baseline)...", flush=True)
        mark = capture.mark()
        before = await download_logs(link, interrupt=False)
        print(
            f"Baseline {len(before.text)} bytes, {before.chunks} chunks, {before.stopped_at}",
            flush=True,
        )
        if not before.complete or len(before.text) <= KNOWN_TRUNCATION_BYTES:
            if not before.complete:
                early = [f"quiet download did not finish: {before.stopped_at} ({len(before.text)} bytes)"]
            else:
                early = [
                    f"device log is {len(before.text)} bytes. This check needs a file larger than "
                    f"{KNOWN_TRUNCATION_BYTES} bytes (the truncated export)."
                ]
            return _finish(app_bin, before, before, before, ChatterStats(), early, capture, mark)

        print(
            "Download with app chatter (battery, errors, dev mode, and failed calls)...",
            flush=True,
        )
        link.stats = ChatterStats()
        stop = asyncio.Event()
        chatter = asyncio.create_task(chatter_loop(link, stop))
        try:
            during = await download_logs(link, interrupt=True)
        finally:
            stop.set()
            await chatter
        print(
            f"Chatter export {len(during.text)} bytes, {during.chunks} chunks, {during.stopped_at}",
            flush=True,
        )
        print(
            f"Chatter replies: {link.stats.ok} ok, {link.stats.failed} failed, "
            f"{link.stats.ignored_foreign} foreign replies ignored",
            flush=True,
        )

        print("Quiet re-read...", flush=True)
        stats = link.stats
        link.stats = ChatterStats()
        after = await download_logs(link, interrupt=False)
        print(
            f"Re-read {len(after.text)} bytes, {after.chunks} chunks, {after.stopped_at}",
            flush=True,
        )
        try:
            await link.client.write_gatt_char(
                SERIAL_CHARACTERISTIC_UUID,
                b"STOP_SERIAL",
                response=True,
            )
        except (BleakError, OSError):
            pass
        errors = assert_export(before, during, after, stats)
        return _finish(app_bin, before, during, after, stats, errors, capture, mark)
    finally:
        if client is not None:
            try:
                if client.is_connected:
                    await client.disconnect()
            except Exception:
                pass
        capture.close()


def _finish(
    app_bin: Path,
    before: Download,
    during: Download,
    after: Download,
    stats: ChatterStats,
    errors: list[str],
    capture: SerialCapture,
    mark: int,
) -> int:
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    directory = REPO_ROOT / "test-results" / f"ble-log-export-{stamp}"
    directory.mkdir(parents=True, exist_ok=True)
    (directory / "quiet_before.txt").write_text(before.text, encoding="utf-8", errors="replace")
    (directory / "during_chatter.txt").write_text(during.text, encoding="utf-8", errors="replace")
    (directory / "quiet_after.txt").write_text(after.text, encoding="utf-8", errors="replace")
    serial_hits = [
        line for line in capture.lines_since(mark) if "Processed GET_LOGS" in line
    ]
    report = [
        f"bin: {app_bin}",
        f"quiet_before: {len(before.text)} bytes, {before.chunks} chunks, {before.stopped_at}",
        f"during_chatter: {len(during.text)} bytes, {during.chunks} chunks, {during.stopped_at}",
        f"quiet_after: {len(after.text)} bytes, {after.chunks} chunks, {after.stopped_at}",
        f"chatter_ok: {stats.ok}",
        f"chatter_failed: {stats.failed}",
        f"foreign_replies_ignored: {stats.ignored_foreign}",
        f"serial_Processed_GET_LOGS: {len(serial_hits)}",
        "samples:",
        *[f"  {sample}" for sample in stats.samples],
        "result: PASS" if not errors else "result: FAIL",
        *[f"error: {error}" for error in errors],
    ]
    text = "\n".join(report) + "\n"
    (directory / "report.txt").write_text(text, encoding="utf-8")
    print(text, flush=True)
    print(f"Wrote {directory}", flush=True)
    return 0 if not errors else 1


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default="COM4", help="USB serial port (default COM4)")
    parser.add_argument("--address", default=None, help="BLE address. Omit to scan for ESP32 Toilet")
    parser.add_argument(
        "--bin",
        dest="app_bin",
        default=None,
        help="Firmware .bin to flash. Default: newest toilet_kat_change.ino.bin in the repo",
    )
    parser.add_argument("--skip-flash", action="store_true", help="Use the firmware already on the board")
    args = parser.parse_args()
    app_bin = Path(args.app_bin).resolve() if args.app_bin else newest_firmware_bin()
    if not app_bin.is_file():
        raise SystemExit(f"firmware bin not found: {app_bin}")
    print(f"Latest binary: {app_bin}", flush=True)
    code = asyncio.run(run(args.port, args.address, app_bin, args.skip_flash))
    raise SystemExit(code)


if __name__ == "__main__":
    main()
