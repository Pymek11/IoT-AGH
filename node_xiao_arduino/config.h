#ifndef CONFIG_H
#define CONFIG_H

// Pins of the XIAO ESP32S3 node (GPIO numbers)
// Arduino IDE has no per-project build flags, so the board is fixed here
// (same values as BOARD_XIAO_ESP32S3 in Source/config.h)

// INMP441 microphone
#define MICR_SD_PIN 2       // D1
#define MICR_WS_PIN 3       // D2
#define MICR_SCK_PIN 4      // D3

// 801S vibration sensor, digital output; must be an RTC pin to wake the board from deep sleep
#define VIBRATION_PIN 5     // D4 / GPIO5

// Battery voltage divider: 100k from BMS P+ to D0, 100k from D0 to P-
#define BATTERY_PIN 1       // D0 / GPIO1 (ADC)

#endif
