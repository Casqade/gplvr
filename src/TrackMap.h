#pragma once

namespace gplvr {
struct GlFunctions;
struct SceneParams;

void sampleSceneCars(const SceneParams* scene, bool showMap, bool proximity);
void trackMapEndFrame();
bool trackMapReady();
void trackMapDrawPanel(const GlFunctions& gl, int width, int height);
}  // namespace gplvr
