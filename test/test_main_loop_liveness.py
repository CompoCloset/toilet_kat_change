"""Release gate: heater-assess loops must not keep the main loop from running.

A stuck boot still enumerates USB serial. setup() and assessBatteryUsable()
print logs and the COM port stays open, while loop() never runs again.
pollUsbTestCommands() is only called from loop(), and GET_TEST_MODE is answered
only there. One reply is not enough: the first loop() pass can answer once and
then sink into startMotorHoming/assessBatteryUsable. Two replies, spread in
time, are the proof that loop() is still iterating.

This file is the harness. It does not add a field recovery command.
"""

from __future__ import annotations

import argparse
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
FIRMWARE_INO = REPO_ROOT / "toilet_kat_change" / "toilet_kat_change.ino"

LOOP_DEADLINE_S = 60.0
PING_INTERVAL_S = 0.4
MIN_LOOP_REPLIES = 2
MIN_REPLY_SPAN_S = 0.8
LOOP_COMMAND = b"GET_TEST_MODE\n"
PRE_HOME_START = "[pre_home] start"
KICK_HOMING = "assess_pass kick homing"
MOTOR_START = "Ensuring Closing motor is at a known position"


@dataclass
class LivenessVerdict:
    passed: bool
    reason: str
    serial_lines: int = 0
    loop_replies: int = 0
    pre_home_starts: int = 0
    homing_kicks: int = 0
    boot_complete: bool = False
    motor_started: bool = False


@dataclass
class LivenessTracker:
    """Decide stuck-loop vs enumeration from lines and loop-only replies."""

    serial_lines: int = 0
    loop_reply_times: list[float] = field(default_factory=list)
    pre_home_starts: int = 0
    pre_home_without_motor: int = 0
    homing_kicks: int = 0
    kicks_without_motor: int = 0
    boot_complete: bool = False
    motor_started: bool = False
    saw_serial_text: bool = False

    def feed_line(self, line: str, now: float) -> None:
        text = line.strip()
        if not text:
            return
        self.serial_lines += 1
        self.saw_serial_text = True
        if text.startswith("TEST_MODE:0") or text.startswith("TEST_MODE:1"):
            self.loop_reply_times.append(now)
            return
        if "Boot checkpoint: boot_complete:" in text:
            self.boot_complete = True
        if PRE_HOME_START in text:
            self.pre_home_starts += 1
            self.pre_home_without_motor += 1
        if KICK_HOMING in text:
            self.homing_kicks += 1
            self.kicks_without_motor += 1
        if MOTOR_START in text:
            self.motor_started = True
            self.pre_home_without_motor = 0
            self.kicks_without_motor = 0

    def verdict(self) -> LivenessVerdict:
        base = LivenessVerdict(
            passed=False,
            reason="",
            serial_lines=self.serial_lines,
            loop_replies=len(self.loop_reply_times),
            pre_home_starts=self.pre_home_starts,
            homing_kicks=self.homing_kicks,
            boot_complete=self.boot_complete,
            motor_started=self.motor_started,
        )
        if self.pre_home_without_motor >= 2 or self.kicks_without_motor >= 2:
            base.reason = (
                "heater-assess loop: pre_home/assess_pass repeated without "
                "starting the motor. Serial is enumerating from the assess path; "
                f"loop() replies={len(self.loop_reply_times)}."
            )
            return base
        if self._loop_is_iterating():
            base.passed = True
            base.reason = (
                f"loop() answered GET_TEST_MODE {len(self.loop_reply_times)} times "
                f"over {self.loop_reply_times[-1] - self.loop_reply_times[0]:.1f}s"
            )
            return base
        if self.saw_serial_text or self.serial_lines:
            base.reason = (
                "USB serial enumerated "
                f"({self.serial_lines} lines, boot_complete={self.boot_complete}) "
                "but loop() is not iterating. "
                f"GET_TEST_MODE replies={len(self.loop_reply_times)} "
                f"(need {MIN_LOOP_REPLIES} spanning {MIN_REPLY_SPAN_S:.1f}s). "
                "A port open or boot log is not main-loop liveness."
            )
            return base
        base.reason = (
            "no serial traffic and no loop() replies within the deadline. "
            "The main loop was not shown to be running."
        )
        return base

    def _loop_is_iterating(self) -> bool:
        times = self.loop_reply_times
        if len(times) < MIN_LOOP_REPLIES:
            return False
        return (times[-1] - times[0]) >= MIN_REPLY_SPAN_S


def _skip_string_or_comment(source: str, index: int) -> int:
    if source.startswith("//", index):
        newline = source.find("\n", index)
        return len(source) if newline < 0 else newline + 1
    if source.startswith("/*", index):
        end = source.find("*/", index + 2)
        return len(source) if end < 0 else end + 2
    quote = source[index]
    if quote not in ("'", '"'):
        return index
    i = index + 1
    while i < len(source):
        if source[i] == "\\":
            i += 2
            continue
        if source[i] == quote:
            return i + 1
        i += 1
    return len(source)


def function_body(source: str, signature: str) -> str:
    search_from = 0
    brace = -1
    while search_from < len(source):
        start = source.find(signature, search_from)
        if start < 0:
            break
        cursor = start + len(signature)
        while cursor < len(source) and source[cursor] in " \t\r\n":
            cursor += 1
        if cursor < len(source) and source[cursor] == "{":
            brace = cursor
            break
        search_from = start + len(signature)
    if brace < 0:
        raise ValueError(f"definition not found: {signature}")
    depth = 0
    i = brace
    while i < len(source):
        if source.startswith(("//", "/*"), i) or source[i] in ("'", '"'):
            i = _skip_string_or_comment(source, i)
            continue
        char = source[i]
        if char == "{":
            depth += 1
        elif char == "}":
            depth -= 1
            if depth == 0:
                return source[brace : i + 1]
        i += 1
    raise ValueError(f"unclosed body for {signature}")


def firmware_release_blockers(source: str) -> list[str]:
    """Return reasons this firmware can brick the main loop. Empty means pass."""
    blockers: list[str] = []
    try:
        homing = function_body(source, "void startMotorHoming(bool batteryPreflightPassed)")
        assess = function_body(
            source,
            "bool assessBatteryUsable(const char* tag, bool forceRefresh, bool* outFlushAllowed)",
        )
        loop_body = function_body(source, "void loop()")
    except ValueError as exc:
        return [f"liveness source check could not parse firmware: {exc}"]

    assess_at = homing.find("assessBatteryUsable(")
    active_at = homing.find("motorHomingActive = true")
    assess_calls_homing = "startMotorHoming(" in assess
    homing_calls_assess_before_active = assess_at >= 0 and (
        active_at < 0 or assess_at < active_at
    )
    if assess_calls_homing and homing_calls_assess_before_active:
        blockers.append(
            "assessBatteryUsable() calls startMotorHoming() while "
            "startMotorHoming() calls assessBatteryUsable() before "
            "motorHomingActive is set. On bench supply with homing deferred "
            "that recursion never returns to loop()."
        )

    def command_calls(text: str) -> list[str]:
        found = []
        for raw in text.splitlines():
            stripped = raw.strip()
            if "pollUsbTestCommands(" not in stripped or stripped.startswith("//"):
                continue
            if stripped.startswith("void pollUsbTestCommands"):
                continue
            found.append(stripped)
        return found

    invocations = command_calls(source)
    loop_invocations = command_calls(loop_body)
    if invocations != loop_invocations or len(loop_invocations) != 1:
        blockers.append(
            "pollUsbTestCommands() must be called only from loop(). "
            "GET_TEST_MODE is the loop-liveness probe; answering it from the "
            f"assess path would hide a stuck main loop. calls={invocations!r} "
            f"loop={loop_invocations!r}"
        )
    return blockers


def default_firmware_source() -> str:
    return FIRMWARE_INO.read_text(encoding="utf-8")


def observe_main_loop(port: str, deadline_s: float = LOOP_DEADLINE_S) -> LivenessVerdict:
    """Watch one boot. Serial traffic alone cannot pass."""
    try:
        import serial
    except ImportError as exc:
        return LivenessVerdict(False, f"pyserial is required to observe the main loop: {exc}")

    tracker = LivenessTracker()
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = 115200
    ser.timeout = 0.05
    ser.dtr = False
    ser.rts = False
    try:
        ser.open()
    except Exception as exc:
        return LivenessVerdict(False, f"could not open {port} to observe loop(): {exc}")

    ser.dtr = False
    ser.rts = False
    started = time.monotonic()
    next_ping = started
    try:
        while True:
            now = time.monotonic()
            if now - started >= deadline_s:
                break
            if now >= next_ping:
                ser.write(LOOP_COMMAND)
                ser.flush()
                next_ping = now + PING_INTERVAL_S
            raw = ser.readline()
            if raw:
                tracker.feed_line(raw.decode("utf-8", errors="replace"), now - started)
            if tracker.pre_home_without_motor >= 2 or tracker.kicks_without_motor >= 2:
                return tracker.verdict()
            verdict = tracker.verdict()
            if verdict.passed:
                return verdict
        return tracker.verdict()
    finally:
        try:
            ser.close()
        except Exception:
            pass


def test_reentrancy_detector_flags_ungarded_mutual_calls() -> None:
    source = """
void loop() {
  pollUsbTestCommands();
}
void pollUsbTestCommands();
void startMotorHoming(bool batteryPreflightPassed) {
  assessBatteryUsable("pre_home", true, nullptr);
  motorHomingActive = true;
}
bool assessBatteryUsable(const char* tag, bool forceRefresh, bool* outFlushAllowed) {
  startMotorHoming(true);
}
"""
    blockers = firmware_release_blockers(source)
    assert any("never returns to loop()" in item for item in blockers)


def test_reentrancy_detector_allows_homing_marked_active_before_assess() -> None:
    source = """
void loop() {
  pollUsbTestCommands();
}
void pollUsbTestCommands();
void startMotorHoming(bool batteryPreflightPassed) {
  motorHomingActive = true;
  assessBatteryUsable("pre_home", true, nullptr);
}
bool assessBatteryUsable(const char* tag, bool forceRefresh, bool* outFlushAllowed) {
  if (!motorHomingActive) {
    startMotorHoming(true);
  }
}
"""
    assert firmware_release_blockers(source) == []


def test_shipped_firmware_has_no_main_loop_brick() -> None:
    blockers = firmware_release_blockers(default_firmware_source())
    assert blockers == [], "\n".join(blockers)


def test_serial_enumeration_without_loop_replies_fails() -> None:
    tracker = LivenessTracker()
    for i in range(6):
        tracker.feed_line(f"[pre_home] start vIdle=12.00 capDuty=255 steps=3 #{i}", float(i))
        tracker.feed_line("[homing_defer] assess_pass kick homing", float(i) + 0.1)
    verdict = tracker.verdict()
    assert not verdict.passed
    assert verdict.serial_lines > 0
    assert verdict.loop_replies == 0
    assert "enumerat" in verdict.reason or "heater-assess" in verdict.reason


def test_single_loop_reply_then_assess_loop_fails() -> None:
    tracker = LivenessTracker()
    tracker.feed_line("Boot checkpoint: boot_complete:cold", 1.0)
    tracker.feed_line("TEST_MODE:0", 1.2)
    tracker.feed_line("[pre_home] start vIdle=12.00", 2.0)
    tracker.feed_line("[pre_home] start vIdle=12.00", 3.0)
    verdict = tracker.verdict()
    assert not verdict.passed
    assert verdict.loop_replies == 1
    assert "heater-assess" in verdict.reason


def test_two_spaced_loop_replies_pass_without_counting_boot_logs() -> None:
    tracker = LivenessTracker()
    tracker.feed_line("Boot checkpoint: boot_complete:cold", 2.0)
    tracker.feed_line("[pre_home] start vIdle=12.00", 2.1)
    tracker.feed_line("Ensuring Closing motor is at a known position...", 2.4)
    tracker.feed_line("TEST_MODE:0", 3.0)
    tracker.feed_line("TEST_MODE:0", 3.9)
    verdict = tracker.verdict()
    assert verdict.passed, verdict.reason
    assert verdict.loop_replies == 2


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Fail if firmware can leave loop() stuck in the heater-assess loop."
    )
    parser.add_argument(
        "--port",
        help="USB serial port. When set, also require live loop() replies after boot.",
    )
    parser.add_argument("--deadline", type=float, default=LOOP_DEADLINE_S)
    parser.add_argument(
        "--device-only",
        action="store_true",
        help="Skip the source check and only observe a connected board.",
    )
    args = parser.parse_args(argv)

    if not args.device_only:
        blockers = firmware_release_blockers(default_firmware_source())
        if blockers:
            print("MAIN LOOP LIVENESS: FAIL")
            for item in blockers:
                print(f"  - {item}")
            return 1
        print("MAIN LOOP LIVENESS: source check passed")

    if args.port:
        verdict = observe_main_loop(args.port, deadline_s=args.deadline)
        print(f"MAIN LOOP LIVENESS: {'PASS' if verdict.passed else 'FAIL'}")
        print(f"  {verdict.reason}")
        return 0 if verdict.passed else 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
