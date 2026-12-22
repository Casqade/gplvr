#pragma once

#include <cstdint>

namespace gplvr {
struct GlFunctions;
struct VrEye;
struct SceneParams;
struct SceneCar {
    uintptr_t record;
    int slot;
    bool viewed;
};

struct RadarAxle {
    float x, halfTrack, radius, halfTyre;
};

// Metres from GPL's physics origin. Both longitudinal extents are positive.
struct CarFootprint {
    float front = 2.15f, rear = 2.15f, halfWidth = 0.95175f;
    RadarAxle frontAxle{1.3f,0.79f,0.32f,0.16f};
    RadarAxle rearAxle{-1.3f,0.79f,0.35f,0.16f};
    float offset() const { return (front-rear)*0.5f; }
    float halfLength() const { return (front+rear)*0.5f; }
};

constexpr float kProximityHorizon = 2.0f;
struct ProximityColour { float r, g, b; };
constexpr ProximityColour kProximityColours[] = {
    {0.77f,0.8f,0.85f}, {1,0.88f,0.14f}, {1,0.5f,0.04f}, {1,0.12f,0.1f}
};

// Metres in the player's frame, unit heading and relative travel to contact.
struct RadarContact {
    float forward, left, headingForward, headingLeft;
    CarFootprint shape;
    float clearance, impact, travelForward, travelLeft;

    int warningLevel(int distanceLevel) const {
        if (clearance <= 0 || (impact >= 0 && impact <= 1.25f)) return 3;
        if (impact >= 0 && impact <= kProximityHorizon && distanceLevel < 2) return 2;
        return distanceLevel;
    }
};

void proximitySample(const SceneCar* cars, int count, bool arrowsEnabled);
bool proximityReady();
void proximityPrepareFlat(const SceneParams& scene);
void proximityDraw(const GlFunctions& gl, int width, int height);
void proximityPrepareEyes(const VrEye* eyes, const float origin[3], const float orientation[9],
                          int width, int height);
void proximityDrawEye(const VrEye* eyes, int pass, const int viewport[4]);
void proximityEndFrame();
}  // namespace gplvr
