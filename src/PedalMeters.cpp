#include "PedalMeters.h"

#include "CodeProbe.h"
#include "HudOverlay.h"
#include "Log.h"
#include "Pribluda.h"

#include <cmath>
#include <cstdint>

namespace gplvr {
// GPL stores one calibrated float per eight-byte action record before applying driver aids.
static uintptr_t pedalActions() {
    constexpr CodeProbe axis = {0x00484620, "control axis",
        "8B 44 24 04 D9 04 C5 ?? ?? ?? ?? C3", 7, 0x0076B2D8, 0};
    uintptr_t base = 0;
    char why[512] = {};
    if (!codeProbeRead(axis, base, why, sizeof(why))) {
        logf("pedals: disabled -- %s", why);
        return 0;
    }
    logf("pedals: action table 0x%08X, clutch 4, brake 6, throttle 5", static_cast<unsigned>(base));
    return base;
}

// These three adjacent fields are passed to the drivetrain after substep overrides.
static uintptr_t pedalControls() {
    static constexpr char stores[] =
        "D9 1D ?? ?? ?? ?? D9 C9 D9 1D ?? ?? ?? ?? D9 1D ?? ?? ?? ?? DD D8 E8 99 00 00 00";
    constexpr CodeProbe probes[] = {
        {0x004A3B0C, "physics throttle", stores, 2, 0x0078AC00, 0},
        {0x004A3B0C, "physics brake", stores, 10, 0x0078AC04, 0},
        {0x004A3B0C, "physics clutch", stores, 16, 0x0078AC08, 0},
    };
    uintptr_t base = 0;
    for (int i = 0; i < 3; ++i) {
        uintptr_t address = 0;
        char why[512] = {};
        if (!codeProbeRead(probes[i], address, why, sizeof(why))) {
            logf("pedals: white markers disabled -- %s", why);
            return 0;
        }
        if (!i) base = address;
        if (address != base + i * sizeof(float)) {
            logf("pedals: white markers disabled -- %s at 0x%08X, expected float %d from 0x%08X",
                 probes[i].name, static_cast<unsigned>(address), i, static_cast<unsigned>(base));
            return 0;
        }
    }
    logf("pedals: white markers enabled, physics throttle/brake/clutch at 0x%08X",
         static_cast<unsigned>(base));
    return base;
}

bool drawPedalMeters(const GlFunctions& gl, int width, int height) {
    if (!hudGlUsable(gl)) return false;
    static uintptr_t actions = pedalActions();
    if (!actions) return false;
    static auto controls = reinterpret_cast<const volatile float*>(pedalControls());
    int x, y, w, h;
    pribludaPedalBox(width, height, x, y, w, h);
    if (w < 14 || h < 12) return false;
    hudProjection(gl, width, height);
    int gap = w / 13;
    int bar = (w - 2 * gap) / 3;
    int rim = 1 + bar / 18;
    constexpr int actionsByPedal[] = {4, 6, 5};
    for (int i = 0; i < 3; ++i) {
        int action = actionsByPedal[i];
        float input = *reinterpret_cast<volatile float*>(actions + action * 8);
        if (!(input >= 0)) input = 0;
        if (input > 1) input = 1;
        float l = static_cast<float>(x + i * (w - bar) / 2);
        float r = l + bar;
        float top = static_cast<float>(y);
        float bottom = top + h;
        gl.color4f(0.78f, 0.80f, 0.82f, 1);
        hudQuad(gl, l, top, r, bottom);
        l += rim;
        r -= rim;
        top += rim;
        bottom -= rim;
        gl.color4f(0.055f, 0.065f, 0.075f, 1);
        hudQuad(gl, l, top, r, bottom);
        if (i == 0) gl.color4f(0.15f, 0.48f, 1, 1);
        else if (i == 1) gl.color4f(1, 0.13f, 0.10f, 1);
        else gl.color4f(0.12f, 0.95f, 0.30f, 1);
        if (input > 0) hudQuad(gl, l, bottom - input * (bottom - top), r, bottom);
        gl.color4f(0.85f, 0.85f, 0.85f, 1);
        for (int mark = 1; mark <= 3; ++mark) {
            float t = top + (bottom - top) * mark / 4;
            hudQuad(gl, l, t, l + (r - l) * 0.25f, t + rim);
        }
        if (!controls) continue;
        float value = controls[2 - i];
        if (!std::isfinite(value)) continue;
        value = value < 0 ? 0 : value > 1 ? 1 : value;
        // Undo GPL's squared throttle/brake response and express clutch travel as disengagement.
        float travel = i == 0 ? 1.0f - value : std::sqrt(value);
        float thickness = 1.0f + rim;
        float y0 = bottom - thickness - travel * (bottom - top - thickness);
        gl.color4f(0.02f, 0.02f, 0.02f, 1);
        hudQuad(gl, l, y0 - 1, r, y0 + thickness + 1);
        gl.color4f(1, 1, 1, 1);
        hudQuad(gl, l, y0, r, y0 + thickness);
    }
    return true;
}

}  // namespace gplvr
