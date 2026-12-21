#pragma once

namespace gplvr {
struct GlFunctions;
struct SceneParams;

void sampleSceneCars(const SceneParams* scene, bool showMap, bool arrows, bool radar);
void trackMapEndFrame();
bool trackMapReady();
bool trackMapReplayReady();
void trackMapDrawPanel(const GlFunctions& gl, int width, int height);
}  // namespace gplvr
