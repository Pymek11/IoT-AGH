#ifndef DETECTOR_H
#define DETECTOR_H

#include <cstddef>
#include <cstdint>

#include "filter.h"

// Plain C++ (no Arduino headers), so the same code can also be compiled on a PC for tuning
//
// Copy of Source/modules/detector (branch microphone-tests), extended for the sleeping node with:
//   - a stored noise floor (setNoiseFloor), the node wakes up with the vehicle already audible
//   - envelope modulation: speech has a syllable rhythm (3-8 Hz), music a beat (1-3 Hz),
//     an engine has a steady level
//   - pitch drift: musical notes and humming hold an exact pitch, an engine's pitch wanders
// A vehicle is reported only when enough blocks look like an engine (per-block criteria)
// AND the last ~2.7 s pass the window criteria (gate).

// Must match MIC_SAMPLE_RATE_HZ and MIC_BLOCK_SIZE in mic.h (checked in node_xiao_arduino.ino)
constexpr uint32_t DETECTOR_SAMPLE_RATE_HZ = 12000;
constexpr size_t DETECTOR_BLOCK_SIZE = 1024;

// Removes wind rumble below the lowest engine firing frequencies
constexpr float DETECTOR_HIGH_PASS_HZ = 35.0f;

// Spectrum bands (FFT of one block, 11.7 Hz per bin)
constexpr float DETECTOR_LOW_BAND_START_HZ = 40.0f;     // engine fundamentals and first harmonics
constexpr float DETECTOR_LOW_BAND_END_HZ = 400.0f;
constexpr float DETECTOR_FLATNESS_END_HZ = 2000.0f;     // flatness is measured over 40 .. 2000 Hz
constexpr float DETECTOR_HIGH_BAND_START_HZ = 2000.0f;  // birds, rain, insects

// Periodicity: normalized autocorrelation of the signal decimated to 1.5 kHz
constexpr size_t DETECTOR_DECIMATION = 8;
constexpr float DETECTOR_DECIMATION_LOW_PASS_HZ = 500.0f;
constexpr float DETECTOR_PITCH_MIN_HZ = 12.0f;          // single-cylinder 4-stroke at idle
constexpr float DETECTOR_PITCH_MAX_HZ = 300.0f;
constexpr size_t DETECTOR_HISTORY_BLOCKS = 3;           // decimated blocks kept for the autocorrelation
constexpr size_t DETECTOR_PERIODICITY_WINDOW = 256;     // decimated samples compared at each lag (~170 ms)
constexpr float DETECTOR_PITCH_PEAK_RATIO = 0.9f;       // shortest lag whose peak reaches this share of the best

// A block counts as engine sound only if every criterion passes
constexpr float DETECTOR_MIN_LOW_BAND_DBFS = -85.0f;    // absolute level, just above the mic self-noise
constexpr float DETECTOR_MIN_SNR_DB = 6.0f;             // low band above the ambient noise floor
constexpr float DETECTOR_MIN_PERIODICITY = 0.45f;
constexpr float DETECTOR_MAX_FLATNESS = 0.35f;
constexpr float DETECTOR_MIN_LOW_RATIO = 0.4f;
constexpr float DETECTOR_MAX_HIGH_RATIO = 0.25f;

// ---- Window criteria (gate), evaluated over the last ~2.7 s ----

// Envelope: level of the low-passed (< 500 Hz) signal every DETECTOR_ENV_HOP samples (~21 ms, 46.9 Hz),
// the last DETECTOR_ENV_LENGTH values (~2.7 s) are analysed. Values below the noise floor minus the
// margin are clamped, so silence between words counts as a dip of SNR + margin, not of 100 dB.
constexpr size_t DETECTOR_ENV_HOP = 256;
constexpr size_t DETECTOR_ENV_LENGTH = 128;             // power of two (FFT)
constexpr float DETECTOR_ENV_FLOOR_MARGIN_DB = 3.0f;

// Modulation bands of the envelope (after removing its mean and linear trend, so a vehicle that
// approaches or revs up slowly does not count). Values are RMS of the level in that band, in dB.
constexpr float DETECTOR_BEAT_BAND_START_HZ = 1.0f;     // music beat
constexpr float DETECTOR_BEAT_BAND_END_HZ = 3.0f;
constexpr float DETECTOR_SPEECH_BAND_START_HZ = 3.0f;   // syllable rate
constexpr float DETECTOR_SPEECH_BAND_END_HZ = 8.0f;
// Bench tests (JBL Go 3): engine beat 0.8-2.8 / speech 0.5-1.0, music beat 3.6-4.7 / speech 2.4-5.0
constexpr float DETECTOR_MAX_ENV_BEAT_DB = 3.3f;        // above: rhythmic (music)          -> gate 'B'
constexpr float DETECTOR_MAX_ENV_SPEECH_DB = 2.0f;      // above: syllables (speech)        -> gate 'S'

// Pitch drift: median change of the pitch between consecutive periodic blocks, in semitones,
// octave jumps folded away. Notes and humming stay put, an engine's speed always wanders.
constexpr uint8_t DETECTOR_PITCH_TRACK_BLOCKS = 24;
constexpr uint8_t DETECTOR_PITCH_MIN_PAIRS = 8;         // fewer periodic pairs: drift unknown, no veto
constexpr float DETECTOR_MIN_PITCH_DRIFT_ST = 0.08f;    // below: held tone (music, humming) -> gate 'H'

// Gate flags in DetectorFeatures::gate, 0 = the window passes
constexpr uint8_t DETECTOR_GATE_WARMUP = 0x01;          // envelope history not full yet          'W'
constexpr uint8_t DETECTOR_GATE_BEAT = 0x02;            //                                        'B'
constexpr uint8_t DETECTOR_GATE_SPEECH = 0x04;          //                                        'S'
constexpr uint8_t DETECTOR_GATE_HELD = 0x08;            //                                        'H'

// Decision over the last blocks (24 blocks ~ 2 s), with hysteresis
constexpr uint8_t DETECTOR_DECISION_BLOCKS = 24;
constexpr uint8_t DETECTOR_ON_BLOCKS = 14;              // engine blocks needed (and gate == 0)
constexpr uint8_t DETECTOR_OFF_BLOCKS = 4;

// Ambient noise floor of the low band: follows quiet quickly, loud slowly, held while detected
constexpr float DETECTOR_FLOOR_FALL = 0.2f;             // fraction of the gap closed per block
constexpr float DETECTOR_FLOOR_RISE_DB = 0.02f;         // dB per block (~10 dB in 40 s)

// Features of the last processed block
struct DetectorFeatures
{
    float lowBandDbfs = 0.0f;       // RMS level of 40 .. 400 Hz, dB re full scale
    float noiseFloorDbfs = 0.0f;
    float snrDb = 0.0f;
    float periodicity = 0.0f;       // 0 .. 1, autocorrelation peak
    float pitchHz = 0.0f;           // period of that peak, firing frequency or a multiple of it
    float flatness = 1.0f;          // 0 (peaky) .. 1 (white noise)
    float lowRatio = 0.0f;          // share of energy in the low band
    float highRatio = 0.0f;         // share of energy above 2 kHz
    bool engine = false;            // every per-block criterion passed

    // Window features (last ~2.7 s)
    float envBeatDb = 0.0f;         // level modulation 1-3 Hz, dB RMS
    float envSpeechDb = 0.0f;       // level modulation 3-8 Hz, dB RMS
    float envDepthDb = 0.0f;        // all level changes (trend removed), dB RMS, for the log only
    float pitchDriftSt = -1.0f;     // median pitch change per block, semitones, -1 = unknown
    uint8_t gate = DETECTOR_GATE_WARMUP;   // DETECTOR_GATE_* flags, 0 = window passes
};

// Detects that a vehicle engine (quad, cross, motorcycle) is audible
// Feed it consecutive blocks from Microphone::read()
class EngineDetector
{
public:
    // Sets up the filters and the windows and clears all state
    void begin();

    // Forgets the history and the noise floor, e.g. after the microphone was stopped
    void reset();

    // Processes one block of DETECTOR_BLOCK_SIZE signed 24-bit samples
    // Returns true while a vehicle is detected
    bool process( const int32_t *samples );

    bool isDetected() const { return _detected; }
    const DetectorFeatures &features() const { return _features; }

    // Ambient noise floor of the low band, dBFS (valid after the first processed block)
    float noiseFloorDbfs() const { return _noiseFloorDbfs; }

    // Starts from a noise floor measured earlier, call after reset() and before process()
    // Used by the sleeping node: it wakes up with the vehicle already audible, so the first
    // block must not be taken as the ambient level
    void setNoiseFloor( float dbfs )
    {
        _noiseFloorDbfs = dbfs;
        _floorPrimed = true;
    }

private:
    void analyzeSpectrum();
    void analyzePeriodicity();
    void analyzeEnvelope();
    void analyzeModulation();
    void analyzePitchTrack();
    void updateGate();
    void updateDecision();
    void updateNoiseFloor();

    BiquadFilter _highPass;
    BiquadFilter _decimationLowPass[2];

    float _block[DETECTOR_BLOCK_SIZE];      // high-passed samples, -1 .. 1
    float _window[DETECTOR_BLOCK_SIZE];
    float _windowPower = 0.0f;
    float _real[DETECTOR_BLOCK_SIZE];       // also reused for the envelope FFT
    float _imag[DETECTOR_BLOCK_SIZE];

    float _history[DETECTOR_HISTORY_BLOCKS * DETECTOR_BLOCK_SIZE / DETECTOR_DECIMATION];
    size_t _historyBlocks = 0;

    float _env[DETECTOR_ENV_LENGTH];        // level in dBFS, oldest first
    size_t _envCount = 0;
    float _envWindow[DETECTOR_ENV_LENGTH];
    float _envWindowPower = 0.0f;
    bool _envReady = false;

    float _pitchTrack[DETECTOR_PITCH_TRACK_BLOCKS];   // Hz, 0 = block not periodic, oldest first

    float _noiseFloorDbfs = 0.0f;
    bool _floorPrimed = false;

    uint32_t _decisions = 0;                // bit per block, newest in bit 0
    bool _detected = false;

    DetectorFeatures _features;
};

#endif // DETECTOR_H
