#include "ProximityRadar.h"

#include "Hooks.h"
#include "HudOverlay.h"
#include "Log.h"
#include "Pribluda.h"
#include "Proximity.h"
#include "VrMenu.h"

#include <chrono>
#include <cmath>

namespace gplvr {
namespace {
using Clock = std::chrono::steady_clock;
struct Radar {
    RadarContact own{};
    const RadarContact* cars = nullptr;
    int count = 0;
    float alpha = 0;
    Clock::time_point last{}, traffic{};
    bool sampled = false;
};
Radar radar;

float distanceTo(const RadarContact& c) {
    return std::sqrt(c.forward*c.forward + c.left*c.left);
}

bool preview() {
    return g_options.vr && (vrMenuEditingWidgets() || pribludaTweakActive());
}

struct Colour { float r, g, b; };
constexpr Colour white{1,1,1}, dark{0.035f,0.045f,0.06f};

Colour warning(const RadarContact& c) {
    if (c.clearance < 0.25f || (c.impact >= 0 && c.impact <= 0.8f)) return {1,0.12f,0.1f};
    if (c.impact >= 0 || c.clearance < 1.5f ||
        (std::fabs(c.forward) <= 3 && std::fabs(c.left) <= 5)) return {1,0.5f,0.04f};
    if (c.clearance < 4) return {1,0.88f,0.14f};
    return {0.77f,0.8f,0.85f};
}

// Screen coordinates in metres, right and down from the player's centre.
struct Point { float x, y; };
struct Canvas {
    const GlFunctions& gl;
    float cx, cy, scale, alpha;

    void colour(Colour c, float opacity = 1) const {
        float a = alpha * opacity;
        gl.color4f(c.r*a, c.g*a, c.b*a, a);
    }
    void vertex(Point p) const {
        gl.vertex2f(cx + p.x*scale, cy + p.y*scale);
    }
    void ring(float radius, float opacity) const {
        colour(white, opacity);
        float half = 0.65f / scale;
        gl.begin(GL_QUAD_STRIP);
        for (int i = 0; i <= 80; ++i) {
            float angle = i * (6.2831853f / 80);
            float x = std::cos(angle), y = std::sin(angle);
            vertex({x*(radius-half), y*(radius-half)});
            vertex({x*(radius+half), y*(radius+half)});
        }
        gl.end();
    }
    void path(const RadarContact& c, float range) const {
        float d = distanceTo(c);
        if (d > range) {
            if (c.impact < 0) return;
            float x = -c.left/d, y = -c.forward/d;
            colour(warning(c));
            gl.begin(GL_TRIANGLES);
            vertex({x*range, y*range});
            vertex({x*(range-1)-y*0.6f, y*(range-1)+x*0.6f});
            vertex({x*(range-1)+y*0.6f, y*(range-1)-x*0.6f});
            gl.end();
            return;
        }
        if (c.impact <= 0) return;
        float dx = -c.travelLeft, dy = -c.travelForward;
        float length = std::sqrt(dx*dx + dy*dy);
        if (length < 0.25f) return;
        float x = -c.left, y = -c.forward;
        float u = -dy/length * 0.42f, v = dx/length * 0.42f;
        colour(warning(c), 0.48f);
        gl.begin(GL_QUADS);
        vertex({x-u,y-v});
        vertex({x+u,y+v});
        vertex({x+dx+u*0.3f,y+dy+v*0.3f});
        vertex({x+dx-u*0.3f,y+dy-v*0.3f});
        gl.end();
    }
    void car(const RadarContact& c, Colour paint) const {
        auto corner = [&](float right, float front) {
            float r = right*c.halfWidth, f = front*c.halfLength;
            vertex({-c.left + r*c.headingForward - f*c.headingLeft,
                    -c.forward - r*c.headingLeft - f*c.headingForward});
        };
        auto box = [&](float l, float back, float r, float front) {
            corner(l, back);
            corner(r, back);
            corner(r, front);
            corner(l, front);
        };
        gl.begin(GL_QUADS);
        colour(dark);
        box(-0.54f,-1,0.54f,0.57f);
        box(-0.34f,0.54f,0.34f,1);
        for (int axle = -1; axle <= 1; axle += 2) {
            float y = axle * 0.61f;
            box(-1,y-0.21f,1,y+0.21f);
        }
        colour(paint);
        box(-0.44f,-0.93f,0.44f,0.5f);
        box(-0.24f,0.5f,0.24f,0.95f);
        for (int axle = -1; axle <= 1; axle += 2) {
            float y = axle * 0.61f;
            box(-0.95f,y-0.16f,-0.66f,y+0.16f);
            box(0.66f,y-0.16f,0.95f,y+0.16f);
        }
        colour(dark);
        box(-0.24f,-0.18f,0.24f,0.1f);
        gl.end();
    }
};
}  // namespace

void radarSample(float halfLength, float halfWidth, const RadarContact* contacts, int count) {
    if (!pribludaRadarEnabled()) return;
    radar.own = {0,0,1,0,halfLength,halfWidth,0,-1,0,0};
    radar.cars = contacts;
    radar.count = count;
    radar.sampled = true;
    auto now = Clock::now();
    float dt = std::chrono::duration<float>(now - radar.last).count();
    radar.last = now;
    if (dt > 0.5f) {
        radar.alpha = 0;
        radar.traffic = {};
        dt = 0.016f;
    }
    float range = pribludaRadarRange();
    for (int i = 0; i < count; ++i) {
        if (distanceTo(contacts[i]) <= range || contacts[i].impact >= 0) {
            radar.traffic = now;
            break;
        }
    }
    bool show = pribludaRadarMode() == 2 || (radar.traffic != Clock::time_point{} &&
                now - radar.traffic < std::chrono::milliseconds(1500));
    radar.alpha = show ? std::fmin(1.0f, radar.alpha + dt/0.1f)
                       : std::fmax(0.0f, radar.alpha - dt/0.35f);
}

void radarEndFrame() {
    if (!radar.sampled) radar = {};
    radar.sampled = false;
}

bool radarReady() {
    return pribludaRadarEnabled() && (preview() || (radar.sampled && radar.alpha > 0));
}

bool radarDraw(const GlFunctions& gl, int width, int height) {
    if (!radarReady() || !hudGlUsable(gl)) return false;
    int x, y, side;
    pribludaRadarBox(width, height, x, y, side);
    if (side < 24) return false;
    float range = pribludaRadarRange();
    int count = radar.sampled ? radar.count : 0;
    RadarContact player = radar.sampled ? radar.own : RadarContact{0,0,1,0,2.15f,0.95f,0,-1,0,0};
    // The largest accepted footprint has half extents 2.95 x 1.41 m.
    // A fixed margin keeps the scale steady as traffic enters and leaves.
    constexpr float margin = 3.3f;
    Canvas canvas{gl, x + side*0.5f, y + side*0.5f, side*0.5f/(range + margin),
                  preview() ? 1.0f : radar.alpha};
    hudProjection(gl, width, height);
    if (!g_options.vr) {
        gl.enable(GL_BLEND);
        gl.blendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }
    canvas.ring(range / 3, 0.28f);
    canvas.ring(2 * range / 3, 0.28f);
    canvas.ring(range, 0.46f);
    for (int i = 0; i < count; ++i) canvas.path(radar.cars[i], range);
    int visible = 0;
    for (int i = 0; i < count; ++i) {
        auto& c = radar.cars[i];
        if (distanceTo(c) > range) continue;
        canvas.car(c, warning(c));
        ++visible;
    }
    canvas.car(player, white);
    static int previous = -1, reports = 0;
    if (visible != previous && reports < 20) {
        previous = visible;
        ++reports;
        logf("radar: %s mode %d, %d px, %.1f m, %d in range, %d sampled",
             g_options.vr ? "VR" : "flat", pribludaRadarMode(), side, range, visible, count);
    }
    return true;
}
}  // namespace gplvr
