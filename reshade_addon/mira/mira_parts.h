#pragma once
// What mira.cpp calls of each module's file once a frame.
#include "mira.h"

namespace MiraDx12 {

void HideStep(); // hide.cpp
void PacksStep(); // packs.cpp
void MatchStep(); // match_draws.cpp
uint32_t CameraStep(); // camera_cbs.cpp; kWatchCamera or 0
void InputStep(); // camera_input.cpp
uint32_t StageStep(); // stage.cpp; kWatchStage or 0

void StageShutdown(); // before its threads lose their code
// Its share of the copies in the present pass's list (mira.h).
void StageRecordReads(ID3D12GraphicsCommandList* cl);
void StageReadsSubmitted(ID3D12Fence* fence, uint64_t value);
void StageReadsDropped();

// What the camera took since it was last asked.
struct CameraCost {
    uint32_t views = 0;
    uint32_t carried = 0;
    uint32_t looks = 0; // buffers read
    uint64_t bytes = 0;
    double us = 0;
};
CameraCost TakeCameraCost();

// What the stage took of the threads that record since it was last asked.
struct StageCost {
    uint32_t looks = 0; // draws with tables nothing was known of yet in their frame
    uint32_t tables = 0; // read
    uint32_t written = 0;
    uint64_t bytes = 0; // read
    double us = 0; // all of it, waits included
    double waited = 0; // for each other
    double longest = 0; // of a single draw
};
StageCost TakeStageCost();

} // namespace MiraDx12
