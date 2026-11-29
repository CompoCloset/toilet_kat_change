// Buzzer test. Version 2 pets the TPS3436. Version 1 does not drive GPIO11.
// SET1 GPIO11 and SET0 GPIO13 held high: close window ~5 ms, open window ~124-186 ms.
// One falling edge on WDI GPIO41, 65 ms after the previous one (safe band 50-80 ms).
#include "hw_board_version.h"

const int buzzerPin = 38;
const uint8_t wdtSet1Pin = kMainBoardPinsV2.wdtSet1;
const uint8_t wdtSet0Pin = kMainBoardPinsV2.wdtSet0;
const uint8_t wdtWdiPin = kMainBoardPinsV2.wdtWdi;

const unsigned long BEEP_INTERVAL_MS = 1000;
const unsigned long WDT_PET_INTERVAL_MS = 65;

unsigned long lastBeepMs = 0;
unsigned long lastPetMs = 0;
bool buzzerOn = false;
bool mainBoardVersion2 = false;

void petWatchdog() {
  if (!mainBoardVersion2) {
    return;
  }
  digitalWrite(wdtWdiPin, LOW);
  delayMicroseconds(2);  // tP-WD minimum is 500 ns
  digitalWrite(wdtWdiPin, HIGH);
}

void setup() {
  mainBoardVersion2 = isMainBoardVersion2();
  // Set the watchdog pins before anything that can stall.
  // A SET change restarts the frame, so leave both pins high after this.
  if (mainBoardVersion2) {
    pinMode(wdtSet1Pin, OUTPUT);
    pinMode(wdtSet0Pin, OUTPUT);
    digitalWrite(wdtSet1Pin, HIGH);
    digitalWrite(wdtSet0Pin, HIGH);

    pinMode(wdtWdiPin, OUTPUT);
    digitalWrite(wdtWdiPin, HIGH);
  }

  pinMode(buzzerPin, OUTPUT);
  digitalWrite(buzzerPin, LOW);

  lastPetMs = millis();
  lastBeepMs = millis();

  Serial.begin(115200);
  if (millis() - lastPetMs >= WDT_PET_INTERVAL_MS) {
    lastPetMs = millis();
    petWatchdog();
  }

  Serial.printf("Main board eFuse 0x%02X, version %s\n",
                readMainBoardEfuseByte(),
                mainBoardVersion2 ? "2" : "1");
  Serial.println("Buzzer test");
  Serial.println("Beep toggles every second; WDI pets every 65 ms");
}

void loop() {
  unsigned long now = millis();

  if (now - lastPetMs >= WDT_PET_INTERVAL_MS) {
    lastPetMs = now;
    petWatchdog();
  }

  if (now - lastBeepMs >= BEEP_INTERVAL_MS) {
    lastBeepMs = now;
    buzzerOn = !buzzerOn;
    digitalWrite(buzzerPin, buzzerOn ? HIGH : LOW);
    Serial.println(buzzerOn ? "Buzzer ON" : "Buzzer OFF");
  }
}
