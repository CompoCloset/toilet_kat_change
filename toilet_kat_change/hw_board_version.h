#pragma once
// Main-board identity and the only pin maps. ESP32-S3 EFUSE_BLK3 is BLOCK_USR_DATA.
// Byte 0 == 0x02 selects kMainBoardPinsV2. Any other value selects kMainBoardPinsV1.
// Firmware reads the eFuse. Firmware does not burn it.
// Test sketches include this same header. Edit a version's pins here only.

#include <Arduino.h>
#include "esp_efuse.h"
#include "esp_timer.h"
#include "esp_private/esp_clk.h"

static const uint8_t MAIN_BOARD_VERSION2_EFUSE = 0x02;
static const uint64_t MAIN_BOARD_WDT_PET_US = 65000;

struct MainBoardPins {
  const char* versionName;
  uint8_t m1Dir;
  uint8_t m1Pwm;
  uint8_t m1En;
  uint8_t m1Fault;
  uint8_t m2Dir;
  uint8_t m2Pwm;
  uint8_t m2En;
  uint8_t m2Fault;
  uint8_t heater;
  uint8_t gpio4;              // Version 1: fan power enable. Version 2: FLTB heater fault.
  bool gpio4IsHeaterFault;
  bool sharedMotorPwm;        // Version 2: both motors use m1Pwm, and both faults are m1Fault.
  uint8_t fanPwm;
  uint8_t fanDir;
  uint8_t wdtSet1;            // Version 2 only. Zero on version 1.
  uint8_t wdtSet0;
  uint8_t wdtWdi;
  float heaterVoltsPerAmp;    // Version 1 INA169 ~2 V/A. Version 2 MP5061, 10k IMON = 0.1 V/A.
  int heaterDetectAdc;        // Counts that mean the heater is actually drawing current.
};

static const MainBoardPins kMainBoardPinsV1 = {
    "version 1",
    1, 42, 48, 40,
    3, 13, 9, 11,
    17,
    4, false, false,
    47, 21,
    0, 0, 0,
    2.0f, 200};

static const MainBoardPins kMainBoardPinsV2 = {
    "version 2",
    1, 42, 48, 40,
    3, 42, 9, 40,
    17,
    4, true, true,
    47, 21,
    11, 13, 41,
    0.1f, 40};

inline uint8_t readMainBoardEfuseByte() {
  return (uint8_t)(esp_efuse_read_reg(EFUSE_BLK3, 0) & 0xFF);
}

inline bool isMainBoardVersion2() {
  return readMainBoardEfuseByte() == MAIN_BOARD_VERSION2_EFUSE;
}

inline const MainBoardPins& mainBoardPins() {
  return isMainBoardVersion2() ? kMainBoardPinsV2 : kMainBoardPinsV1;
}

inline void configureMainBoardPins(const MainBoardPins& pins) {
  pinMode(pins.m1Dir, OUTPUT);
  pinMode(pins.m1Pwm, OUTPUT);
  pinMode(pins.m1En, OUTPUT);
  pinMode(pins.m1Fault, INPUT);
  pinMode(pins.m2Dir, OUTPUT);
  pinMode(pins.m2En, OUTPUT);
  digitalWrite(pins.m1En, HIGH);
  digitalWrite(pins.m2En, HIGH);
  // Heater PWM is attached by the sketch. pinMode here would detach that LEDC
  // channel, so the boot current test would see no heater current.
  pinMode(pins.fanDir, OUTPUT);
  if (pins.sharedMotorPwm) {
    pinMode(pins.gpio4, INPUT);
  } else {
    pinMode(pins.m2Pwm, OUTPUT);
    pinMode(pins.m2Fault, INPUT);
    pinMode(pins.gpio4, OUTPUT);
    digitalWrite(pins.gpio4, LOW);
  }
}

inline uint64_t& mainBoardWatchdogLastPetUs() {
  static uint64_t lastPetUs = 0;
  return lastPetUs;
}

inline esp_timer_handle_t& mainBoardWatchdogTimer() {
  static esp_timer_handle_t timer = nullptr;
  return timer;
}

inline void petMainBoardWatchdog(void* /*arg*/) {
  digitalWrite(kMainBoardPinsV2.wdtWdi, LOW);
  delayMicroseconds(2);
  digitalWrite(kMainBoardPinsV2.wdtWdi, HIGH);
  mainBoardWatchdogLastPetUs() = esp_clk_rtc_time();
}

// Call only after mainBoardPins().sharedMotorPwm is true.
// SET0 and SET1 stay high. The timer pets WDI so delay() cannot miss the window.
// A second start restarts the same timer. Deep sleep stops the timer. The
// watchdog reset track is removed, so a missed pet holds the heater off only.
inline void startMainBoardWatchdog() {
  const MainBoardPins& pins = kMainBoardPinsV2;
  pinMode(pins.wdtSet1, OUTPUT);
  pinMode(pins.wdtSet0, OUTPUT);
  digitalWrite(pins.wdtSet1, HIGH);
  digitalWrite(pins.wdtSet0, HIGH);
  pinMode(pins.wdtWdi, OUTPUT);
  digitalWrite(pins.wdtWdi, HIGH);

  esp_timer_handle_t& timer = mainBoardWatchdogTimer();
  if (timer != nullptr) {
    esp_timer_stop(timer);
    esp_timer_start_periodic(timer, MAIN_BOARD_WDT_PET_US);
    return;
  }

  esp_timer_create_args_t args = {};
  args.callback = &petMainBoardWatchdog;
  args.dispatch_method = ESP_TIMER_TASK;
  args.name = "wdi";
  args.skip_unhandled_events = true;
  if (esp_timer_create(&args, &timer) != ESP_OK) {
    timer = nullptr;
    return;
  }
  esp_timer_start_periodic(timer, MAIN_BOARD_WDT_PET_US);
}

// Stops the periodic pet. SET1 and SET0 stay high. Does not pulse WDI.
inline void stopMainBoardWatchdog() {
  esp_timer_handle_t timer = mainBoardWatchdogTimer();
  if (timer != nullptr) {
    esp_timer_stop(timer);
  }
  const MainBoardPins& pins = kMainBoardPinsV2;
  digitalWrite(pins.wdtSet1, HIGH);
  digitalWrite(pins.wdtSet0, HIGH);
}
