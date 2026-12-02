// Battery sensor node: XIAO ESP32S3 + Wio-SX1262 + INMP441 microphone + 801S vibration sensor.
// Arduino IDE firmware for the XIAO ESP32S3 node, with the engine detector from Source/modules/detector.
//
// The node sleeps (deep sleep) and wakes for one of three reasons:
//   - VIBRATION: the 801S output on D4 (GPIO5) goes HIGH -> listens up to LISTEN_MAX_BLOCKS (~5.5 s)
//                and runs the engine detector on the microphone signal
//                    engine heard -> EVT_ENGINE_ALERT (1)
//                    no engine    -> no event
//                The detector needs ~2.7 s of envelope history to rule out speech and music
//                (see detector.h), so a detection comes ~2.7 s after the microphone starts at the earliest.
//   - TIMER:     every 2 h, measures battery and calibrates ambient noise; low battery may alert.
//   - POWER-ON:  initial battery check and heartbeat
// Only vibration + confirmed engine sends event 1. Heartbeat (event 0) includes battery voltage every 2 h.
// LoRa packets include event metrics as well as sensor id, event type, counter and battery; see lora_link.h.
//
// Why the noise level is measured on timer wakes: the detector needs a block's low-band level to be
// DETECTOR_MIN_SNR_DB above the ambient level. After a vibration wake the vehicle is usually already
// audible, so the ambient level must come from earlier, quiet moments.
//
// Arduino IDE: board "XIAO_ESP32S3", USB CDC On Boot: Enabled, library RadioLib.
// In deep sleep the USB port disappears. To flash again: hold BOOT, tap RESET, release BOOT,
// or flash while the board is awake (NODE_BENCH 1 keeps it awake).

// ---------------------------------------------------------------- settings

// Sensor id, becomes device "sensor-<id>" in ThingsBoard
#define SENSOR_ID 4

// 1 = bench test: no deep sleep (waits in a loop), serial log stays connected
// 0 = real behaviour with deep sleep
#define NODE_BENCH 0

#define DEEP_SLEEP_SERIAL_DEBUG 1

// 1 = log the detector features every ~1 s while listening (for tuning the thresholds in detector.h)
#define DETECTOR_DEBUG 1

#include <Arduino.h>
#include <math.h>
#include <Preferences.h>
#include <RadioLib.h>
#include <driver/rtc_io.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <sys/time.h>

#include "config.h"
#include "detector.h"
#include "lora_link.h"
#include "listen_result.h"
#include "mic.h"

static_assert( MIC_SAMPLE_RATE_HZ == DETECTOR_SAMPLE_RATE_HZ, "microphone and detector sample rates differ" );
static_assert( MIC_BLOCK_SIZE == DETECTOR_BLOCK_SIZE, "microphone and detector block sizes differ" );

constexpr uint32_t BATTERY_CHECK_INTERVAL_MS = 2UL * 60 * 60 * 1000;
constexpr uint32_t ENGINE_COOLDOWN_MS = 8000;
constexpr uint32_t BENCH_POLL_MS = 5UL * 60 * 1000;
constexpr uint8_t ALARM_COPIES = 2;                          // alarm packets are sent twice, the receiver drops the duplicate
constexpr uint32_t COPY_GAP_MS = 250;
constexpr float BATTERY_WARNING_V = 3.5f;
constexpr float BATTERY_CRITICAL_V = 3.3f;
constexpr float BATTERY_REARM_V = 3.7f;

// Microphone blocks, ~85 ms each at 12 kHz
constexpr size_t MIC_SETTLE_BLOCKS = 4;      // INMP441 output is not valid right after its clock starts, discarded
constexpr size_t LISTEN_MAX_BLOCKS = 64;     // after a vibration, ~5.5 s; stops earlier as soon as an engine is detected
constexpr size_t CALIBRATION_BLOCKS = 12;    // timer wake, ~1 s
constexpr size_t FEATURE_LOG_BLOCKS = 6;     // DETECTOR_DEBUG log interval, ~0.5 s

// A noise level measured on a timer wake may rise by at most this much over the stored one,
// in case a vehicle was passing at that moment
constexpr float NOISE_FLOOR_MAX_RISE_DB = 3.0f;
constexpr float BATTERY_DIVIDER_RATIO = 2.0f;  // 100k/100k divider on D0

// XIAO ESP32S3 + Wio-SX1262 kit pins: NSS, DIO1, RST, BUSY
SX1262 radio = new Module( 41, 39, 42, 40 );
constexpr float TCXO_V = 1.8f;               // Wio-SX1262: TCXO powered from DIO3 (1.7-3.3 V)

static Microphone microphone;
static EngineDetector detector;               // ~30 kB of buffers, kept static
static Preferences batteryPreferences;

enum class Wake { PowerOn, Timer, Vibration };

static float readBatteryVoltage()
{
    constexpr size_t samples = 16;
    (void) analogReadMilliVolts( BATTERY_PIN );
    uint32_t totalMilliVolts = 0;
    for ( size_t i = 0; i < samples; i++ )
    {
        totalMilliVolts += analogReadMilliVolts( BATTERY_PIN );
        delay( 2 );
    }
    return (float) totalMilliVolts * BATTERY_DIVIDER_RATIO / ( samples * 1000.0f );
}

// Counters and schedules survive deep sleep; battery alert latches are also persisted in NVS.
RTC_DATA_ATTR static uint8_t g_counter = 0;
RTC_DATA_ATTR static int64_t g_lastAlarmMs[4] = { -1000000, -1000000, -1000000, -1000000 };   // per event type
RTC_DATA_ATTR static int64_t g_lastBatteryCheckMs = -1000000000LL;
RTC_DATA_ATTR static bool g_batteryWarningSent = false;
RTC_DATA_ATTR static bool g_batteryCriticalSent = false;
RTC_DATA_ATTR static float g_noiseFloorDbfs = 0.0f;
RTC_DATA_ATTR static bool g_noiseFloorValid = false;

static bool g_radioReady = false;

static void loadBatteryAlertState()
{
    if ( !batteryPreferences.begin( "battery-alerts", true ) )
    {
        Serial.println( "  battery alert state unavailable in NVS" );
        return;
    }
    g_batteryWarningSent = batteryPreferences.getBool( "warning", false );
    g_batteryCriticalSent = batteryPreferences.getBool( "critical", false );
    batteryPreferences.end();
}

static void saveBatteryAlertState()
{
    if ( !batteryPreferences.begin( "battery-alerts", false ) )
    {
        Serial.println( "  failed to open NVS for battery alert state" );
        return;
    }
    const bool saved = batteryPreferences.putBool( "warning", g_batteryWarningSent ) > 0 &&
                       batteryPreferences.putBool( "critical", g_batteryCriticalSent ) > 0;
    batteryPreferences.end();
    if ( !saved )
    {
        Serial.println( "  failed to save battery alert state" );
    }
}

// Wall-clock milliseconds since power-on; unlike millis() it keeps counting through deep sleep
static int64_t nowMs()
{
    struct timeval tv;
    gettimeofday( &tv, nullptr );
    return (int64_t) tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

// ---------------------------------------------------------------- radio

static bool ensureRadio()
{
    if ( g_radioReady )
    {
        return true;
    }
    for ( int attempt = 0; attempt < 3; attempt++ )
    {
#if RADIOLIB_VERSION_MAJOR >= 8
        // RadioLib 8: configuration struct, frequency and bandwidth in Hz
        radio.tcxoVoltage = RadioLibTCXOVoltage_t::Voltage1V8;
        ConfigLoRa_t cfg;
        cfg.frequency = (uint32_t) lroundf( LORA_FREQ_MHZ * 1000.0f ) * 1000UL;
        cfg.bandwidth = (uint32_t) lroundf( LORA_BW_KHZ * 1000.0f );
        cfg.spreadingFactor = LORA_SF;
        cfg.codingRate = LORA_CR;
        cfg.syncWord = LORA_SYNC_WORD;
        cfg.power = LORA_POWER_DBM;
        cfg.preambleLength = LORA_PREAMBLE;
        int st = radio.begin( cfg );
#else
        int st = radio.begin( LORA_FREQ_MHZ, LORA_BW_KHZ, LORA_SF, LORA_CR, LORA_SYNC_WORD,
                              LORA_POWER_DBM, LORA_PREAMBLE, TCXO_V );
#endif
        if ( st == RADIOLIB_ERR_NONE )
        {
            radio.setDio2AsRfSwitch( true );   // DIO2 drives the antenna switch
            g_radioReady = true;
            return true;
        }
        Serial.printf( "radio.begin() error: %d\n", st );
        delay( 50 );
    }
    return false;
}

static void radioSleep()
{
    if ( g_radioReady )
    {
        radio.sleep( false );   // lowest power, configuration is lost and redone by ensureRadio()
        g_radioReady = false;
    }
}

// One event = one counter value; the same packet is repeated `copies` times for reliability
static int16_t encodeDbMetric( float value )
{
    return (int16_t) lroundf( value * 10.0f );
}

static bool sendEvent( uint8_t eventType, uint8_t copies, float batteryVoltage,
                       int16_t engineLevelDbfs, int16_t noiseFloorDbfs, int16_t micSnrDb )
{
    if ( !ensureRadio() )
    {
        Serial.println( "  -> NOT sent: radio not available" );
        return false;
    }
    const uint16_t batteryMilliVolts = (uint16_t) ( batteryVoltage * 1000.0f + 0.5f );
    const uint16_t engineLevel = (uint16_t) engineLevelDbfs;
    const uint16_t noiseFloor = (uint16_t) noiseFloorDbfs;
    const uint16_t micSnr = (uint16_t) micSnrDb;
    uint8_t payload[LORA_PACKET_LEN] = {
        (uint8_t) SENSOR_ID, eventType, g_counter,
        (uint8_t) batteryMilliVolts, (uint8_t) ( batteryMilliVolts >> 8 ),
        (uint8_t) engineLevel, (uint8_t) ( engineLevel >> 8 ),
        (uint8_t) noiseFloor, (uint8_t) ( noiseFloor >> 8 ),
        (uint8_t) micSnr, (uint8_t) ( micSnr >> 8 )
    };
    bool sent = false;
    for ( uint8_t i = 0; i < copies; i++ )
    {
        int st = radio.transmit( payload, sizeof( payload ) );
        if ( st == RADIOLIB_ERR_NONE )
        {
            sent = true;
            Serial.printf( "  -> sent sensor=%u type=%u #%u (copy %u/%u)\n", payload[0], payload[1],
                           payload[2], (unsigned) ( i + 1 ), (unsigned) copies );
        }
        else
        {
            Serial.printf( "  -> transmit() error: %d\n", st );
        }
        if ( i + 1 < copies )
        {
            delay( COPY_GAP_MS );
        }
    }
    if ( sent )
    {
        g_counter++;
    }
    return sent;
}

// ---------------------------------------------------------------- microphone + engine detector

// Gate flags as letters: W = warming up, B = beat (music), S = syllables (speech), H = held tone
static const char *gateText( uint8_t gate )
{
    static char text[5];
    size_t n = 0;
    if ( gate & DETECTOR_GATE_WARMUP ) text[n++] = 'W';
    if ( gate & DETECTOR_GATE_BEAT )   text[n++] = 'B';
    if ( gate & DETECTOR_GATE_SPEECH ) text[n++] = 'S';
    if ( gate & DETECTOR_GATE_HELD )   text[n++] = 'H';
    if ( n == 0 )
    {
        return "ok";
    }
    text[n] = '\0';
    return text;
}

#if DETECTOR_DEBUG
static void logFeatures( size_t block )
{
    const DetectorFeatures &f = detector.features();
    Serial.printf( "    [%5.2f s] level=%0.1f snr=%0.1f per=%0.2f pitch=%0.1f flat=%0.2f low=%0.2f high=%0.2f "
                   "| beat=%0.1f spch=%0.1f depth=%0.1f drift=%0.2f gate=%s | %s%s\n",
                   block * (float) MIC_BLOCK_SIZE / MIC_SAMPLE_RATE_HZ, f.lowBandDbfs, f.snrDb, f.periodicity,
                   f.pitchHz, f.flatness, f.lowRatio, f.highRatio, f.envBeatDb, f.envSpeechDb, f.envDepthDb,
                   f.pitchDriftSt, gateText( f.gate ), f.engine ? "ENGINE" : "-",
                   detector.isDetected() ? " DETECTED" : "" );
}
#endif

// Listens for up to `maxBlocks` blocks after the microphone settles.
// stopOnDetection = true ends the window as soon as the detector reports a vehicle.
static ListenResult listen( size_t maxBlocks, bool stopOnDetection )
{
    static int32_t block[MIC_BLOCK_SIZE];
    ListenResult result;

    if ( !microphone.begin() )
    {
        Serial.println( "  microphone not available, sound check skipped" );
        return result;
    }

    detector.reset();
    if ( g_noiseFloorValid )
    {
        detector.setNoiseFloor( g_noiseFloorDbfs );
    }

    for ( size_t i = 0; i < MIC_SETTLE_BLOCKS + maxBlocks; i++ )
    {
        size_t n = microphone.read( block );
        if ( n != MIC_BLOCK_SIZE || i < MIC_SETTLE_BLOCKS )
        {
            continue;
        }

        const bool detected = detector.process( block );
        const DetectorFeatures &f = detector.features();
        result.valid = true;
        result.blocks++;
        if ( f.engine )
        {
            result.engineBlocks++;
        }
        if ( f.periodicity > result.maxPeriodicity )
        {
            result.maxPeriodicity = f.periodicity;
            result.pitchHz = f.pitchHz;
        }
        if ( f.snrDb > result.maxSnrDb )
        {
            result.maxSnrDb = f.snrDb;
        }
        if ( f.lowBandDbfs > result.maxLowBandDbfs )
        {
            result.maxLowBandDbfs = f.lowBandDbfs;
            result.noiseFloorAtMaxLevelDbfs = f.noiseFloorDbfs;
        }
        if ( !( f.gate & DETECTOR_GATE_WARMUP ) )
        {
            result.maxBeatDb = fmaxf( result.maxBeatDb, f.envBeatDb );
            result.maxSpeechDb = fmaxf( result.maxSpeechDb, f.envSpeechDb );
        }
        if ( f.pitchDriftSt >= 0 && ( result.minDriftSt < 0 || f.pitchDriftSt < result.minDriftSt ) )
        {
            result.minDriftSt = f.pitchDriftSt;
        }
        // Engine-like block that did not lead to a detection because of the window criteria
        if ( f.engine && !detected && ( f.gate & ~DETECTOR_GATE_WARMUP ) )
        {
            result.vetoedBlocks++;
            result.vetoFlags |= f.gate & ~DETECTOR_GATE_WARMUP;
        }

#if DETECTOR_DEBUG
        if ( result.blocks % FEATURE_LOG_BLOCKS == 0 || ( detected && !result.engine ) )
        {
            logFeatures( result.blocks );
        }
#endif

        if ( detected && !result.engine )
        {
            result.engine = true;
            result.detectedAfterS = result.blocks * (float) MIC_BLOCK_SIZE / MIC_SAMPLE_RATE_HZ;
            if ( stopOnDetection )
            {
                break;
            }
        }
    }
    microphone.end();
    return result;
}

// Measures the ambient noise level and stores it in RTC memory for the next vibration wake
static void calibrateNoiseFloor()
{
    ListenResult r = listen( CALIBRATION_BLOCKS, false );
    if ( !r.valid )
    {
        return;
    }
    float measured = detector.noiseFloorDbfs();
    if ( g_noiseFloorValid && measured > g_noiseFloorDbfs + NOISE_FLOOR_MAX_RISE_DB )
    {
        measured = g_noiseFloorDbfs + NOISE_FLOOR_MAX_RISE_DB;
    }
    g_noiseFloorDbfs = measured;
    g_noiseFloorValid = true;
    Serial.printf( "  noise floor %.1f dBFS (engine blocks %u/%u)\n", g_noiseFloorDbfs,
                   (unsigned) r.engineBlocks, (unsigned) r.blocks );
}

// ---------------------------------------------------------------- decision

static const char *wakeName( Wake w )
{
    switch ( w )
    {
    case Wake::Vibration: return "vibration";
    case Wake::Timer:     return "timer";
    default:              return "power-on";
    }
}

static bool cooldownElapsed( uint8_t eventType, int64_t now )
{
    return now - g_lastAlarmMs[eventType] >= (int64_t) ENGINE_COOLDOWN_MS;
}

static void runCycle( Wake wake )
{
    const float batteryVoltage = readBatteryVoltage();
    Serial.printf( "[%8lld ms] wake=%s | battery=%.3f V\n",
                   (long long) nowMs(), wakeName( wake ), batteryVoltage );

    if ( wake == Wake::Vibration )
    {
        ListenResult r = listen( LISTEN_MAX_BLOCKS, true );
        if ( r.valid )
        {
            Serial.printf( "  listened %.1f s: engine=%s", r.blocks * (float) MIC_BLOCK_SIZE / MIC_SAMPLE_RATE_HZ,
                           r.engine ? "YES" : "no" );
            if ( r.engine )
            {
                Serial.printf( " after %.1f s", r.detectedAfterS );
            }
            Serial.printf( " | engine blocks %u/%u, max level %.1f dBFS, floor %.1f dBFS, max mic SNR %.1f dB\n",
                           (unsigned) r.engineBlocks, (unsigned) r.blocks,
                           r.maxLowBandDbfs, r.noiseFloorAtMaxLevelDbfs, r.maxSnrDb );
            Serial.printf( "  window: max beat %.1f dB (limit %.1f), max speech %.1f dB (limit %.1f), "
                           "min drift %.2f st (limit %.2f), engine blocks vetoed %u by %s\n",
                           r.maxBeatDb, (double) DETECTOR_MAX_ENV_BEAT_DB, r.maxSpeechDb,
                           (double) DETECTOR_MAX_ENV_SPEECH_DB, r.minDriftSt, (double) DETECTOR_MIN_PITCH_DRIFT_ST,
                           (unsigned) r.vetoedBlocks, r.vetoFlags ? gateText( r.vetoFlags ) : "-" );
        }
        if ( r.engine )
        {
            const int64_t now = nowMs();
            if ( cooldownElapsed( EVT_ENGINE_ALERT, now ) )
            {
                if ( sendEvent( EVT_ENGINE_ALERT, ALARM_COPIES, batteryVoltage,
                                encodeDbMetric( r.maxLowBandDbfs ),
                                encodeDbMetric( r.noiseFloorAtMaxLevelDbfs ),
                                encodeDbMetric( r.maxSnrDb ) ) )
                {
                    g_lastAlarmMs[EVT_ENGINE_ALERT] = now;
                }
            }
            else
            {
                Serial.println( "  engine alert suppressed (cooldown)" );
            }
        }
    }
    else
    {
        calibrateNoiseFloor();
    }

    const int64_t now = nowMs();
    if ( wake == Wake::PowerOn || now - g_lastBatteryCheckMs >= (int64_t) BATTERY_CHECK_INTERVAL_MS )
    {
        g_lastBatteryCheckMs = now;
        uint8_t batteryEvent = EVT_HEARTBEAT;
        if ( batteryVoltage >= BATTERY_REARM_V )
        {
            const bool hadBatteryAlert = g_batteryWarningSent || g_batteryCriticalSent;
            g_batteryWarningSent = false;
            g_batteryCriticalSent = false;
            if ( hadBatteryAlert )
            {
                saveBatteryAlertState();
            }
        }
        else if ( batteryVoltage <= BATTERY_CRITICAL_V && !g_batteryCriticalSent )
        {
            batteryEvent = EVT_BATTERY_CRITICAL;
        }
        else if ( batteryVoltage <= BATTERY_WARNING_V && !g_batteryWarningSent )
        {
            batteryEvent = EVT_BATTERY_WARNING;
        }

        const uint8_t copies = batteryEvent == EVT_HEARTBEAT ? 1 : ALARM_COPIES;
        const int16_t noiseFloor = g_noiseFloorValid
                                       ? encodeDbMetric( g_noiseFloorDbfs )
                                       : LORA_DB_METRIC_MISSING;
        if ( sendEvent( batteryEvent, copies, batteryVoltage,
                        LORA_DB_METRIC_MISSING, noiseFloor, LORA_DB_METRIC_MISSING ) )
        {
            if ( batteryEvent == EVT_BATTERY_CRITICAL )
            {
                g_batteryCriticalSent = true;
                g_batteryWarningSent = true;
                saveBatteryAlertState();
            }
            else if ( batteryEvent == EVT_BATTERY_WARNING )
            {
                g_batteryWarningSent = true;
                saveBatteryAlertState();
            }
        }
    }
}

// ---------------------------------------------------------------- sleeping

// The vibration wake is only armed when a new vibration alarm could actually be sent. While the sensor is
// still chattering during the cooldown it stays disarmed, otherwise the node would wake over and over.
static bool vibrationArmed()
{
    int64_t now = nowMs();
    return cooldownElapsed( EVT_ENGINE_ALERT, now );
}

#if NODE_BENCH
static volatile bool vibrationFlag = false;
static void IRAM_ATTR onVibrationEdge() { vibrationFlag = true; }

// Bench mode: wait in a loop instead of deep sleep, so the USB serial log stays connected
static Wake waitForNextCycle()
{
    radioSleep();
    uint32_t start = millis();
    uint32_t lastStatus = start;
    vibrationFlag = false;
    while ( millis() - start < BENCH_POLL_MS )
    {
        if ( vibrationArmed() && ( vibrationFlag || digitalRead( VIBRATION_PIN ) == HIGH ) )
        {
            return Wake::Vibration;
        }
        if ( millis() - lastStatus >= 1000 )
        {
            lastStatus = millis();
            Serial.printf( "BENCH waiting | D4=%d\n", digitalRead( VIBRATION_PIN ) );
        }
        if ( !vibrationArmed() )
        {
            vibrationFlag = false;   // ignore chatter during the cooldown
        }
        delay( 2 );
    }
    return Wake::Timer;
}
#else
// Never returns (no [[noreturn]]: Arduino IDE drops it from its generated prototype)
static void deepSleep()
{
    radioSleep();

    esp_sleep_disable_wakeup_source( ESP_SLEEP_WAKEUP_ALL );
    const int64_t now = nowMs();
    const int64_t batteryLeft = ( g_lastBatteryCheckMs < 0 )
                                    ? 60000
                                    : (int64_t) BATTERY_CHECK_INTERVAL_MS - ( now - g_lastBatteryCheckMs );
    int64_t sleepMs = batteryLeft > 0 ? batteryLeft : 60000;

    if ( vibrationArmed() )
    {
        esp_sleep_enable_ext1_wakeup_io( 1ULL << VIBRATION_PIN, ESP_EXT1_WAKEUP_ANY_HIGH );
        rtc_gpio_pullup_dis( (gpio_num_t) VIBRATION_PIN );
        rtc_gpio_pulldown_en( (gpio_num_t) VIBRATION_PIN );   // defined LOW if the sensor output floats
    }
    else
    {
        const int64_t cooldownLeft = (int64_t) ENGINE_COOLDOWN_MS -
                                     ( now - g_lastAlarmMs[EVT_ENGINE_ALERT] );
        if ( cooldownLeft > 0 && cooldownLeft < sleepMs )
        {
            sleepMs = cooldownLeft;
        }
    }

    esp_sleep_enable_timer_wakeup( (uint64_t) sleepMs * 1000ULL );
#if DEEP_SLEEP_SERIAL_DEBUG
    Serial.println( "Entering deep sleep" );
#endif
    Serial.flush();
    esp_deep_sleep_start();
    while ( true ) {}   // not reached
}

static Wake detectWake( esp_sleep_wakeup_cause_t cause, uint64_t ext1Status )
{
    if ( ( ext1Status & ( 1ULL << VIBRATION_PIN ) ) || cause == ESP_SLEEP_WAKEUP_EXT1 )
    {
        return Wake::Vibration;
    }
    if ( cause == ESP_SLEEP_WAKEUP_TIMER )
    {
        return Wake::Timer;
    }
    return Wake::PowerOn;
}
#endif

void setup()
{
    Serial.begin( 115200 );
    setCpuFrequencyMhz( 80 );   // enough for the detector on 12 kHz audio, saves power while awake
    pinMode( VIBRATION_PIN, INPUT );
    pinMode( BATTERY_PIN, INPUT );
    analogSetPinAttenuation( BATTERY_PIN, ADC_11db );
    loadBatteryAlertState();
    detector.begin();

#if NODE_BENCH
    delay( 2000 );   // time to open the serial monitor
    Serial.printf( "\n=== BENCH mode (no deep sleep), sensor id %u ===\n", (unsigned) SENSOR_ID );
    attachInterrupt( digitalPinToInterrupt( VIBRATION_PIN ), onVibrationEdge, RISING );
    runCycle( Wake::PowerOn );
#else
#if DEEP_SLEEP_SERIAL_DEBUG
    delay( 5000 );   // allow USB CDC to re-enumerate after a deep-sleep wake
    Serial.println( "Serial debug ready" );
#endif
    const esp_reset_reason_t resetReason = esp_reset_reason();
    const esp_sleep_wakeup_cause_t wakeCause = esp_sleep_get_wakeup_cause();
    const uint64_t ext1Status = esp_sleep_get_ext1_wakeup_status();
    Serial.printf( "Wake diagnostics: reset_reason=%d wake_cause=%d ext1_status=0x%llX D4=%d\n",
                   (int) resetReason, (int) wakeCause, (unsigned long long) ext1Status,
                   digitalRead( VIBRATION_PIN ) );
    const Wake wake = detectWake( wakeCause, ext1Status );
    Serial.printf( "Wake reason: %s\n", wakeName( wake ) );
    runCycle( wake );
    deepSleep();
#endif
}

void loop()
{
#if NODE_BENCH
    runCycle( waitForNextCycle() );
#endif
}
