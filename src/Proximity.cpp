#include "Proximity.h"
#include "CodeProbe.h"
#include "GlInterop.h"
#include "Hooks.h"
#include "Log.h"
#include "Pe.h"

#include <chrono>
#include <cmath>
#include <cstring>

namespace gplvr {
namespace {
using Clock = std::chrono::steady_clock;
struct Vec { float x, y, z; };
struct Pose { Vec position, forward, left, up; };
struct Size { float length, width; }; // Half extents in metres.
struct Sample { Vec delta; Clock::time_point time; };
struct History {
    Sample samples[5];
    int count = 0;
    Clock::time_point pulse{}, lastUrgent{};
};
struct Arrow {
    float x, y, distance, impact;
    int level, slot;
};
History history[20];
Arrow arrows[20];
int arrowCount = 0, driver = -1;
bool sampled = false;

template<class T> T read(uintptr_t address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    return value;
}

float dot(Vec a, Vec b) { return a.x*b.x + a.y*b.y + a.z*b.z; }
Vec difference(Vec a, Vec b) { return {a.x-b.x, a.y-b.y, a.z-b.z}; }
Vec local(const Pose& p, Vec d) { return {dot(d,p.forward), dot(d,p.left), dot(d,p.up)}; }

bool pose(uintptr_t record, Pose& p) {
    p.position = read<Vec>(record + 16);
    float m[9];
    std::memcpy(m, reinterpret_cast<const void*>(record + 56), sizeof(m));
    p.forward = {m[0], m[3], m[6]};
    p.left = {m[1], m[4], m[7]};
    p.up = {m[2], m[5], m[8]};
    return std::isfinite(dot(p.position, p.position)) &&
           std::fabs(dot(p.forward,p.forward)-1) < 0.05f &&
           std::fabs(dot(p.left,p.left)-1) < 0.05f &&
           std::fabs(dot(p.up,p.up)-1) < 0.05f &&
           std::fabs(dot(p.left,p.forward)) < 0.05f;
}

struct Layout {
    uintptr_t player = 0;
    ModuleImage image;
    Layout() {
        CodeProbe index = {0x00451540, "gpl_playerCarIndexGet", "A1 ?? ?? ?? ?? C3", 1, 0x005FCB5A, 0};
        CodeProbe shape = {0x0049E9A2, "gpl_physCarSetup dimensions",
                           "8B B8 F4 02 00 00 83 C4 04 B9", -1, 0, 0};
        char why[256] = {};
        uintptr_t value = 0;
        if (!codeProbeRead(index, value, why, sizeof(why)) || !value) {
            logf("proximity: unavailable, player index probe: %s", why);
            return;
        }
        player = value;
        if (!codeProbeRead(shape, value, why, sizeof(why)))
            logf("proximity: using standard footprint, dimensions probe: %s", why);
        else if (!getModuleImage(GetModuleHandleA(nullptr), image))
            logf("proximity: using standard footprint, executable sections unavailable");
    }
};

Size footprint(const Layout& layout, const SceneCar& car) {
    // GPL's slipstream model uses 4.30 x 1.9035 m. Estimate overhang and
    // tyre width when the individual wheelbase and tracks are available.
    Size size = {2.15f, 0.95175f};
    bool measured = false;
    if (!layout.image.sections.empty()) {
        uintptr_t data = read<uintptr_t>(car.record - 0x4FC + 0x2F4);
        for (auto& section : layout.image.sections) {
            uintptr_t end = reinterpret_cast<uintptr_t>(section.end);
            if (section.executable || data < reinterpret_cast<uintptr_t>(section.begin) ||
                data >= end || end - data < 64) continue;
            float wheelbase = read<float>(data + 52);
            float front = read<float>(data + 56), rear = read<float>(data + 60);
            if (wheelbase > 1.5f && wheelbase < 4 && front > 1 && front < 2.5f &&
                rear > 1 && rear < 2.5f) {
                size = {wheelbase * 0.5f + 0.95f, std::fmax(front, rear) * 0.5f + 0.16f};
                measured = true;
            }
            break;
        }
    }
    static int source[20] = {}, reports = 0;
    int kind = measured ? 1 : 2;
    if (source[car.slot] != kind && reports < 40) {
        source[car.slot] = kind;
        ++reports;
        logf("proximity: slot %d footprint %.2f x %.2f m (%s)", car.slot, size.length*2,
             size.width*2, measured ? "wheelbase and tracks" : "standard estimate");
    }
    return size;
}

// Difference in world space first so yaw alone contributes no closing speed.
bool velocity(History& h, Vec delta, Clock::time_point now, Vec& result) {
    float dt = 0;
    if (h.count) {
        Sample& last = h.samples[h.count-1];
        dt = std::chrono::duration<float>(now-last.time).count();
        Vec step = difference(delta, last.delta);
        float limit = 2 + dt*120;
        if (dt > 0.12f || dot(step,step) > limit*limit) h.count = 0;
    }
    float age = h.count ? std::chrono::duration<float>(now-h.samples[0].time).count() : 0;
    if (age >= 0.1f) {
        Vec travel = difference(delta, h.samples[0].delta);
        result = {travel.x/age, travel.y/age, travel.z/age};
    }
    if (!h.count || dt >= 0.03f) {
        if (h.count == 5) {
            for (int i = 1; i < 5; ++i) h.samples[i-1] = h.samples[i];
            --h.count;
        }
        h.samples[h.count++] = {delta, now};
    }
    return age >= 0.1f;
}

// Intersect time intervals on both rectangles' separating axes. A hit
// requires simultaneous overlap on every axis within the prediction window.
float predict(Vec p, Vec v, Vec forward, Size own, Size other, float& clearance) {
    Vec left = {-forward.y, forward.x, 0};
    Vec axes[] = {{1,0,0}, {0,1,0}, forward, left};
    float enter = 0, leave = 1.5f;
    clearance = 0;
    for (Vec axis : axes) {
        float radius = own.length*std::fabs(axis.x) + own.width*std::fabs(axis.y)
                     + other.length*std::fabs(dot(forward,axis))
                     + other.width*std::fabs(dot(left,axis));
        float x = dot(p,axis), speed = dot(v,axis);
        clearance = std::fmax(clearance, std::fabs(x)-radius);
        if (std::fabs(speed) < 0.001f) {
            if (std::fabs(x) > radius) leave = -1;
        } else {
            float a = (-radius-x)/speed, b = (radius-x)/speed;
            enter = std::fmax(enter, std::fmin(a,b));
            leave = std::fmin(leave, std::fmax(a,b));
        }
    }
    return enter <= leave ? enter : -1;
}

void consider(const Layout& layout, const Pose& own, Size size, const SceneCar& car,
              Clock::time_point now) {
    Pose other;
    History& h = history[car.slot];
    if (!pose(car.record, other)) { h.count = 0; return; }
    Vec d = difference(other.position, own.position);
    if (dot(d,d) > 40*40) { h.count = 0; return; }
    Vec worldSpeed = {};
    bool measured = velocity(h, d, now, worldSpeed);
    Vec p = local(own, d);
    // X is forward, Y is left. Include a small tolerance for abreast cars.
    if (p.x > 0.5f || std::fabs(p.z) > 1.6f) return;
    Vec f = local(own, other.forward);
    float norm = std::sqrt(f.x*f.x + f.y*f.y);
    if (norm < 0.2f) return;
    f = {f.x/norm, f.y/norm, 0};
    float clearance = 0;
    float hit = predict(p, local(own,worldSpeed), f, size, footprint(layout,car), clearance);
    bool predicted = measured && hit >= 0;
    float side = std::fabs(p.y);
    bool nearby = side <= 5 && p.x >= (side < 1.9f ? -15 : -10);
    if (!nearby && !predicted) return;
    int level = clearance < 0.25f || (predicted && hit <= 0.8f) ? 3 :
                predicted || clearance < 1.5f || p.x >= -3 ? 2 : 1;
    if (level == 3) {
        if (now-h.lastUrgent > std::chrono::milliseconds(500)) h.pulse = now;
        h.lastUrgent = now;
    }
    float x = -p.y, y = std::fmax(0.0f, -p.x);
    float distance = std::sqrt(x*x + y*y);
    if (distance < 0.05f) return;
    Arrow next = {x/distance, y/distance, distance, predicted ? hit : -1, level, car.slot};
    // Keep the more urgent arrow when several cars occupy the same bearing.
    for (int i = 0; i < arrowCount; ++i) {
        Arrow& old = arrows[i];
        if (old.x*next.x + old.y*next.y < 0.985f) continue;
        if (level > old.level || (level == old.level && distance < old.distance)) old = next;
        return;
    }
    arrows[arrowCount++] = next;
}

void resetHistory() {
    for (auto& h : history) h.count = 0;
}
}  // namespace

void proximitySample(const SceneCar* cars, int count) {
    static Layout layout;
    arrowCount = 0;
    if (!layout.player) return;
    int player = read<int>(layout.player);
    if (player != cars[0].slot) {
        static int mismatches = 0;
        if (mismatches++ < 4)
            logf("proximity: skipping viewed car %d, player slot is %d", cars[0].slot, player);
        return;
    }
    Pose own;
    if (!pose(cars[0].record, own)) {
        static int failures = 0;
        if (failures++ < 4) logf("proximity: invalid cockpit pose for slot %d", cars[0].slot);
        return;
    }
    sampled = true;
    if (driver != cars[0].slot) resetHistory();
    driver = cars[0].slot;
    auto now = Clock::now();
    Size size = footprint(layout, cars[0]);
    bool seen[20] = {};
    for (int i = 1; i < count; ++i) {
        seen[cars[i].slot] = true;
        consider(layout, own, size, cars[i], now);
    }
    for (int i = 0; i < 20; ++i) if (!seen[i]) history[i].count = 0;
}

bool proximityReady() { return arrowCount > 0; }

void proximityEndFrame() {
    if (!sampled) resetHistory();
    sampled = false;
    arrowCount = 0;
}

void proximityDraw(const GlFunctions& gl, int width, int height) {
    float unit = std::fmin(float(height), width * 0.8f);
    float opacity = g_options.proximityOpacity;
    auto now = Clock::now();
    gl.begin(GL_TRIANGLES);
    for (int i = 0; i < arrowCount; ++i) {
        Arrow a = arrows[i];
        float x = width*0.5f + unit*0.48f*a.x, y = height*0.52f + unit*0.31f*a.y;
        float scale = unit*g_options.proximitySize*(0.011f + 0.003f*a.level);
        float age = std::chrono::duration<float>(now-history[a.slot].pulse).count();
        if (a.level == 3 && age >= 0 && age < 0.24f) scale *= 1 + 0.2f*std::sin(age*13.09f);
        auto vertex = [&](float along, float across) {
            gl.vertex2f(x + scale*(along*a.x - across*a.y), y + scale*(along*a.y + across*a.x));
        };
        gl.color4f(1, 1, 1, opacity);
        vertex(1.25f,0); vertex(-0.9f,1.04f); vertex(-0.9f,-1.04f);
        gl.color4f(1, a.level == 3 ? 0.1f : a.level == 2 ? 0.5f : 0.9f, 0.05f,
                   opacity*(0.55f + 0.15f*a.level));
        vertex(1,0); vertex(-0.76f,0.83f); vertex(-0.76f,-0.83f);
    }
    gl.end();
    static int previous = 0, reports = 0;
    int key = 0;
    for (int i = 0; i < arrowCount; ++i) key |= 1 << arrows[i].level;
    if (key != previous && reports < 40) {
        ++reports;
        for (int i = 0; i < arrowCount; ++i) {
            Arrow a = arrows[i];
            logf("proximity: %dx%d slot %d bearing (%.2f,%.2f) %.1f m level %d impact %.2f s (-1 none)",
                 width, height, a.slot, a.x, a.y, a.distance, a.level, a.impact);
        }
    }
    previous = key;
}
}  // namespace gplvr
