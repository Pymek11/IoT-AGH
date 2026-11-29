#include <Arduino.h>
#include <algorithm>
#include <cmath>
#include <cstring>

#include "utils/logger/logger.h"
#include "utils/filter/filter.h"
#include "modules/microphone/mic.h"

static Logger logger( "main" );
static Microphone microphone;

namespace
{
constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 2.0f * kPi;
constexpr float SAMPLE_RATE = static_cast<float>( MIC_SAMPLE_RATE_HZ );

// Bandpass filter cutoffs (HPF=25 Hz, LPF=400 Hz) to isolate engine fundamental + harmonics 1..4
constexpr float HIGH_PASS_CUTOFF_HZ = 25.0f;
constexpr float LOW_PASS_CUTOFF_HZ = 400.0f;

// Detection thresholds matching plot_engine_sounds.py
constexpr float MIN_AUDIO_RMS = 0.0015f;
constexpr float MIN_ENGINE_RMS = 0.0040f;
constexpr float ENGINE_BAND_RATIO = 0.70f;
constexpr float MIN_FUNDAMENTAL_BAND_RATIO = 0.05f;
constexpr float F0_BAND_MAX_HZ = 120.0f;

// 256 ms snapshot (3 blocks of 1024 samples at 12 kHz) zero-padded to 8192-point FFT (~1.46 Hz/bin)
constexpr size_t ENGINE_WINDOW_BLOCKS = 3;
constexpr size_t ENGINE_WINDOW_SAMPLES = MIC_BLOCK_SIZE * ENGINE_WINDOW_BLOCKS;
constexpr size_t FFT_SIZE = 8192;

// Log-HPS parameters matching plot_engine_sounds.py
constexpr size_t HPS_NUM_HARMONICS = 4;
constexpr float HPS_MIN_HZ = 25.0f;
constexpr float HPS_MAX_HZ = 95.0f;
constexpr float HPS_MIN_PEAK_DIST_HZ = 8.0f;
constexpr float HPS_PROMINENCE_DB = 6.0f;
constexpr float ALIAS_RTOL = 0.05f;
constexpr size_t MAX_HPS_BINS = 64;
constexpr size_t MAX_DETECTED_ENGINES = 8;

BiquadFilter highPass;
BiquadFilter lowPass;

float rawWindow[ENGINE_WINDOW_SAMPLES];
float filteredWindow[ENGINE_WINDOW_SAMPLES];
size_t windowCount = 0;

float fftReal[FFT_SIZE];
float fftImag[FFT_SIZE];

void calculateFft()
{
    for ( size_t i = 1, j = 0; i < FFT_SIZE; i++ )
    {
        size_t bit = FFT_SIZE >> 1;
        for ( ; j & bit; bit >>= 1 )
        {
            j ^= bit;
        }
        j ^= bit;
        if ( i < j )
        {
            std::swap( fftReal[i], fftReal[j] );
        }
    }

    for ( size_t length = 2; length <= FFT_SIZE; length <<= 1 )
    {
        const float angle = -kTwoPi / static_cast<float>( length );
        const float stepReal = cosf( angle );
        const float stepImag = sinf( angle );

        for ( size_t start = 0; start < FFT_SIZE; start += length )
        {
            float currentReal = 1.0f;
            float currentImag = 0.0f;
            const size_t halfLength = length >> 1;
            for ( size_t offset = 0; offset < halfLength; offset++ )
            {
                const size_t even = start + offset;
                const size_t odd = even + halfLength;
                const float oddReal = currentReal * fftReal[odd] - currentImag * fftImag[odd];
                const float oddImag = currentReal * fftImag[odd] + currentImag * fftReal[odd];
                const float evenReal = fftReal[even];
                const float evenImag = fftImag[even];

                fftReal[even] = evenReal + oddReal;
                fftImag[even] = evenImag + oddImag;
                fftReal[odd] = evenReal - oddReal;
                fftImag[odd] = evenImag - oddImag;

                const float nextReal = currentReal * stepReal - currentImag * stepImag;
                currentImag = currentReal * stepImag + currentImag * stepReal;
                currentReal = nextReal;
            }
        }
    }
}

void prepareWindowedFft( const float *samples )
{
    for ( size_t i = 0; i < ENGINE_WINDOW_SAMPLES; i++ )
    {
        const float window = 0.5f * ( 1.0f - cosf( kTwoPi * static_cast<float>( i ) /
                                                   static_cast<float>( ENGINE_WINDOW_SAMPLES - 1 ) ) );
        fftReal[i] = samples[i] * window;
        fftImag[i] = 0.0f;
    }
    for ( size_t i = ENGINE_WINDOW_SAMPLES; i < FFT_SIZE; i++ )
    {
        fftReal[i] = 0.0f;
        fftImag[i] = 0.0f;
    }
    calculateFft();
}

size_t findPeaksWithProminence( const float *y,
                                size_t count,
                                float prominence,
                                size_t minDistance,
                                size_t *outIndices,
                                size_t maxOut )
{
    if ( count < 3 || maxOut == 0 )
    {
        return 0;
    }

    size_t candidates[MAX_HPS_BINS];
    size_t candidateCount = 0;

    for ( size_t idx = 1; idx + 1 < count; idx++ )
    {
        const float val = y[idx];
        if ( !( val > y[idx - 1] && val >= y[idx + 1] ) )
        {
            continue;
        }

        float leftMin = val;
        for ( size_t j = idx; j > 0; j-- )
        {
            const float v = y[j - 1];
            if ( v > val )
            {
                break;
            }
            if ( v < leftMin )
            {
                leftMin = v;
            }
        }

        float rightMin = val;
        for ( size_t j = idx + 1; j < count; j++ )
        {
            const float v = y[j];
            if ( v > val )
            {
                break;
            }
            if ( v < rightMin )
            {
                rightMin = v;
            }
        }

        const float prom = val - std::max( leftMin, rightMin );
        if ( prom >= prominence && candidateCount < MAX_HPS_BINS )
        {
            candidates[candidateCount++] = idx;
        }
    }

    if ( candidateCount == 0 )
    {
        return 0;
    }

    // Sort candidates by descending strength so strong fundamentals suppress weak subharmonics
    std::sort( candidates, candidates + candidateCount,
               [y]( size_t a, size_t b ) { return y[a] > y[b]; } );

    size_t selectedCount = 0;
    for ( size_t i = 0; i < candidateCount && selectedCount < maxOut; i++ )
    {
        const size_t idx = candidates[i];
        bool tooClose = false;
        for ( size_t j = 0; j < selectedCount; j++ )
        {
            const size_t prev = outIndices[j];
            const size_t dist = idx > prev ? idx - prev : prev - idx;
            if ( dist < minDistance )
            {
                tooClose = true;
                break;
            }
        }
        if ( !tooClose )
        {
            outIndices[selectedCount++] = idx;
        }
    }

    return selectedCount;
}

bool isHarmonicAlias( float freq, const float *accepted, size_t acceptedCount )
{
    static constexpr float kRatios[] = { 0.5f, 1.0f / 1.5f, 1.5f, 2.0f };
    for ( size_t i = 0; i < acceptedCount; i++ )
    {
        for ( float ratio : kRatios )
        {
            const float target = ratio * accepted[i];
            if ( fabsf( freq - target ) <= ALIAS_RTOL * target )
            {
                return true;
            }
        }
    }
    return false;
}

void analyzeEngineWindow()
{
    double rawSum = 0.0;
    double filteredSum = 0.0;
    float peak = 0.0f;
    for ( size_t i = 0; i < ENGINE_WINDOW_SAMPLES; i++ )
    {
        rawSum += static_cast<double>( rawWindow[i] ) * rawWindow[i];
        filteredSum += static_cast<double>( filteredWindow[i] ) * filteredWindow[i];
        peak = std::max( peak, fabsf( rawWindow[i] ) );
    }

    const float rawRms = sqrtf( static_cast<float>( rawSum / ENGINE_WINDOW_SAMPLES ) );
    const float filteredRms = sqrtf( static_cast<float>( filteredSum / ENGINE_WINDOW_SAMPLES ) );

    if ( filteredRms < MIN_AUDIO_RMS )
    {
        return;
    }

    // 1. Compute band-energy ratios on the raw snapshot (matching compute_band_ratio in Python)
    prepareWindowedFft( rawWindow );
    const float binWidth = SAMPLE_RATE / static_cast<float>( FFT_SIZE );
    float totalEnergy = 0.0f;
    float bandEnergy = 0.0f;
    float f0BandEnergy = 0.0f;

    for ( size_t bin = 1; bin < FFT_SIZE / 2; bin++ )
    {
        const float freq = static_cast<float>( bin ) * binWidth;
        const float energy = fftReal[bin] * fftReal[bin] + fftImag[bin] * fftImag[bin];
        totalEnergy += energy;
        if ( freq >= HIGH_PASS_CUTOFF_HZ && freq <= LOW_PASS_CUTOFF_HZ )
        {
            bandEnergy += energy;
        }
        if ( freq >= HPS_MIN_HZ && freq <= F0_BAND_MAX_HZ )
        {
            f0BandEnergy += energy;
        }
    }

    const float bandRatio = totalEnergy > 0.0f ? bandEnergy / totalEnergy : 0.0f;
    const float f0BandRatio = totalEnergy > 0.0f ? f0BandEnergy / totalEnergy : 0.0f;

    if ( filteredRms < MIN_ENGINE_RMS ||
         bandRatio < ENGINE_BAND_RATIO ||
         f0BandRatio < MIN_FUNDAMENTAL_BAND_RATIO )
    {
        logger.log( LogLevel::INFO,
                    "[NO ENGINE] rawRms=%0.5f filtRms=%0.5f peak=%0.1f%% band=%0.2f f0_band=%0.3f",
                    rawRms, filteredRms, peak * 100.0f, bandRatio, f0BandRatio );
        return;
    }

    // 2. Compute Log-HPS on the filtered snapshot
    prepareWindowedFft( filteredWindow );
    for ( size_t bin = 0; bin <= FFT_SIZE / 2; bin++ )
    {
        fftReal[bin] = sqrtf( fftReal[bin] * fftReal[bin] + fftImag[bin] * fftImag[bin] );
    }

    const size_t startBin = static_cast<size_t>( ceilf( HPS_MIN_HZ / binWidth ) );
    const size_t maxAllowedBin = ( FFT_SIZE / 2 ) / HPS_NUM_HARMONICS;
    const size_t endBin = std::min( static_cast<size_t>( floorf( HPS_MAX_HZ / binWidth ) ),
                                    maxAllowedBin );

    if ( endBin <= startBin || ( endBin - startBin + 1 ) > MAX_HPS_BINS )
    {
        return;
    }

    float hpsDb[MAX_HPS_BINS];
    float hpsFreqs[MAX_HPS_BINS];
    size_t hpsCount = 0;
    float maxHpsDb = -1e30f;

    for ( size_t bin = startBin; bin <= endBin; bin++ )
    {
        float logHps = 0.0f;
        for ( size_t h = 1; h <= HPS_NUM_HARMONICS; h++ )
        {
            logHps += log10f( fftReal[bin * h] + 1e-12f );
        }
        const float db = 20.0f * ( logHps / static_cast<float>( HPS_NUM_HARMONICS ) );
        hpsDb[hpsCount] = db;
        hpsFreqs[hpsCount] = static_cast<float>( bin ) * binWidth;
        if ( db > maxHpsDb )
        {
            maxHpsDb = db;
        }
        hpsCount++;
    }

    for ( size_t i = 0; i < hpsCount; i++ )
    {
        hpsDb[i] -= maxHpsDb;
    }

    // 3. Peak detection + strongest-first harmonic alias suppression
    const size_t minDistBins = std::max<size_t>( 1, static_cast<size_t>( HPS_MIN_PEAK_DIST_HZ / binWidth ) );
    size_t peakIndices[MAX_DETECTED_ENGINES];
    const size_t peakCount = findPeaksWithProminence( hpsDb,
                                                      hpsCount,
                                                      HPS_PROMINENCE_DB,
                                                      minDistBins,
                                                      peakIndices,
                                                      MAX_DETECTED_ENGINES );

    float detectedF0s[MAX_DETECTED_ENGINES];
    size_t engineCount = 0;
    for ( size_t i = 0; i < peakCount; i++ )
    {
        const float freq = hpsFreqs[peakIndices[i]];
        if ( !isHarmonicAlias( freq, detectedF0s, engineCount ) )
        {
            detectedF0s[engineCount++] = freq;
        }
    }

    std::sort( detectedF0s, detectedF0s + engineCount );

    if ( engineCount == 0 )
    {
        logger.log( LogLevel::INFO,
                    "[SOUND] filtRms=%0.5f band=%0.2f f0_band=%0.3f (no Log-HPS peaks)",
                    filteredRms, bandRatio, f0BandRatio );
        return;
    }

    for ( size_t i = 0; i < engineCount; i++ )
    {
        logger.log( LogLevel::INFO,
                    "[ENGINE #%u/%u] f0=%0.1f Hz (~%0.0f RPM) filtRms=%0.5f band=%0.2f f0_band=%0.3f",
                    static_cast<unsigned>( i + 1 ),
                    static_cast<unsigned>( engineCount ),
                    detectedF0s[i],
                    detectedF0s[i] * 120.0f,
                    filteredRms,
                    bandRatio,
                    f0BandRatio );
    }
}

void applyFilters( int32_t *samples )
{
    for ( size_t i = 0; i < MIC_BLOCK_SIZE; i++ )
    {
        const float normalized = static_cast<float>( samples[i] ) / 8388608.0f;
        const float filtered = lowPass.process( highPass.process( normalized ) );
        const float limited = std::max( -1.0f, std::min( 1.0f, filtered ) );
        samples[i] = static_cast<int32_t>( limited * 8388607.0f );
    }
}

void processAudio( const int32_t *samples )
{
    for ( size_t i = 0; i < MIC_BLOCK_SIZE; i++ )
    {
        const float normalized = static_cast<float>( samples[i] ) / 8388608.0f;
        const float filtered = lowPass.process( highPass.process( normalized ) );
        rawWindow[windowCount] = normalized;
        filteredWindow[windowCount] = filtered;
        windowCount++;

        if ( windowCount >= ENGINE_WINDOW_SAMPLES )
        {
            analyzeEngineWindow();
            windowCount = 0;
        }
    }
}
}

// Gracefully stops every module, add new modules here
static void shutdown()
{
    logger.log( LogLevel::WARN, "Gracefully shutting down all modules" );

    microphone.end();
}

void setup() {
#if defined( MIC_STREAM ) || defined( MIC_DUAL_STREAM )
    // The capture script expects a binary-only serial stream after this point.
    Logger::setEnabled( false );
#endif
    logger.begin();
#if defined( MIC_STREAM ) || defined( MIC_DUAL_STREAM )
    Serial.setTimeout( 1000 );
#endif
    logger.log( LogLevel::INFO, "Starting setup process" );
    highPass.setHighPass( SAMPLE_RATE, HIGH_PASS_CUTOFF_HZ );
    lowPass.setLowPass( SAMPLE_RATE, LOW_PASS_CUTOFF_HZ );
    logger.log( LogLevel::INFO,
                "Audio processing: signed 24-bit, HPF=%0.0f Hz, LPF=%0.0f Hz, Win=%u, FFT=%u",
                HIGH_PASS_CUTOFF_HZ, LOW_PASS_CUTOFF_HZ,
                static_cast<unsigned>( ENGINE_WINDOW_SAMPLES ),
                static_cast<unsigned>( FFT_SIZE ) );

    bool anyFailures = false;

    logger.log( LogLevel::INFO, "Attempting to setup microphone" );
    if ( !microphone.begin() )
    {
        logger.log( LogLevel::ERR, "Microphone setup failed" );
        anyFailures = true;
    }

    if ( anyFailures )
    {
        shutdown();
    }
#if defined( MIC_STREAM ) || defined( MIC_DUAL_STREAM )
    else
    {
        Serial.print( "MICSTREAM\n" );
    }
#endif
}

void loop() {
    static int32_t samples[MIC_BLOCK_SIZE];
#ifdef MIC_DUAL_STREAM
    static int32_t filteredSamples[MIC_BLOCK_SIZE];
#endif

    // Blocks until the block is filled (~85 ms at 12 kHz), so no delay is needed
    size_t n = microphone.read( samples );
    if ( n != MIC_BLOCK_SIZE )
    {
        logger.log( LogLevel::WARN, "Incomplete block: %u of %u samples",
                    (unsigned) n, (unsigned) MIC_BLOCK_SIZE );
        return;
    }

#ifdef MIC_DUAL_STREAM
    memcpy( filteredSamples, samples, n * sizeof( int32_t ) );
    applyFilters( filteredSamples );
    Serial.write( reinterpret_cast<const uint8_t *>( samples ),
                  n * sizeof( int32_t ) );
    Serial.write( reinterpret_cast<const uint8_t *>( filteredSamples ),
                  n * sizeof( int32_t ) );
#elif defined( MIC_STREAM )
    applyFilters( samples );
    Serial.write( reinterpret_cast<const uint8_t *>( samples ),
                  n * sizeof( int32_t ) );
#else
    processAudio( samples );
#endif
}
