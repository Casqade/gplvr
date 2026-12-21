#pragma once

namespace gplvr {
struct GlFunctions;
struct RadarContact;

// Contact storage belongs to Proximity until the end of this frame.
void radarSample(float halfLength, float halfWidth, const RadarContact* contacts, int count);
void radarEndFrame();
bool radarReady();
bool radarDraw(const GlFunctions& gl, int width, int height);
}  // namespace gplvr
