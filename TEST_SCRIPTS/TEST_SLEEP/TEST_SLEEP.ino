#include <esp_sleep.h>
#include "esp_private/esp_clk.h"
#include "hw_board_version.h"

// V6 light-sleep test. TPS3436 WD-EN is tied to 3.3 V, so it cannot be turned off.
// SET1 GPIO11 and SET0 GPIO13 held high: close window ~5 ms, open window ~124-186 ms.
// One falling edge on WDI GPIO41, 65 ms after the previous one (safe band 50-80 ms).
// The CPU cannot pet during sleep, and GPIO41 is not an LP GPIO, so the 5 s sleep
// is sliced to wake just before each pet. millis() stops in light sleep; the RTC counter does not.
// Cycle: 5 s silent sleep, then 3 s awake with one beep per second.

const int buzzerPin = 38;
const uint8_t wdtSet1Pin = kMainBoardPinsV2.wdtSet1;
const uint8_t wdtSet0Pin = kMainBoardPinsV2.wdtSet0;
const uint8_t wdtWdiPin = kMainBoardPinsV2.wdtWdi;

const uint64_t SLEEP_US = 5000000;
const uint64_t AWAKE_US = 3000000;
const uint64_t BEEP_INTERVAL_US = 1000000;
const uint64_t WDT_PET_INTERVAL_US = 65000;
// Skip light sleep when the next pet is this close. Entry overhead would
// push the falling edge past the safe band.
const uint64_t WDT_MIN_SLEEP_US = 5000;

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

void sleepWithPet(uint64_t durationUs) {
  uint64_t startUs = esp_clk_rtc_time();
  while (esp_clk_rtc_time() - startUs < durationUs) {
    uint64_t nowUs = esp_clk_rtc_time();
    uint64_t sincePetUs = nowUs - lastPetUs;
    if (sincePetUs >= WDT_PET_INTERVAL_US) {
      petWatchdog();
      continue;
    }

    uint64_t remainPetUs = WDT_PET_INTERVAL_US - sincePetUs;
    uint64_t remainSleepUs = durationUs - (nowUs - startUs);
    uint64_t sliceUs = remainPetUs < remainSleepUs ? remainPetUs : remainSleepUs;
    if (sliceUs > WDT_MIN_SLEEP_US &&
        esp_sleep_enable_timer_wakeup(sliceUs - 2000) == ESP_OK) {
      esp_light_sleep_start();
      continue;
    }

    while (esp_clk_rtc_time() - lastPetUs < WDT_PET_INTERVAL_US &&
           esp_clk_rtc_time() - startUs < durationUs) {
    }
    if (esp_clk_rtc_time() - lastPetUs >= WDT_PET_INTERVAL_US) {
      petWatchdog();
    }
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

void setup() {
  mainBoardVersion2 = isMainBoardVersion2();
  // A SET change restarts the frame, so leave both pins high after this.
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

  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
  Serial.setTxTimeoutMs(0);
#endif
  serviceWatchdog();
  Serial.printf("Main board eFuse 0x%02X, version %s\n",
                readMainBoardEfuseByte(),
                mainBoardVersion2 ? "2" : "1");
  Serial.println("Sleep 5s (pet WDI on version 2), awake 3s (beep each second)");
  restartChirp();
}

void loop() {
  sleepWithPet(SLEEP_US);
  awakeBeeping();
}
