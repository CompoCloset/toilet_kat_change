/*
 * Bi-directional PWM Fan Test
 * Tests the amended motor 3 (sealer fan) - now a bi-directional PWM fan.
 * Button 1 (MCP pin 7): advance state | Button 2 (Wake GPIO2): previous state
 */

#include <Wire.h>
#include <Adafruit_MCP23X17.h>
#include "hw_board_version.h"

// Custom I2C instance
TwoWire myI2C = TwoWire(0);
Adafruit_MCP23X17 mcp;

// Fan and GPIO4 pins come from the selected MainBoardPins map.
const MainBoardPins* boardPins = &kMainBoardPinsV1;

// PWM config (25 kHz, 8-bit for fanSpeed 0-100)
const int FAN_PWM_FREQ = 25000;
const int FAN_PWM_RESOLUTION = 8;

// Control panel
const int button1Pin = 15;         // MCP pin 15
const int controlPanelWake = 2;   // GPIO2 (Button 2 / Wake)

// LED pins (MCP) - use first 13 for state feedback
const int ledPins[] = {1, 9, 13, 14, 10, 6, 11, 12, 8, 0, 2, 3, 4, 5};
const int totalLeds = sizeof(ledPins) / sizeof(ledPins[0]);
const int NUM_STATES = 13;

// Fan state: power, fanSpeed [0-100], reverse
struct FanState {
  bool power;
  int fanSpeed;
  bool reverse;
};

const FanState fanStates[NUM_STATES] = {
  {true,  0,   false},  // 0:  on, 0%,   forward
  {true,  25,  false},  // 1:  on, 25%,  forward
  {true,  50,  false},  // 2:  on, 50%,  forward
  {true,  75,  false},  // 3:  on, 75%,  forward
  {true,  100, false},  // 4:  on, 100%, forward
  {true,  0,   true},   // 5:  on, 0%,   reverse
  {true,  25,  true},   // 6:  on, 25%,  reverse
  {true,  50,  true},   // 7:  on, 50%,  reverse
  {true,  75,  true},   // 8:  on, 75%,  reverse
  {true,  100, true},   // 9:  on, 100%, reverse
  {true,  100, false},  // 10: on, 100%, forward
  {false, 100, false},  // 11: off, 100%, forward
  {false, 0,   false},  // 12: off, 0%,   forward
};

int stateIndex = 0;

void setup() {
  boardPins = &mainBoardPins();
  if (boardPins->sharedMotorPwm) {
    startMainBoardWatchdog();
  }

  Serial.begin(115200);
  delay(500);
  Serial.printf("Main board eFuse 0x%02X, %s\n",
                readMainBoardEfuseByte(),
                boardPins->versionName);
  Serial.printf("Fan map: pwm=%u dir=%u, GPIO4 %s\n",
                boardPins->fanPwm, boardPins->fanDir,
                boardPins->gpio4IsHeaterFault ? "FLTB input" : "fan power");
  Serial.println("Bi-directional PWM Fan Test Starting...");

  // I2C for MCP
  myI2C.begin(6, 7, 100000);
  if (!mcp.begin_I2C(0x20, &myI2C)) {
    Serial.println("Error initializing MCP23017!");
    while (1);
  }
  Serial.println("MCP23017 Initialized.");

  // Buttons
  mcp.pinMode(button1Pin, INPUT_PULLUP);
  pinMode(controlPanelWake, INPUT_PULLUP);

  // LEDs
  for (int i = 0; i < totalLeds; i++) {
    mcp.pinMode(ledPins[i], OUTPUT);
  }

  if (boardPins->gpio4IsHeaterFault) {
    pinMode(boardPins->gpio4, INPUT);
  } else {
    pinMode(boardPins->gpio4, OUTPUT);
  }
  pinMode(boardPins->fanDir, OUTPUT);
  ledcAttach(boardPins->fanPwm, FAN_PWM_FREQ, FAN_PWM_RESOLUTION);

  Serial.println("Setup complete.");
  Serial.println("Button 1 (MCP 7): next state | Button 2 (Wake GPIO2): prev state");

  applyFanState(stateIndex);
}

void loop() {
  bool button1Pressed = (mcp.digitalRead(button1Pin) == LOW);
  bool wakePressed = (digitalRead(controlPanelWake) == LOW);

  if (button1Pressed) {
    stateIndex = (stateIndex + 1) % NUM_STATES;
    Serial.print("Button 1 -> State ");
    Serial.println(stateIndex);
    applyFanState(stateIndex);
    delay(150);
  }
  if (wakePressed) {
    stateIndex = (stateIndex + NUM_STATES - 1) % NUM_STATES;
    Serial.print("Button 2 (Wake) -> State ");
    Serial.println(stateIndex);
    applyFanState(stateIndex);
    delay(150);
  }

  delay(50);
}

void applyFanState(int idx) {
  const FanState& s = fanStates[idx];

  if (!boardPins->gpio4IsHeaterFault) {
    digitalWrite(boardPins->gpio4, s.power ? HIGH : LOW);
  }

  digitalWrite(boardPins->fanDir, s.reverse ? HIGH : LOW);

  // Version 2 has no power-enable pin, so power off is PWM 0.
  int duty = (s.fanSpeed * 255) / 100;
  if (boardPins->gpio4IsHeaterFault && !s.power) {
    duty = 0;
  }
  ledcWrite(boardPins->fanPwm, duty);

  // LEDs: only current state 
  for (int i = 0; i < totalLeds; i++) {
    mcp.digitalWrite(ledPins[i], (i == idx) ? HIGH : LOW);
  }

  Serial.print("State ");
  Serial.print(idx);
  Serial.print(": power=");
  Serial.print(s.power ? "ON" : "OFF");
  Serial.print(" speed=");
  Serial.print(s.fanSpeed);
  Serial.print("% dir=");
  Serial.print(s.reverse ? "REV" : "FWD");
  if (boardPins->gpio4IsHeaterFault) {
    Serial.print(" FLTB=");
    Serial.print(digitalRead(boardPins->gpio4) == LOW ? "LOW" : "HIGH");
  }
  Serial.println();
}
