// Battery sensor node: XIAO ESP32S3 + Wio-SX1262 + INMP441 microphone + 801S vibration sensor.
// Arduino IDE version of lora/node_xiao, with the engine detector from Source/modules/detector.
//
// The node sleeps (deep sleep) and wakes for one of three reasons:
//   - VIBRATION: the 801S output on D0 (GPIO1) goes HIGH -> listens up to LISTEN_MAX_BLOCKS (~5.5 s)
//                and runs the engine detector on the microphone signal
//                    engine heard -> EVT_BOTH (3, CRITICAL alarm)
//                    no engine    -> EVT_VIBRATION (1, WARNING alarm)
//                The detector needs ~2.7 s of envelope history to rule out speech and music
//                (see detector.h), so a detection comes ~2.7 s after the microphone starts at the earliest.
//   - TIMER:     every CALIBRATION_PERIOD_MS, listens ~1 s to measure the ambient noise level
//                (kept in RTC memory) and sends a heartbeat when one is due. Sends no alarm.
//   - POWER-ON:  first start, same as the timer wake plus a heartbeat
// A heartbeat (type 0, no alarm) goes out every HEARTBEAT_MS so the dashboard shows the node as online.
// Packet: 3 bytes [sensor id, event type, counter] over LoRa P2P, see lora_link.h.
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
#define NODE_BENCH 1

// 1 = log the detector features every ~1 s while listening (for tuning the thresholds in detector.h)
#define DETECTOR_DEBUG 1

#include <Arduino.h>
#include <RadioLib.h>
#include <driver/rtc_io.h>
#include <esp_sleep.h>
#include <sys/time.h>

#include "config.h"
#include "detector.h"
#include "lora_link.h"
#include "mic.h"

static_assert( MIC_SAMPLE_RATE_HZ == DETECTOR_SAMPLE_RATE_HZ, "microphone and detector sample rates differ" );
static_assert( MIC_BLOCK_SIZE == DETECTOR_BLOCK_SIZE, "microphone and detector block sizes differ" );

constexpr uint32_t CALIBRATION_PERIOD_MS = 5UL * 60 * 1000;  // timer wake: noise level + heartbeat
constexpr uint32_t HEARTBEAT_MS = 10UL * 60 * 1000;          // must stay well below the sensor's 1 h inactivity timeout
constexpr uint32_t ALARM_COOLDOWN_MS = 8000;                 // min time between alarms of the same kind (1% duty cycle)
constexpr uint8_t ALARM_COPIES = 2;                          // alarm packets are sent twice, the receiver drops the duplicate
constexpr uint32_t COPY_GAP_MS = 250;

// Microphone blocks, ~85 ms each at 12 kHz
constexpr size_t MIC_SETTLE_BLOCKS = 4;      // INMP441 output is not valid right after its clock starts, discarded
constexpr size_t LISTEN_MAX_BLOCKS = 64;     // after a vibration, ~5.5 s; stops earlier as soon as an engine is detected
constexpr size_t CALIBRATION_BLOCKS = 12;    // timer wake, ~1 s
constexpr size_t FEATURE_LOG_BLOCKS = 6;     // DETECTOR_DEBUG log interval, ~0.5 s

// A noise level measured on a timer wake may rise by at most this much over the stored one,
// in case a vehicle was passing at that moment
constexpr float NOISE_FLOOR_MAX_RISE_DB = 3.0f;

// XIAO ESP32S3 + Wio-SX1262 kit pins: NSS, DIO1, RST, BUSY
SX1262 radio = new Module( 41, 39, 42, 40 );
constexpr float TCXO_V = 1.8f;               // Wio-SX1262: TCXO powered from DIO3 (1.7-3.3 V)

static Microphone microphone;
static EngineDetector detector;               // ~30 kB of buffers, kept static

enum class Wake { PowerOn, Timer, Vibration };

// Defined before the first function: Arduino IDE puts its generated prototypes there
struct ListenResult
{
    bool valid = false;         // false if the microphone could not be started
    bool engine = false;        // the detector reported a vehicle at some point
    size_t blocks = 0;          // blocks analysed
    size_t engineBlocks = 0;    // blocks that passed every criterion
    float detectedAfterS = 0;   // time from the first analysed block to the detection
    float maxPeriodicity = 0;
    float pitchHz = 0;          // pitch of the block with the highest periodicity
    float maxSnrDb = -100;
    // Window criteria: blocks where enough engine blocks were collected but the gate said no
    size_t vetoedBlocks = 0;
    uint8_t vetoFlags = 0;      // DETECTOR_GATE_* seen in those blocks
    float maxBeatDb = 0;        // highest window values seen
    float maxSpeechDb = 0;
    float minDriftSt = -1;      // lowest known pitch drift, -1 = never known
};

// State kept in RTC memory, survives deep sleep (reset on power loss)
RTC_DATA_ATTR static uint8_t g_counter = 0;
RTC_DATA_ATTR static int64_t g_lastAlarmMs[4] = { -1000000, -1000000, -1000000, -1000000 };   // per event type
RTC_DATA_ATTR static int64_t g_lastPacketMs = -1000000000LL;
RTC_DATA_ATTR static float g_noiseFloorDbfs = 0.0f;
RTC_DATA_ATTR static bool g_noiseFloorValid = false;

static bool g_radioReady = false;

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
static void sendEvent( uint8_t eventType, uint8_t copies )
{
    if ( !ensureRadio() )
    {
        Serial.println( "  -> NOT sent: radio not available" );
        return;
    }
    uint8_t payload[LORA_PACKET_LEN] = { (uint8_t) SENSOR_ID, eventType, g_counter };
    for ( uint8_t i = 0; i < copies; i++ )
    {
        int st = radio.transmit( payload, sizeof( payload ) );
        if ( st == RADIOLIB_ERR_NONE )
        {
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
    g_counter++;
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
    return now - g_lastAlarmMs[eventType] >= (int64_t) ALARM_COOLDOWN_MS;
}

static void runCycle( Wake wake )
{
    Serial.printf( "[%8lld ms] wake=%s\n", (long long) nowMs(), wakeName( wake ) );
    uint8_t eventType = EVT_TEST;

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
            Serial.printf( " | engine blocks %u/%u, max periodicity %.2f (%.0f Hz), max snr %.1f dB, floor %s\n",
                           (unsigned) r.engineBlocks, (unsigned) r.blocks, r.maxPeriodicity, r.pitchHz,
                           r.maxSnrDb, g_noiseFloorValid ? "stored" : "from 1st block" );
            Serial.printf( "  window: max beat %.1f dB (limit %.1f), max speech %.1f dB (limit %.1f), "
                           "min drift %.2f st (limit %.2f), engine blocks vetoed %u by %s\n",
                           r.maxBeatDb, (double) DETECTOR_MAX_ENV_BEAT_DB, r.maxSpeechDb,
                           (double) DETECTOR_MAX_ENV_SPEECH_DB, r.minDriftSt, (double) DETECTOR_MIN_PITCH_DRIFT_ST,
                           (unsigned) r.vetoedBlocks, r.vetoFlags ? gateText( r.vetoFlags ) : "-" );
        }
        eventType = r.engine ? EVT_BOTH : EVT_VIBRATION;
    }
    else
    {
        calibrateNoiseFloor();
    }

    const int64_t now = nowMs();
    bool sent = false;

    if ( eventType != EVT_TEST )
    {
        Serial.printf( "  event=%u\n", (unsigned) eventType );
        if ( cooldownElapsed( eventType, now ) )
        {
            sendEvent( eventType, ALARM_COPIES );
            g_lastAlarmMs[eventType] = now;
            sent = true;
        }
        else
        {
            Serial.println( "  alarm suppressed (cooldown)" );
        }
    }

    if ( !sent && ( wake == Wake::PowerOn || now - g_lastPacketMs >= (int64_t) HEARTBEAT_MS ) )
    {
        sendEvent( EVT_TEST, 1 );   // heartbeat, raises no alarm
        sent = true;
    }

    if ( sent )
    {
        g_lastPacketMs = nowMs();
    }
}

// ---------------------------------------------------------------- sleeping

// The vibration wake is only armed when a new vibration alarm could actually be sent. While the sensor is
// still chattering during the cooldown it stays disarmed, otherwise the node would wake over and over.
static bool vibrationArmed()
{
    int64_t now = nowMs();
    return cooldownElapsed( EVT_VIBRATION, now ) && cooldownElapsed( EVT_BOTH, now );
}

#if NODE_BENCH
static volatile bool vibrationFlag = false;
static void IRAM_ATTR onVibrationEdge() { vibrationFlag = true; }

// Bench mode: wait in a loop instead of deep sleep, so the USB serial log stays connected
static Wake waitForNextCycle()
{
    radioSleep();
    uint32_t start = millis();
    vibrationFlag = false;
    while ( millis() - start < CALIBRATION_PERIOD_MS )
    {
        if ( vibrationArmed() && ( vibrationFlag || digitalRead( VIBRATION_PIN ) ) )
        {
            return Wake::Vibration;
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
    esp_sleep_enable_timer_wakeup( (uint64_t) CALIBRATION_PERIOD_MS * 1000ULL );

    if ( vibrationArmed() )
    {
        esp_sleep_enable_ext1_wakeup_io( 1ULL << VIBRATION_PIN, ESP_EXT1_WAKEUP_ANY_HIGH );
        rtc_gpio_pullup_dis( (gpio_num_t) VIBRATION_PIN );
        rtc_gpio_pulldown_en( (gpio_num_t) VIBRATION_PIN );   // defined LOW if the sensor output floats
    }
    else
    {
        // Cooldown still running: wake when it ends, then the vibration wake is armed again
        int64_t now = nowMs();
        int64_t lastAlarm = max( g_lastAlarmMs[EVT_VIBRATION], g_lastAlarmMs[EVT_BOTH] );
        int64_t left = (int64_t) ALARM_COOLDOWN_MS - ( now - lastAlarm );
        if ( left > 0 && left < (int64_t) CALIBRATION_PERIOD_MS )
        {
            esp_sleep_enable_timer_wakeup( (uint64_t) left * 1000ULL );
        }
    }

    Serial.flush();
    esp_deep_sleep_start();
    while ( true ) {}   // not reached
}

static Wake detectWake()
{
    if ( esp_sleep_get_ext1_wakeup_status() & ( 1ULL << VIBRATION_PIN ) )
    {
        return Wake::Vibration;
    }
    if ( esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER )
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
    detector.begin();

#if NODE_BENCH
    delay( 2000 );   // time to open the serial monitor
    Serial.printf( "\n=== BENCH mode (no deep sleep), sensor id %u ===\n", (unsigned) SENSOR_ID );
    attachInterrupt( digitalPinToInterrupt( VIBRATION_PIN ), onVibrationEdge, RISING );
    runCycle( Wake::PowerOn );
#else
    runCycle( detectWake() );
    deepSleep();
#endif
}

void loop()
{
#if NODE_BENCH
    runCycle( waitForNextCycle() );
#endif
}
