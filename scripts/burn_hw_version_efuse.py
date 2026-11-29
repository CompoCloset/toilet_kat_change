#!/usr/bin/env python3
"""Read or burn the main-board version in ESP32-S3 BLOCK_USR_DATA byte 0.

Byte 0x02 is version 2 (V6). Blank is version 1. The burn is permanent.
Reading is the default. Burning requires --burn-v6, and only an all-zero
user block is burned.

Examples:
  python scripts/burn_hw_version_efuse.py --port COM5
  python scripts/burn_hw_version_efuse.py --port COM5 --burn-v6
  python scripts/burn_hw_version_efuse.py --port COM5 --flash-bin image.bin --burn-v6
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

VERSION2_BYTE = 0x02
CHIP = "esp32s3"
BLOCK_LINE = re.compile(
    r"BLOCK_USR_DATA\s+\(BLOCK3\s*\)\s+\[\s*3\s*\]\s+dump:\s+((?:[0-9a-fA-F]{8}\s*)+)",
    re.IGNORECASE,
)


def parse_user_block(dump_text: str) -> bytes:
    """First dumped word is register 0. Its low byte is block byte 0."""
    match = BLOCK_LINE.search(dump_text)
    if not match:
        raise RuntimeError(
            "BLOCK_USR_DATA dump line not found. espefuse output was:\n" + dump_text
        )
    words = [int(part, 16) for part in match.group(1).split()]
    if len(words) < 8:
        raise RuntimeError(f"BLOCK_USR_DATA dump has {len(words)} words, expected 8")
    data = bytearray()
    for word in words[:8]:
        data.extend(word.to_bytes(4, "little"))
    return bytes(data)


def version_name(byte0: int) -> str:
    if byte0 == VERSION2_BYTE:
        return "version 2"
    if byte0 == 0x00:
        return "version 1 (blank)"
    return "not a board version"


def run_tool(cmd: list[str]) -> subprocess.CompletedProcess[str]:
    print("+", " ".join(cmd), flush=True)
    return subprocess.run(cmd, capture_output=True, text=True)


def tool_text(result: subprocess.CompletedProcess[str]) -> str:
    return (result.stdout or "") + (result.stderr or "")


def fail(result: subprocess.CompletedProcess[str], what: str) -> None:
    print(tool_text(result), file=sys.stderr)
    raise SystemExit(f"{what} failed (exit {result.returncode})")


def dump_user_block(port: str, *, after: str) -> bytes:
    result = run_tool(
        [
            sys.executable,
            "-m",
            "espefuse",
            "--chip",
            CHIP,
            "--port",
            port,
            "--after",
            after,
            "dump",
        ]
    )
    text = tool_text(result)
    if result.returncode != 0:
        fail(result, "espefuse dump")
    block = parse_user_block(text)
    print(
        f"BLOCK_USR_DATA byte0=0x{block[0]:02X} ({version_name(block[0])}) "
        f"block={block.hex(' ')}"
    )
    return block


def flash_bin(port: str, image: Path, *, after: str) -> None:
    result = run_tool(
        [
            sys.executable,
            "-m",
            "esptool",
            "--chip",
            CHIP,
            "--port",
            port,
            "--baud",
            "921600",
            "--after",
            after,
            "write-flash",
            "--flash-size",
            "16MB",
            "0x0",
            str(image),
        ]
    )
    if result.returncode != 0:
        fail(result, "esptool write-flash")
    print(tool_text(result))


def burn_version2(port: str) -> None:
    with tempfile.NamedTemporaryFile(delete=False, suffix=".bin") as tmp:
        tmp.write(bytes([VERSION2_BYTE]) + bytes(31))
        path = tmp.name
    try:
        result = run_tool(
            [
                sys.executable,
                "-m",
                "espefuse",
                "--chip",
                CHIP,
                "--port",
                port,
                "--do-not-confirm",
                "--after",
                "no-reset",
                "burn-block-data",
                "--offset",
                "0",
                "BLOCK_USR_DATA",
                path,
            ]
        )
    finally:
        Path(path).unlink(missing_ok=True)
    if result.returncode != 0:
        fail(result, "espefuse burn-block-data")
    print(tool_text(result))


def reset_chip(port: str) -> None:
    result = run_tool(
        [
            sys.executable,
            "-m",
            "esptool",
            "--chip",
            CHIP,
            "--port",
            port,
            "run",
        ]
    )
    if result.returncode != 0:
        fail(result, "esptool run")


def self_test() -> None:
    blank = (
        "BLOCK_USR_DATA  (BLOCK3          ) [ 3] dump: "
        + " ".join(["00000000"] * 8)
    )
    burned = blank.replace("00000000", "00000002", 1)
    mac = (
        "BLOCK_USR_DATA  (BLOCK3          ) [ 3] dump: "
        "00000000 00000000 00000000 00000000 00000000 00000000 78563412 00000000"
    )
    assert parse_user_block(blank)[0] == 0x00
    assert parse_user_block(blank) == bytes(32)
    assert parse_user_block(burned)[0] == 0x02
    assert parse_user_block(mac)[0] == 0x00
    assert parse_user_block(mac)[24:28] == bytes.fromhex("12 34 56 78")
    print("parser self-test ok")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", help="Serial port, for example COM5")
    parser.add_argument(
        "--burn-v6",
        action="store_true",
        help="Burn BLOCK_USR_DATA byte 0 to 0x02. Refused unless the block is all zero.",
    )
    parser.add_argument("--flash-bin", type=Path, help="Image to write at 0x0 before the burn")
    parser.add_argument(
        "--no-run",
        action="store_true",
        help="Leave the chip in download mode after a burn or flash",
    )
    parser.add_argument("--self-test", action="store_true", help="Check dump parsing and exit")
    args = parser.parse_args()

    if args.self_test:
        self_test()
        return
    if not args.port:
        parser.error("--port is required")
    if args.flash_bin is not None and not args.flash_bin.is_file():
        raise SystemExit(f"Missing image: {args.flash_bin}")

    if args.flash_bin is not None:
        flash_after = "no-reset" if args.burn_v6 or args.no_run else "hard-reset"
        flash_bin(args.port, args.flash_bin, after=flash_after)

    if not args.burn_v6:
        if args.flash_bin is None:
            dump_user_block(args.port, after="hard-reset")
        return

    block = dump_user_block(args.port, after="no-reset")
    byte0 = block[0]
    if byte0 == VERSION2_BYTE:
        print("Already version 2. Not burning again.")
    elif byte0 != 0x00 or any(b != 0 for b in block):
        raise SystemExit(
            "Refusing to burn. BLOCK_USR_DATA byte 0 is "
            f"0x{byte0:02X} and the block must be all zero before a version 2 burn."
        )
    else:
        print("Burning BLOCK_USR_DATA byte 0 = 0x02")
        burn_version2(args.port)
        block = dump_user_block(args.port, after="no-reset")
        if block[0] != VERSION2_BYTE:
            raise SystemExit(f"Burn readback failed: byte 0 is 0x{block[0]:02X}")
        print("Burn readback ok: version 2")

    if not args.no_run:
        reset_chip(args.port)


if __name__ == "__main__":
    main()
