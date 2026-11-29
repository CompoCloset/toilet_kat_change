#include <Wire.h>
#include <Adafruit_MCP23X17.h>
#include "hw_board_version.h"

// V6 TPS3436. SET1 and SET0 held high. Falling edge on WDI every 65 ms.
const uint8_t wdtSet1Pin = kMainBoardPinsV2.wdtSet1;
const uint8_t wdtSet0Pin = kMainBoardPinsV2.wdtSet0;
const uint8_t wdtWdiPin = kMainBoardPinsV2.wdtWdi;
const unsigned long WDT_PET_INTERVAL_MS = 65;

// V2.2 control panel: flush MCP7, feed MCP15. LEDs use the v2.0 map.
const int button1Pin = 7;
const int button2Pin = 15;
const int ledPins[] = {1, 9, 13, 14, 10, 6, 11, 12, 8, 0, 2, 3, 4, 5};
const int totalLeds = sizeof(ledPins) / sizeof(ledPins[0]);

TwoWire myI2C = TwoWire(0);
Adafruit_MCP23X17 mcp;

unsigned long lastPetMs = 0;
bool mainBoardVersion2 = false;

void petWatchdog() {
  if (!mainBoardVersion2) {
    return;
  }
  digitalWrite(wdtWdiPin, LOW);
  delayMicroseconds(2);
  digitalWrite(wdtWdiPin, HIGH);
}

void serviceWatchdog() {
  unsigned long now = millis();
  if (now - lastPetMs >= WDT_PET_INTERVAL_MS) {
    lastPetMs = now;
    petWatchdog();
  }
}

void wdtDelay(unsigned long ms) {
  unsigned long start = millis();
  while (millis() - start < ms) {
    serviceWatchdog();
  }
}

void startWatchdog() {
  mainBoardVersion2 = isMainBoardVersion2();
  if (!mainBoardVersion2) {
    return;
  }
  pinMode(wdtSet1Pin, OUTPUT);
  pinMode(wdtSet0Pin, OUTPUT);
  digitalWrite(wdtSet1Pin, HIGH);
  digitalWrite(wdtSet0Pin, HIGH);
  pinMode(wdtWdiPin, OUTPUT);
  digitalWrite(wdtWdiPin, HIGH);
  lastPetMs = millis();
}

void turnAllLEDsOn() {
  for (int i = 0; i < totalLeds; i++) {
    mcp.digitalWrite(ledPins[i], HIGH);
  }
}

void turnAllLEDsOff() {
  for (int i = 0; i < totalLeds; i++) {
    mcp.digitalWrite(ledPins[i], LOW);
  }
}

void flashAllLEDsWithDelay(int times, int delayMs) {
  for (int t = 0; t < times; t++) {
    turnAllLEDsOff();
    wdtDelay(delayMs);
    turnAllLEDsOn();
    wdtDelay(delayMs);
  }
}

void circleLEDsOnce() {
  const int stepDelay = 50;
  turnAllLEDsOff();
  for (int i = 0; i < totalLeds; i++) {
    mcp.digitalWrite(ledPins[i], HIGH);
    wdtDelay(stepDelay);
    mcp.digitalWrite(ledPins[i], LOW);
  }
}

void setup() {
  startWatchdog();

  Serial.begin(115200);
  serviceWatchdog();
  Serial.printf("Main board eFuse 0x%02X, version %s\n",
                readMainBoardEfuseByte(),
                mainBoardVersion2 ? "2" : "1");
  Serial.println("ILLUMINATE_LEDS - V2.2 panel");

  myI2C.begin(6, 7, 100000);
  myI2C.setTimeOut(50);

  bool mcpOk = false;
  for (int attempt = 1; attempt <= 20 && !mcpOk; attempt++) {
    serviceWatchdog();
    if (mcp.begin_I2C(0x20, &myI2C)) {
      mcpOk = true;
      Serial.printf("MCP23017 OK on attempt %d\n", attempt);
    } else {
      Serial.printf("MCP23017 attempt %d failed\n", attempt);
      wdtDelay(100);
    }
  }

  if (!mcpOk) {
    Serial.println("MCP23017 unavailable. Petting watchdog.");
    while (true) {
      serviceWatchdog();
    }
  }

  mcp.pinMode(button1Pin, INPUT_PULLUP);
  mcp.pinMode(button2Pin, INPUT_PULLUP);
  for (int i = 0; i < totalLeds; i++) {
    mcp.pinMode(ledPins[i], OUTPUT);
  }

  turnAllLEDsOn();
  Serial.println("All LEDs on. B1 (MCP7) flash, B2 (MCP15) circle, both fast flash.");
}

void loop() {
  serviceWatchdog();

  bool button1Pressed = (mcp.digitalRead(button1Pin) == LOW);
  bool button2Pressed = (mcp.digitalRead(button2Pin) == LOW);

  if (button1Pressed || button2Pressed) {
    while (button1Pressed || button2Pressed) {
      serviceWatchdog();
      button1Pressed = (mcp.digitalRead(button1Pin) == LOW);
      button2Pressed = (mcp.digitalRead(button2Pin) == LOW);
      if (button1Pressed && button2Pressed) {
        flashAllLEDsWithDelay(1, 80);
      } else if (button1Pressed) {
        flashAllLEDsWithDelay(3, 200);
      } else if (button2Pressed) {
        circleLEDsOnce();
      }
    }
    turnAllLEDsOn();
  }
}
