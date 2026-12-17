#include "VirtualMirror.h"

#include "GlInterop.h"
#include "Log.h"
#include "MirrorCache.h"

#include <cmath>
#include <cstring>

namespace gplvr {
namespace {

constexpr float kHeightOfWidth = 0.25f;  // the glass's height, of its width
constexpr float kRimMetres = 0.004f;
// The picture is this many glasses tall, the glass showing its middle: 2:1, the shape of the rear
// view GPL renders into mirror.mip, so the car's glasses show it undistorted.
constexpr float kPictureTall = 2.0f;

// GPL's eye is averaged over at most this many frames, about half a minute, and the mean starts
// again when the eye is this far from it: the sway is a few centimetres.
constexpr int   kSeatSamples = 4096;
constexpr float kSeatJump = 0.15f;

// The picture has this many pixels for each the glass covers in the eye, and a width in steps, so
// resizing the mirror does not rebuild its camera and textures at every step of the stick.
constexpr float kPictureDensity = 1.25f;
constexpr int   kPictureStep = 128;
constexpr int   kPictureMinWidth = 256;
constexpr int   kPictureMaxWidth = 2048;

constexpr ULONGLONG kHeldMs = 2000;

constexpr GLenum kGlRgba8 = 0x8058;
constexpr GLenum kGlViewport = 0x0BA2;

float dot(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

void cross(const float a[3], const float b[3], float out[3]) {
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

bool normalise(float v[3]) {
    float length = std::sqrt(dot(v, v));
    if (length < 1e-6f) return false;
    for (int i = 0; i < 3; ++i) v[i] /= length;
    return true;
}

float clampFov(float fov) {
    return fov < kMirrorMinFov ? kMirrorMinFov : (fov > kMirrorMaxFov ? kMirrorMaxFov : fov);
}

struct Seat {
    float mean[3] = {};
    int   samples = 0;
};

struct Slot {
    GLuint    texture = 0;
    int       width = 0;
    int       height = 0;
    bool      held = false;
    ULONGLONG at = 0;
};

struct State {
    GlFunctions gl;
    bool        resolved = false;
    bool        gaveUp = false;
    HGLRC       context = nullptr;
    GLuint      framebuffer = 0;
    Slot        slot[2];
    int         mipSlot = -1;  // whose picture mirror.mip holds, -1 for anything else
    bool        mipThisFrame = false;  // and it was captured in this frame
    bool        mipRefusalSaid = false;
    int         pictureReports = 12;
    int         errorChecks = 0;
    int         errorReports = 6;
};

Seat  g_seat;
State g_state;

void drainErrors(const GlFunctions& gl) {
    for (int i = 0; i < 16 && gl.getError() != GL_NO_ERROR; ++i) {
    }
}

// GL errors are looked at for the first calls after a picture was built, not on every frame:
// glGetError waits for the driver's worker thread. Whatever is pending before the calls checked
// is somebody else's, so it is drained first.
void beginErrors(State& s) {
    if (s.errorChecks > 0) drainErrors(s.gl);
}

void checkErrors(State& s, const char* what) {
    if (s.errorChecks <= 0) return;
    --s.errorChecks;
    GLenum error = s.gl.getError();
    if (error == GL_NO_ERROR || s.errorReports <= 0) return;
    --s.errorReports;
    logf("virtual mirror: GL error 0x%04X from %s", static_cast<unsigned>(error), what);
    drainErrors(s.gl);
}

// The GL entry points and this context's objects. False once something needed is missing.
bool ensure(State& s) {
    if (s.gaveUp) return false;
    if (!s.resolved) {
        GlFunctions& gl = s.gl;
        if (!glResolve(gl) || !glResolveFramebuffer(gl) || !gl.blitFramebuffer ||
            !gl.framebufferTexture2D || !gl.checkFramebufferStatus || !gl.getIntegerv ||
            !gl.pushAttrib || !gl.popAttrib || !gl.pushMatrix || !gl.popMatrix || !gl.begin ||
            !gl.end || !gl.vertex4f || !gl.texCoord2f || !gl.color4f || !gl.texEnvi ||
            !gl.polygonMode || !gl.colorMask || !gl.matrixMode || !gl.loadIdentity || !gl.enable ||
            !gl.disable || !gl.viewport || !gl.texImage2D || !gl.texParameteri) {
            s.gaveUp = true;
            logf("virtual mirror: a GL entry point it needs did not resolve, so it is not drawn");
            return false;
        }
        s.resolved = true;
    }
    HGLRC context = s.gl.wglGetCurrentContext();
    if (!context) return false;
    if (context != s.context) {
        // The names belong to the context that made them.
        s.context = context;
        s.framebuffer = 0;
        s.mipSlot = -1;
        for (Slot& slot : s.slot) slot = Slot{};
    }
    if (!s.framebuffer) s.gl.genFramebuffers(1, &s.framebuffer);
    return s.framebuffer != 0;
}

bool sizeSlot(State& s, int index, int width, int height) {
    Slot& slot = s.slot[index];
    if (slot.texture && slot.width == width && slot.height == height) return true;

    const GlFunctions& gl = s.gl;
    s.errorChecks = 8;
    beginErrors(s);
    GLint previous = 0;
    gl.getIntegerv(GL_TEXTURE_BINDING_2D, &previous);
    if (!slot.texture) gl.genTextures(1, &slot.texture);
    if (!slot.texture) return false;
    gl.bindTexture(GL_TEXTURE_2D, slot.texture);
    gl.texParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    gl.texParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    gl.texParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, kGlClampToEdge);
    gl.texParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, kGlClampToEdge);
    gl.texImage2D(GL_TEXTURE_2D, 0, kGlRgba8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                  nullptr);
    gl.bindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous));
    checkErrors(s, "making its picture");
    slot.width = width;
    slot.height = height;
    slot.held = false;
    if (s.pictureReports > 0) {
        --s.pictureReports;
        logf("virtual mirror: picture %d is %dx%d, GL texture %u", index, width, height,
             slot.texture);
    }
    return true;
}

void drawQuad(const GlFunctions& gl, const float corner[4][4]) {
    constexpr float    kLow = 0.5f - 0.5f / kPictureTall;
    constexpr float    kHigh = 0.5f + 0.5f / kPictureTall;
    static const float kUv[4][2] = {{0.0f, kLow}, {1.0f, kLow}, {1.0f, kHigh}, {0.0f, kHigh}};
    gl.begin(GL_QUADS);
    for (int i = 0; i < 4; ++i) {
        gl.texCoord2f(kUv[i][0], kUv[i][1]);
        gl.vertex4f(corner[i][0], corner[i][1], corner[i][2], corner[i][3]);
    }
    gl.end();
}

}  // namespace

void virtualMirrorSeat(const float eye[3]) {
    Seat& s = g_seat;
    float d[3] = {eye[0] - s.mean[0], eye[1] - s.mean[1], eye[2] - s.mean[2]};
    if (!s.samples || dot(d, d) > kSeatJump * kSeatJump) {
        std::memcpy(s.mean, eye, sizeof(s.mean));
        s.samples = 1;
        return;
    }
    if (s.samples < kSeatSamples) ++s.samples;
    for (int i = 0; i < 3; ++i) s.mean[i] += d[i] / static_cast<float>(s.samples);
}

void virtualMirrorForgetSeat() { g_seat.samples = 0; }

bool virtualMirrorPlace(const float cameraOffset[3], const MirrorAim& aim, VirtualMirror& out) {
    if (!g_seat.samples) return false;
    for (int i = 0; i < 3; ++i) out.eye[i] = g_seat.mean[i] + cameraOffset[i];

    MirrorGlass& glass = out.glass;
    float        toGlass[3] = {aim.ahead, -aim.right, aim.up};
    for (int i = 0; i < 3; ++i) glass.centre[i] = out.eye[i] + toGlass[i];
    if (!normalise(toGlass)) return false;
    float normal[3] = {-1.0f - toGlass[0], -toGlass[1], -toGlass[2]};
    if (!normalise(normal)) return false;
    std::memcpy(glass.normal, normal, sizeof(normal));
    glass.halfWidth = 0.5f * aim.width;
    glass.halfHeight = glass.halfWidth * kHeightOfWidth;

    MirrorGlassView view;
    if (!mirrorGlassView(glass, aim, out.eye, view) || !(view.exact.depth > 0.0f)) return false;
    float left[3];
    cross(view.exact.up, view.exact.forward, left);
    if (!normalise(left)) return false;
    static const float kSign[4][2] = {{1.0f, -1.0f}, {-1.0f, -1.0f}, {-1.0f, 1.0f}, {1.0f, 1.0f}};
    for (int k = 0; k < 4; ++k)
        for (int i = 0; i < 3; ++i) {
            out.corner[k][i] = glass.centre[i] + kSign[k][0] * glass.halfWidth * left[i] +
                               kSign[k][1] * glass.halfHeight * view.exact.up[i];
            out.rim[k][i] = glass.centre[i] +
                            kSign[k][0] * (glass.halfWidth + kRimMetres) * left[i] +
                            kSign[k][1] * (glass.halfHeight + kRimMetres) * view.exact.up[i];
        }
    return true;
}

bool virtualMirrorView(const VirtualMirror& mirror, const MirrorAim& aim, const float eye[3],
                       MirrorGlassView& out) {
    const MirrorGlass& glass = mirror.glass;
    if (!mirrorGlassView(glass, aim, eye, out)) return false;
    MirrorPortal& p = out.exact;
    if (!(p.depth > 0.0f) || !(aim.fovScale > 0.0f)) return false;

    // On the glass's plane, along an axis of it from the glass's centre, with f the eye's own
    // coordinate and D its depth, f0 and D0 the seated eye's: what lies in direction t behind the
    // glass meets the plane at X = f + D t. It is wanted where the eye looks in direction
    //
    //     t' = (t - (s - 1) f0 / D0) / s
    //
    // which is t at s = 1, is the same for both eyes whatever their depths, so the horizon stays at
    // infinity, and at the glass's centre is the seated eye's own t whatever s is. On the glass
    // that is x = f + D t', so a point x of it shows X = s x - (s - 1)(f - f0 D / D0). The
    // reflected eye, the camera, has the eye's f and D.
    float seatDepth = 0.0f;
    for (int i = 0; i < 3; ++i) seatDepth += (mirror.eye[i] - glass.centre[i]) * p.forward[i];
    if (!(seatDepth > 1e-3f)) return false;
    float left[3];
    cross(p.up, p.forward, left);
    if (!normalise(left)) return false;
    const float* axis[2] = {left, p.up};
    float        half[2] = {glass.halfWidth, glass.halfHeight * kPictureTall};
    float        s = aim.fovScale;
    float        fov[2];
    float        centre[2];
    for (int k = 0; k < 2; ++k) {
        float f = 0.0f, f0 = 0.0f;
        for (int i = 0; i < 3; ++i) {
            f += (out.camera[i] - glass.centre[i]) * axis[k][i];
            f0 += (mirror.eye[i] - glass.centre[i]) * axis[k][i];
        }
        f0 *= p.depth / seatDepth;
        fov[k] = clampFov(2.0f * std::atan(s * half[k] / p.depth));
        // The principal point, at screen (0, 0) of gpl_cameraRebuildProjection's
        // screen_x = cx - cot(fov/2) y/x and screen_y = cy - z/(x tan(fovV/2)).
        centre[k] = (-(s - 1.0f) * (f - f0) - f) / (p.depth * std::tan(fov[k] * 0.5f));
    }
    p.fov = fov[0];
    p.fovV = fov[1];
    p.cx = centre[0];
    p.cy = centre[1];
    return true;
}

void virtualMirrorPictureSize(const MirrorAim& aim, float focal, int maxWidth, int maxHeight,
                              int& width, int& height) {
    float distance = std::sqrt(aim.ahead * aim.ahead + aim.up * aim.up + aim.right * aim.right);
    float most = static_cast<float>(kPictureMaxWidth);
    float covered = distance > 0.0f ? focal * aim.width / distance * kPictureDensity : 0.0f;
    if (!(covered > 0.0f)) covered = 0.0f;
    if (covered > most) covered = most;
    width = (static_cast<int>(covered) / kPictureStep + 1) * kPictureStep;
    if (width < kPictureMinWidth) width = kPictureMinWidth;
    if (width > kPictureMaxWidth) width = kPictureMaxWidth;
    if (width > maxWidth) width = maxWidth;
    height = static_cast<int>(static_cast<float>(width) * kHeightOfWidth * kPictureTall + 0.5f);
    if (height > maxHeight) height = maxHeight;
}

void virtualMirrorCapture(int slot, int width, int height) {
    State& s = g_state;
    if (slot < 0 || slot > 1 || width < 1 || height < 1 || !ensure(s)) return;
    if (!sizeSlot(s, slot, width, height)) return;

    const GlFunctions& gl = s.gl;
    // The picture is at the top left of the display, whose height the mirror's framebuffer has
    // too (MirrorTarget.h), and GL counts rows from the bottom.
    GLint viewport[4] = {0, 0, 0, 0};
    gl.getIntegerv(kGlViewport, viewport);
    int bottom = viewport[1] + viewport[3] - height;
    if (bottom < 0) return;
    beginErrors(s);

    GLint source = 0;
    GLint previousRead = 0;
    gl.getIntegerv(kGlFramebufferBinding, &source);
    gl.getIntegerv(kGlReadFramebufferBinding, &previousRead);
    gl.bindFramebuffer(kGlReadFramebuffer, static_cast<GLuint>(source));
    gl.bindFramebuffer(kGlDrawFramebuffer, s.framebuffer);
    gl.framebufferTexture2D(kGlDrawFramebuffer, kGlColorAttachment0, GL_TEXTURE_2D,
                            s.slot[slot].texture, 0);
    bool complete = gl.checkFramebufferStatus(kGlDrawFramebuffer) == kGlFramebufferComplete;
    if (complete) {
        // A blit obeys the scissor and the colour mask roglv2 has set.
        gl.pushAttrib(GL_SCISSOR_BIT | GL_COLOR_BUFFER_BIT);
        gl.disable(GL_SCISSOR_TEST);
        gl.colorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        gl.blitFramebuffer(0, bottom, width, bottom + height, 0, 0, width, height,
                           GL_COLOR_BUFFER_BIT, GL_NEAREST);
        gl.popAttrib();
    }
    gl.framebufferTexture2D(kGlDrawFramebuffer, kGlColorAttachment0, GL_TEXTURE_2D, 0, 0);
    gl.bindFramebuffer(kGlReadFramebuffer, static_cast<GLuint>(previousRead));
    gl.bindFramebuffer(kGlDrawFramebuffer, static_cast<GLuint>(source));
    checkErrors(s, "the picture's copy");

    if (!complete) {
        s.gaveUp = true;
        logf("virtual mirror: this driver will not draw into its %dx%d texture, so it is not "
             "shown",
             width, height);
        return;
    }
    s.slot[slot].held = true;
    s.slot[slot].at = GetTickCount64();
    if (s.mipSlot == slot) s.mipSlot = -1;  // mirror.mip has this slot's picture before this one
}

namespace {

bool fillMip(State& s, int slot, bool thisFrame) {
    if (slot < 0 || slot > 1 || !ensure(s) || !s.slot[slot].held) return false;
    const Slot& from = s.slot[slot];
    if (mirrorCacheFill(from.texture, from.width, from.height)) {
        s.mipSlot = slot;
        s.mipThisFrame = thisFrame;
        return true;
    }
    if (!s.mipRefusalSaid) {
        s.mipRefusalSaid = true;
        logf("virtual mirror: its picture could not be copied into mirror.mip (the mirror: line "
             "above says why, if it was refused for good), so the car's own mirrors keep what they "
             "had");
    }
    return false;
}

}  // namespace

void virtualMirrorNewFrame() { g_state.mipThisFrame = false; }

void virtualMirrorShowInCar(int slot) {
    State& s = g_state;
    if (s.mipSlot >= 0 && s.mipThisFrame) return;
    fillMip(s, slot, true);
}

bool virtualMirrorInCar() { return g_state.mipSlot >= 0; }

void virtualMirrorKeepInCar() {
    State& s = g_state;
    if (s.mipSlot >= 0) return;
    fillMip(s, s.slot[0].held ? 0 : 1, false);
}

void virtualMirrorNoteWrite(int bitmap) {
    if (g_state.mipSlot >= 0 && bitmap == mirrorCacheBitmap()) g_state.mipSlot = -1;
}

bool virtualMirrorHeld(int slot) {
    const State& s = g_state;
    return slot >= 0 && slot <= 1 && s.slot[slot].held &&
           GetTickCount64() - s.slot[slot].at < kHeldMs;
}

void virtualMirrorDraw(int slot, const int viewport[4], const float corner[4][4],
                       const float rim[4][4]) {
    State& s = g_state;
    if (!virtualMirrorHeld(slot) || viewport[2] < 1 || viewport[3] < 1 || !ensure(s)) return;
    // ensure drops the pictures of a context that is gone.
    if (!s.slot[slot].held) return;

    const GlFunctions& gl = s.gl;
    beginErrors(s);
    GLint matrixMode = GL_PROJECTION;
    gl.getIntegerv(GL_MATRIX_MODE, &matrixMode);
    gl.pushAttrib(GL_ENABLE_BIT | GL_CURRENT_BIT | GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
                  GL_POLYGON_BIT | GL_SCISSOR_BIT | GL_TEXTURE_BIT | GL_VIEWPORT_BIT);
    gl.viewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    gl.matrixMode(GL_PROJECTION);
    gl.pushMatrix();
    gl.loadIdentity();
    gl.matrixMode(GL_MODELVIEW);
    gl.pushMatrix();
    gl.loadIdentity();

    gl.disable(GL_TEXTURE_1D);
    gl.disable(GL_TEXTURE_2D);
    gl.disable(GL_BLEND);
    gl.disable(GL_ALPHA_TEST);
    gl.disable(GL_DEPTH_TEST);
    gl.disable(GL_STENCIL_TEST);
    gl.disable(GL_SCISSOR_TEST);
    gl.disable(GL_CULL_FACE);
    gl.disable(GL_LIGHTING);
    gl.disable(GL_FOG);
    gl.disable(GL_COLOR_LOGIC_OP);
    gl.polygonMode(GL_FRONT_AND_BACK, GL_FILL);
    gl.colorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);

    gl.color4f(0.02f, 0.02f, 0.02f, 1.0f);
    drawQuad(gl, rim);
    gl.enable(GL_TEXTURE_2D);
    gl.bindTexture(GL_TEXTURE_2D, s.slot[slot].texture);
    gl.texEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    gl.color4f(1.0f, 1.0f, 1.0f, 1.0f);
    drawQuad(gl, corner);

    gl.matrixMode(GL_MODELVIEW);
    gl.popMatrix();
    gl.matrixMode(GL_PROJECTION);
    gl.popMatrix();
    gl.popAttrib();
    gl.matrixMode(static_cast<GLenum>(matrixMode));
    checkErrors(s, "drawing it");
}

void virtualMirrorRelease() {
    g_state.slot[0].held = false;
    g_state.slot[1].held = false;
    g_state.mipSlot = -1;
}

}  // namespace gplvr
