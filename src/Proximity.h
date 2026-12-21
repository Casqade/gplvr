#pragma once

#include <cstdint>

namespace gplvr {
struct GlFunctions;
struct SceneCar {
    uintptr_t record;
    int slot;
    bool viewed;
};

void proximitySample(const SceneCar* cars, int count);
bool proximityReady();
void proximityDraw(const GlFunctions& gl, int width, int height);
void proximityEndFrame();
}  // namespace gplvr
