#include "HudOverlay.h"

#include "DamageOverlay.h"
#include "FlatTarget.h"
#include "Hooks.h"
#include "MenuScale.h"
#include "MirrorGeometry.h"
#include "RenderTarget.h"
#include "Log.h"
#include "PedalMeters.h"
#include "Pribluda.h"
#include "Proximity.h"
#include "ProximityRadar.h"
#include "QuickMenu.h"
#include "TrackMap.h"

#include <algorithm>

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

void drawFlatMirror(const GlFunctions& gl, int width, int height) {
    uint32_t mip = mirrorGeometryMip();
    bool flip = false;
    GLuint texture = rasterMipGlTexture(static_cast<int>(mip), flip);
    const char* reason = nullptr;
    if (!mip) reason = "no live mirror.mip handle";
    else if (!texture || !flip) reason = "missing GL texture or mirror T flip";
    else if (!gl.bindTexture || !gl.texCoord2f || !gl.texEnvi || !gl.getTexLevelParameteriv)
        reason = "missing GL texture functions";

    GLint w = 0, h = 0;
    if (!reason) {
        gl.bindTexture(GL_TEXTURE_2D, texture);
        GLint bound = 0;
        gl.getIntegerv(GL_TEXTURE_BINDING_2D, &bound);
        gl.getTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
        gl.getTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
        if (static_cast<GLuint>(bound) != texture || w <= 0 || h <= 0)
            reason = "mirror texture failed binding or size check";
    }
    static GLuint last = 0;
    static const char* previous = nullptr;
    static int reports = 0;
    if ((last != texture || previous != reason) && reports < 12) {
        logf("flat virtual mirror: %s (mip %u, texture %u, %dx%d)",
             reason ? reason : "using GPL rear view", mip, texture, w, h);
        ++reports;
    }
    last = texture;
    previous = reason;
    if (reason) return;

    // Size from height keeps the glass on the centre monitor of a wide desktop.
    float span = height * 0.55f;
    if (span > width * 0.6f) span = width * 0.6f;
    constexpr float rimRatio = 0.008f;
    span = std::min(span * g_options.flatVirtualMirrorSize, width / (1 + 2 * rimRatio));
    float rim = span * rimRatio;
    float left = std::clamp(width * g_options.flatVirtualMirrorX - span * 0.5f,
                            rim, std::max(rim, width - span - rim));
    float top = std::clamp(height * g_options.flatVirtualMirrorY, rim, height - span * 0.25f - rim);
    float right = left + span, bottom = top + span * 0.25f;
    gl.disable(GL_BLEND);
    gl.color4f(0.03f, 0.03f, 0.03f, 1);
    hudQuad(gl, left - rim, top - rim, right + rim, bottom + rim);
    // The carsSC virtual cockpits put U=1 on the driver's left. GPL's 2:1
    // rear view fills a 4:1 glass with the middle half of its height.
    gl.enable(GL_TEXTURE_2D);
    gl.texEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    gl.begin(GL_QUADS);
    gl.texCoord2f(1, 0.75f);
    gl.vertex2f(left, top);
    gl.texCoord2f(0, 0.75f);
    gl.vertex2f(right, top);
    gl.texCoord2f(0, 0.25f);
    gl.vertex2f(right, bottom);
    gl.texCoord2f(1, 0.25f);
    gl.vertex2f(left, bottom);
    gl.end();
    gl.disable(GL_TEXTURE_2D);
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

void drawFlatWidgets(bool mirror) {
    if (g_options.vr) return;
    float damageX, damageY, damageSize;
    int show = pribludaFlatDamage(damageX, damageY, damageSize);
    bool damage = show && damageOverlayFlatReady();
    bool pedals = quickMenuDrivingScreenShown() && pribludaPedalsEnabled();
    if (!mirror && !damage && !pedals && !trackMapReady() && !radarReady() && !proximityReady())
        return;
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
    if (mirror) {
        gl.pushAttrib(GL_TEXTURE_BIT | GL_CURRENT_BIT);
        drawFlatMirror(gl, width, height);
        gl.popAttrib();
    }
    gl.enable(GL_BLEND);
    gl.blendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    if (damage) damageOverlayDrawFlat(gl, width, height, show == 2, damageX, damageY, damageSize);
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
