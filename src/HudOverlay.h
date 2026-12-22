#pragma once

#include "GlInterop.h"

namespace gplvr {

// Shared by flat and VR widgets. The caller saves and restores GL state.
bool hudGlUsable(const GlFunctions& gl);
void hudProjection(const GlFunctions& gl, int width, int height);
void hudQuad(const GlFunctions& gl, float x0, float y0, float x1, float y1);

// One saved GL state for all flat widgets.
void drawFlatWidgets(bool mirror);

}  // namespace gplvr
