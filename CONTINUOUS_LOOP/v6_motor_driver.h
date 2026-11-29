#pragma once
// Drives the two MAX14870 bridges from a MainBoardPins map.
// The map chooses the pins. This file has no GPIO numbers.
// Version 1 writes each motor's own PWM pin.
// Version 2 writes the one shared PWM and disables a stopped motor with nEN high,
// so the shared PWM can keep the other motor running.

#include <Arduino.h>
#include "hw_board_version.h"

class BoardMotors {
 public:
  void begin(const MainBoardPins& pins) { pins_ = &pins; }

  void setM1Speed(int16_t speed) {
    m1_ = speed;
    apply();
  }

  void setM2Speed(int16_t speed) {
    m2_ = speed;
    apply();
  }

  void enableDrivers() { apply(); }

  bool getFault() const {
    if (pins_ == nullptr) {
      return false;
    }
    bool m1Fault = digitalRead(pins_->m1Fault) == LOW;
    bool m2Fault = digitalRead(pins_->m2Fault) == LOW;
    return m1Fault || m2Fault;
  }

 private:
  const MainBoardPins* pins_ = nullptr;
  int16_t m1_ = 0;
  int16_t m2_ = 0;

  static int magnitude(int16_t speed) {
    int mag = speed < 0 ? -static_cast<int>(speed) : static_cast<int>(speed);
    if (mag > 400) {
      mag = 400;
    }
    return mag;
  }

  static int dutyFromMagnitude(int mag) { return mag * 51 / 80; }

  static void driveEnableAndDir(int16_t speed, uint8_t dirPin, uint8_t enPin) {
    if (speed == 0) {
      digitalWrite(enPin, HIGH);
      return;
    }
    digitalWrite(dirPin, speed < 0 ? HIGH : LOW);
    digitalWrite(enPin, LOW);
  }

  void apply() {
    if (pins_ == nullptr) {
      return;
    }
    const int mag1 = magnitude(m1_);
    const int mag2 = magnitude(m2_);
    if (pins_->sharedMotorPwm) {
      const int pwm = mag1 > mag2 ? mag1 : mag2;
      analogWrite(pins_->m1Pwm, dutyFromMagnitude(pwm));
    } else {
      analogWrite(pins_->m1Pwm, dutyFromMagnitude(mag1));
      analogWrite(pins_->m2Pwm, dutyFromMagnitude(mag2));
    }
    driveEnableAndDir(m1_, pins_->m1Dir, pins_->m1En);
    driveEnableAndDir(m2_, pins_->m2Dir, pins_->m2En);
  }
};
