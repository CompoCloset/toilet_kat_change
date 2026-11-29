#include <Wire.h>
#include <Adafruit_MCP23X17.h>
#include "hw_board_version.h"

// Custom I2C instance
TwoWire myI2C = TwoWire(0);

// MCP23017 setup
Adafruit_MCP23X17 mcp;

// V6 TPS3436. SET1 and SET0 held high. Falling edge on WDI every 65 ms.
const uint8_t wdtSet1Pin = kMainBoardPinsV2.wdtSet1;
const uint8_t wdtSet0Pin = kMainBoardPinsV2.wdtSet0;
const uint8_t wdtWdiPin = kMainBoardPinsV2.wdtWdi;
const unsigned long WDT_PET_INTERVAL_MS = 65;
unsigned long lastPetMs = 0;

// V2.2 control panel: flush MCP7, feed MCP15. LEDs use the v2.0 map.
const int button1Pin = 7;
const int button2Pin = 15;

// Microswitch pins (ESP32 side)
const int microswitchClosePin = 16;
const int microswitchOpenPin = 15;

// Buzzer pin
const int buzzerPin = 38;        // GPIO38 (BUZ)

const int ledPins[] = {1, 9, 13, 14, 10, 6, 11, 12, 8, 0, 2, 3, 4, 5};
const int totalLeds = sizeof(ledPins) / sizeof(ledPins[0]);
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

void setup() {
  startWatchdog();
  Serial.begin(115200);
  serviceWatchdog();
  Serial.printf("Main board eFuse 0x%02X, version %s\n",
                readMainBoardEfuseByte(),
                mainBoardVersion2 ? "2" : "1");
  Serial.println("Microswitch Test Starting (V2.2 panel)...");

  // ✅ Use GPIO6 for SDA and GPIO7 for SCL
  myI2C.begin(6, 7, 100000);
  myI2C.setTimeOut(50);

  // Init MCP23017 with custom I2C bus
  if (!mcp.begin_I2C(0x20, &myI2C)) {
    Serial.println("Error initializing MCP23017!");
    while (1) {
      serviceWatchdog();
    }
  } else {
    Serial.println("MCP23017 Initialized Successfully.");
  }

  // Setup button pins on expander
  mcp.pinMode(button1Pin, INPUT_PULLUP);
  mcp.pinMode(button2Pin, INPUT_PULLUP);

  // Setup LED pins on expander
  for (int i = 0; i < totalLeds; i++) {
    mcp.pinMode(ledPins[i], OUTPUT);
  }

  // Setup microswitch pins
  pinMode(microswitchClosePin, INPUT_PULLUP);
  pinMode(microswitchOpenPin, INPUT_PULLUP);
  
  // Setup buzzer pin
  pinMode(buzzerPin, OUTPUT);

  Serial.println("Setup complete.");
  Serial.println("Microswitch Test Instructions:");
  Serial.println("- Close Switch 1 (Close): Buzzer beeps ONCE");
  Serial.println("- Close Switch 2 (Open): Buzzer beeps TWICE");
  Serial.println("- Press Button 1: Run LED test sequence");
  Serial.println("- Press Button 2: Test all switches");

  // Test buzzer immediately
  Serial.println("Testing buzzer...");
  for (int i = 0; i < 3; i++) {
    digitalWrite(buzzerPin, HIGH);
    Serial.println("Buzzer ON");
    wdtDelay(1000);
    digitalWrite(buzzerPin, LOW);
    Serial.println("Buzzer OFF");
    wdtDelay(1000);
  }
  Serial.println("Buzzer test complete");

  runLEDTestSequence();
  runLEDTestSequence();
}

void loop() {
  // Read button states
  bool button1Pressed = (mcp.digitalRead(button1Pin) == LOW);
  bool button2Pressed = (mcp.digitalRead(button2Pin) == LOW);

  // Read microswitch states
  bool switch1Closed = (digitalRead(microswitchClosePin) == LOW);
  bool switch2Closed = (digitalRead(microswitchOpenPin) == LOW);

  // Handle microswitch 1 (Close switch) - 1 beep
  if (switch1Closed) {
    Serial.println("Switch 1 (Close) - CLOSED");
    beepBuzzer(1);
    flashLEDs(1); // Flash first LED
    wdtDelay(500); // Prevent multiple triggers
  }

  // Handle microswitch 2 (Open switch) - 2 beeps
  if (switch2Closed) {
    Serial.println("Switch 2 (Open) - CLOSED");
    beepBuzzer(2);
    flashLEDs(2); // Flash first two LEDs
    wdtDelay(500); // Prevent multiple triggers
  }

  // Button 1: LED test sequence
  if (button1Pressed) {
    Serial.println("Button 1 Pressed - Running LED Test Sequence");
    flashLEDs(1);
  }
  
  // Button 2: Test all switches
  if (button2Pressed) {
    Serial.println("Button 2 Pressed - Testing All Switches");
    flashLEDs(2);
    //testAllSwitches();
  }

  wdtDelay(50); // Small delay to prevent button bounce
}

void beepBuzzer(int beepCount) {
  for (int i = 0; i < beepCount; i++) {
    digitalWrite(buzzerPin, HIGH);
    wdtDelay(200);
    digitalWrite(buzzerPin, LOW);
    wdtDelay(200);
  }
}

void flashLEDs(int ledCount) {
  // Turn off all LEDs first
  for (int i = 0; i < totalLeds; i++) {
    mcp.digitalWrite(ledPins[i], LOW);
  }
  
  // Flash the specified number of LEDs
  for (int i = 0; i < ledCount && i < totalLeds; i++) {
    mcp.digitalWrite(ledPins[i], HIGH);
  }
  wdtDelay(1000);
  
  // Turn off LEDs
  for (int i = 0; i < totalLeds; i++) {
    mcp.digitalWrite(ledPins[i], LOW);
  }
}

void runLEDTestSequence() {
  Serial.println("=== LED Test Sequence ===");
  
  // Turn off all LEDs first
  for (int i = 0; i < totalLeds; i++) {
    mcp.digitalWrite(ledPins[i], LOW);
  }
  wdtDelay(200);
  
  // Test each LED individually
  for (int ledIndex = 0; ledIndex < totalLeds; ledIndex++) {
    Serial.print("Testing LED ");
    Serial.print(ledIndex);
    Serial.print(" (MCP pin ");
    Serial.print(ledPins[ledIndex]);
    Serial.println(")");
    
    mcp.digitalWrite(ledPins[ledIndex], HIGH);
    wdtDelay(100);
    mcp.digitalWrite(ledPins[ledIndex], LOW);
    wdtDelay(100);
  }
  
  Serial.println("LED Test Sequence Complete!");
}

void testAllSwitches() {
  Serial.println("=== Switch Test ===");
  
  // Turn off all LEDs
  for (int i = 0; i < totalLeds; i++) {
    mcp.digitalWrite(ledPins[i], LOW);
  }
  
  // Test Switch 1
  Serial.println("Testing Switch 1 (Close) - Please close the switch");
  Serial.println("Waiting for Switch 1...");
  
  while (digitalRead(microswitchClosePin) == HIGH) {
    wdtDelay(100);
  }
  
  Serial.println("Switch 1 CLOSED!");
  beepBuzzer(1);
  flashLEDs(1);
  wdtDelay(1000);
  
  // Test Switch 2
  Serial.println("Testing Switch 2 (Open) - Please close the switch");
  Serial.println("Waiting for Switch 2...");
  
  while (digitalRead(microswitchOpenPin) == HIGH) {
    wdtDelay(100);
  }
  
  Serial.println("Switch 2 CLOSED!");
  beepBuzzer(2);
  flashLEDs(2);
  wdtDelay(1000);
  
  Serial.println("Switch Test Complete!");
}