#pragma once
// What mira.cpp calls of each module's file once a frame.
#include "mira.h"

namespace MiraDx12 {

void HideStep(); // hide.cpp
void MatchStep(); // match_draws.cpp
uint32_t CameraStep(); // camera_cbs.cpp; kWatchCamera or 0
uint32_t StageStep(); // stage.cpp; kWatchStage or 0

void StageShutdown(); // before its threads lose their code

// What the camera took since it was last asked.
struct CameraCost {
    uint32_t views = 0;
    uint32_t carried = 0;
    uint32_t looks = 0; // buffers read
    uint64_t bytes = 0;
    double us = 0;
};
CameraCost TakeCameraCost();

} // namespace MiraDx12
