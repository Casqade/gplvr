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

using Colour = ProximityColour;
constexpr Colour white{1,1,1}, dark{0.035f,0.045f,0.06f};

Colour warning(const RadarContact& c, float range) {
    float distance = distanceTo(c);
    int band = distance <= range / 3 ? 2 : distance <= 2 * range / 3 ? 1 : 0;
    return kProximityColours[c.warningLevel(band)];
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
            colour(warning(c, range));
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
        colour(warning(c, range), 0.48f);
        gl.begin(GL_QUADS);
        vertex({x-u,y-v});
        vertex({x+u,y+v});
        vertex({x+dx+u*0.3f,y+dy+v*0.3f});
        vertex({x+dx-u*0.3f,y+dy-v*0.3f});
        gl.end();
    }
    void car(const RadarContact& c, Colour paint) const {
        auto& s = c.shape;
        auto corner = [&](float r, float f) {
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
        float w = s.halfWidth, shoulder = s.frontAxle.x*0.85f;
        box(-0.54f*w,-s.rear,0.54f*w,shoulder);
        box(-0.34f*w,shoulder-0.1f,0.34f*w,s.front);
        colour(paint);
        box(-0.44f*w,0.12f-s.rear,0.44f*w,shoulder-0.1f);
        box(-0.24f*w,shoulder-0.1f,0.24f*w,s.front-0.1f);
        auto wheels = [&](const RadarAxle& a) {
            colour(dark);
            box(-a.halfTrack,a.x-0.06f,a.halfTrack,a.x+0.06f);
            for (int sign = -1; sign <= 1; sign += 2) {
                float x = sign*a.halfTrack, r = a.radius, t = a.halfTyre;
                colour(dark);
                box(x-t-0.05f,a.x-r-0.05f,x+t+0.05f,a.x+r+0.05f);
                colour(paint);
                box(x-t,a.x-r,x+t,a.x+r);
            }
        };
        wheels(s.frontAxle);
        wheels(s.rearAxle);
        colour(dark);
        box(-0.24f*w,-0.38f,0.24f*w,0.21f);
        gl.end();
    }
};
}  // namespace

void radarSample(const CarFootprint& own, const RadarContact* contacts, int count) {
    if (!pribludaRadarEnabled()) return;
    radar.own = {0,0,1,0,own,0,-1,0,0};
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
    RadarContact player = radar.sampled ? radar.own : RadarContact{0,0,1,0,{},0,-1,0,0};
    // A fixed margin keeps the scale steady as traffic enters and leaves.
    constexpr float margin = 3.3f;
    Canvas canvas{gl, x + side*0.5f, y + side*0.5f, side*0.5f/(range + margin),
                  preview() ? 1.0f : radar.alpha};
    hudProjection(gl, width, height);
    gl.enable(GL_BLEND);
    gl.blendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    float background = pribludaRadarBackground();
    if (background > 0) {
        canvas.colour({0, 0, 0}, background);
        gl.begin(GL_TRIANGLE_FAN);
        canvas.vertex({0, 0});
        for (int i = 0; i <= 80; ++i) {
            float angle = i * (6.2831853f / 80);
            canvas.vertex({range * std::cos(angle), range * std::sin(angle)});
        }
        gl.end();
    }
    canvas.ring(range / 3, 0.28f);
    canvas.ring(2 * range / 3, 0.28f);
    canvas.ring(range, 0.46f);
    for (int i = 0; i < count; ++i) canvas.path(radar.cars[i], range);
    int visible = 0;
    for (int i = 0; i < count; ++i) {
        auto& c = radar.cars[i];
        if (distanceTo(c) > range) continue;
        canvas.car(c, warning(c, range));
        ++visible;
    }
    canvas.car(player, white);
    if (g_options.vr) gl.disable(GL_BLEND);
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
