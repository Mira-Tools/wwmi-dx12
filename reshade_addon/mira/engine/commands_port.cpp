// Mira/Commands.cpp is part of this file as long as there is no stage on Direct3D 12 (../stage.cpp): the features of
// the control channel are what a tool goes by, and `motion` can only say that it is not ready.
#include "Mira/Control.h"

namespace Mira::Control {
namespace {
void AddFeature(std::string name)
{
    if (name != "motion") add_feature(std::move(name));
}
} // namespace
} // namespace Mira::Control

#define add_feature AddFeature
#include "Mira/Commands.cpp"
