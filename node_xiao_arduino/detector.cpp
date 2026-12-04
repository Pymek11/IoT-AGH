#include "detector.h"

#include <cmath>
#include <cstring>

#include "fft.h"

namespace
{
constexpr float TWO_PI = 6.28318530717958647692f;
constexpr float FULL_SCALE = 8388608.0f;    // 2^23, signed 24-bit
constexpr float EPSILON = 1e-20f;

constexpr float BIN_WIDTH_HZ = static_cast<float>( DETECTOR_SAMPLE_RATE_HZ ) / DETECTOR_BLOCK_SIZE;
constexpr size_t BIN_COUNT = DETECTOR_BLOCK_SIZE / 2;

constexpr float DECIMATED_RATE_HZ = static_cast<float>( DETECTOR_SAMPLE_RATE_HZ ) / DETECTOR_DECIMATION;
constexpr size_t DECIMATED_BLOCK = DETECTOR_BLOCK_SIZE / DETECTOR_DECIMATION;
constexpr size_t HISTORY_SIZE = DETECTOR_HISTORY_BLOCKS * DECIMATED_BLOCK;
constexpr size_t MIN_LAG = static_cast<size_t>( DECIMATED_RATE_HZ / DETECTOR_PITCH_MAX_HZ );
constexpr size_t MAX_LAG = static_cast<size_t>( DECIMATED_RATE_HZ / DETECTOR_PITCH_MIN_HZ );

// Envelope: values per block, decimated samples per value, rate and FFT bin width
constexpr size_t ENV_PER_BLOCK = DETECTOR_BLOCK_SIZE / DETECTOR_ENV_HOP;
constexpr size_t ENV_DECIMATED_HOP = DETECTOR_ENV_HOP / DETECTOR_DECIMATION;
constexpr float ENV_RATE_HZ = static_cast<float>( DETECTOR_SAMPLE_RATE_HZ ) / DETECTOR_ENV_HOP;
constexpr float ENV_BIN_WIDTH_HZ = ENV_RATE_HZ / DETECTOR_ENV_LENGTH;

static_assert( ( DETECTOR_BLOCK_SIZE & ( DETECTOR_BLOCK_SIZE - 1 ) ) == 0,
               "FFT needs a power of two block" );
static_assert( DETECTOR_BLOCK_SIZE % DETECTOR_DECIMATION == 0, "block must split into whole decimated samples" );
static_assert( DETECTOR_PERIODICITY_WINDOW + MAX_LAG + 1 <= HISTORY_SIZE,
               "history too short for the lowest pitch, raise DETECTOR_HISTORY_BLOCKS" );
static_assert( DETECTOR_DECISION_BLOCKS <= 32, "decisions are kept in a 32-bit mask" );
static_assert( DETECTOR_BLOCK_SIZE % DETECTOR_ENV_HOP == 0 && DETECTOR_ENV_HOP % DETECTOR_DECIMATION == 0,
               "envelope hop must split the block into whole decimated samples" );
static_assert( ( DETECTOR_ENV_LENGTH & ( DETECTOR_ENV_LENGTH - 1 ) ) == 0 &&
               DETECTOR_ENV_LENGTH <= DETECTOR_BLOCK_SIZE && DETECTOR_ENV_LENGTH % ENV_PER_BLOCK == 0,
               "envelope length must be a power of two that fits the FFT buffers" );
static_assert( ENV_RATE_HZ / 2.0f > DETECTOR_SPEECH_BAND_END_HZ, "envelope rate too low for the speech band" );

size_t binOf( float frequencyHz )
{
    return static_cast<size_t>( ceilf( frequencyHz / BIN_WIDTH_HZ ) );
}

// RMS level in dB re full scale from the summed power of some bins
float levelDbfs( float binPower, float windowPower )
{
    // Parseval for a one-sided spectrum, corrected for the window's energy
    const float meanSquare = 2.0f * binPower / ( DETECTOR_BLOCK_SIZE * windowPower );
    return 10.0f * log10f( meanSquare + EPSILON );
}

int popCount( uint32_t value )
{
    int count = 0;
    for ( ; value; value &= value - 1 )
    {
        count++;
    }
    return count;
}

// Sum of the envelope spectrum power from startHz (inclusive) to endHz (exclusive)
float envBandPower( const float *real, const float *imag, float startHz, float endHz )
{
    const size_t start = static_cast<size_t>( ceilf( startHz / ENV_BIN_WIDTH_HZ ) );
    const size_t end = static_cast<size_t>( ceilf( endHz / ENV_BIN_WIDTH_HZ ) );
    float power = 0.0f;
    for ( size_t bin = start; bin < end && bin < DETECTOR_ENV_LENGTH / 2; bin++ )
    {
        power += real[bin] * real[bin] + imag[bin] * imag[bin];
    }
    return power;
}
}

void EngineDetector::begin()
{
    _highPass.setHighPass( DETECTOR_SAMPLE_RATE_HZ, DETECTOR_HIGH_PASS_HZ );
    for ( BiquadFilter &filter : _decimationLowPass )
    {
        filter.setLowPass( DETECTOR_SAMPLE_RATE_HZ, DETECTOR_DECIMATION_LOW_PASS_HZ );
    }

    // Hann windows, sums of squares kept to turn bin power back into a level
    _windowPower = 0.0f;
    for ( size_t i = 0; i < DETECTOR_BLOCK_SIZE; i++ )
    {
        _window[i] = 0.5f - 0.5f * cosf( TWO_PI * i / DETECTOR_BLOCK_SIZE );
        _windowPower += _window[i] * _window[i];
    }
    _envWindowPower = 0.0f;
    for ( size_t i = 0; i < DETECTOR_ENV_LENGTH; i++ )
    {
        _envWindow[i] = 0.5f - 0.5f * cosf( TWO_PI * i / DETECTOR_ENV_LENGTH );
        _envWindowPower += _envWindow[i] * _envWindow[i];
    }

    reset();
}

void EngineDetector::reset()
{
    _highPass.reset();
    for ( BiquadFilter &filter : _decimationLowPass )
    {
        filter.reset();
    }
    memset( _history, 0, sizeof( _history ) );
    _historyBlocks = 0;
    memset( _env, 0, sizeof( _env ) );
    _envCount = 0;
    _envReady = false;
    memset( _pitchTrack, 0, sizeof( _pitchTrack ) );
    _floorPrimed = false;
    _decisions = 0;
    _detected = false;
    _features = DetectorFeatures();
}

bool EngineDetector::process( const int32_t *samples )
{
    for ( size_t i = 0; i < DETECTOR_BLOCK_SIZE; i++ )
    {
        _block[i] = _highPass.process( static_cast<float>( samples[i] ) / FULL_SCALE );
    }

    analyzeSpectrum();
    analyzePeriodicity();

    if ( !_floorPrimed )
    {
        _noiseFloorDbfs = _features.lowBandDbfs;
        _floorPrimed = true;
    }
    _features.noiseFloorDbfs = _noiseFloorDbfs;
    _features.snrDb = _features.lowBandDbfs - _noiseFloorDbfs;

    _features.engine = _features.lowBandDbfs >= DETECTOR_MIN_LOW_BAND_DBFS &&
                       _features.snrDb >= DETECTOR_MIN_SNR_DB &&
                       _features.periodicity >= DETECTOR_MIN_PERIODICITY &&
                       _features.flatness <= DETECTOR_MAX_FLATNESS &&
                       _features.lowRatio >= DETECTOR_MIN_LOW_RATIO &&
                       _features.highRatio <= DETECTOR_MAX_HIGH_RATIO;

    analyzeEnvelope();      // uses the decimated block from analyzePeriodicity() and the noise floor
    analyzeModulation();    // reuses _real / _imag, after analyzeSpectrum()
    analyzePitchTrack();
    updateGate();

    updateDecision();
    updateNoiseFloor();
    return _detected;
}

void EngineDetector::analyzeSpectrum()
{
    for ( size_t i = 0; i < DETECTOR_BLOCK_SIZE; i++ )
    {
        _real[i] = _block[i] * _window[i];
        _imag[i] = 0.0f;
    }
    fft( _real, _imag, DETECTOR_BLOCK_SIZE );

    const size_t lowStart = binOf( DETECTOR_LOW_BAND_START_HZ );
    const size_t lowEnd = binOf( DETECTOR_LOW_BAND_END_HZ );
    const size_t flatnessEnd = binOf( DETECTOR_FLATNESS_END_HZ );
    const size_t highStart = binOf( DETECTOR_HIGH_BAND_START_HZ );

    float lowPower = 0.0f;
    float totalPower = 0.0f;
    float highPower = 0.0f;
    float flatnessSum = 0.0f;
    float flatnessLogSum = 0.0f;

    for ( size_t bin = lowStart; bin < BIN_COUNT; bin++ )
    {
        const float power = _real[bin] * _real[bin] + _imag[bin] * _imag[bin];
        totalPower += power;
        if ( bin < lowEnd )
        {
            lowPower += power;
        }
        if ( bin >= highStart )
        {
            highPower += power;
        }
        if ( bin < flatnessEnd )
        {
            flatnessSum += power + EPSILON;
            flatnessLogSum += logf( power + EPSILON );
        }
    }

    // Flatness: geometric mean / arithmetic mean of the bin powers
    const float flatnessBins = static_cast<float>( flatnessEnd - lowStart );
    _features.flatness = expf( flatnessLogSum / flatnessBins ) / ( flatnessSum / flatnessBins );
    _features.lowBandDbfs = levelDbfs( lowPower, _windowPower );
    _features.lowRatio = lowPower / ( totalPower + EPSILON );
    _features.highRatio = highPower / ( totalPower + EPSILON );
}

void EngineDetector::analyzePeriodicity()
{
    // Low-pass and keep every DETECTOR_DECIMATION-th sample, appended to the history
    memmove( _history, _history + DECIMATED_BLOCK, ( HISTORY_SIZE - DECIMATED_BLOCK ) * sizeof( float ) );
    float *decimated = _history + HISTORY_SIZE - DECIMATED_BLOCK;
    for ( size_t i = 0; i < DETECTOR_BLOCK_SIZE; i++ )
    {
        const float value = _decimationLowPass[1].process( _decimationLowPass[0].process( _block[i] ) );
        if ( i % DETECTOR_DECIMATION == 0 )
        {
            decimated[i / DETECTOR_DECIMATION] = value;
        }
    }

    if ( _historyBlocks < DETECTOR_HISTORY_BLOCKS )
    {
        _historyBlocks++;
    }
    _features.periodicity = 0.0f;
    _features.pitchHz = 0.0f;
    if ( _historyBlocks < DETECTOR_HISTORY_BLOCKS )
    {
        return;
    }

    // Normalized autocorrelation of the oldest window against windows shifted by each lag
    // (one lag beyond MAX_LAG is computed for the interpolation of a peak at MAX_LAG)
    float correlations[MAX_LAG + 2];
    const float *head = _history;
    float headEnergy = 0.0f;
    for ( size_t n = 0; n < DETECTOR_PERIODICITY_WINDOW; n++ )
    {
        headEnergy += head[n] * head[n];
    }

    bool crossedZero = false;
    size_t bestLag = 0;
    for ( size_t lag = 1; lag <= MAX_LAG + 1; lag++ )
    {
        const float *tail = _history + lag;
        float product = 0.0f;
        float tailEnergy = 0.0f;
        for ( size_t n = 0; n < DETECTOR_PERIODICITY_WINDOW; n++ )
        {
            product += head[n] * tail[n];
            tailEnergy += tail[n] * tail[n];
        }
        const float correlation = product / sqrtf( headEnergy * tailEnergy + EPSILON );
        correlations[lag] = correlation;
        if ( lag > MAX_LAG )
        {
            break;
        }

        // Look for the pitch peak only after the first negative dip, so the short-lag
        // correlation of any smooth (low-passed) signal, e.g. wind, is not taken for a pitch
        if ( correlation < 0.0f )
        {
            crossedZero = true;
        }
        if ( crossedZero && lag >= MIN_LAG && correlation > _features.periodicity )
        {
            _features.periodicity = correlation;
            bestLag = lag;
        }
    }

    if ( bestLag == 0 )
    {
        return;
    }

    // A periodic signal correlates almost as well at 2, 3, ... times its period, and the highest
    // of those peaks wins by chance, so the pitch would jump between subharmonics from block to block.
    // Take the shortest lag whose peak is nearly as high as the best one instead.
    const float nearlyBest = DETECTOR_PITCH_PEAK_RATIO * _features.periodicity;
    for ( size_t lag = MIN_LAG > 1 ? MIN_LAG : 2; lag < bestLag; lag++ )
    {
        const float c = correlations[lag];
        if ( c >= nearlyBest && c >= correlations[lag - 1] && c >= correlations[lag + 1] && c > 0.0f )
        {
            bestLag = lag;
            break;
        }
    }

    // Parabolic interpolation around the peak: sub-sample period, needed to measure the pitch
    // drift (the integer lag alone is 2-5 % coarse at 50-100 Hz)
    float lag = static_cast<float>( bestLag );
    if ( bestLag > 1 )
    {
        const float a = correlations[bestLag - 1];
        const float b = correlations[bestLag];
        const float c = correlations[bestLag + 1];
        const float denominator = a - 2.0f * b + c;
        if ( denominator < 0.0f )
        {
            lag += fmaxf( -0.5f, fminf( 0.5f, 0.5f * ( a - c ) / denominator ) );
        }
    }
    _features.pitchHz = DECIMATED_RATE_HZ / lag;
}

void EngineDetector::analyzeEnvelope()
{
    // Level of each hop of the decimated (< 500 Hz) block, clamped just below the noise floor
    const float *decimated = _history + HISTORY_SIZE - DECIMATED_BLOCK;
    const float clampDbfs = _noiseFloorDbfs - DETECTOR_ENV_FLOOR_MARGIN_DB;

    memmove( _env, _env + ENV_PER_BLOCK, ( DETECTOR_ENV_LENGTH - ENV_PER_BLOCK ) * sizeof( float ) );
    for ( size_t hop = 0; hop < ENV_PER_BLOCK; hop++ )
    {
        float meanSquare = 0.0f;
        for ( size_t n = 0; n < ENV_DECIMATED_HOP; n++ )
        {
            const float value = decimated[hop * ENV_DECIMATED_HOP + n];
            meanSquare += value * value;
        }
        meanSquare /= ENV_DECIMATED_HOP;
        const float dbfs = 10.0f * log10f( meanSquare + EPSILON );
        _env[DETECTOR_ENV_LENGTH - ENV_PER_BLOCK + hop] = fmaxf( dbfs, clampDbfs );
    }

    // The first block's hops include the filters settling, so it is not counted
    if ( _historyBlocks > 1 && _envCount < DETECTOR_ENV_LENGTH )
    {
        _envCount += ENV_PER_BLOCK;
    }
    _envReady = _envCount >= DETECTOR_ENV_LENGTH;
}

void EngineDetector::analyzeModulation()
{
    _features.envBeatDb = 0.0f;
    _features.envSpeechDb = 0.0f;
    _features.envDepthDb = 0.0f;
    if ( !_envReady )
    {
        return;
    }

    // Remove mean and linear trend: a vehicle approaching or revving up slowly is not modulation
    constexpr float N = static_cast<float>( DETECTOR_ENV_LENGTH );
    const float center = ( N - 1.0f ) / 2.0f;
    float mean = 0.0f;
    float slopeSum = 0.0f;
    float xSquares = 0.0f;
    for ( size_t i = 0; i < DETECTOR_ENV_LENGTH; i++ )
    {
        mean += _env[i];
    }
    mean /= N;
    for ( size_t i = 0; i < DETECTOR_ENV_LENGTH; i++ )
    {
        const float x = static_cast<float>( i ) - center;
        slopeSum += x * ( _env[i] - mean );
        xSquares += x * x;
    }
    const float slope = slopeSum / xSquares;

    float depth = 0.0f;
    for ( size_t i = 0; i < DETECTOR_ENV_LENGTH; i++ )
    {
        const float detrended = _env[i] - mean - slope * ( static_cast<float>( i ) - center );
        depth += detrended * detrended;
        _real[i] = detrended * _envWindow[i];
        _imag[i] = 0.0f;
    }
    _features.envDepthDb = sqrtf( depth / N );

    fft( _real, _imag, DETECTOR_ENV_LENGTH );

    // Parseval as in levelDbfs(): mean square of the level inside the band, then its root (dB RMS)
    const float scale = 2.0f / ( N * _envWindowPower );
    _features.envBeatDb = sqrtf( scale * envBandPower( _real, _imag, DETECTOR_BEAT_BAND_START_HZ,
                                                       DETECTOR_BEAT_BAND_END_HZ ) );
    _features.envSpeechDb = sqrtf( scale * envBandPower( _real, _imag, DETECTOR_SPEECH_BAND_START_HZ,
                                                         DETECTOR_SPEECH_BAND_END_HZ ) );
}

void EngineDetector::analyzePitchTrack()
{
    memmove( _pitchTrack, _pitchTrack + 1, ( DETECTOR_PITCH_TRACK_BLOCKS - 1 ) * sizeof( float ) );
    _pitchTrack[DETECTOR_PITCH_TRACK_BLOCKS - 1] =
        ( _features.periodicity >= DETECTOR_MIN_PERIODICITY ) ? _features.pitchHz : 0.0f;

    // Pitch change between consecutive periodic blocks, octave jumps folded away
    // (the autocorrelation may lock on the firing frequency or twice it from block to block)
    float changes[DETECTOR_PITCH_TRACK_BLOCKS];
    size_t count = 0;
    for ( size_t i = 1; i < DETECTOR_PITCH_TRACK_BLOCKS; i++ )
    {
        const float previous = _pitchTrack[i - 1];
        const float current = _pitchTrack[i];
        if ( previous <= 0.0f || current <= 0.0f )
        {
            continue;
        }
        float octaves = log2f( current / previous );
        octaves -= floorf( octaves + 0.5f );           // -0.5 .. 0.5
        const float semitones = fabsf( octaves ) * 12.0f;

        // Insertion sort, at most 23 values
        size_t j = count++;
        while ( j > 0 && changes[j - 1] > semitones )
        {
            changes[j] = changes[j - 1];
            j--;
        }
        changes[j] = semitones;
    }

    _features.pitchDriftSt = ( count >= DETECTOR_PITCH_MIN_PAIRS ) ? changes[count / 2] : -1.0f;
}

void EngineDetector::updateGate()
{
    uint8_t gate = 0;
    if ( !_envReady )
    {
        gate |= DETECTOR_GATE_WARMUP;
    }
    else
    {
        if ( _features.envBeatDb > DETECTOR_MAX_ENV_BEAT_DB )
        {
            gate |= DETECTOR_GATE_BEAT;
        }
        if ( _features.envSpeechDb > DETECTOR_MAX_ENV_SPEECH_DB )
        {
            gate |= DETECTOR_GATE_SPEECH;
        }
    }
    if ( _features.pitchDriftSt >= 0.0f && _features.pitchDriftSt < DETECTOR_MIN_PITCH_DRIFT_ST )
    {
        gate |= DETECTOR_GATE_HELD;
    }
    _features.gate = gate;
}

void EngineDetector::updateDecision()
{
    const uint32_t mask = ( DETECTOR_DECISION_BLOCKS == 32 ) ? 0xFFFFFFFFu
                                                             : ( 1u << DETECTOR_DECISION_BLOCKS ) - 1u;
    _decisions = ( ( _decisions << 1 ) | ( _features.engine ? 1u : 0u ) ) & mask;

    const int passed = popCount( _decisions );
    if ( !_detected && passed >= DETECTOR_ON_BLOCKS && _features.gate == 0 )
    {
        _detected = true;
    }
    else if ( _detected && passed <= DETECTOR_OFF_BLOCKS )
    {
        _detected = false;
    }
}

void EngineDetector::updateNoiseFloor()
{
    const float level = _features.lowBandDbfs;
    if ( level < _noiseFloorDbfs )
    {
        _noiseFloorDbfs += DETECTOR_FLOOR_FALL * ( level - _noiseFloorDbfs );
    }
    else if ( !_detected )
    {
        _noiseFloorDbfs += fminf( DETECTOR_FLOOR_RISE_DB, level - _noiseFloorDbfs );
    }
}
