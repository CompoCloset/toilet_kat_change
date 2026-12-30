#!/usr/bin/env python3
"""
ESP32 Toilet System OTA Update Script
Updates firmware over Bluetooth Low Energy (BLE)

Usage:
    python ota_update.py <firmware.bin>                    # Update firmware (auto-scan for device)
    python ota_update.py <firmware.bin> --address XX:XX:XX:XX:XX:XX  # Update with specific address
    python ota_update.py <firmware.bin> --check-version  # Only check version, don't update

Requirements:
    pip install bleak

Example:
    python ota_update.py build/toilet_kat_change.bin
"""

import asyncio
import hashlib
import sys
import argparse
import time
from bleak import BleakClient, BleakScanner
from typing import Callable, Optional, TYPE_CHECKING

if TYPE_CHECKING:
    from ota_regression_diagnostics import BleConnectionTracker, DiagnosticsHeartbeat

LogFn = Callable[[str], None]
CONNECT_TIMEOUT_S = 20.0

# ESP32 BLE Configuration (from toilet_kat_change.ino)
UPDATE_SERVICE_UUID = "5636340f-afc7-47b1-b0a8-15bcb9d7d29a6"
UPDATE_CHARACTERISTIC_UUID = "c327b077-560f-46a1-8f35-b4ab0332fea3"
VERSION_CHARACTERISTIC_UUID = "c327b077-560f-46a1-8f35-b4ab0332fea2"
DEVICE_NAME = "ESP32 Toilet"
COMMAND_CHARACTERISTIC_UUID = "c327b077-560f-46a1-8f35-b4ab0332fea0"
RESPONSE_CHARACTERISTIC_UUID = "c327b077-560f-46a1-8f35-b4ab0332fea4"
CHARACTERISTIC_UUID = COMMAND_CHARACTERISTIC_UUID
SERIAL_CHARACTERISTIC_UUID = "c327b077-560f-46a1-8f35-b4ab0332fea1"
OTA_ENABLE_WAIT_S = 4.0

# Same transfer limits as CompoCloset-S1-app/lib/firmwareOta.ts.
REQUESTED_MTU = 517
DEFAULT_CHUNK_SIZE = 512
FALLBACK_CHUNK_SIZE = 200
MIN_CHUNK_SIZE = 64
CHUNK_SIZES = (DEFAULT_CHUNK_SIZE, FALLBACK_CHUNK_SIZE, MIN_CHUNK_SIZE)
CHUNK_DELAY_S = 0.05
TRANSFER_STATUS_CHECK_EVERY_CHUNKS = 25
PROGRESS_CONFIRM_TIMEOUT_S = 30.0
# Host percent may lead the board's UPDATE_PROGRESS notifications by this much.
# Past that, the transfer is aborted instead of sending the rest of the image.
DEVICE_PROGRESS_MAX_LAG = 2
# Factory firmware compares BLE payloads with Arduino String ==, which uses
# strcmp and stops at the first NUL. A binary chunk such as
# b"CHECK_VERSION\\0..." is treated as the version command and never written.
OTA_CONTROL_COMMANDS = (
    b"CHECK_VERSION",
    b"PREPARE_UPDATE",
    b"START_UPDATE",
    b"FINALIZE_UPDATE",
)

class OTAUpdater:
    def __init__(
        self,
        log: Optional[LogFn] = None,
        tracker: Optional["BleConnectionTracker"] = None,
    ):
        self.client: Optional[BleakClient] = None
        self.connected = False
        self.update_progress = 0
        self.device_progress = 0
        self.chunk_size = DEFAULT_CHUNK_SIZE
        self.negotiated_mtu: Optional[int] = None
        self._log = log or (lambda msg: print(msg, flush=True))
        self.tracker = tracker
        self.address: Optional[str] = None

    def log(self, message: str) -> None:
        self._log(message)

    def _set_state(self, state: str, detail: str = "") -> None:
        if self.tracker:
            self.tracker.set(state, detail)

    def _fail(self, operation: str, reason: str) -> None:
        self.connected = False
        if self.tracker:
            self.tracker.fail(operation, reason)
        else:
            self.log(f"[ble] FAILED {operation} | {reason}")

    def _require_connected(self, operation: str) -> bool:
        if not self.client or not self.connected:
            self._fail(operation, "not connected")
            return False
        try:
            is_up = getattr(self.client, "is_connected", True)
            if callable(is_up):
                is_up = is_up()
            if is_up is False:
                self._fail(operation, "client.is_connected=False")
                return False
        except Exception as exc:
            self._fail(operation, f"connection check error: {exc}")
            return False
        return True
        
    def notification_handler(self, sender, data):
        """Handle notifications from device"""
        try:
            message = data.decode('utf-8', errors='replace')
            if "UPDATE_PROGRESS:" in message:
                # Extract progress percentage
                progress_str = message.split(":")[1]
                progress = int(progress_str)
                if progress != self.device_progress:
                    self.device_progress = progress
                    self.log(f"Device progress: {self.device_progress}%")
                else:
                    self.device_progress = progress
            elif "UPDATE_" in message:
                self.log(f"Device status: {message}")
        except Exception as e:
            self.log(f"Error handling notification: {e}")
        
    async def scan_for_device(self) -> Optional[str]:
        """Scan for ESP32 Toilet device"""
        self.log("Scanning for ESP32 Toilet device...")
        devices = await BleakScanner.discover(timeout=20.0)
        
        for device in devices:
            if device.name == DEVICE_NAME:
                self.log(f"Found device: {device.name} at {device.address}")
                return device.address
        
        self.log("ESP32 Toilet device not found!")
        return None
    
    async def connect(self, address: str, max_retries: int = 5) -> bool:
        """Connect to ESP32 device (Windows BLE often needs retries)."""
        last_error = None
        for attempt in range(1, max_retries + 1):
            self._set_state("connecting", f"attempt={attempt}/{max_retries} addr={address}")
            try:
                if attempt > 1:
                    self.log(f"[ble] retry {attempt}/{max_retries} after prior failure: {last_error}")
                    await asyncio.sleep(2.0)
                self.client = BleakClient(address)
                self.log(f"[ble] GATT connect starting (timeout {CONNECT_TIMEOUT_S:.0f}s)...")
                await asyncio.wait_for(self.client.connect(), timeout=CONNECT_TIMEOUT_S)
                self.address = address
                self.connected = True
                self._set_state("connected", address)

                await self._request_app_mtu()
                mtu = self.negotiated_mtu
                self.chunk_size = self._chunk_size_for_mtu(mtu)
                self.log(
                    f"[ble] negotiated MTU={mtu}; chunk size {self.chunk_size} "
                    f"(app ladder {CHUNK_SIZES})"
                )

                try:
                    await self.client.start_notify(VERSION_CHARACTERISTIC_UUID, self.notification_handler)
                    self.log("[ble] notifications enabled on version characteristic")
                except Exception as e:
                    self.log(f"[ble] WARN: notifications disabled ({e}); OTA may still work")

                await asyncio.sleep(1.0)
                if not self._require_connected("post-connect"):
                    last_error = "connection dropped immediately after connect"
                    continue
                return True
            except asyncio.TimeoutError:
                last_error = f"connect timeout after {CONNECT_TIMEOUT_S:.0f}s"
                self.connected = False
                self.log(f"[ble] {last_error}")
            except Exception as e:
                last_error = str(e)
                self.connected = False
                self.log(f"[ble] connect error: {e}")

        self._fail("connect", f"exhausted {max_retries} attempts: {last_error}")
        return False
    
    async def disconnect(self):
        """Disconnect from ESP32 device"""
        if self.client and self.connected:
            try:
                await self.client.stop_notify(VERSION_CHARACTERISTIC_UUID)
            except Exception:
                pass
            try:
                await self.client.disconnect()
            except Exception as exc:
                self.log(f"[ble] disconnect error: {exc}")
            self.connected = False
            if self.tracker:
                self.tracker.disconnected("ota session ended")
            else:
                self.log("[ble] disconnected")

    async def log_services(self):
        """Log discovered services and characteristics for debugging"""
        if not self.client or not self.connected:
            return
        # Support multiple bleak versions: try get_services(), else use .services
        try:
            services = await self.client.get_services()
        except AttributeError:
            services = getattr(self.client, 'services', None)
            if services is None:
                try:
                    services = await self.client.get_services()
                except Exception:
                    self.log("Could not obtain services from BleakClient")
                    return
        self.log("Discovered services:")
        for service in services:
            self.log(f"  Service: {service.uuid}")
            for char in service.characteristics:
                props = []
                if "read" in char.properties:
                    props.append("read")
                if "write" in char.properties:
                    props.append("write")
                if "write-without-response" in char.properties:
                    props.append("write-without-response")
                if "notify" in char.properties:
                    props.append("notify")
                self.log(f"    Char: {char.uuid}  props: {props}")
    
    async def check_version(self) -> Optional[str]:
        """Check current firmware version"""
        if not self.connected:
            self.log("Not connected to device")
            return None

        try:
            await self.client.write_gatt_char(UPDATE_CHARACTERISTIC_UUID, b"CHECK_VERSION")
            version_str = "v1.0"
            for attempt in range(1, 8):
                await asyncio.sleep(0.75 if attempt > 1 else 1.0)
                version_data = await self.client.read_gatt_char(VERSION_CHARACTERISTIC_UUID)
                try:
                    version_str = version_data.decode("utf-8")
                except UnicodeDecodeError:
                    version_str = version_data.decode("utf-8", errors="replace")
                version_str = version_str.strip("\x00").strip()
                if "SW:" in version_str or (version_str and version_str != "v1.0"):
                    break
            self.log(f"Current firmware version: {version_str}")
            return version_str
        except Exception as e:
            self.log(f"Failed to check version: {e}")
            # Version check is informational; don't fail the update if it errors
            return "UNKNOWN"
    
    async def prepare_update(self, max_retries: int = 3) -> bool:
        """Prepare device for OTA update with retry logic"""
        if not self._require_connected("PREPARE_UPDATE"):
            return False
        self._set_state("ota_prepare")

        for attempt in range(1, max_retries + 1):
            try:
                if attempt > 1:
                    self.log(f"[ota] PREPARE_UPDATE retry {attempt}/{max_retries}...")
                else:
                    self.log("[ota] PREPARE_UPDATE -> device")
                
                await self.client.write_gatt_char(UPDATE_CHARACTERISTIC_UUID, b"PREPARE_UPDATE")
                await asyncio.sleep(1.5)  # Increased wait time for device to process
                
                # Read response
                response = await self.client.read_gatt_char(UPDATE_CHARACTERISTIC_UUID)
                response_str = response.decode('utf-8')
                
                if "UPDATE_PREPARED" in response_str:
                    self.log("[ota] PREPARE_UPDATE ack: UPDATE_PREPARED")
                    return True
                elif "UPDATE_BLOCKED" in response_str:
                    if attempt < max_retries:
                        self.log(f"Update preparation blocked (attempt {attempt}/{max_retries})")
                        self.log("Device may be busy - waiting 3 seconds before retry...")
                        await asyncio.sleep(3.0)  # Wait before retry
                    else:
                        self.log("ERROR: Update preparation blocked (device may be busy)")
                        self.log("Troubleshooting: stop flush, wait, reboot device, check serial logs")
                        return False
                else:
                    self.log(f"Unexpected response: {response_str}")
                    if attempt < max_retries:
                        self.log("Retrying in 2 seconds...")
                        await asyncio.sleep(2.0)
                    else:
                        return False
            except Exception as e:
                self.log(f"Failed to prepare update: {e}")
                if attempt < max_retries:
                    self.log("Retrying in 2 seconds...")
                    await asyncio.sleep(2.0)
                else:
                    return False
        
        return False
    
    async def start_update(self) -> bool:
        """Start OTA update process"""
        if not self._require_connected("START_UPDATE"):
            return False
        self._set_state("ota_start")

        max_retries = 3
        for attempt in range(1, max_retries + 1):
            try:
                if attempt > 1:
                    self.log(f"[ota] START_UPDATE retry {attempt}/{max_retries}...")
                    await asyncio.sleep(2.0)
                self.log("[ota] START_UPDATE -> beginning firmware transfer")
                await self.client.write_gatt_char(UPDATE_CHARACTERISTIC_UUID, b"START_UPDATE")
                await asyncio.sleep(1.5)

                response = await self.client.read_gatt_char(UPDATE_CHARACTERISTIC_UUID)
                response_str = response.decode("utf-8")

                if "UPDATE_STARTED" in response_str:
                    self.log("[ota] START_UPDATE ack: UPDATE_STARTED — transfer open")
                    return True
                if response_str in {"START_UPDATE", "PREPARING"} and attempt < max_retries:
                    self.log(f"Unexpected response: {response_str}")
                    continue
                self.log(f"ERROR: Failed to start update: {response_str}")
                return False
            except Exception as e:
                self.log(f"Failed to start update: {e}")
                if attempt >= max_retries:
                    return False
        return False
    
    async def _request_app_mtu(self) -> None:
        """Request the same MTU as the app (517). Keep the link MTU if the stack refuses."""
        if not self.client:
            return
        try:
            negotiated = await self.client.exchange_mtu(REQUESTED_MTU)
            if isinstance(negotiated, int) and negotiated > 0:
                self.negotiated_mtu = negotiated
        except Exception as exc:
            self.log(f"[ble] MTU request {REQUESTED_MTU} skipped: {exc}")
        if self.negotiated_mtu is None:
            mtu = getattr(self.client, "mtu_size", None)
            self.negotiated_mtu = int(mtu) if isinstance(mtu, int) and mtu > 0 else None

    @staticmethod
    def _chunk_size_for_mtu(mtu: Optional[int]) -> int:
        """Largest app chunk size that fits in one write (MTU minus the 3-byte ATT header)."""
        payload = (mtu - 3) if mtu and mtu > 3 else MIN_CHUNK_SIZE
        for size in CHUNK_SIZES:
            if size <= payload:
                return size
        return MIN_CHUNK_SIZE

    @staticmethod
    def _smaller_chunk_size(chunk_size: int) -> Optional[int]:
        if chunk_size > FALLBACK_CHUNK_SIZE:
            return FALLBACK_CHUNK_SIZE
        if chunk_size > MIN_CHUNK_SIZE:
            return MIN_CHUNK_SIZE
        return None

    @staticmethod
    def _payload_misparsed_as_ota_control(chunk: bytes) -> bool:
        """True when factory firmware would treat this firmware chunk as OTA control."""
        if not chunk:
            return False
        # handleOTAChunk() keys SIZE/MD5 off the raw prefix, not a C string.
        if chunk.startswith(b"SIZE") or chunk.startswith(b"MD5"):
            return True
        c_string = chunk.split(b"\x00", 1)[0].strip()
        return c_string in OTA_CONTROL_COMMANDS

    async def _write_firmware_payload(self, chunk: bytes) -> None:
        """Write one firmware slice, splitting payloads factory firmware would steal."""
        if len(chunk) > 1 and self._payload_misparsed_as_ota_control(chunk):
            self.log(
                f"[ota] splitting {len(chunk)}-byte chunk that factory firmware "
                "would treat as an OTA command"
            )
            await self.client.write_gatt_char(UPDATE_CHARACTERISTIC_UUID, chunk[:1])
            await asyncio.sleep(CHUNK_DELAY_S)
            await self.client.write_gatt_char(UPDATE_CHARACTERISTIC_UUID, chunk[1:])
            return
        await self.client.write_gatt_char(UPDATE_CHARACTERISTIC_UUID, chunk)

    @staticmethod
    def _is_link_dead(exc: Exception) -> bool:
        text = str(exc).lower()
        return any(
            token in text
            for token in ("disconnect", "canceled", "cancelled", "not connected")
        )

    @staticmethod
    def _transfer_status_error(status: str) -> Optional[str]:
        if status.startswith("UPDATE_ERROR:") or status.startswith("UPDATE_VALIDATION_FAILED"):
            return status
        if "UPDATE_TIMEOUT" in status:
            return status
        return None

    async def _read_transfer_status(self) -> Optional[str]:
        if not self.client:
            return None
        data = await self.client.read_gatt_char(UPDATE_CHARACTERISTIC_UUID)
        return data.decode("utf-8", errors="replace").strip()

    async def send_firmware_size(self, size: int) -> bool:
        """Send firmware size metadata"""
        if not self._require_connected("SIZE"):
            return False

        try:
            self.log(f"[ota] SIZE:{size} -> update characteristic")
            size_msg = f"SIZE:{size}".encode('utf-8')
            await self.client.write_gatt_char(UPDATE_CHARACTERISTIC_UUID, size_msg)
            await asyncio.sleep(0.2)
            self.log(f"Sent firmware size: {size} bytes")
            return True
        except Exception as e:
            self.log(f"Failed to send firmware size: {e}")
            return False
    
    async def send_firmware_chunks(
        self, firmware_data: bytes, md5_hash: str, heartbeat=None
    ) -> bool:
        """Send firmware in chunks, using the app's size ladder and progress checks."""
        if not self._require_connected("firmware_transfer"):
            return False

        total_size = len(firmware_data)
        bytes_sent = 0
        chunks_sent = 0
        chunk_size = self.chunk_size
        self._set_state("ota_transfer", f"0/{total_size} bytes")
        self.log(
            f"[ota] TRANSFER begin: {total_size} bytes, chunk size {chunk_size}"
        )

        try:
            while bytes_sent < total_size:
                if not self._require_connected("firmware_chunk"):
                    return False
                chunk = firmware_data[bytes_sent:bytes_sent + chunk_size]
                try:
                    await self._write_firmware_payload(chunk)
                except Exception as exc:
                    if self._is_link_dead(exc) or not self._require_connected("firmware_chunk"):
                        self._fail("firmware_transfer", str(exc))
                        return False
                    smaller = self._smaller_chunk_size(chunk_size)
                    if smaller is None:
                        self._fail("firmware_transfer", f"chunk write failed at {chunk_size} bytes: {exc}")
                        return False
                    self.log(
                        f"[ota] chunk write failed at {chunk_size} bytes ({exc}); "
                        f"falling back to {smaller}"
                    )
                    chunk_size = smaller
                    self.chunk_size = smaller
                    continue

                bytes_sent += len(chunk)
                chunks_sent += 1
                progress = (bytes_sent * 100) // total_size
                if progress > self.device_progress + DEVICE_PROGRESS_MAX_LAG:
                    self._fail(
                        "firmware_transfer",
                        f"device progress stalled at {self.device_progress}% "
                        f"while host reached {progress}%",
                    )
                    return False
                if progress != self.update_progress:
                    self.update_progress = progress
                    self._set_state(
                        "ota_transfer",
                        f"{bytes_sent}/{total_size} bytes ({progress}%) chunk={chunk_size}",
                    )
                    self.log(
                        f"[ota] TRANSFER {progress}% ({bytes_sent}/{total_size} bytes, "
                        f"chunk {chunk_size})"
                    )

                if chunks_sent % TRANSFER_STATUS_CHECK_EVERY_CHUNKS == 0:
                    status = await self._read_transfer_status()
                    if status:
                        self.log(f"[ota] transfer status: {status}")
                        status_error = self._transfer_status_error(status)
                        if status_error:
                            self._fail("firmware_transfer", status_error)
                            return False

                if heartbeat is not None and chunks_sent % 100 == 0:
                    await heartbeat.maybe_emit_async()

                await asyncio.sleep(CHUNK_DELAY_S)

            self.log(
                f"[ota] TRANSFER bytes sent; waiting up to {PROGRESS_CONFIRM_TIMEOUT_S:.0f}s "
                f"for device progress 100% (now {self.device_progress}%)"
            )
            deadline = time.monotonic() + PROGRESS_CONFIRM_TIMEOUT_S
            while self.device_progress < 100 and time.monotonic() < deadline:
                if not self._require_connected("firmware_progress"):
                    return False
                await asyncio.sleep(0.5)
            if self.device_progress < 100:
                self._fail(
                    "firmware_transfer",
                    f"device progress {self.device_progress}% did not reach 100% "
                    f"within {PROGRESS_CONFIRM_TIMEOUT_S:.0f}s",
                )
                return False

            if not self._require_connected("firmware_md5"):
                return False
            self.log("[ota] TRANSFER sending MD5...")
            md5_msg = f"MD5:{md5_hash}".encode("utf-8")
            await self.client.write_gatt_char(UPDATE_CHARACTERISTIC_UUID, md5_msg)
            await asyncio.sleep(0.5)

            self.log("[ota] TRANSFER complete; all chunks sent")
            return True
        except Exception as e:
            self._fail("firmware_transfer", str(e))
            return False
    
    async def finalize_update(self) -> bool:
        """Finalize OTA update"""
        if not self._require_connected("FINALIZE_UPDATE"):
            return False
        self._set_state("ota_finalize")
        
        try:
            self.log("[ota] FINALIZE_UPDATE -> device")
            await self.client.write_gatt_char(UPDATE_CHARACTERISTIC_UUID, b"FINALIZE_UPDATE")
            await asyncio.sleep(1.0)
            
            # Read response
            response = await self.client.read_gatt_char(UPDATE_CHARACTERISTIC_UUID)
            response_str = response.decode('utf-8')
            
            if "UPDATE_COMPLETE" in response_str:
                self.log("Update finalized successfully! Device will reboot...")
                return True
            elif "UPDATE_VALIDATION_FAILED" in response_str:
                self.log("ERROR: Firmware validation failed (MD5 mismatch please verify the calculations manually)")
                return True
            elif "UPDATE_ERROR" in response_str:
                self.log(f"ERROR: Update failed: {response_str}")
                return False
            else:
                self.log(f"Unexpected response: {response_str}")
                return False
        except Exception as e:
            self.log(f"Failed to finalize update: {e}")
            return False
    
    def calculate_md5(self, data: bytes) -> str:
        """Calculate MD5 hash of firmware"""
        md5_hash = hashlib.md5(data).hexdigest()
        return md5_hash

    @staticmethod
    def _services_have_update_char(services) -> bool:
        if not services:
            return False
        for svc in services:
            for char in svc.characteristics:
                if str(char.uuid).lower() == UPDATE_CHARACTERISTIC_UUID.lower():
                    return True
        return False

    async def _wait_for_device(self, addr: str, timeout: float = 20.0) -> bool:
        deadline = asyncio.get_event_loop().time() + timeout
        while asyncio.get_event_loop().time() < deadline:
            self.log("Scanning for device...")
            try:
                devices = await BleakScanner.discover(timeout=3.0)
            except Exception as e:
                self.log(f"Scan failed: {e}")
                devices = []
            for device in devices:
                if device.address.lower() == addr.lower():
                    self.log(f"Device {addr} found")
                    return True
            await asyncio.sleep(0.5)
        return False

    async def _write_command_read_response(self, command: str, retries: int = 3) -> Optional[str]:
        """Write command to fea0, read ack from fea4 (same as toilet_bluetooth_interface)."""
        if not self.connected:
            return None
        payload = command.encode("utf-8")
        for _ in range(retries):
            await self.client.write_gatt_char(COMMAND_CHARACTERISTIC_UUID, payload)
            await asyncio.sleep(0.15)
            data = await self.client.read_gatt_char(RESPONSE_CHARACTERISTIC_UUID)
            response = data.decode("utf-8", errors="replace").strip()
            if response:
                return response
            await asyncio.sleep(0.1)
        return None

    async def enable_ota_mode(self, heartbeat=None) -> bool:
        """Send ENABLE_OTA on fea0, confirm ENABLE_OTA_ACK on fea4, keep connection."""
        if not self._require_connected("ENABLE_OTA"):
            return False

        self._set_state("ota_enable", "sending ENABLE_OTA")
        self.log("[ota] ENABLE_OTA -> command channel")
        try:
            await self.client.write_gatt_char(COMMAND_CHARACTERISTIC_UUID, b"ENABLE_OTA")
        except Exception as exc:
            self._fail("ENABLE_OTA write", str(exc))
            return False

        deadline = time.monotonic() + 15.0
        wait_start = time.monotonic()
        last_status = wait_start
        response = None
        read_attempt = 0
        while time.monotonic() < deadline:
            if not self._require_connected("ENABLE_OTA wait"):
                return False
            await asyncio.sleep(0.25)
            read_attempt += 1
            now = time.monotonic()
            if now - last_status >= 2.0:
                self.log(
                    f"[ota] ENABLE_OTA waiting for ACK... "
                    f"{now - wait_start:.0f}s elapsed, {read_attempt} reads"
                )
                last_status = now
            try:
                data = await self.client.read_gatt_char(RESPONSE_CHARACTERISTIC_UUID)
            except Exception as exc:
                self.log(f"[ota] ENABLE_OTA read error (attempt {read_attempt}): {exc}")
                if not self._require_connected("ENABLE_OTA read"):
                    return False
                continue
            response = data.decode("utf-8", errors="replace").strip()
            if response:
                self.log(f"[ota] ENABLE_OTA response: {response}")
            if "ENABLE_OTA_ACK" in (response or ""):
                self._set_state("ota_enable", "ENABLE_OTA_ACK received")
                break

        if not response or "ENABLE_OTA_ACK" not in response:
            self._fail("ENABLE_OTA", f"no ACK within 15s (last={response!r})")
            return False

        self._set_state("ota_enable_wait", f"{OTA_ENABLE_WAIT_S:.0f}s OTA window")
        self.log(f"[ota] ENABLE_OTA_ACK ok; waiting {OTA_ENABLE_WAIT_S:.0f}s for OTA service...")
        if heartbeat is not None:
            await heartbeat.sleep(OTA_ENABLE_WAIT_S, phase="ota_enable_window")
        else:
            await asyncio.sleep(OTA_ENABLE_WAIT_S)

        if not self._require_connected("post ENABLE_OTA wait"):
            return False

        try:
            services = getattr(self.client, "services", None)
            if services is None:
                services = await self.client.get_services()
        except Exception as exc:
            self._fail("service discovery", str(exc))
            return False
        if not self._services_have_update_char(services):
            self._fail("ENABLE_OTA", "update characteristic fea3 not found after ACK")
            return False
        self.log("[ota] OTA service ready on existing connection")
        return True
    
    async def update_firmware(self, firmware_path: str, heartbeat=None) -> bool:
        """Complete OTA update process"""

        # Read firmware file first
        try:
            self.log(f"Reading firmware file: {firmware_path}")
            with open(firmware_path, 'rb') as f:
                firmware_data = f.read()
        except FileNotFoundError:
            self.log(f"ERROR: Firmware file not found: {firmware_path}")
            return False
        except Exception as e:
            self.log(f"ERROR: Could not read firmware file: {e}")
            return False

        firmware_size = len(firmware_data)
        self.log(f"Firmware size: {firmware_size} bytes")
        MAX_OTA_PARTITION_SIZE = 0x480000
        if firmware_size > MAX_OTA_PARTITION_SIZE:
            self.log(f"WARNING: Firmware size ({firmware_size} bytes) exceeds OTA partition size ({MAX_OTA_PARTITION_SIZE} bytes)")
        else:
            self.log(f"Firmware size OK: {firmware_size / 1024 / 1024:.2f} MB (max: {MAX_OTA_PARTITION_SIZE / 1024 / 1024:.2f} MB)")

        self.log("Calculating MD5 hash...")
        md5_hash = self.calculate_md5(firmware_data)
        self.log(f"MD5 hash: {md5_hash}")

        if heartbeat is not None:
            heartbeat.set_phase("ota_enable_ota")
        if not await self.enable_ota_mode(heartbeat=heartbeat):
            self._fail("update_firmware", "ENABLE_OTA phase failed")
            return False

        await self.check_version()

        if not await self.prepare_update():
            self._fail("update_firmware", "PREPARE_UPDATE failed")
            return False
        if not await self.start_update():
            self._fail("update_firmware", "START_UPDATE failed")
            return False
        if not await self.send_firmware_size(firmware_size):
            self._fail("update_firmware", "SIZE send failed")
            return False
        if heartbeat is not None:
            heartbeat.set_phase("ota_transfer")
        if not await self.send_firmware_chunks(firmware_data, md5_hash, heartbeat=heartbeat):
            self._fail("update_firmware", "firmware transfer failed")
            return False
        if heartbeat is not None:
            heartbeat.set_phase("ota_finalize")
        if not await self.finalize_update():
            self._fail("update_firmware", "FINALIZE_UPDATE failed")
            return False

        self._set_state("connected", "OTA complete, reboot pending")
        self.log("[ota] UPDATE COMPLETE — device rebooting")
        return True


async def main():
    parser = argparse.ArgumentParser(description='OTA Update for ESP32 Toilet System')
    parser.add_argument('firmware', type=str, help='Path to firmware binary file (.bin)')
    parser.add_argument('--address', type=str, help='BLE device address (optional, will scan if not provided)')
    parser.add_argument('--check-version', action='store_true', help='Only check firmware version, do not update')
    
    args = parser.parse_args()
    
    updater = OTAUpdater()
    
    print("="*60)
    print("ESP32 Toilet System OTA Update")
    print("="*60)
    
    # Scan for device or use provided address
    if args.address:
        address = args.address
        print(f"Using provided address: {address}")
    else:
        address = await updater.scan_for_device()
        if not address:
            print("ERROR: Could not find device")
            return 1
    
    # Connect to device
    if not await updater.connect(address):
        print("ERROR: Failed to connect to device")
        return 1
    
    try:
        if args.check_version:
            # Only check version
            await updater.check_version()
        else:
            # Perform full update
            success = await updater.update_firmware(args.firmware)
            if not success:
                print("\n" + "="*60)
                print("OTA UPDATE FAILED!")
                print("="*60)
                print("The device should automatically rollback to the previous firmware.")
                return 1
    finally:
        await updater.disconnect()
    
    return 0


if __name__ == "__main__":
    # Check if bleak is installed
    try:
        import bleak
    except ImportError:
        print("ERROR: bleak library not installed.")
        print("Install it with: pip install bleak")
        sys.exit(1)
    
    # Run the update
    exit_code = asyncio.run(main())
    sys.exit(exit_code)
