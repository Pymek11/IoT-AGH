# LoRa -> ThingsBoard data flow

How a detection travels from a sensor node to the "Forest ATV Detection" dashboard.

```
 sensor node                 receiver / gateway                    ThingsBoard (79.76.56.250)
┌──────────────────┐  LoRa  ┌─────────────────────┐  Wi-Fi/MQTT  ┌──────────────────────────────┐
│ XIAO ESP32S3 +   │ 868.1  │ Pycom LoPy 1.0      │  port 1883   │ gateway device "lopy"        │
│ Wio-SX1262       │ ─────► │ (ESP32 + SX1272)    │ ───────────► │  └► device "sensor-<id>"     │
│ node_xiao_arduino │ 11 B│ lora/receiver_lopy │ gateway API │     profile "Sensor"         │
└──────────────────┘        └─────────────────────┘              │     rule chain "Sensors"     │
                                                                 │      ├ saves telemetry        │
                                                                 │      └ alarm "ATV detected"   │
                                                                 │ dashboard "Forest ATV         │
                                                                 │ Detection"                    │
                                                                 └──────────────────────────────┘
```

## LoRa packet (`lora/common/lora_link.h`)

Radio: LoRa P2P (not LoRaWAN), 868.1 MHz, BW 125 kHz, SF7, CR 4/5, sync word 0x12, preamble 8, 14 dBm.
The receiver uses `lora/common/lora_link.h`; the Arduino IDE node mirrors its payload definition in
`lora/node_xiao_arduino/lora_link.h`.

| Byte | Meaning | ThingsBoard key |
|---|---|---|
| 0 | sensor id (1..254) | device name `sensor-<id>` |
| 1 | event type | `typ` |
| 2 | counter (wraps at 255) | `licznik` |
| 3..4 | battery millivolts, little-endian | `battery_v` in volts |
| 5..6 | engine level, signed tenths of dBFS, little-endian (`-32768` = missing) | `engine_level_dbfs` |
| 7..8 | noise floor, signed tenths of dBFS, little-endian (`-32768` = missing) | `noise_floor_dbfs` |
| 9..10 | microphone SNR, signed tenths of dB, little-endian (`-32768` = missing) | `mic_snr_db` |

Each 2 h battery check sends one status event with the measured voltage: `0` heartbeat if voltage is
normal, `2` low battery at or below 3.5 V (WARNING, once per battery), or `3` critical battery at or below 3.3 V
(CRITICAL, once per battery). Event `1` means confirmed engine (vibration + microphone). A replacement
is detected at 3.7 V or above and rearms battery alerts. Engine events report band level, noise floor
and microphone SNR; status events report the calibrated noise floor when available. Levels are
relative dBFS estimates, not calibrated sound-pressure levels (dB SPL). The receiver adds `rssi` and
radio-link `snr`.

## ThingsBoard telemetry fields

The gateway publishes sensor data to `v1/gateway/telemetry` under device name `sensor-<id>`.
All values below are numeric. `typ` is an event code, not a string or percentage.

| Key | Unit / type | Meaning |
|---|---|---|
| `typ` | integer | `0` heartbeat, `1` confirmed engine, `2` low battery, `3` critical battery |
| `licznik` | integer | Node packet counter (0..255, wraps) |
| `battery_v` | volts | Measured battery voltage; the firmware does not convert it to percent |
| `rssi` | dBm | Received LoRa signal strength, added by the gateway |
| `snr` | dB | LoRa link SNR, added by the gateway |
| `engine_level_dbfs` | dBFS | Detected low-band engine sound level; included when available |
| `noise_floor_dbfs` | dBFS | Microphone background-noise estimate; included when available |
| `mic_snr_db` | dB | Microphone signal-to-noise ratio; included when available |

The optional microphone metrics are omitted when unavailable. The receiver adds `ts` (Unix
milliseconds) to the telemetry row when its clock has synchronized; otherwise it lets ThingsBoard
assign the timestamp. Battery event thresholds in firmware are `<= 3.5 V` for WARNING and `<= 3.3 V`
for CRITICAL; battery alerts are rearmed at `>= 3.7 V`.

The gateway device `lopy` separately publishes these health keys to `v1/devices/me/telemetry`:
`odebrane` (received packets), `odrzucone` (dropped packets), `w_kolejce` (queued packets),
`wifi_rssi` (dBm), and `uptime_s` (seconds).

## What the node does (`lora/node_xiao_arduino/node_xiao_arduino.ino`)

- **Vibration:** 801S digital output on **D4 (GPIO5)** wakes the node. Event `1` is sent only if the
  microphone confirms an engine; unconfirmed vibration returns to sleep without an event.
- **Battery:** D0 (GPIO1) reads the 100k/100k divider. The node checks every 2 h and sends battery
  events only below configured thresholds; heartbeat event `0` sends voltage in the same 2 h cycle.

`tools/vibration_801s_test` is a stand-alone monitor that prints every level change on D0 and D1; use it to
check the sensor wiring or tune the module's sensitivity screw. It replaces the firmware on the board.

## What the receiver does (`lora/receiver_lopy/src/main.cpp`)

1. Receives a packet (interrupt on DIO0), validates length and CRC.
2. Puts it in a 32-packet queue with a timestamp (SNTP over Wi-Fi), so packets can wait while Wi-Fi or
   the server is down. The queue drops the oldest packet when full and counts it.
3. Once MQTT is connected, announces the sensor with `v1/gateway/connect`
   (`{"device":"sensor-4","type":"Sensor"}`; creates the device with the Sensor profile if missing)
   and publishes `v1/gateway/telemetry`:
   `{"sensor-4":[{"ts":...,"values":{"typ":1,"licznik":7,"battery_v":3.812,"engine_level_dbfs":-38.4,"noise_floor_dbfs":-72.1,"mic_snr_db":33.7,"rssi":-91.0,"snr":9.2}}]}`.
4. Every 60 s publishes its own health to the gateway device (`odebrane`, `odrzucone`, `w_kolejce`,
   `wifi_rssi`, `uptime_s`).

MQTT socket timeout is 3 s, so a dead server cannot stall radio reception for long.

## ThingsBoard configuration (already present on the server)

- Gateway device `lopy` (ACCESS_TOKEN credentials, "Is gateway" enabled).
- Device profile `Sensor` with rule chain `Sensors` and alarm rules: `typ` 1 or 2 -> WARNING,
  `typ` 3 -> CRITICAL. Update the server-side alarm rules if battery alerts need a distinct alarm
  name from "ATV detected". The rule chain mirrors alarms into `alarmActive` / `alarmSeverity`.
- Device `sensor-4` (latitude/longitude, location name, inactivity timeout attributes).
- Dashboard "Forest ATV Detection": map, sensor table, alarm history, detections over time, status,
  last event, battery, LoRa link quality (RSSI/SNR) and event history. Telemetry also includes
  `engine_level_dbfs`, `noise_floor_dbfs` and `mic_snr_db` for custom widgets or rules.

A new sensor needs no server work: the first packet from a new id creates `sensor-<id>` with the Sensor
profile. Set its location attributes afterwards (dashboard -> sensor -> "Sensor info").

## Setup

Receiver:

```bash
cp lora/receiver_lopy/include/secrets.example.h lora/receiver_lopy/include/secrets.h
# edit secrets.h: Wi-Fi name/password (2.4 GHz) and the access token of the gateway device "lopy"
pio run -d lora/receiver_lopy -t upload     # bridge G23 to GND first, remove it and reset afterwards
pio device monitor -d lora/receiver_lopy
```

Node:

Open `lora/node_xiao_arduino/node_xiao_arduino.ino` in Arduino IDE, select the XIAO ESP32S3 board,
enable USB CDC on boot, and upload the sketch.

`secrets.h` is git-ignored. Do not commit tokens or Wi-Fi passwords.

## Testing without hardware

`tools/thingsboard/gateway_publish_test.py` does exactly what the receiver does, from your PC:

```bash
export TB_GATEWAY_TOKEN=<access token of the gateway device "lopy">
python3 tools/thingsboard/gateway_publish_test.py                    # typ 0, no alarm
python3 tools/thingsboard/gateway_publish_test.py --sensor 4 --typ 3 # CRITICAL alarm on sensor-4
```

Then check the dashboard: Sensor 4 becomes Online, a new row appears in Event history, and type 3 raises
the critical low-battery alarm (clear it in Alarm history when done).

## Troubleshooting

| Symptom | Cause |
|---|---|
| Receiver prints `radio.begin() error: -2` | SX1272 not found: SPI pins or the board is not a LoPy 1.0 |
| `Packet rejected (code -7 ...)` | CRC mismatch: weak signal or different radio parameters |
| Nothing received, no errors | Frequency / SF / sync word differ, antenna missing, or the node is not transmitting |
| MQTT `state=5` (or 4) | Wrong gateway access token |
| MQTT `state=-2` | Server unreachable: check Wi-Fi, host and port 1883 |
| Packets arrive but no `sensor-<id>` data | Gateway device is not marked as a gateway, or a typo in the token of another device |
| Sensor shows Offline | No data within the sensor's `inactivityTimeout` (default 1 h) |

## Status

The earlier 3-byte packet was verified on hardware. The current 11-byte packet and revised event
behavior still need hardware verification. Thresholds 3.5 V / 3.3 V are initial values and
should be tuned from measurements on the actual device. Range outside the lab has not been measured.
