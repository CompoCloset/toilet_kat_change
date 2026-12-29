# Design Decision Rationale

## About this document

This document captures the reasoning behind the functionality in this project so we can understand why each decision was made and evaluate future changes against that rationale.

## EEPROM initialization strategy: detect virgin magic at runtime

When the firmware sees a virgin EEPROM header (`0xFFFF`), it now writes the in-firmware default parameters on first boot instead of requiring those parameters to be preflashed into EEPROM during manufacturing.

Rationale:

- Simpler production flow: only firmware flashing is required; no separate EEPROM data image generation, versioning, and flashing step.
- Better maintainability: default parameter changes live in one place (firmware source), reducing mismatch risk between code and factory images.
- Safer updates: if storage is erased during reflash or board replacement, the device can self-initialize to valid defaults automatically.
- Clear fault separation: virgin/uninitialized storage is treated as expected first-boot state, while non-virgin invalid magic is treated as genuine corruption and flagged as an error.
- Lower operational risk at scale: fewer manufacturing steps and fewer opportunities for process drift or stale parameter images.

## EEPROM error handling for a safety-critical toilet workflow

When EEPROM data is corrupt (non-virgin invalid magic), firmware rewrites default parameters so the toilet can continue operating, but keeps a latched EEPROM warning state (`ERROR_CODE = 7`) until parameters are successfully updated over Bluetooth.

Rationale:

- Product continuity first: for this device, degraded operation is preferable to full lockout so users can still use the toilet.
- Visible persistent alert: while the device is awake, the EEPROM warning LED remains illuminated to clearly signal maintenance is required.
- Controlled latch clearing: the EEPROM warning is only cleared after a verified BLE parameter write, preventing silent recovery without operator action.
- Wake-time awareness: after each wake from sleep, a 10-second alert pause keeps the warning visible before normal control resumes.
- Balanced behavior: users retain functionality while still being prompted to correct parameters for optimal heat-seal performance across supported bag materials.

## EEPROM error latch persistence over power cycles

The EEPROM error latch (`eepromErrorState`) is currently runtime-only (RAM) and is not persisted independently in non-volatile storage.

Implications:

- On each boot, firmware re-evaluates EEPROM health from the stored magic/header.
- If EEPROM magic is valid, the system boots without EEPROM error.
- If EEPROM is invalid/non-virgin, firmware rewrites defaults and sets `ERROR_CODE = 7` for that runtime session.
- A successful BLE parameter update clears the latched runtime EEPROM warning.
- Because the latch itself is not persisted, power cycling does not preserve the warning state on its own; warning reappearance depends on EEPROM validity at next boot.

## Heater over-temperature shutdown threshold

The firmware enforces a hard safety shutdown when measured heater temperature reaches 20% above the active target temperature. This is the **process-proportional** overheat layer; for normal K values it trips earlier than the absolute ceiling (e.g. 168 °C at K=140). See also **Absolute heater temperature failsafe (`MAX_TEMP_FAILSAFE_C`)** below.

Behavior:

- Safety threshold is computed as `active_target * 1.2`.
- In normal heating, `active_target` is the current PID setpoint (`K`).
- During cut-bag flushing, overheat protection uses the higher heating target (`max(K, CUT_MODE_TEMP)`) to avoid false trips while still preserving the 20% safety margin.
- If exceeded, firmware raises heater over-temp error (`ERROR_CODE = 3`), stops all relevant activity, and signals the fault via BLE/LED error handling.

Rationale:

- Protect hardware and surrounding components from runaway heating relative to the intended process temperature.
- Keep overheat logic proportional to the intended process temperature, rather than using only a fixed absolute threshold.
- Maintain process continuity in cut mode by preventing premature shutdown at temperatures that are expected for `CUT_MODE_TEMP`, while preserving a clear safety boundary.

## Absolute heater temperature failsafe (`MAX_TEMP_FAILSAFE_C`)

Behavior:

- BLE/EEPROM parameter `MAX_TEMP_FAILSAFE_C` (default 200 °C, validated range 50–250 °C).
- Checked unconditionally every `loop()` iteration in `checkHeaterRuntimeSafety()` — no guard on `heaterOn`, flush step, or cut mode.
- If `readTemperature() >= MAX_TEMP_FAILSAFE_C`, firmware raises `ERROR_CODE = 9` (`heater_max_temp_failsafe`), calls `stopEverything()`, and signals via LED index 9 / buzzer.
- Catches runaway heating that PID cycling or relative overheat might miss (e.g. slow thermal creep, software state desync, heater output stuck on while `heaterOn` is false).

Rationale:

- Fixed ceiling is independent of configured `K` / `CUT_MODE_TEMP`, so a parameter or logic bug cannot raise the safety trip point.
- Unconditional check in the runtime safety choke point ensures the guard runs even when the flush state machine or PID path is wrong.
- Deliberately separate from `ERROR_CODE 3` so field logs distinguish "above process target margin" vs "above hardware absolute limit".
- Default 200 °C provides headroom above normal operating temps (~140 °C) while still bounding worst-case heating.

## Mid-flush main thermistor disconnect (`ERROR_CODE 11`)

Behavior:

- While `isFlushing`, every `loop()` iteration in `checkHeaterRuntimeSafety()` (before the `MAX_TEMP_FAILSAFE_C` check) calls `isHardwareLikelyDisconnectedForUserAction()` twice back-to-back in that same function — same single helper as button, feed, homing, and boot heater-test gates (test `THERM:OPEN`, or one `analogRead` on GPIO14 with disconnect when resistance is 0 Ω / guard-low / 0-count ADC, or above `HARDWARE_DISCONNECT_RESISTANCE_OHMS`), not a temperature threshold.
- If both reads in that call are disconnected, the flush aborts immediately on that `loop()` pass (`ERROR_CODE = 11`, `thermistor_disconnected`, `stopEverything()`, LED index 11 / buzzer via `LEDErrorCode()`) before `updateHeaterPID()` or `flushSequence()` run, so cooling-step false cold cannot start the open motor on the same pass. Blocking like other flush errors except advisory code 6.
- Applies for the whole flush (heat and cool-down), so a held-open ADC cannot keep the heater on or let flush step 7 treat a false cold reading as safe to open the jaw.
- Cancel-recovery (`abortFlushForCancel()` / case 14) is not used: that path trusts thermistor temperature and would open the mechanism on the same false cold reading.

Rationale:

- Field failure: pin at ADC full scale reads as ~−214 °C, so relative overheat and absolute max-temp guards never trip; the heater can run until wall time and the cool-open step can release the jaw while the bag is still hot.
- `stopEverything()` leaves the mechanism where it is instead of driving open on bogus temperature.

## Heater fail-safe firmware (crash and runaway monitoring)

![Heater fail-safe boot and main-loop flow](docs/heater_failsafe_flow.png)

Behavior:

- Early GPIO17 LOW in `setup()` before any intentional heater test (`initHeaterGpioSafe()`).
- Cold-boot reorder: heater safety (boot check, 5 s TWDT, current test) before BLE and LED startup animation.
- TWDT (5 s) with loop feeding (~5 ms typical iteration); reset releases GPIO to hardware pull-down (R35).
- Shutdown handler forces heater off on orderly restart (`esp_restart()`).
- RTC memory records whether heater was on across resets for post-crash forensics.
- Boot check: abnormal reset + (RTC flag or HS_OUT current) → `ERROR_CODE 8`.
- Boot check: current with GPIO off → MOSFET short suspicion.
- Runtime: sustained current with GPIO off; configurable continuous PWM on-time cap via `heaterAbsoluteMaxOnS` (default 200 s, BLE/EEPROM parameter) → `ERROR_CODE 8` (`heater_absolute_max_on`). Timer tracks uninterrupted `heaterOutputOn` (duty > 0) and resets when PWM returns to 0 — a continuous-on backstop, not cumulative session time. Distinct from `maxHeaterWallTimeS` (flush step 6 process timeout, `ERROR_CODE 6`).
- Runtime: absolute thermistor ceiling via `MAX_TEMP_FAILSAFE_C` in `checkHeaterRuntimeSafety()` → `ERROR_CODE 9` (`heater_max_temp_failsafe`).
- Runtime: main thermistor open during flush (two back-to-back disconnect reads in one `checkHeaterRuntimeSafety()` call, abort before PWM/flush motion that pass) → `ERROR_CODE 11` (`thermistor_disconnected`); `stopEverything()` without cancel-recovery.
- Flush refused or aborted with `ERROR_CODE 10` (`task_wdt_unhealthy`) when the Arduino loop task is not subscribed to the task watchdog (init/re-init failed, pending flush re-init after `ENABLE_TASK_WDT`, or `esp_task_wdt_status` not `ESP_OK`). Boot `initTaskWatchdog()` and flush `ensureTaskWatchdogForFlush()` both retry up to `TASK_WDT_INIT_MAX_ATTEMPTS` (3) with `TASK_WDT_INIT_RETRY_DELAY_MS` (50 ms) between attempts. Case 0 runs ensure then a health check before battery/heater preflight or motors; a failed re-init does not clear `taskWatchdogPendingFlushReinit`. While `isFlushing`, the same health check runs before heater PWM updates and cancels like over-temp (`stopEverything()` + LED) without further re-init retries. Idle, homing, manual feed, and boot heater test are out of scope. 5 s TWDT timeout, `trigger_panic`, and BLE `DISABLE_TASK_WDT` / `ENABLE_TASK_WDT` are unchanged.
- Case 6 motor cuts and cold-boot motor homing are non-blocking so safety checks and TWDT feeding continue.
- Flush blocked until `motorHomingActive` is false and `motorHomingDeferred` is false.
- Light sleep: explicit `heaterOff()` before sleep.
- `testHeaterCurrent()` skipped when boot safety already latched an error.

Abnormal-reset persistent logging:

- After pin init, all abnormal reboots (task_wdt, wdt, panic, brownout, SDIO, int_wdt) append two SPIFFS lines: `reset` (reason/code/boot_ms) and `reset_forensics` (prior session heater snapshot + post-boot ADC/temp).
- Task TWDT resets report as `task_wdt` (code 6); `trigger_panic` may instead appear as `panic`.
- RTC memory stores pre-crash snapshot: uptime, heater temp (x10), PWM duty, flush step, cut-bag flag. Uses `RTC_NOINIT_ATTR` so data survives task-WDT reset on ESP32-S3 (plain `RTC_DATA_ATTR` is zeroed on software reset).
- Task WDT with `trigger_panic` typically appears as `panic` in the reset reason; the forensics line captures prior heater state regardless.
- Retrieve logs over BLE with `GET_LOGS` or paginated `GET_LOGS:<offset>` (existing command handler).

Rationale:

- Software complements hardware R35 pull-down (safe on reset) but cannot fix GPIO stuck HIGH during hang — 5 s TWDT bounds that window.
- Setup reorder minimizes the window where TWDT is disabled; heater test runs before long BLE init.
- Non-blocking motor cuts and homing avoid a class of bug where `delay()` disables over-temp and watchdog feeding.
- 5 s TWDT chosen because typical `loop()` is ~5 ms; non-blocking homing/flush means feed runs every iteration without special cases.
- HS_OUT provides independent confirmation of actual current, not just GPIO belief.
- RTC forensics distinguish "crashed while heating" from benign resets.
- Forensics logging runs after pins are ready so post-reset ADC/temp are meaningful; `initErrorLog()` only mounts SPIFFS.
- Configurable continuous on-time (`heaterAbsoluteMaxOnS`, default 200 s) tightens the prior hardcoded 20 min cap to match flush wall-time scale and reduce runaway exposure from software bugs; BLE tuning avoids rebuild while validated bounds (30–3600 s) cap extremes.
- Absolute temp check (`MAX_TEMP_FAILSAFE_C`) runs in the same `checkHeaterRuntimeSafety()` function before on-time and GPIO-mismatch checks.
- Absolute on-time is a backstop independent of flush state machine / PID.
- Software-only protection is not a substitute for a thermal fuse or hardware watchdog on the heater power path.

Note: `docs/heater_failsafe_flow.png` may be updated later to show the absolute temp check and configurable on-time cap; not required for this change.

## Brownout and low-battery voltage guard

Behavior:

- **Usable battery assessment** (`assessBatteryUsable`): user-facing battery % (LED bar, `GET_BATTERY`, flush block) is derived from a scaled heater load pulse, not idle open-circuit VMON. Assessment steps through duties up to `getHeaterPwmCapForVoltage(vIdle)`, records worst loaded voltage (and sag for diagnostics only), and maps usable % from `minLoadedBatteryV` (0%, default 10.0 V) to `usableVFull` (100%, default 11.4 V). Pass/fail is based on loaded voltage ≥ `minLoadedBatteryV` only — delta sag (`maxBatterySagV`) is logged but does not gate. Packs above 11.4 V under load report 100% (full plateau / ageing buffer). Soft margin for brownout is the 10.0 V floor vs ~9.5 V hardware brownout, not a large % threshold.
- **Unified flush block**: `batteryThreshold` (default 1% for both materials) is the minimum usable % before flush. Flush is blocked at the button handler and re-checked in flush case 0; both use the same cached assessment. `assessPassed` must also prove the pack can sustain `capDuty` (255 or `heaterPwmReduced`).
- **Two-tier heater PWM** (`getHeaterPwmCapForVoltage`): VMON at/above `heaterCapVFull` → PWM 255; below → `heaterPwmReduced` (255 high barrier, 170 compostable). No 255/170/100 voltage ladder or runtime preflight derate cascade.
- **Max heater wall time** (`maxHeaterWallTimeS`, default 200 s): fixed BLE/EEPROM parameter sets flush step 6 timeout before error 6 (`heater_max_wall`); replaces per-flush `(ramp + hold) * 1.2` calculation. Error 6 is an **advisory**: flush continues with progress LEDs, each occurrence is logged to SPIFFS, preflight does not block on code 6, first occurrence silently latches code 6, recurring consecutive occurrence shows LED/buzzer after completion flash, cleared when a latched advisory flush completes without re-triggering.
- **Loaded VMON preflight** (`measureBatteryUnderLoad`, legacy helper): still available for single-step tests; boot/flush/homing paths now use `assessBatteryUsable` instead of idle % plus light-duty-only load test.
- **Boot brownout streak**: RTC `BrownoutRtc` counter increments on brownout reset; when streak ≥ `BROWNOUT_STREAK_LIMIT`, boot heater test is skipped.
- **Ramped boot heater test** (`testHeaterCurrent`): PWM ramps up to assessed `capDuty` instead of always targeting full duty at boot.
- **Flush case 0 gates**: preflight (task WDT healthy/subscribed, usable battery assess, motor faults, heater current test) before entering the flush sequence; WDT failure latches `ERROR_CODE 10`; battery failures latch `ERROR_CODE 2` via `latchLowBatteryStop`.
- **Runtime heater cap** (`updateHeaterPID`): PID output limited by `getHeaterPwmCapForVoltage()` on live VMON each tick.
- **Runtime low-voltage debounce** (`checkRuntimeSagDebounced`): requires `RUNTIME_SAG_STRIKES` consecutive VMON samples below `minLoadedBatteryV` before latching low battery mid-heat (absolute floor, not delta sag).
- **M1/heater mutual exclusion**: heater is not armed until case 5 close completes (end of case 5 before case 6); `isM1MotorActive()` blocks heater PID while M1 runs; heat timers pause during M1 motion.
- **Diagnostics**: `logPowerTestEvent()` writes `power_test` lines to Serial, BLE (when streaming), and SPIFFS for assessment steps, boot skip, flush preflight, and heater ramp outcomes.

Rationale:

- Idle VMON misses load sag; a pack can look healthy at rest but collapse under heater or M1 stall current.
- Light-duty-only preflight (duty 64) passed while full heat PWM failed mid-cycle; scaled assessment matches runtime stress.
- LED bar, `GET_BATTERY`, and flush gates must share one usable metric so the operator is not misled before starting a cycle.
- Parallel heater + M1 clamp causes stall-level brownouts; deferring heat until the mechanism is closed avoids the worst combined load.
- Full-PWM heater test at boot can reset-loop a weak battery; ramped test and skip-on-streak reduce that risk.
- Loaded preflight aligns boot heater test, flush case 0, and deferred homing retry on the same battery gate.
- `power_test` SPIFFS events complement abnormal-reset forensics for field diagnosis without a debugger.
- **Dual-button battery report**: idle dual press runs `assessBatteryUsable("display")` then emits a structured `=== BATTERY ASSESS ===` block on USB Serial (and BLE serial when streaming is enabled) with per-step vLoad, sag, heater ADC/current, and summary thresholds. SPIFFS context logging uses quiet ADC reads to avoid debug spam.

### Verification checklist (bench)

1. **Full pack**: dual-button display shows most LEDs; `[display]` assessment logs pass at high duty; flush starts.
2. **Marginal pack (~11.45 V idle)**: usable % near one LED; flush blocked at button with `Flush blocked: usable=...`; no mid-heat ERROR 2.
3. **Prior failure scenario**: confirm scaled preflight fails or blocks before heat phase when idle VMON still reads ~11.47 V.
4. **Charge recovery**: deferred homing retry uses `assessBatteryUsable`; ERROR 2 clears only after successful homing.
5. **Logs**: SPIFFS/serial `power_test` entries include assessment `step_result`, `vLoadWorst`, `usable`, and `flushAllowed`.
6. **Dual-button report**: structured `=== BATTERY ASSESS ===` on Serial; per-step heater ADC/current; no `Battery Debug` spam during assess; BLE lines only when streaming enabled.

## Motor homing deferred on low battery

Behavior:

- Cold boot runs battery/brownout preflight (same gates as boot heater test) before `startMotorHoming()`.
- Homing is **skipped** when battery preflight fails or brownout streak caused heater-test skip; M1 is not run on a weak pack.
- If NVS `homing_deferred` is already set from a prior session **and** battery/brownout preflight now passes, cold boot **resumes homing immediately** (`[homing_defer] boot_resume battery_ok`) without latching `ERROR_CODE 2`.
- If NVS `homing_deferred` is set and battery/brownout still blocks, boot keeps the defer and latches `ERROR_CODE 2` via `applyLoadedMotorHomingDeferred()` (`boot_skip persisted`).
- Deferred state is persisted in NVS (`homing_deferred`, optional `homing_defer_reason` string) so position-unknown survives reboot and charge cycles.
- `ERROR_CODE = 2` and the error LED are latched only while deferred **and** battery/brownout still insufficient (true charge-required signal). A full pack must not flash a false low-battery indication.
- `loop()` polls every ~5 s via `tryStartDeferredHomingIfReady()`; when battery preflight passes, homing auto-retries; deferred state and `ERROR_CODE 2` clear only on homing success in `updateMotorHoming()`.
- **Consecutive failure cap:** up to 3 deferred homing failures per power session (`HOMING_DEFER_MAX_CONSECUTIVE_FAILURES`). Each timeout logs `Homing FAILED (timeout): phase=...` on Serial/BLE and `[homing_defer] attempt_fail attempt=N/3 phase=...` to SPIFFS. After 3 failures, `motorHomingRetrySuppressed` stops further M1 commands until power cycle; `[homing_defer] retry_exhausted failures=3/3 ...` and `logError("runtime", 1, "homing_retry_exhausted")` are recorded. Throttled `[homing_defer] retry_suppressed ...` while waiting. `motorHomingDeferred` stays true (flush blocked). Counter resets on power cycle or successful homing (`retry_state_reset reason=homing_success`).
- A cold boot or wake with the main thermistor open keeps `homing_deferred` and reason `hw_disconnected`. It does not clear the flag and does not latch `ERROR_CODE 2` (that LED means the pack needs charge). The 5 s retry still waits until the thermistor reads connected.
- A flush hold is the explicit retry. If the thermistor is open it plays `playHardwareNotConnectedAlert()` and does not move. A connected or floating thermistor does not take that path: the boot and case 0 heater-current tests are what check the heater can be powered, and a failure there is `ERROR_CODE 5`. If the mechanism is now connected and startup homing never finished, or the mechanism is not fully open, that same hold starts homing and starts the flush when the open switch closes. Battery and latched-error checks still run before the flush. A weak pack keeps the battery-bar response. Case 0 battery gates remain as redundant safety.
- Deep-sleep wake does not run homing by itself; deferred retry logic in `loop()` still applies. NVS reload on wake calls `applyLoadedMotorHomingDeferred()`: an open thermistor persists `hw_disconnected` without error 2; otherwise it latches `ERROR_CODE 2` only if battery still blocks, or logs `boot_resume pending` and leaves retry to `loop()`.
- `logPowerTestEvent("homing_defer", ...)` records boot skip, boot resume, retry checks, retry start (`attempt=N/3`), attempt_fail, retry_exhausted, retry_suppressed, retry_state_reset, and completion.

Rationale:

- M1 homing draws stall-level current; on a very low battery it can brownout the ESP like the heater test or flush clamp.
- Skipping homing without persistence leaves the unit unaware after recharge: mechanism position unknown, flush unsafe, no operator signal.
- NVS flag (not RAM-only `ERROR_CODE`) survives power cycle. Re-applying `ERROR_CODE 2` on boot is only appropriate while the pack is still too weak; after recharge, resume (or pending-retry) without a misleading low-battery LED flash.
- Auto-retry on battery recovery avoids requiring a power cycle after charging; the operator does not need to know internal state.
- `ERROR_CODE 2` is cleared only after successful homing, not when voltage merely recovers — position is the gating concern, not voltage alone. Voltage recovery may suppress the LED latch and kick/resume homing, but the NVS defer flag remains until homing succeeds.
- A flush hold does not enter the case 0 motor/heater sequence with an unknown mechanism state. It homes first, then flushes only after the open switch closes. An open thermistor never starts that motion. A thermistor that reads connected, or sits in the floating range, does not skip `testHeaterCurrent()`: that ramp is the check that the heater can be powered.
- Aligns with the non-blocking homing design in the heater fail-safe section: homing stays async in `loop()`, TWDT feeding continues.

See also **Brownout and low-battery voltage guard** above for loaded VMON preflight, brownout streak, and M1/heater mutual exclusion.

## BLE stay-on-while-awake (deep sleep tears down radio)

BLE remains initialized and advertising whenever the device is awake:

- While awake, there is no separate BLE idle timeout; clients can connect/reconnect at any time.
- On disconnect, advertising restarts so the device stays discoverable.
- On inactivity deep sleep entry, BLE is torn down via `shutdownBleForPowerDown("inactivity_deep_sleep")` before `esp_deep_sleep_start()`.
- After wake from deep sleep (GPIO2), BLE is re-initialized and advertised again (including a short post-wake advertising guard).
- DEV mode disables inactivity deep sleep; BLE behavior while awake is the same as normal mode.

Rationale:

- Keep the app discoverable while the unit is awake (including cases that block deep sleep, such as charging).
- Put radio power savings on the existing inactivity deep-sleep path instead of a separate BLE-only kill that left the MCU awake without advertising.
- Keep wake behavior serviceable: every wake reopens the normal diagnostics/configuration window.
- Improve shutdown safety: BLE send paths are guarded by `bleEnabled`, and streaming/connection state is cleared before BLE deinit to avoid stale-notify behavior during shutdown.

## Open microswitch latch during flush (cases 8–10)

During the post-cooling open phase, firmware uses `openSwitchLatched` to record the first time the open microswitch (`microswitchOpenPin`) reads LOW, then continues the timed post-open sequence even if the switch reads HIGH again.

**Behavior**:

- Latch is cleared when the open phase starts (case 7), on `stopEverything()`, and when advancing from case 10 to case 11.
- Latch is set on first LOW read in case 8 or case 10; M1 is stopped at that point.
- Once latched, backup → fan → feed steps run on timers (`backupTimeAfterReopen`, `postCoolingFanDuration`, `continueFeeder`) without requiring the switch to stay LOW.
- Open-phase timeout uses `motorStartMillis` from case 7 and `maxOpeningTime`, but only while `!openSwitchLatched` (waiting for first LOW read). After latch, post-open steps use their own timers and are not subject to `maxOpeningTime`.
- `sw10` debug output is logged only on state change to avoid BLE spam.

**Rationale**:

- The open switch is a momentary end-of-travel indicator, not a “held closed” interlock. Requiring LOW for the entire backup/fan/feed chain is incorrect for this hardware.
- Switch bounce, mechanical overshoot, or brief release after trigger can cause LOW → HIGH transitions in production (not only during manual bench testing). Without a latch, M2 backup can start and then stall with no path to advance, leaving motors running indefinitely.
- Latch-on-first-detection matches the intended process: “open complete” is an event; subsequent steps are time-based.
- `maxOpeningTime` protects only the unlatched open-wait phase; if the switch never latches within that window, ERROR_CODE 1 is raised.

**Close side (case 5) — latch intentionally not used**:

- The close microswitch near the heater **must be closed and held closed** for safe sealing and heating. Case 5 requires the switch to read LOW and additionally confirms M1 load current (`> 0.5 A`) before stopping the close motor and advancing.
- If the close switch opens again, the mechanism is no longer in a verified sealed state; firmware should not treat a momentary close as completion. A latch on the close side would incorrectly allow progression after the mechanism had opened.
- Close-phase timeout is enforced in case 5 via `motorStartMillis` and `maxOpeningTime` (default 16.5 s). Switch closed and current above `0.5 A` is a seal and starts heat, including during the extra close below. Switch closed with current still at or below `0.5 A` keeps closing until `maxOpeningTime`, then logs `switch_closed_low_current` and reopens. Switch still open with current at or below `0.5 A` is still closing; at `maxOpeningTime` it logs `switch_open_no_stall` and reopens. Switch still open with current above `0.5 A` (`jam_stall`) logs once and keeps closing for another 1.5 s. If the close switch is still open when that 1.5 s ends, or it closed but current never rose above `0.5 A`, M1 reopens. `startCase5JamReopen()` latches ERROR_CODE 1 before the motor moves. Reopen then runs until the open switch. If that reopen times out or open-stalls, M1 backs toward close for 2 s (stopping early if the close switch closes). The error LEDs are shown when that motion finishes.

## M1 jam reverse on stall

A trap mid-travel used to leave M1 stopped at the jam (close timeout or open timeout). Open stalls and homing jams still back M1 up for 2 s opposite the last move, then abort with ERROR_CODE 1. A flush case-5 close jam reopens fully first, described below. Successful close clamp and successful open endstop are unchanged.

**Close (flush case 5):** stall at the sealed endstop is expected (`close switch LOW` + current `> 0.5 A`). Firmware does **not** reverse early on current. Switch closed and current above `0.5 A` stops M1 and starts heat; that sample is not a timeout. Switch closed with current at or below `0.5 A` keeps closing until `maxOpeningTime`, then logs `switch_closed_low_current` and reopens. Switch still open with current at or below `0.5 A` keeps closing until `maxOpeningTime`, then logs `switch_open_no_stall` and reopens. Switch still open with current above `0.5 A` (`jam_stall`) logs once at `maxOpeningTime` and keeps closing for `CASE5_JAM_CLOSE_GRACE_MS` (1.5 s). If the close switch is still open when that ends, or it closed but current is still at or below `0.5 A`, M1 reopens (`setM1Speed(-400)`) until the open switch. ERROR_CODE 1 is latched at the start of that reopen, before the motor moves, so a new flush is already blocked. A direction change coasts the bridge for 25 ms first so the reverse can turn around while stalled. Reaching the open switch stops M1. If that reopen hits `maxOpeningTime` without the open switch, or open-stall current stays above `0.5 A` (300 ms inrush ignore, 150 ms debounce), hand off to the 2 s close jam reverse (`startM1JamReverse(-400)`), which stops early if the close switch closes. The error LEDs are shown when the reopen or the 2 s backup finishes. Error 1 is RAM-only, so a power cycle clears it. `flushSequence()` does not run during the reopen, so case 5 cannot time out again on the original close timer. On that case 5 timeout, before the full reopen, firmware writes one SPIFFS `logError` line: `case5_timeout close_sw=<0|1> m1A=<amps> cause=<jam_stall|switch_open_no_stall|switch_closed_low_current>`. `close_sw` is 1 when the close pin reads LOW. `LEDErrorCode` still also logs `motor_timeout` on the ERROR 1 path. Case 6 cut/strain pulses are excluded (intentional stall already closed).

**Homing partial-close:** same jam rule as before. At `maxOpeningTime`, if the close switch is still HIGH and current is above `0.5 A`, reverse open for `M1_JAM_REVERSE_MS` (2 s), then abort. No full reopen.

**Open (flush cases 8/10 while M1 is still running, homing open-full):** opening should not stall. If current stays above `0.5 A` while the open switch is still HIGH, reverse close (`setM1Speed(400)`) for 2 s **immediately**, then abort. Ignore the first `300 ms` after open starts (inrush) and require `150 ms` of high current before firing. If current never spikes, the existing `maxOpeningTime` timeout still stops in place.

**Reverse completion:** stop M1, `ERROR_CODE = 1`, `stopEverything()`, LED error. No auto-retry. If the opposite endstop hits during reverse, stop M1 early instead of driving into the stop.

**Control panel:** a button press during a flush still cancels the flush (`acceptFlushCancel()`), which stops the cycle, including an in-progress jam reverse or case-5 full reopen. A dual-press that is only a battery read does not call `stopEverything()`, so homing, manual feed, jam reverse, and a case-5 reopen keep running. Fault paths (over-temp, motor fault, low-battery latch) may still call `stopEverything()`.

## Flush cancel recovery

During an active flush, the user can cancel via control panel input (button 1, button 2, or the GPIO2 wake line). Cancel does **not** immediately call `stopEverything()`; instead, firmware runs a temperature-aware recovery sequence so the sealer ends in a safe, open, ready state for the next flush.

**Cancel input and `flushCancelArmed`**:

- Cancel sources are the same as flush/feed buttons plus the wake line (`readFlushCancelInput()`).
- **Dual-button press during flush** bypasses `flushCancelArmed` and calls `acceptFlushCancel()` immediately (original “press both to cancel” gesture). Handled in the dual-button block before the single-button flush cancel logic runs.
- Single-button / wake-line cancel uses `flushCancelArmed`: while flushing, firmware sets it when all cancel inputs are **released**, and cancel fires only on a **new** press while armed. This prevents the hold-to-start-flush press from instantly cancelling the flush it just started.
- `flushCancelArmed` is cleared as soon as cancel is accepted (`abortFlushForCancel()`), on flush start, on normal flush complete (case 13), in `clearFlushStateForCancel()`, and in `stopEverything()`.

**Recovery flow** (via `abortFlushForCancel()`):

1. Stop active flush operations immediately: heater off, M2 feed stopped, cut/precool flags cleared, fan off.
2. Read thermistor temperature and branch:
   - **Cold** (`temp < COOL_OPEN_TEMP_C`, default 80 °C): skip cooling. If the mechanism moved from its open ready position (`flushStep >= 2` or open microswitch not LOW), run `startMotorHoming()` via `beginCancelRecoveryHoming()`. If already open and ready (typically flush steps 0–1), call `completeCancelRecoveryReady()` immediately.
   - **Hot** (`temp >= COOL_OPEN_TEMP_C`): enter dedicated flush step **14** (`FLUSH_STEP_CANCEL_COOL`) and passively cool with the mechanism closed until `temp < COOL_OPEN_TEMP_C` or `MAX_COOL_WAIT_S` timeout, then call `beginCancelRecoveryHoming()`.

**Hardware constraint used in routing**: the main thermistor only reads above 80 °C when the mechanism is closed. A hot reading therefore implies the sealer is already closed; no separate “finish close” step is required before cooling.

**Opening / reset path (shared for hot and cold)**:

- Both paths use existing **`startMotorHoming()`** (partial-close confirm → open full), not the normal flush cases 7–8 open sequence. Cases 7–8 start M2 feed and run a timed bag backup; those steps are intentionally skipped on cancel.
- **`completeCancelRecoveryReady()`** is the single “ready for next flush” exit for every path: flush state cleared, `lastActivityMillis` refreshed, dev log `cancel_complete`, **no flush count increment**. When homing was required, it runs from `updateMotorHoming()` when the open switch latches; when the mechanism was already open, it runs immediately after cancel.

**Case 14 (cancel cool only)**:

- Derived from case 7 cooling logic but with **no motor motion** during the cool-down.
- Re-cancel is ignored while `flushStep == 14`.
- Cancel ack: 3× all-LED flash + buzzer (`playHardwareNotConnectedAlert()`, 80 ms on/off).
- Recovery UX: `flushCancelRecoveryActive` keeps all 14 LEDs on until `cancel_complete` (no flush progress bar or cooling drain during case 14 or homing).

**Guards**:

- A flush press is never a silent fail. No answer to that button press is not allowed. A missing mechanism always plays `playHardwareNotConnectedAlert()` (including while homing is active or deferred) and does not home or flush. That check is an open thermistor only (ADC near 3.3 V). GPIO14 is held by the on-board 10 kΩ divider, so a mid-scale reading is not treated as unplugged and the internal pulls are not used. If the thermistor reads connected or sits in that floating range, `testHeaterCurrent()` is the check that the heater can be powered: it still runs at boot and in flush case 0, and no current latches `ERROR_CODE 5`. If the mechanism is connected but not fully open, or startup homing never finished, the hold runs homing and then the flush when `microswitchOpenPin` is LOW. Battery, latched-error, and homing-retry-exhausted responses stay visible. A new flush does not start while `isFlushing` (including case 14).
- Dual-button press during flush uses `acceptFlushCancel()` (same recovery as single-button cancel), not `stopEverything()`.
- Dual-button press when not flushing displays the battery level and does not call `stopEverything()`. Homing, manual feed, and jam reverse keep running.
- Fault paths and OTA enable still use `stopEverything()`, which clears `cancelRecoveryHomingPending`.
- Normal flush post-open tail (cases 8–13) is never entered on cancel recovery.

**Rationale**:

- Cancelling mid-flush must leave the device safe and usable: a closed, hot sealer is not ready for the next cycle.
- Temperature-based routing minimizes delay when cold (fast homing or immediate ready) while enforcing cool-down when the heater has been active.
- Reusing `startMotorHoming()` for all open/reset paths avoids duplicating open logic and matches the established “known open position” routine used elsewhere.
- Dedicated case 14 avoids patching cases 7–8, which couple open with bag feed and backup timers inappropriate for cancel.
- `flushCancelArmed` clearing at cancel accept prevents held-button re-entry into cancel logic during case 14 while `isFlushing` remains true.
- Cancel recovery LED UX (ack flash, then all-on until complete) gives a distinct operator signal without reusing the flush progress bar, which would misrepresent passive cool/homing as normal flush progress.
- A single `completeCancelRecoveryReady()` exit keeps cold-immediate and homing-complete paths equivalent for operators and diagnostics.

## Heater tolerance gap enforcement policy (2C minimum)

The system now enforces a minimum 2C separation between `heaterLowerToleranceC` and `heaterUpperToleranceC` using a split policy:

- Bluetooth interface (`toilet_bluetooth_interface.py`) performs strict validation and rejects updates when `heaterUpperToleranceC - heaterLowerToleranceC < 2.0`.
- Firmware (`toilet_kat_change.ino`) acts as a safety backstop for non-compliant clients by auto-correcting invalid pairs to `heaterLowerToleranceC = heaterUpperToleranceC - 2.0` and continuing operation.

Rationale:

- Operator-facing tools should fail fast and clearly when a parameter set is invalid.
- Firmware must remain resilient even if a third-party or stale client bypasses interface validation.
- The chosen correction direction prioritizes keeping the requested upper bound while lowering the ON threshold, which preserves process continuity and biases behavior toward safer/lower heating when payloads are malformed.
- Applying the same normalization at BLE ingest and EEPROM load prevents legacy or corrupted persisted values from violating the minimum gap rule after reboot.

## Error log persistence and BLE retrieval

The firmware persists error codes, crashes, brownouts, and runtime faults to a file on SPIFFS, retrievable over BLE via chunked `GET_LOGS` so users can share logs with support when troubleshooting.

**What is logged**:

- **Reset/crash/brownout**: `esp_reset_reason()` at boot for unexpected resets (panic, WDT, brownout, SDIO). Normal power-on and software resets are skipped.
- **Runtime errors**: When `LEDErrorCode()` is called (ERROR_CODE 1–5, 7–10) or when error 6 is logged via `logError()` in flush step 6: motor timeout, low battery, heater overheat, motor fault, heater current fail, heater max wall time (advisory), EEPROM invalid, task WDT unhealthy.
- **EEPROM invalid (ERROR_CODE 7)**: Full reason from `enterEEPROMInvalidErrorState()`. Steady LED 7 indicator; **blocks flush** at preflight until recovered via verified BLE param write.
- **OTA failures**: When `setOTAState(OTA_ERROR)` is invoked.
- **OTA boot diagnostics**: `ota_boot`, `ota_boot_fail`, `ota_rollback`, `ota_boot_ok`, `ota_spiffs_capture` while verifying or running a recently OTA-installed partition. NVS snapshot available via `GET_OTA_DIAG`.
- **MCP unavailable**: When I2C expander init fails after retries.
- **Power tests** (`power_test` log type): Battery/heater preflight, boot heater skip, flush case 0 gates, loaded VMON measurements, and `homing_defer` events (boot skip, retry, completion) via `logPowerTestEvent()`. SPIFFS persistence is selective: routine boot battery/heater PASS paths are Serial/BLE only; flush preflight PASS collapses to one summary line; failures retain full detail.
- **Flush lifecycle**: **`flush_event`** always persisted (start / complete / cancel / abort). **`flush_step`** SPIFFS only when DEV mode is enabled. `flush_status` ticks not logged.

**Context for runtime errors**: Each runtime error log includes flush/feed state (`step`, `cut`, `feed`), sensor values (`bat`, `temp`, `m1A`, `heaterA`), and fan status (`off`, `forward`, `reverse`) to aid diagnostics.

**Storage**: SPIFFS file `/errors.txt`. Max **75 KB** (`MAX_LOG_SIZE`); trim to **50 KB** when approaching full; **10 KB** headroom before sleep trim; OTA prep trims to **40 KB**. Line length capped at 200 chars. Boot checkpoints and boot timing are **Serial only** (not SPIFFS). `boot_status` is SPIFFS only for abnormal reset reasons.

**Retrieval**: BLE command `GET_LOGS` or `GET_LOGS:<offset>`. Response `LOGS:<offset>:<length>:<data>` (chunked, ~450 bytes per chunk) or `LOGS_END`. Also `GET_OTA_DIAG` for NVS OTA rollback metadata. No trust handshake required so diagnostics work even when the user cannot complete trust (e.g. broken flush button).

**Rationale**:

- Support needs visibility into device failures; on-device logs survive power cycles and are accessible without a debugger.
- Bounded size prevents unbounded flash wear and memory use.
- Chunked retrieval fits BLE MTU limits (~512 bytes).
- No auth for GET_LOGS keeps diagnostics available when trust flow cannot be completed.
- Rich context (flush step, sensors, fan) helps support correlate failures with process state.

## Hardware matrix history and rollback metadata (on-device, offline)

The hardware matrix stores both current and previous values per component directly on-device (no cloud dependency) so service users can inspect what was installed before an upgrade and support rollback workflows.

Per component, the persisted record should include:

- `current_version`
- `current_description`
- `install_date` (ISO 8601 date, `YYYY-MM-DD`)
- `previous_version`
- `previous_description`
- `previous_install_date` (ISO 8601 date, `YYYY-MM-DD`)

Update logic (single component update over BLE):

1. Validate component name and payload bounds.
2. Read existing component record.
3. Copy current fields to previous fields:
   - `previous_version = current_version`
   - `previous_description = current_description`
   - `previous_install_date = install_date`
4. Write new current fields from request:
   - `current_version = new_version`
   - `current_description = new_description`
   - `install_date = new_install_date` (ISO 8601)
5. Persist to SPIFFS (`/hw_matrix_active.bin` + `/hw_matrix_lkg.bin`) and verify the write before ACK.

Rationale:

- Enables offline serviceability: technicians can see pre-upgrade component metadata without network access.
- Supports practical rollback decisions by preserving immediate historical context on-device.
- Keeps storage bounded and deterministic by retaining one previous snapshot per component (instead of unbounded history).
- Provides consistent parsing/sorting across firmware and Python tools by standardizing date format to ISO 8601.
- **SPIFFS, not NVS:** the NVS partition is 16 KB. Each matrix blob is ~2.6 KB; storing active + last-good and then rewriting both requires a second copy before the old pages can be erased. After EEPROM, OTA diag, and (legacy) HWCFG occupancy, `nvs_set_blob` returns `ESP_ERR_NVS_NOT_ENOUGH_SPACE` and `SET_HW_COMPONENT` fails with `PERSIST_FAIL` (seen when switching CONTROL_PANEL 2.2 → 2.0). HWCFG already moved to SPIFFS for the same reason. Firmware ≥ 4.2.8 writes the matrix to SPIFFS, migrates any NVS copy on boot, then erases the NVS keys.

## Control panel pinout versioning (CONTROL_PANEL silk 2.0 / 2.2)

The control panel uses an MCP23017 I/O expander (I2C `0x20`) for LEDs and button inputs.

**Background**:

- Silk **2.0** (matrix version `"2.0"`, migrated from legacy stored `"5"` on first boot of firmware ≥ 4.2.7): flush on ESP32 **GPIO2**, feed on MCP pin 15, original 14-LED map.
- Silk **2.2** (matrix version `"2.2"`, schematic “Control Panel V6.2”): same LED map as 2.0; flush on MCP pin 7, feed on MCP pin 15; both buttons diode-OR onto GPIO2 for wake/trust only.
- An earlier firmware experiment (`CONTROL_PANEL` version `"6"`, `ledPinsV6`, MCP6/MCP14) remains **dormant** in code — it is not used for silk 2.2 and must not be offered in the app.

**Pinout table** (firmware read paths):

| Function | Silk 2.0 (`"2.0"`) | Silk 2.2 (`"2.2"`) | Dormant v6 (`"6"`) |
|----------|--------------------|--------------------|--------------------|
| Button 1 (flush) | ESP32 GPIO2 | MCP23017 pin 7 | MCP23017 pin 6 |
| Button 2 (feed) | MCP23017 pin 15 | MCP23017 pin 15 | MCP23017 pin 14 |
| Wake / light sleep | GPIO2 (flush only) | GPIO2 via diode-OR (either button) | GPIO2 via diode-OR |
| LED map | `ledPinsV2_0` (original) | `ledPinsV2_0` (same as 2.0) | `ledPinsV6` (remapped UI 3/5) |

Full 14-LED UI-order table for production silk 2.0 / 2.2 (`ledPinsV2_0`): `{1, 9, 13, 14, 10, 6, 11, 12, 8, 0, 2, 3, 4, 5}`

**Firmware behavior**:

- Pinout is selected from the on-device hardware matrix `CONTROL_PANEL` version (`"2.0"`, `"2.2"`, or dormant `"6"`). Unknown / not-yet-migrated `"5"` falls back to V2.0 pinout; firmware one-time migrates stored `"5"` → `"2.0"` on matrix load.
- On silk **2.2**, flush/feed/battery dual-press and DEV hold use `readControlPanelButton1()` / `readControlPanelButton2()` (MCP7 + MCP15). GPIO2 stays the wake/trust/sleep line. If MCP7 is not low and feed is not pressed, a low GPIO2 is still accepted as flush, so a silk 2.0 panel stored as `"2.2"` is not a silent flush button. Feed-down suppresses that fallback, so a 2.2 feed press (which also pulls GPIO2) does not look like flush.
- On silk **2.0**, flush uses GPIO2 and feed uses MCP15; dual-button gestures require GPIO2 **and** MCP15.
- LED I/O uses `getLedPin(uiIndex)` → `ledPinsV2_0` for both 2.0 and 2.2.
- Optional compile-time `CONTROL_PANEL_PINOUT_OVERRIDE`: `0` = matrix; `20` = 2.0; `22` = 2.2; `6` = dormant v6.

**Configuration paths**:

- **Field / production**: App SUPPORT MODE (`SET_HW_COMPONENT:CONTROL_PANEL:<ver>:<YYYY-MM-DD>:CONTROL INTERFACE FOR DEVICE`, where `<ver>` is `2.0` or `2.2`) or HWCFG apply. Requires firmware ≥ 4.2.7 for `"2.2"`.
- **Development**: `-DCONTROL_PANEL_PINOUT_OVERRIDE=22` (or `20` / `6`) at build.

**Rationale**:

- **Single firmware binary**: one image supports both silk revisions; pinout is data in the hardware matrix.
- **Factory default**: boards with no stored matrix are initialized to `"2.2"`. A stored `"2.0"`, `"2.2"`, or `"6"` is left unchanged on update. Legacy stored `"5"` still migrates to `"2.0"`.
- **Separation of wake vs logic on 2.2**: GPIO2 stays on the RTC wake path; MCP reads distinguish flush from feed.
- **No v6 remap for 2.2**: silk 2.2 keeps the original LED map; only button MCP pins change.

## BLE trust confirmation uses GPIO2 (SW1), not version-aware button reads

The BLE trust handshake requires a physical button press near the device before privileged commands (parameter writes, hardware updates) are allowed.

**Behavior**:

- Firmware always reads ESP32 **GPIO2** (`controlPanelWake` / connector **SW1**) to confirm trust during `TRUST_WAITING`, regardless of `CONTROL_PANEL` version.
- **Silk 2.0**: GPIO2 is wired to the flush button only; only flush confirms trust.
- **Silk 2.2**: GPIO2 is driven by a diode-OR from both panel buttons; either button confirms trust. Flush vs feed for normal operation uses MCP pins 7 and 15 respectively.
- Trust is a proximity gate, not a flush action; using GPIO2 keeps pairing compatible with all control panel revisions and aligned with wake/sleep paths (no MCP dependency for trust).

**Rationale**:

- One stable confirmation signal across silk 2.0 and 2.2 without duplicating pinout logic in the trust path.
- Matches hardware wake wiring on 2.2 (both buttons already pull SW1 low).
- Avoids trust failures when MCP expander reads differ from the GPIO2 wake line.

## Flush owns control-panel LEDs until complete, cancel, or abort

Flush progress is the only LED owner while `isFlushing` or `flushCancelRecoveryActive`. Idle writers (trust timeout/confirm, OTA/trust `slowCircleLeds()`, battery-display exit) must not blank the panel during that window. Trust **flags** still reset on connect/disconnect; the matching LED clear waits until `loop()` and only runs when the flush does not own the panel.

Each 90 ms progress tick advances the remaining bar (HIGH for UI indexes `0..ledIndex`, LOW above). Drain stays monotonic. The loop repaints that pattern, the completion cue, and cancel-recovery all-on from a shadow with one `writeGPIOAB` every pass, so a failed per-pin read-modify-write cannot leave the panel dark. Blocking error flashes (`LEDErrorCode`) still take over after `stopEverything()` clears flush ownership.

A failed MCP23017 transaction is not a button press. Expander samples count as released unless the GPIOAB read completes. Flush cancel needs two consecutive loop samples that read pressed (`noteFlushCancelSample()`), so one failed or released sample clears the streak and cannot call `acceptFlushCancel()`. Silk 2.0 flush is GPIO2, not the expander; only the MCP-backed buttons use the failed-read rule. This path does not look at the BLE connection.

BLE connect, disconnect, and `TRUST_CANCEL` do not read the MCP, cancel the flush, or call `stopEverything()`. They only set `pendingIdleLedClear`. `loop()` applies that clear when the flush does not own the panel. Re-advertising after disconnect does not `delay(500)` while a flush owns the panel.

## Hardware DEV mode toggle via dual-button hold

Holding both control panel buttons for 10 seconds while **DEV mode is off** enables persisted DEV mode via `setDevModeEnabled(true)`. A short simultaneous dual press shows the battery unless a flush is running, in which case it cancels the flush.

When **DEV mode is on**, the same dual-button hold gesture does **not** turn DEV mode off at 10 seconds. Instead, at 10 seconds the device gives warning feedback (double beep + brief LED flash). If both buttons remain held for **20 seconds total** from a battery-read dual press, the device performs a **factory firmware rollback** (same outcome as BLE `OTA_ROLLBACK_FACTORY`). Turn DEV mode off via BLE `SET_DEV_MODE:0` or the app.

**Behavior**:

- **Not flushing**: short dual press shows battery level on the LEDs and starts the dual-button hold timer. It does not call `stopEverything()`. Homing and jam reverse keep running. An in-progress manual feed is stopped first, including the sealer fan, so the heater load test is not stacked on the auger and releasing the buttons cannot leave M2 running. LEDs auto-clear a few seconds after release.
- **Flushing**: short dual press runs flush cancel recovery via `acceptFlushCancel()`, not `stopEverything()`.
- **DEV off**, 10-second continuous dual hold: enable DEV mode (persisted in NVS); from the battery-read path (`dualButtonHoldActive`); blocked while an OTA window is active or a flush is running.
- **DEV on**, 10-second hold: warning only (no DEV toggle off).
- **DEV on**, 20-second continuous dual hold: factory partition rollback and reboot; same battery-read and OTA guards as the DEV-on path above.
- OTA firmware updates are app-only: send `ENABLE_OTA` over BLE; there is no hardware path to OTA mode.

**Rationale**:

- OTA entry via a hidden button sequence is redundant now that the app handles firmware updates.
- A hardware DEV mode toggle remains useful for field debugging (inactivity deep sleep disabled) without requiring the app.
- Factory rollback via hardware is deliberately hard to trigger (DEV on + 20 s hold on a battery-read dual press, and not during a flush) to avoid accidental customer rollbacks.
- A battery-read dual press must not call `stopEverything()`. That call cleared `motorHomingActive` without the mechanism being open, and the next flush hold was then allowed to start. During a flush, dual press still cancels the flush.
- Dual-button flush cancel predates single-button cancel and must work on first simultaneous press without the `flushCancelArmed` release-then-press debounce.

## BLE payload chunking in the Python client

The Python BLE client (`toilet_bluetooth_interface.py`) splits large writes into chunks when sending to GATT characteristics.

**Why**: BLE GATT writes are limited by the ATT MTU. Each `write_gatt_char` call can send at most `MTU - 3` bytes (3 bytes reserved for ATT protocol overhead). The default MTU is 23 bytes, so only ~20 bytes can be sent per write. Even with negotiated MTU (e.g. 185), payloads larger than `MTU - 3` must be split.

**What gets chunked**: Parameter writes (22-float CSV), long commands, and any framed payloads that exceed the per-write limit. The client uses `_write_ble_payload_chunked` to split payloads and send them sequentially.

**Rationale**:

- BLE_APP_MIGRATION_SPEC does not require framed payloads; the protocol is plain UTF-8. Chunking is a transport-layer necessity, not a protocol requirement.
- Chunk size is derived from `client.mtu_size` (or 23 if unknown) minus 3.
- Optional `BLE_CHUNK_PACING_S` allows inserting delays between chunks to avoid overwhelming slower stacks (e.g. some Android BLE implementations).

## Idle charging detection (`isCharging`)

Firmware infers charging from idle VMON_CAL mV drift (same 5 s trimmed ADC samples as full-anchor learn), not from a charger-present GPIO.

**Measurement**:

- Keep up to 60 samples (~5 min). Gate only after ≥8 samples (enough for 4+4 edge means) and span ≥45 s.
- `rise` = mean(newest 4) − mean(oldest 4).
- `slope` = least-squares fit of all history samples in mV/min.
- A ≥5 mV single-step drop vs the previous sample clears history (unplug / sag).

**Assert / clear (hysteresis)**:

- Assert `isCharging` if `rise >= 5.0 mV` **or** `slope >= 1.0 mV/min`.
- Clear only if `rise <= 0 mV` **and** `slope <= 0 mV/min` (flat or falling on both metrics).

**Rationale**:

- Early thresholds (0.5 mV rise / 0.1 mV/min slope) were too sensitive: plugging in a charger causes an immediate open-circuit → charging voltage step that then ripples through the long n=60 window and looks like a lasting positive slope even when the pack is not still climbing meaningfully.
- Raising assert to **5 mV rise** and **1 mV/min slope** requires a real sustained climb (or a large edge-to-edge lift) before LED/charge UI treats the unit as charging.
- Clear at **≤0 rise and ≤0 slope** (not a mid-band hysteresis) so after a charge session ends, residual positive noise in the long window does not keep `isCharging` latched forever; once the history is truly flat/falling, the flag drops. Assert stays high enough that reconnect noise alone is unlikely to re-arm.
- Still OR-based on assert: either a clear smoothed step or a sustained LS slope is enough. Both clear checks must pass to drop the flag.
- `isCharging` drives charging LED UX. It does not gate upward full-anchor learn.

## Battery full-anchor ratchet (`vFullMv`)

Board-to-board VMON readings at the same pack voltage vary, largely because of Zener leakage into the battery voltage divider. A single factory quadratic (`battMvCalA/B/C` on eFuse-calibrated `analogReadMilliVolts`) therefore cannot place “12.6 V full” correctly on every unit.

**Approach**: treat 100% / terminal charge as a **learned** full-scale VMON_CAL mV (`vFullMv`). Start deliberately **low**, then **ratchet upward only** when idle samples look like a stable higher mean. A pack must be present: NTC OPEN freezes `vFullMv`.

**Measurement domain**:

- Learn uses trimmed-mean `analogReadMilliVolts(batteryVoltagePin)` (`mvCal` / `VMON_CAL`), same domain as idle charging detection — not raw `analogRead` counts and not the quadratic volts used for assess.
- Sampling is shared with `updateChargingDetection()` (one ADC pass per 5 s idle interval). Busy paths (flush, heater, motor, assess, OTA) and a 60 s post-load settle skip learn updates. A ≥5 mV drop clears the learn window (unplug / sag).

**Stability gate**:

- Keep a 6-sample window of idle means.
- Compare `mean(window)` to the stored anchor; require a full window (`n == 6`) and `stdev <= LEARN_STDEV_MAX_MV` (1.0 mV).
- **No `isCharging` gate**: raise whenever a stable higher idle mean is observed. Slow or already-full packs can miss the 5 mV / 1 mV/min charge latch.

**Ratchet**:

- Raise only when a pack is present and `mean − vFullMv > LEARN_MIN_DELTA_MV` (0.1 mV). The comparison uses the plain mean. `vFullMv` already includes the store pad, so a later mean must clear that padded anchor.
- When that gate passes, set `vFullMv` to `mean + LEARN_ANCHOR_PAD_MV` (1.5 mV) in one step. The pad is applied only on store, not added again on the next comparison. The 6-sample stdev check is the stability gate, so there is no per-update millivolt cap.
- An anchor already saved without the pad is left as-is until the next accepted raise. It does not get 1.5 mV added on boot.
- Floor at `VFULL_MV_MIN` (1500) only — **no soft upper clamp**; persist learned state; emit `[batt_full_learn] ...` on USB Serial + BLE serial (`SerialBLE_println`) and append the same line to `GET_LOGS`.
- Never auto-lower for normal noise. If learned `vFullMv` overshoots in the field, reset via BLE `RESET_BATTERY_CAL` (dev mode).

**Parameters and persistence**:

- BLE / material params (`PARAM_COUNT` 36): `vFullMvSeed` (default 1550) — initial seed when learn state is empty; writable with other material params. Seed write sanity uses `VFULL_MV_HARD_MAX` (2200); learned value is not soft-capped.
- Material param EEPROM schema: production units are **V2**; this firmware bumps to a single **V3** that stores `battMvCalA/B/C` + `vFullMvSeed` (unshipped interim V3/V4 layouts collapsed into this V3).
- Separate EEPROM block (after flush count): magic + schema + learned `vFullMv` only. Missing/invalid → seed from `vFullMvSeed`. Schema bump keeps a valid learned `vFullMv` and rewrites schema/magic.

**Reported volts (12.6 V ↔ `vFullMv`)**:

- Factory BLE params `battMvCalA/B/C` stay unchanged.
- `batteryVoltageFromMvCal()` applies a **constant post-quadratic offset**:
  `V = V_quad(mv) + (12.6 − V_quad(vFullMv))` when `V_quad(vFullMv)` is finite and in ~8–16 V; otherwise return raw quadratic.
- Guarantees `batteryVoltageFromMvCal(vFullMv) == 12.6`. Offset preserves sag deltas (idle − load). All `sampleBatteryVoltage` / assess / debug paths pick this up automatically.
- LED / `GET_BATTERY` / display still use existing assess `usablePercent` on these corrected volts (no separate mV endpoint SoC map).
- Support / Contact Support: BLE `GET_BATTERY_DEBUG` returns ADC, VMON_CAL mV, corrected Battery V, `charging`, learned `vFullMv`, and seed so the app can attach a battery-calibration section to support emails without relying on dual-button UART spam. Overshoot correction is `RESET_BATTERY_CAL`.
- If corrected **vIdle > 12.6 V** (typical while seed is still low and offset is optimistic), SoC is capped so the bar lights **all but 3 LEDs** (`ceil((totalLeds-3)*100/totalLeds)` → 79% on a 14-LED panel) instead of showing full.
- Battery display while charging: flash the **single tip LED** by default. Chase the **first 3 LEDs** (UI 0–2) **backwards** (2→1→0) when smoothed VMON rise `> 25 mV` **or** when corrected `vIdle > 12.6 V` (same animation for strong charge / unanchored overshoot).

**Rationale**:

- **Board variability**: Zener/divider spread moves the VMON reading at true 12.6 V by tens to >100 mV across boards; a fixed curve either never hits 100% or saturates early.
- **Start low, ratchet up on a stable higher idle mean**: seed defaults to 1550 mV. The 6-sample window, 1.0 mV stdev, 60 s post-load settle, and 1.5 mV store pad keep a noisy idle from racing the anchor.
- **No charge gate**: a slow or already-full pack can miss `isCharging`. Learn still requires idle, settle, window, and stdev.
- **Monotonic learn**: discharge, load sag, and brief ADC glitches must not pull the full point down.
- **Mean over max**: with ~0.5–0.6 mV sample noise on a flat pack (about 1.8 mV peak to peak, window max about 0.6–1.1 mV above the mean), `max(window)` is the noisy high of that window. The comparison stays on the mean. Storing `mean + 1.5 mV` puts the anchor above that noise, so a later single sample usually stays under `vFullMv` and the corrected idle voltage stays at or under 12.6 V instead of tripping the 79% / still-calibrating cap. The next plain mean has to rise by about 1.6 mV before another raise is accepted, which this noise does not do.
- **Minimum raise delta**: require `mean − vFullMv > 0.1 mV` before EEPROM write / `[batt_full_learn]` log. The 1.5 mV pad is not part of this comparison.
- **Seed/max as BLE params**: service can tune initial optimism and hard ceiling without a rebuild; learned peak stays independent of material CSV so bag changes do not wipe board calibration.
- **mV learn + volt offset**: learn the divider error in VMON mV; correct displayed/assess volts with an additive offset so learned full ↔ 12.6 V without rewriting material `battMvCalC` or stretching sag.

## No-battery voltage path (`mv10`)

`BATT_TEMP_ERR:OPEN` means no pack. That path does not use the 12.6 V shift.

**Map**:

- `V = 10.0 + (mv - mv10) * 0.01185`, then cap reported V at 14.7.
- `k = 0.01185 V/mV` is shared. Do not use 5.545.
- Seed `mv10` at 1500 mV so a fresh board reads high until it learns.
- EEPROM schema 2 stores `mv10` beside `vFullMv`. Schema 1 keeps `vFullMv` and seeds `mv10`.

**Learn**:

- Idle `mv10` moves only from a stable 6-sample window, stdev at most 1.0 mV, after the 60 s post-load settle.
- If that idle mean would report above 14.7 V, set `mv10 = (mean + 1.5 mV) - (14.7 - 10.0) / k`.
- A brownout uses the RTC snapshot, not a post-reboot read. Stable idle needs the 6-sample window. Stable loaded needs heater high, failed reads within trim, and stdev at most 2.0 mV.
- Brownout sets `mv10 = brownoutMv + (10.0 - 9.5) / k`. Do not store the raw 9.5 V mV as `mv10`.
- A normal loaded pulse with no brownout does not set `mv10`.
- While NTC is OPEN, do not update `vFullMv`.

**Sag**:

- Do not block flush, heater, or homing on the 10.0 V floor.
- Keep the heater pulse and log loaded voltage.
- Hardware brownout stops a collapsed rail. After reboot, log `brownout_low_power` and report error 2 without blocking the next flush.

**One assess per homing start**: On the no-battery path, one assess is all it needs — if the check already passed, do not immediately check again (no duplicate pre-home pulse).

**Bounds**:

- 9.5 V brownout, 10.0 V anchor, 14.7 V cap.
- Battery path keeps the 10.0 V floors and 12.6 V pin.
