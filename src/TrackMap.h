#pragma once

namespace gplvr {
struct GlFunctions;
struct SceneParams;

void trackMapSample(const SceneParams* scene);
void trackMapEndFrame();
bool trackMapReady();
void trackMapDrawPanel(const GlFunctions& gl, int width, int height);
void trackMapDraw(const GlFunctions& gl, int width, int height, int x, int y, int side);
}  // namespace gplvr
