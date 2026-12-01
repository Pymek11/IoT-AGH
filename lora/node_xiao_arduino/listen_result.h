#ifndef LISTEN_RESULT_H
#define LISTEN_RESULT_H

#include <stddef.h>
#include <stdint.h>

struct ListenResult
{
    bool valid = false;
    bool engine = false;
    size_t blocks = 0;
    size_t engineBlocks = 0;
    float detectedAfterS = 0;
    float maxPeriodicity = 0;
    float pitchHz = 0;
    float maxSnrDb = -100;
    float maxLowBandDbfs = -100;
    float noiseFloorAtMaxLevelDbfs = -100;
    size_t vetoedBlocks = 0;
    uint8_t vetoFlags = 0;
    float maxBeatDb = 0;
    float maxSpeechDb = 0;
    float minDriftSt = -1;
};

#endif
