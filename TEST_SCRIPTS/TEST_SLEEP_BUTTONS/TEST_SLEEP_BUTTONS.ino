#include <esp_sleep.h>
#include <driver/rtc_io.h>
#include <Wire.h>
#include <Adafruit_MCP23X17.h>
#include "esp_private/esp_clk.h"
#include "hw_board_version.h"

// V6 light-sleep test with the control panel.
// TPS3436 WD-EN is tied to 3.3 V. SET1 GPIO11 and SET0 GPIO13 stay high.
// Falling edge on WDI GPIO41 every 65 ms (safe band 50-80 ms).
// GPIO2 is the diode-OR of both panel buttons to ground. Sleep has no timeout.
// Either button wakes the chip. All MCP LEDs stay on for 3 s, one beep per second.
// A reset runs setup() and plays 10 fast beeps. Light sleep does not.

const int controlPanelWake = 2;
const int buzzerPin = 38;
const uint8_t wdtSet1Pin = kMainBoardPinsV2.wdtSet1;
const uint8_t wdtSet0Pin = kMainBoardPinsV2.wdtSet0;
const uint8_t wdtWdiPin = kMainBoardPinsV2.wdtWdi;

const int button1Pin = 7;
const int button2Pin = 15;
const int ledPins[] = {1, 9, 13, 14, 10, 6, 11, 12, 8, 0, 2, 3, 4, 5};
const int totalLeds = sizeof(ledPins) / sizeof(ledPins[0]);

const uint64_t AWAKE_US = 3000000;
const uint64_t BEEP_INTERVAL_US = 1000000;
const uint64_t WDT_PET_INTERVAL_US = 65000;
const uint64_t WDT_MIN_SLEEP_US = 5000;

TwoWire myI2C = TwoWire(0);
Adafruit_MCP23X17 mcp;
bool mcpOk = false;
uint64_t lastPetUs = 0;
bool mainBoardVersion2 = false;

void petWatchdog() {
  if (!mainBoardVersion2) {
    return;
  }
  digitalWrite(wdtWdiPin, LOW);
  delayMicroseconds(2);  // tP-WD minimum is 500 ns
  digitalWrite(wdtWdiPin, HIGH);
  lastPetUs = esp_clk_rtc_time();
}

void serviceWatchdog() {
  if (esp_clk_rtc_time() - lastPetUs >= WDT_PET_INTERVAL_US) {
    petWatchdog();
  }
}

void waitWithPet(uint64_t durationUs) {
  uint64_t startUs = esp_clk_rtc_time();
  while (esp_clk_rtc_time() - startUs < durationUs) {
    serviceWatchdog();
  }
}

void beepOnce() {
  digitalWrite(buzzerPin, HIGH);
  waitWithPet(25000);
  digitalWrite(buzzerPin, LOW);
}

void restartChirp() {
  for (int i = 0; i < 10; i++) {
    digitalWrite(buzzerPin, HIGH);
    waitWithPet(20000);
    digitalWrite(buzzerPin, LOW);
    waitWithPet(40000);
  }
}

void turnAllLEDsOn() {
  if (!mcpOk) {
    return;
  }
  for (int i = 0; i < totalLeds; i++) {
    mcp.digitalWrite(ledPins[i], HIGH);
  }
}

void turnAllLEDsOff() {
  if (!mcpOk) {
    return;
  }
  for (int i = 0; i < totalLeds; i++) {
    mcp.digitalWrite(ledPins[i], LOW);
  }
}

void awakeBeeping() {
  uint64_t startUs = esp_clk_rtc_time();
  uint64_t nextBeepUs = startUs;
  while (esp_clk_rtc_time() - startUs < AWAKE_US) {
    serviceWatchdog();
    if (esp_clk_rtc_time() >= nextBeepUs) {
      beepOnce();
      nextBeepUs += BEEP_INTERVAL_US;
    }
  }
  digitalWrite(buzzerPin, LOW);
}

bool buttonPressed() {
  if (rtc_gpio_get_level((gpio_num_t)controlPanelWake) != 0) {
    return false;
  }
  // ext0 is level triggered. A single low sample during the pet wake is not a press.
  uint64_t startUs = esp_clk_rtc_time();
  while (esp_clk_rtc_time() - startUs < 10000) {
    serviceWatchdog();
    if (rtc_gpio_get_level((gpio_num_t)controlPanelWake) != 0) {
      return false;
    }
  }
  return true;
}

void sleepUntilButton() {
  pinMode(controlPanelWake, INPUT_PULLUP);
  // Level wake: a button already held at sleep entry is the wake, not something to wait out.
  if (digitalRead(controlPanelWake) == LOW) {
    return;
  }

  // rtc_gpio_get_level stays 0 until the pad is an RTC input, which used to
  // skip this loop and look like an immediate wake.
  rtc_gpio_init((gpio_num_t)controlPanelWake);
  rtc_gpio_set_direction((gpio_num_t)controlPanelWake, RTC_GPIO_MODE_INPUT_ONLY);
  rtc_gpio_pulldown_dis((gpio_num_t)controlPanelWake);
  rtc_gpio_pullup_en((gpio_num_t)controlPanelWake);
  waitWithPet(5000);

  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  esp_sleep_enable_ext0_wakeup((gpio_num_t)controlPanelWake, 0);

  while (!buttonPressed()) {
    uint64_t sincePetUs = esp_clk_rtc_time() - lastPetUs;
    if (sincePetUs >= WDT_PET_INTERVAL_US) {
      petWatchdog();
      continue;
    }

    uint64_t remainPetUs = WDT_PET_INTERVAL_US - sincePetUs;
    if (remainPetUs > WDT_MIN_SLEEP_US &&
        esp_sleep_enable_timer_wakeup(remainPetUs - 2000) == ESP_OK) {
      esp_light_sleep_start();
      continue;
    }

    while (esp_clk_rtc_time() - lastPetUs < WDT_PET_INTERVAL_US) {
      if (buttonPressed()) {
        break;
      }
    }
    if (buttonPressed()) {
      break;
    }
    petWatchdog();
  }

  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  rtc_gpio_deinit((gpio_num_t)controlPanelWake);
  pinMode(controlPanelWake, INPUT_PULLUP);
}

void setup() {
  mainBoardVersion2 = isMainBoardVersion2();
  if (mainBoardVersion2) {
    pinMode(wdtSet1Pin, OUTPUT);
    pinMode(wdtSet0Pin, OUTPUT);
    digitalWrite(wdtSet1Pin, HIGH);
    digitalWrite(wdtSet0Pin, HIGH);

    pinMode(wdtWdiPin, OUTPUT);
    digitalWrite(wdtWdiPin, HIGH);
  }
  lastPetUs = esp_clk_rtc_time();

  pinMode(buzzerPin, OUTPUT);
  digitalWrite(buzzerPin, LOW);
  pinMode(controlPanelWake, INPUT_PULLUP);

  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
  Serial.setTxTimeoutMs(0);
#endif
  serviceWatchdog();
  Serial.printf("Main board eFuse 0x%02X, version %s\n",
                readMainBoardEfuseByte(),
                mainBoardVersion2 ? "2" : "1");
  Serial.println("Sleep until GPIO2 low. Awake 3s, all LEDs on.");

  myI2C.begin(6, 7, 100000);
  myI2C.setTimeOut(50);
  for (int attempt = 1; attempt <= 20 && !mcpOk; attempt++) {
    serviceWatchdog();
    if (mcp.begin_I2C(0x20, &myI2C)) {
      mcpOk = true;
    } else {
      waitWithPet(100000);
    }
  }

  if (mcpOk) {
    mcp.pinMode(button1Pin, INPUT_PULLUP);
    mcp.pinMode(button2Pin, INPUT_PULLUP);
    for (int i = 0; i < totalLeds; i++) {
      mcp.pinMode(ledPins[i], OUTPUT);
    }
    turnAllLEDsOff();
  } else {
    Serial.println("MCP23017 unavailable");
  }

  restartChirp();
}

void loop() {
  Serial.println("Wake-Up");
  turnAllLEDsOn();
  awakeBeeping();
  turnAllLEDsOff();
  Serial.println("Sleeping");
  sleepUntilButton();
}
