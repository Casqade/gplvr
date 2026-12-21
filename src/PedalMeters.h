#pragma once

namespace gplvr {
struct GlFunctions;

// Calibrated pedal inputs with white markers for the effective controls.
bool drawPedalMeters(const GlFunctions& gl, int width, int height);

}  // namespace gplvr
