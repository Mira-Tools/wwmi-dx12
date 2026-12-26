#pragma once
#include "dxil_text.h"

// Edit only the pixel entry point, after the caller has allocated both Texture2D handles.
// Returns the number of complete scalar gates changed. Zero leaves the module untouched.
unsigned ApplyStarCoverage(DxilText::Module& module, size_t begin, size_t end, int inputs, int samplers,
    const std::string& normal, const std::string& blue, std::string& why);
