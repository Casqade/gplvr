#pragma once

#include <cstdint>

namespace gplvr {
struct GlFunctions;
struct VrEye;
struct SceneCar {
    uintptr_t record;
    int slot;
    bool viewed;
};

// Metres in the player's frame. Half extents, unit heading and relative travel to contact.
struct RadarContact {
    float forward, left, headingForward, headingLeft;
    float halfLength, halfWidth;
    float clearance, impact, travelForward, travelLeft;
};

void proximitySample(const SceneCar* cars, int count, bool arrowsEnabled);
bool proximityReady();
void proximityDraw(const GlFunctions& gl, int width, int height);
void proximityPrepareEyes(const VrEye* eyes, const float origin[3], const float orientation[9],
                          int width, int height);
void proximityDrawEye(const VrEye* eyes, int pass, const int viewport[4]);
void proximityEndFrame();
}  // namespace gplvr
