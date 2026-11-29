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

// Buzzer pin (ESP32 GPIO)
const int buzzerPin = 38;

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

// LED state tracking
bool allLEDsOn = false;

void setup() {
  startWatchdog();
  Serial.begin(115200);
  serviceWatchdog();
  Serial.printf("Main board eFuse 0x%02X, version %s\n",
                readMainBoardEfuseByte(),
                mainBoardVersion2 ? "2" : "1");
  Serial.println("LED Position Test Starting (V2.2 panel)...");

  // Setup buzzer pin
  pinMode(buzzerPin, OUTPUT);
  digitalWrite(buzzerPin, LOW);

  // ✅ Use GPIO6 for SDA and GPIO7 for SCL
  myI2C.begin(6, 7, 100000);
  myI2C.setTimeOut(50);

  // Init MCP23017 with custom I2C bus
  if (!mcp.begin_I2C(0x20, &myI2C)) {
    Serial.println("Error initializing MCP23017!");
    Serial.println("Buzzer will beep every second to indicate MCP failure.");
    while (1) {
      beepBuzzer();
      wdtDelay(1000);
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

  Serial.println("Setup complete.");
  Serial.println("This test will flash each LED a number of times equal to its position in the array.");
  Serial.println("Array positions: 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13");
  Serial.println("Press Button 1 to start the position test sequence.");
  Serial.println("Press Button 2 to toggle all LEDs ON/OFF.");
}

void loop() {
  // Read button states
  bool button1Pressed = (mcp.digitalRead(button1Pin) == LOW);
  bool button2Pressed = (mcp.digitalRead(button2Pin) == LOW);

  if (button1Pressed) {
    Serial.println("Button 1 Pressed - Starting LED Position Test");
    runLEDPositionTest();
  }
  
  if (button2Pressed) {
    if (allLEDsOn) {
      Serial.println("Button 2 Pressed - Turning All LEDs OFF");
      turnAllLEDsOff();
    } else {
      Serial.println("Button 2 Pressed - Turning All LEDs ON");
      turnAllLEDsOn();
    }
  }

  wdtDelay(100); // Small delay to prevent button bounce
}

void runLEDPositionTest() {
  Serial.println("=== LED Position Test ===");
  
  // Turn off all LEDs first
  for (int i = 0; i < totalLeds; i++) {
    mcp.digitalWrite(ledPins[i], LOW);
  }
  wdtDelay(1000);
  
  // Flash each LED according to its array position
  for (int ledIndex = 0; ledIndex < totalLeds; ledIndex++) {
    Serial.print("Testing LED at array position ");
    Serial.print(ledIndex);
    Serial.print(" (MCP pin ");
    Serial.print(ledPins[ledIndex]);
    Serial.println(")");
    
    // Flash the LED a number of times equal to its position
    for (int flashCount = 0; flashCount <= ledIndex; flashCount++) {
      mcp.digitalWrite(ledPins[ledIndex], HIGH);
      wdtDelay(300);
      mcp.digitalWrite(ledPins[ledIndex], LOW);
      wdtDelay(300);
    }
    
    wdtDelay(500); // Pause between LEDs
  }
  
  Serial.println("LED Position Test Complete!");
  wdtDelay(2000);
}

void turnAllLEDsOn() {
  Serial.println("=== Turning All LEDs ON ===");
  
  // Turn on all LEDs
  for (int i = 0; i < totalLeds; i++) {
    mcp.digitalWrite(ledPins[i], HIGH);
    Serial.print("LED ");
    Serial.print(i);
    Serial.print(" (MCP pin ");
    Serial.print(ledPins[i]);
    Serial.println(") ON");
  }
  
  allLEDsOn = true;
  Serial.println("All LEDs are now ON!");
  Serial.println("Press Button 1 to run position test, or Button 2 again to turn them off.");
}

void turnAllLEDsOff() {
  Serial.println("=== Turning All LEDs OFF ===");
  
  // Turn off all LEDs
  for (int i = 0; i < totalLeds; i++) {
    mcp.digitalWrite(ledPins[i], LOW);
    Serial.print("LED ");
    Serial.print(i);
    Serial.print(" (MCP pin ");
    Serial.print(ledPins[i]);
    Serial.println(") OFF");
  }
  
  allLEDsOn = false;
  Serial.println("All LEDs are now OFF!");
  Serial.println("Press Button 1 to run position test, or Button 2 again to turn them on.");
}

void beepBuzzer() {
  digitalWrite(buzzerPin, HIGH);
  wdtDelay(100);
  digitalWrite(buzzerPin, LOW);
}