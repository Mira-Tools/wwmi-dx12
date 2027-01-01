#pragma once
// The dissolving of characters near the camera (Mira/NearFade.h, which has what is known of it), in DXIL.
#include <string>
#include "dxil_text.h"

enum class NearFadeDxil : uint8_t {
    kNone, // the shader has no such choice between two opacities
    kCleared,
    kLeft, // it has one, and what its other side does is not certain enough
};

// Lets the distance to the camera hide nothing, in the text of a pixel shader whose input signature is at
// `in_list_node`. `why` says what was done or why nothing was.
NearFadeDxil ClearNearFade(DxilText::Module& m, int in_list_node, std::string& why);
