#include "HudOverlay.h"

#include "DamageOverlay.h"
#include "FlatTarget.h"
#include "Hooks.h"
#include "MenuScale.h"
#include "PedalMeters.h"
#include "Pribluda.h"
#include "Proximity.h"
#include "ProximityRadar.h"
#include "QuickMenu.h"
#include "TrackMap.h"

namespace gplvr {
namespace {
// The state a 2D pass over somebody else's frame or texture needs, after the caller has saved
// everything with glPushAttrib: no texturing, depth, stencil, scissor, culling or lighting.
void plainState(const GlFunctions& gl) {
    gl.disable(GL_TEXTURE_2D);
    gl.disable(GL_TEXTURE_1D);
    gl.disable(GL_DEPTH_TEST);
    gl.disable(GL_STENCIL_TEST);
    gl.disable(GL_ALPHA_TEST);
    gl.disable(GL_SCISSOR_TEST);
    gl.disable(GL_CULL_FACE);
    gl.disable(GL_LIGHTING);
    gl.disable(GL_FOG);
    gl.disable(GL_COLOR_LOGIC_OP);
    gl.disable(GL_LINE_STIPPLE);
    if (gl.polygonMode) gl.polygonMode(GL_FRONT_AND_BACK, GL_FILL);
    gl.colorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}
}  // namespace

bool hudGlUsable(const GlFunctions& gl) {
    return gl.begin && gl.end && gl.vertex2f && gl.color4f && gl.viewport && gl.matrixMode &&
           gl.loadIdentity && gl.ortho && gl.pushMatrix && gl.popMatrix && gl.pushAttrib &&
           gl.popAttrib && gl.getIntegerv && gl.disable && gl.enable && gl.blendFunc &&
           gl.colorMask;
}

void hudQuad(const GlFunctions& gl, float x0, float y0, float x1, float y1) {
    gl.begin(GL_QUADS);
    gl.vertex2f(x0, y0);
    gl.vertex2f(x1, y0);
    gl.vertex2f(x1, y1);
    gl.vertex2f(x0, y1);
    gl.end();
}

// HUD textures store coverage in alpha. The flat pass enables blending for translucent draws.
void hudProjection(const GlFunctions& gl, int width, int height) {
    gl.viewport(0, 0, width, height);
    gl.matrixMode(GL_PROJECTION);
    gl.loadIdentity();
    gl.ortho(0.0, width, height, 0.0, -1.0, 1.0);
    gl.matrixMode(GL_MODELVIEW);
    gl.loadIdentity();
    plainState(gl);
    gl.disable(GL_BLEND);
}

void drawFlatWidgets() {
    if (g_options.vr) return;
    static int show = pribludaReadDamageShow();
    bool damage = show && damageOverlayFlatReady();
    bool pedals = quickMenuDrivingScreenShown() && pribludaPedalsEnabled();
    if (!damage && !pedals && !trackMapReady() && !radarReady() && !proximityReady()) return;
    GlFunctions gl;
    if (!glResolve(gl) || !hudGlUsable(gl)) return;

    int width = 0;
    int height = 0;
    bool sized = flatTargetActive() ? flatTargetFrameSize(width, height)
                                    : glDrawableSize(gl, width, height);
    if (!sized || width <= 0 || height <= 0) return;

    // Flush binned geometry before drawing the HUD.
    rasterFlushPending();

    GLint savedMode = GL_MODELVIEW;
    gl.getIntegerv(GL_MATRIX_MODE, &savedMode);
    gl.pushAttrib(GL_ALL_ATTRIB_BITS);
    gl.matrixMode(GL_PROJECTION);
    gl.pushMatrix();
    gl.loadIdentity();
    gl.ortho(0.0, width, height, 0.0, -1.0, 1.0);
    gl.matrixMode(GL_MODELVIEW);
    gl.pushMatrix();
    gl.loadIdentity();
    gl.viewport(0, 0, width, height);
    plainState(gl);
    gl.enable(GL_BLEND);
    gl.blendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    if (damage) damageOverlayDrawFlat(gl, width, height, show == 2);
    if (trackMapReady()) trackMapDrawPanel(gl, width, height);
    if (pedals) drawPedalMeters(gl, width, height);
    if (radarReady()) radarDraw(gl, width, height);
    if (proximityReady()) {
        // The map restores the full viewport and leaves blending disabled.
        plainState(gl);
        gl.enable(GL_BLEND);
        gl.blendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        proximityDraw(gl, width, height);
    }

    gl.matrixMode(GL_MODELVIEW);
    gl.popMatrix();
    gl.matrixMode(GL_PROJECTION);
    gl.popMatrix();
    gl.popAttrib();
    gl.matrixMode(static_cast<GLenum>(savedMode));
}

}  // namespace gplvr
