# Main board GPIO pinout: V5.1 v10 vs V6

ESP32-S3-WROOM-1-N16R8. Firmware names are from `toilet_kat_change.ino` for the V5.1 board. Rows where the V5.1 and V6 functions differ are bold.

SDA and SCL are numeric literals in `myI2C.begin(6, 7)`, not named constants.

| GPIO | Firmware variable | V5.1 function | V6 function |
|---|---|---|---|
| 0 | | BOOT | BOOT |
| 1 | `M1DIR_PIN` | M1DIR, feed-motor direction | M1DIR, feed-motor direction |
| 2 | `controlPanelWake` | SW1, control-panel wake | SW1, control-panel wake |
| 3 | `M2DIR_PIN` | M2DIR, fan-motor direction | M2DIR, fan-motor direction |
| **4** | **`sealerFanPwr`** | **FAN_2, fan 2 power enable** | **FLTB, heater fault** |
| 5 | `batteryTempPin` | B_TEMP, battery temperature | B_TEMP, battery temperature |
| 6 | | SDA | SDA |
| 7 | | SCL | SCL |
| 8 | `m1CurrentPin` | M1_A, feed-motor current | M1_A, feed-motor current |
| 9 | `M2NEN_PIN` | M2NEN, fan-motor enable | M2NEN, fan-motor enable |
| 10 | `batteryVoltagePin` | VMON, battery voltage | VMON, battery voltage |
| **11** | **`M2NFAULT_PIN`** | **M2NFAULT, fan-motor fault** | **SET1, watchdog timing** |
| 12 | `heaterCurrentPin` | HS_OUT, heater current | HS_OUT, heater current |
| **13** | **`M2PWM_PIN`** | **M2PWM, fan-motor PWM** | **SET0, watchdog timing** |
| 14 | `thermistorPin` | ADC0, thermistor | ADC0, thermistor |
| 15 | `microswitchOpenPin` | IO15, switch | IO15, switch |
| 16 | `microswitchClosePin` | IO16, switch | IO16, switch |
| 17 | `heaterPin` | HEATER | HEATER |
| 18 | `auxFanPin` | FAN, 150 mA fan | FAN, 150 mA fan |
| 19 | | USB D− | USB D− |
| 20 | | USB D+ | USB D+ |
| 21 | `sealerFanReverse` | FAN_2_DIR, fan 2 direction | FAN_2_DIR, fan 2 direction |
| 35–37 | | Do not use | Do not use |
| 38 | `buzzerPin` | BUZ, buzzer | BUZ, buzzer |
| **39** | | **Unconnected** | **FLASH** |
| **40** | **`M1NFAULT_PIN`** | **M1NFAULT, feed-motor fault** | **MNFAULT, shared motor fault** |
| **41** | | **Unconnected** | **WDI, watchdog kick** |
| **42** | **`M1PWM_PIN`** | **M1PWM, feed-motor PWM** | **MPWM, shared motor PWM** |
| 43 | | TX | TX |
| 44 | | RX | RX |
| 45, 46 | | Do not use | Do not use |
| 47 | `sealerFanPWM` | FAN_2_PWM, fan 2 PWM | FAN_2_PWM, fan 2 PWM |
| 48 | `M1NEN_PIN` | M1NEN, feed-motor enable | M1NEN, feed-motor enable |

On V6, feed motor (M1) and fan motor (M2) share one PWM (GPIO42) and one fault line (GPIO40). Fan 2 no longer has a separate power-enable pin. GPIO17 still drives the heater, but that signal is AND-gated with ESP EN before it reaches the load switch.
