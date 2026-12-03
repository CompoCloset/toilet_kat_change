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

  void setMechanismMotorSpeed(int16_t speed) {
    // A stalled V1 MAX14870 is already in current-limit fast decay. Flipping
    // DIR while enabled does not produce torque. Coast, then start the new
    // direction so a jam backup actually turns around.
    const bool reversing =
        (mechanismSpeed_ > 0 && speed < 0) || (mechanismSpeed_ < 0 && speed > 0);
    if (reversing && pins_ != nullptr) {
      digitalWrite(pins_->m1En, HIGH);
      delay(25);
    }
    mechanismSpeed_ = speed;
    apply();
  }

  void setFeedMotorSpeed(int16_t speed) {
    feedSpeed_ = speed;
    apply();
  }

  void enableDrivers() { apply(); }

  bool getFault() const {
    if (pins_ == nullptr) {
      return false;
    }
    bool mechanismFault = digitalRead(pins_->m1Fault) == LOW;
    bool feedFault = digitalRead(pins_->m2Fault) == LOW;
    return mechanismFault || feedFault;
  }

 private:
  const MainBoardPins* pins_ = nullptr;
  int16_t mechanismSpeed_ = 0;
  int16_t feedSpeed_ = 0;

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
    const int magMechanism = magnitude(mechanismSpeed_);
    const int magFeed = magnitude(feedSpeed_);
    if (pins_->sharedMotorPwm) {
      const int pwm = magMechanism > magFeed ? magMechanism : magFeed;
      analogWrite(pins_->m1Pwm, dutyFromMagnitude(pwm));
    } else {
      analogWrite(pins_->m1Pwm, dutyFromMagnitude(magMechanism));
      analogWrite(pins_->m2Pwm, dutyFromMagnitude(magFeed));
    }
    driveEnableAndDir(mechanismSpeed_, pins_->m1Dir, pins_->m1En);
    driveEnableAndDir(feedSpeed_, pins_->m2Dir, pins_->m2En);
  }
};
