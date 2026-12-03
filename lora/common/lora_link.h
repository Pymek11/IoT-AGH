#ifndef LORA_LINK_H
#define LORA_LINK_H

// LoRa parameters and packet format used by the receiver / ThingsBoard gateway.
// The Arduino IDE sensor sketch mirrors these values in lora/node_xiao_arduino/lora_link.h.

#include <stddef.h>
#include <stdint.h>

// ---- Radio (EU868, LoRa P2P, no LoRaWAN) ----
constexpr float   LORA_FREQ_MHZ     = 868.1f;
constexpr float   LORA_BW_KHZ       = 125.0f;
constexpr uint8_t LORA_SF           = 7;      // 7 = fast/short, 12 = max range
constexpr uint8_t LORA_CR           = 5;      // coding rate 4/5
constexpr uint8_t LORA_SYNC_WORD    = 0x12;   // "private" network word, same value for SX126x and SX127x in RadioLib
constexpr int8_t  LORA_POWER_DBM    = 14;     // EU868 limit for this sub-band
constexpr uint16_t LORA_PREAMBLE    = 8;

// ---- Packet: 11 bytes, no addressing ----
//   [0] sensor id  (1..254)   -> ThingsBoard device "sensor-<id>"
//   [1] event type            -> telemetry key "typ" (see below)
//   [2] counter (wraps at 255) -> telemetry key "licznik", lets the dashboard spot lost packets
//   [3..4] battery voltage in millivolts, little-endian -> telemetry key "battery_v"
//   [5..6] engine level, signed tenths of dBFS, little-endian (missing = -32768)
//   [7..8] noise floor, signed tenths of dBFS, little-endian (missing = -32768)
//   [9..10] microphone SNR, signed tenths of dB, little-endian (missing = -32768)
constexpr size_t LORA_PACKET_LEN = 11;
constexpr int16_t LORA_DB_METRIC_MISSING = -32768;

// Event types used by the ThingsBoard "Sensor" device profile alarm rules:
//   1 -> WARNING  confirmed engine detection (vibration + microphone)
//   2 -> WARNING  low battery
//   3 -> CRITICAL critically low battery
//   0 -> heartbeat with battery telemetry, no alarm
enum LoraEvent : uint8_t
{
    EVT_HEARTBEAT         = 0,
    EVT_ENGINE_ALERT      = 1,
    EVT_BATTERY_WARNING   = 2,
    EVT_BATTERY_CRITICAL  = 3
};

#endif // LORA_LINK_H
