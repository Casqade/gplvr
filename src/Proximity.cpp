#include "Proximity.h"
#include "ProximityRadar.h"
#include "CodeProbe.h"
#include "GlInterop.h"
#include "Hooks.h"
#include "Log.h"
#include "Pe.h"
#include "Stereo.h"
#include "VrCamera.h"

#include <chrono>
#include <cmath>
#include <cstring>

namespace gplvr {
namespace {
using Clock = std::chrono::steady_clock;
struct Vec { float x, y, z; };
struct Pose { Vec position, forward, left, up; };
struct Sample { Vec delta; Clock::time_point time; };
struct History {
    Sample samples[5];
    int count = 0;
    Clock::time_point pulse{}, lastUrgent{};
};
struct Arrow {
    float x, y, distance, impact;
    int level, slot;
    Pose pose;
    CarFootprint shape;
    float alpha;
};
struct Cue { float x, y, alpha; };
Cue cues[20];
float radiusX, radiusY;
History history[20];
Arrow arrows[20];
RadarContact contacts[20];
int contactCount = 0;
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

Vec inverseRotate(const float* m, Vec d) {
    return {m[0]*d.x+m[3]*d.y+m[6]*d.z, m[1]*d.x+m[4]*d.y+m[7]*d.z,
            m[2]*d.x+m[5]*d.y+m[8]*d.z};
}

// Sample the oriented footprint in camera space. A narrow strip at the
// screen edge gets partial credit so a single visible tyre keeps its cue.
float hiddenFraction(const Arrow& a, Vec centre, const float* orientation,
                     const VrEye& eye, float h, float v, float limit) {
    if (!(h > 0 && v > 0)) return 1;
    Vec forward = inverseRotate(eye.rotation, inverseRotate(orientation, a.pose.forward));
    Vec left = inverseRotate(eye.rotation, inverseRotate(orientation, a.pose.left));
    float visible = 0;
    for (int i = -4; i <= 4; ++i) {
        float x = a.shape.offset() + a.shape.halfLength()*(2*i/9.0f);
        for (int j = -1; j <= 1; ++j) {
            float y = a.shape.halfWidth*(2*j/3.0f);
            float depth = centre.x + forward.x*x + left.x*y;
            if (depth <= 0.01f) continue;
            float u = eye.principalX - (centre.y + forward.y*x + left.y*y)/(depth*h);
            float w = eye.principalY - (centre.z + forward.z*x + left.z*y)/(depth*v);
            float margin = limit - std::fmax(std::fabs(u), std::fabs(w));
            visible += std::fmin(1.0f, std::fmax(0.0f, margin/0.1f));
        }
    }
    // Fade between 10% and 40% coverage.
    return std::fmin(1.0f, std::fmax(0.0f, (0.4f-visible/27)/0.3f));
}

// Resolve competing bearings after visibility so a hidden car keeps its warning.
void mergeArrows() {
    for (int i = 0; i < arrowCount; ++i) {
        if (cues[i].alpha <= 0) continue;
        for (int j = 0; j < i; ++j) {
            if (cues[j].alpha <= 0 || cues[i].x*cues[j].x + cues[i].y*cues[j].y < 0.985f) continue;
            Arrow& a = arrows[i];
            Arrow& b = arrows[j];
            int winner = a.level > b.level || (a.level == b.level && a.distance < b.distance) ? i : j;
            cues[winner].alpha = std::fmax(cues[i].alpha, cues[j].alpha);
            cues[winner == i ? j : i].alpha = 0;
            break;
        }
    }
}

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

constexpr unsigned kTyreSlots = 40;

struct Layout {
    uintptr_t player = 0;
    uintptr_t playerBody = 0, opponents = 0, tyres = 0;
    ModuleImage image;
    bool dataRange(uintptr_t p, size_t bytes) const {
        for (auto& section : image.sections) {
            uintptr_t end = reinterpret_cast<uintptr_t>(section.end);
            if (!section.executable && p >= reinterpret_cast<uintptr_t>(section.begin) &&
                p < end && bytes <= end-p) return true;
        }
        return false;
    }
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
        if (!codeProbeRead(shape, value, why, sizeof(why))) {
            logf("proximity: using standard footprint, dimensions probe: %s", why);
            return;
        }
        if (!getModuleImage(GetModuleHandleA(nullptr), image)) {
            logf("proximity: using standard footprint, executable sections unavailable");
            return;
        }
        CodeProbe own = {0x407590, "player spheres",
            "BF ?? ?? ?? ?? 8D 73 08 85 FF 74 22", 1, 0x5A7278, 0};
        CodeProbe others = {0x40815B, "opponent spheres",
            "BB 0B 00 00 00 8D 04 80 8D 14 C0 8D AC 55 ?? ?? ?? ?? 85 ED", 14, 0x5A1AE0, 0};
        // GEM+ relocates the table as a unit. All three indexed loads must
        // select the same pointer array for fields at +0, +8 and +12.
        CodeProbe tyre = {0x411860, "tyre getters",
            "8B 44 24 04 8B 0C 85 ?? ?? ?? ?? D9 01 C3 90 90 "
            "8B 44 24 04 8B 0C 85 ?? ?? ?? ?? D9 41 08 C3 90 "
            "8B 44 24 04 8B 0C 85 ?? ?? ?? ?? D9 41 0C C3",
            -1, 0, 0};
        if (!codeProbeRead(own, playerBody, why, sizeof(why)) ||
            !codeProbeRead(others, opponents, why, sizeof(why)) ||
            !codeProbeRead(tyre, value, why, sizeof(why))) {
            logf("proximity: estimating bounds, %s", why);
            return;
        }
        uintptr_t radiusTable = read<uintptr_t>(tyre.at+7);
        uintptr_t widthTable = read<uintptr_t>(tyre.at+23);
        uintptr_t massTable = read<uintptr_t>(tyre.at+39);
        if (radiusTable != widthTable || radiusTable != massTable ||
            radiusTable % sizeof(uintptr_t) || !dataRange(radiusTable, kTyreSlots*sizeof(uintptr_t)) ||
            !dataRange(playerBody, 451) || !dataRange(opponents, 20*451)) {
            logf("proximity: estimating bounds, unexpected sphere tables %p %p or tyre tables %p %p %p",
                 (void*)playerBody, (void*)opponents, (void*)radiusTable, (void*)widthTable, (void*)massTable);
            return;
        }
        tyres = radiusTable;
        logf("proximity: three tyre getters agree on table %p", (void*)tyres);
    }
};

const char* collisionBounds(const Layout& layout, const SceneCar& car, uintptr_t data,
                            CarFootprint& shape) {
    if (!layout.tyres) return "tables unavailable";
    if (!layout.dataRange(data, 88)) return "short dimensions";
    float split = read<float>(data+68);
    if (!(split > 0.2f && split < 0.8f)) return "invalid axle split";
    CarFootprint result = shape;
    float base = shape.frontAxle.x - shape.rearAxle.x;
    result.frontAxle.x = base*split;
    result.rearAxle.x = result.frontAxle.x-base;
    result.front = result.rear = result.halfWidth = 0;
    // The constructed spheres belong to the same rigid body as the render pose.
    // GPL packs 11 records of 41 bytes per slot, with a separate player array.
    // car[195] selects a 148-byte pose within the sphere owner's rigid body.
    uintptr_t poseAddress = read<uintptr_t>(car.record-0x4FC+780);
    uintptr_t sphere = car.viewed ? layout.playerBody : layout.opponents + car.slot*451;
    uintptr_t body = read<uintptr_t>(sphere+4);
    if (!body || (poseAddress != body && poseAddress != body+148))
        return "pose outside sphere owner";
    for (int i = 0; i < 11; ++i, sphere += 41) {
        if (read<uintptr_t>(sphere+4) != body || read<int>(sphere+16) != 16)
            return "sphere owner or type mismatch";
        float x = read<float>(sphere+20), y = read<float>(sphere+24), r = read<float>(sphere+32);
        if (!(std::fabs(x) < 4 && std::fabs(y) < 2 && r > 0 && r < 2))
            return "invalid body sphere";
        result.front = std::fmax(result.front, x+r);
        result.rear = std::fmax(result.rear, r-x);
        result.halfWidth = std::fmax(result.halfWidth, std::fabs(y)+r);
    }
    // Apply GPL's opponent wheel envelope to both cars. The outer contact
    // edge lies 10 cm beyond the tyre, while the drawing uses tyre width.
    for (int i = 0; i < 4; ++i) {
        unsigned index = read<unsigned>(data+72+4*i);
        if (index >= kTyreSlots) return "invalid tyre index";
        uintptr_t entry = layout.tyres + sizeof(uintptr_t)*index;
        uintptr_t tyre = read<uintptr_t>(entry);
        if (!layout.dataRange(tyre, 12)) return "tyre outside image";
        float radius = read<float>(tyre), width = read<float>(tyre+8);
        if (!(radius > 0.15f && radius < 0.65f && width > 0.02f && width < 0.45f))
            return "invalid tyre dimensions";
        auto& axle = i < 2 ? result.frontAxle : result.rearAxle;
        axle.radius = i%2 ? std::fmax(axle.radius,radius) : radius;
        axle.halfTyre = i%2 ? std::fmax(axle.halfTyre,width) : width;
        result.front = std::fmax(result.front, axle.x+radius);
        result.rear = std::fmax(result.rear, radius-axle.x);
        result.halfWidth = std::fmax(result.halfWidth, axle.halfTrack+width+0.1f);
    }
    if (!(result.front > 1 && result.rear > 0.6f &&
          std::hypot(std::fmax(result.front,result.rear),result.halfWidth) <= 3.3f))
        return "bounds outside radar limits";
    shape = result;
    return nullptr;
}

CarFootprint footprint(const Layout& layout, const SceneCar& car) {
    CarFootprint size;
    uintptr_t data = read<uintptr_t>(car.record - 0x4FC + 0x2F4);
    const char* reason = "standard estimate";
    int kind = 1;
    if (layout.dataRange(data,64)) {
        float base = read<float>(data+52);
        float front = read<float>(data+56), rear = read<float>(data+60);
        if (base > 1.5f && base < 4 && front > 1 && front < 2.5f && rear > 1 && rear < 2.5f) {
            size.front = size.rear = base*0.5f+0.95f;
            size.halfWidth = std::fmax(front,rear)*0.5f+0.16f;
            size.frontAxle.x = base*0.5f;
            size.rearAxle.x = -size.frontAxle.x;
            size.frontAxle.halfTrack = front*0.5f;
            size.rearAxle.halfTrack = rear*0.5f;
            reason = collisionBounds(layout,car,data,size);
            kind = reason ? 2 : 3;
        }
    }
    static int source[20] = {}, reports = 0;
    if (source[car.slot] != kind && reports < 40) {
        source[car.slot] = kind;
        ++reports;
        logf("proximity: slot %d footprint %.2f x %.2f m, front %.2f rear %.2f (%s%s)",
             car.slot, size.front+size.rear, size.halfWidth*2, size.front, size.rear,
             kind == 2 ? "estimated, " : "", reason ? reason : "collision spheres and tyres");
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
float predict(Vec p, Vec v, Vec forward, const CarFootprint& own,
              const CarFootprint& other, float& clearance) {
    // Shift each physics origin along its own heading to the rectangle centre.
    p.x += forward.x*other.offset() - own.offset();
    p.y += forward.y*other.offset();
    Vec left = {-forward.y, forward.x, 0};
    Vec axes[] = {{1,0,0}, {0,1,0}, forward, left};
    float enter = 0, leave = kProximityHorizon;
    clearance = 0;
    for (Vec axis : axes) {
        float radius = own.halfLength()*std::fabs(axis.x) + own.halfWidth*std::fabs(axis.y)
                     + other.halfLength()*std::fabs(dot(forward,axis))
                     + other.halfWidth*std::fabs(dot(left,axis));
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

void consider(const Layout& layout, const Pose& own, const CarFootprint& size, const SceneCar& car,
              Clock::time_point now, bool arrowsEnabled) {
    Pose other;
    History& h = history[car.slot];
    if (!pose(car.record, other)) { h.count = 0; return; }
    Vec d = difference(other.position, own.position);
    if (dot(d,d) > 40*40) { h.count = 0; return; }
    Vec worldSpeed = {};
    bool measured = velocity(h, d, now, worldSpeed);
    Vec p = local(own, d);
    if (std::fabs(p.z) > 1.6f) return;
    Vec f = local(own, other.forward);
    float norm = std::sqrt(f.x*f.x + f.y*f.y);
    if (norm < 0.2f) return;
    f = {f.x/norm, f.y/norm, 0};
    float clearance = 0;
    Vec speed = local(own, worldSpeed);
    CarFootprint otherSize = footprint(layout, car);
    float hit = predict(p, speed, f, size, otherSize, clearance);
    bool predicted = measured && hit >= 0;
    RadarContact& contact = contacts[contactCount++];
    contact = {p.x, p.y, f.x, f.y, otherSize, clearance, predicted ? hit : -1,
               predicted ? speed.x * hit : 0, predicted ? speed.y * hit : 0};
    if (!arrowsEnabled) return;
    // Keep side warnings until the opponent's trailing edge clears our nose.
    float tail = otherSize.halfLength()*std::fabs(f.x) + otherSize.halfWidth*std::fabs(f.y)
                 - otherSize.offset()*f.x;
    float overlap = size.front + tail - p.x;
    if (overlap <= 0) return;
    // Measure range before clamping the bearing of an overtaking car to the side.
    float distance = std::hypot(p.x, p.y);
    if (!predicted && distance >= 15.0f) return;
    float fade = predicted ? 1.0f : std::fmin(1.0f, (15.0f-distance)/3.0f);
    int distanceLevel = distance <= 5 ? 2 : distance <= 10 ? 1 : 0;
    if (clearance < 1.5f) distanceLevel = 3;
    else if (clearance < 3) distanceLevel = 2;
    int level = contact.warningLevel(distanceLevel);
    if (level == 3) {
        if (now-h.lastUrgent > std::chrono::milliseconds(500)) h.pulse = now;
        h.lastUrgent = now;
    }
    float x = -p.y, y = std::fmax(0.0f, -p.x);
    float length = std::hypot(x,y);
    if (length < 0.05f) return;
    arrows[arrowCount++] = {x/length, y/length, distance, predicted ? hit : -1,
                            level, car.slot, other, otherSize, fade*std::fmin(1.0f, overlap)};
}

void resetHistory() {
    for (auto& h : history) h.count = 0;
}
}  // namespace

void proximitySample(const SceneCar* cars, int count, bool arrowsEnabled) {
    static Layout layout;
    arrowCount = 0;
    contactCount = 0;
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
    CarFootprint size = footprint(layout, cars[0]);
    bool seen[20] = {};
    for (int i = 1; i < count; ++i) {
        seen[cars[i].slot] = true;
        consider(layout, own, size, cars[i], now, arrowsEnabled);
    }
    for (int i = 0; i < 20; ++i) if (!seen[i]) history[i].count = 0;
    radarSample(size, contacts, contactCount);
}

bool proximityReady() { return arrowCount > 0; }

void proximityEndFrame() {
    radarEndFrame();
    if (!sampled) resetHistory();
    sampled = false;
    arrowCount = 0;
}

namespace {
template<class Project>
void drawArrows(const GlFunctions& gl, int width, int height, bool vr, Project project) {
    float unit = vr ? 2.0f : std::fmin(float(height), width * 0.8f);
    auto now = Clock::now();
    gl.begin(GL_TRIANGLES);
    for (int i = 0; i < arrowCount; ++i) {
        const Arrow& a = arrows[i];
        if (cues[i].alpha <= 0) continue;
        float opacity = g_options.proximityOpacity*cues[i].alpha;
        float x = width*0.5f + unit*0.48f*a.x, y = height*0.52f + unit*0.31f*a.y;
        if (vr) {
            x = radiusX*cues[i].x;
            y = 0.10f + radiusY*cues[i].y;
        }
        float scale = unit*g_options.proximitySize*(0.011f + 0.003f*a.level);
        float age = std::chrono::duration<float>(now-history[a.slot].pulse).count();
        if (a.level == 3 && age >= 0 && age < 0.24f) scale *= 1 + 0.2f*std::sin(age*13.09f);
        auto vertex = [&](float along, float across) {
            project(x + scale*(along*cues[i].x - across*cues[i].y),
                    y + scale*(along*cues[i].y + across*cues[i].x));
        };
        gl.color4f(1, 1, 1, opacity);
        vertex(1.25f,0); vertex(-0.9f,1.04f); vertex(-0.9f,-1.04f);
        auto colour = kProximityColours[a.level];
        gl.color4f(colour.r, colour.g, colour.b, opacity*(0.55f + 0.15f*a.level));
        vertex(1,0); vertex(-0.76f,0.83f); vertex(-0.76f,-0.83f);
    }
    gl.end();
    static int previous = 0, reports = 0;
    int key = 0;
    for (int i = 0; i < arrowCount; ++i)
        if (cues[i].alpha > 0) key |= 1 << arrows[i].level;
    if (key != previous && reports < 40) {
        ++reports;
        for (int i = 0; i < arrowCount; ++i) {
            if (cues[i].alpha <= 0) continue;
            const Arrow& a = arrows[i];
            logf("proximity: %s %dx%d slot %d bearing (%.2f,%.2f) %.1f m level %d impact %.2f s (-1 none) alpha %.2f",
                 vr ? "VR" : "flat", width, height, a.slot, a.x, a.y, a.distance, a.level, a.impact, cues[i].alpha);
        }
    }
    previous = key;
}
}  // namespace

void proximityPrepareFlat(const SceneParams& scene) {
    VrEye eye;
    eye.principalX = scene.mainCx;
    eye.principalY = scene.mainCy;
    float h = std::tan(scene.mainFov*0.5f);
    float v = 0;
    if (scene.camera) {
        uintptr_t camera = reinterpret_cast<uintptr_t>(scene.camera);
        float width = read<float>(camera+kCameraHalfWExtent);
        if (width > 0)
            v = h*read<float>(camera+kCameraAspect)*read<float>(camera+kCameraHalfHExtent)/width;
    }
    Vec origin = {scene.eyeX, scene.eyeY, scene.eyeZ};
    for (int i = 0; i < arrowCount; ++i) {
        Arrow& a = arrows[i];
        Vec centre = inverseRotate(scene.orientation, difference(a.pose.position, origin));
        cues[i] = {a.x, a.y, a.alpha*hiddenFraction(a, centre, scene.orientation, eye, h, v, 1)};
    }
    mergeArrows();
}

void proximityDraw(const GlFunctions& gl, int width, int height) {
    drawArrows(gl, width, height, false, [&](float x, float y) { gl.vertex2f(x,y); });
}

void proximityPrepareEyes(const VrEye* eyes, const float origin[3], const float orientation[9],
                          int width, int height) {
    // Both eyes share the fade from the eye with better coverage.
    constexpr float visible = 0.75f;
    radiusX = 0.62f;
    radiusY = 0.48f;
    for (int e = 0; e < 2; ++e) {
        const VrEye& eye = eyes[e];
        float h = std::tan(eye.fov*0.5f);
        float v = width > 0 ? h*eye.aspect*height/width : 0;
        radiusX = std::fmin(radiusX, 0.85f*h*std::fmax(0.1f, visible-std::fabs(eye.principalX)));
        radiusY = std::fmin(radiusY, 0.65f*v*std::fmax(0.1f, visible-eye.principalY));
    }
    for (int i = 0; i < arrowCount; ++i) {
        cues[i] = {};
        Vec camera = inverseRotate(orientation, difference(arrows[i].pose.position,
                                    {origin[0], origin[1], origin[2]}));
        float right = 0, down = 0, ahead = 0, alpha = 1;
        for (int e = 0; e < 2; ++e) {
            const VrEye& eye = eyes[e];
            float h = std::tan(eye.fov*0.5f);
            float v = width > 0 ? h*eye.aspect*height/width : 0;
            if (!(h > 0 && v > 0)) { alpha = 0; break; }
            Vec axis = inverseRotate(eye.rotation, difference(camera,
                                     {eye.offset[0], eye.offset[1], eye.offset[2]}));
            ahead += axis.x;
            right -= axis.y;
            down -= axis.z;
            alpha = std::fmin(alpha, hiddenFraction(arrows[i], axis, orientation, eye, h, v, visible));
        }
        // Blend toward the bottom cue as the car moves behind the head.
        float rear = std::fmax(0.0f, -ahead);
        float distance = std::sqrt(right*right + down*down + ahead*ahead);
        if (distance <= 0.001f) continue;
        down = down*(1.0f - rear/distance) + rear;
        float length = std::hypot(right, down);
        if (length > 0.001f) cues[i] = {right/length, down/length, alpha*arrows[i].alpha};
    }
    mergeArrows();
}

void proximityDrawEye(const VrEye* eyes, int pass, const int viewport[4]) {
    const VrEye& eye = eyes[pass];
    if (viewport[2] <= 0 || viewport[3] <= 0) return;
    float tanH = std::tan(eye.fov*0.5f);
    float tanV = tanH*eye.aspect*viewport[3]/viewport[2];
    if (!(tanH > 0 && tanV > 0)) return;

    // Construct one plane for both eyes, including headsets with canted displays.
    float basis[9];
    for (int col = 0; col < 3; ++col) {
        float norm = 0;
        for (int i = col; i < 9; i += 3) {
            basis[i] = eyes[0].rotation[i] + eyes[1].rotation[i];
            norm += basis[i]*basis[i];
        }
        if (!(norm > 0.01f)) return;
        for (int i = col; i < 9; i += 3) basis[i] /= std::sqrt(norm);
    }
    auto project = [&](float right, float down) {
        float axis[3] = {};
        for (int i = 0; i < 3; ++i) {
            float offset = 0.5f*(eyes[1-pass].offset[i] - eye.offset[i]);
            float d = offset + 1.5f*(basis[3*i] - right*basis[3*i+1] - down*basis[3*i+2]);
            for (int j = 0; j < 3; ++j) axis[j] += eye.rotation[3*i+j]*d;
        }
        return Vec{eye.principalX*axis[0] - axis[1]/tanH,
                   axis[2]/tanV - eye.principalY*axis[0], axis[0]};
    };

    static GlFunctions gl;
    static bool available = glResolve(gl) && gl.vertex4f && gl.color4f && gl.begin && gl.end &&
        gl.getIntegerv && gl.pushAttrib && gl.popAttrib && gl.viewport && gl.matrixMode &&
        gl.pushMatrix && gl.loadIdentity && gl.popMatrix && gl.disable && gl.enable &&
        gl.blendFunc && gl.colorMask && gl.polygonMode;
    if (!available) {
        static int reports = 0;
        if (reports++ < 2) logf("proximity: VR arrows unavailable, missing OpenGL functions");
        return;
    }
    GLint mode = GL_MODELVIEW;
    gl.getIntegerv(GL_MATRIX_MODE, &mode);
    gl.pushAttrib(GL_ALL_ATTRIB_BITS);
    gl.viewport(viewport[0],viewport[1],viewport[2],viewport[3]);
    gl.matrixMode(GL_PROJECTION);
    gl.pushMatrix();
    gl.loadIdentity();
    gl.matrixMode(GL_MODELVIEW);
    gl.pushMatrix();
    gl.loadIdentity();
    gl.disable(GL_TEXTURE_1D);
    gl.disable(GL_TEXTURE_2D);
    gl.disable(GL_DEPTH_TEST);
    gl.disable(GL_ALPHA_TEST);
    gl.disable(GL_STENCIL_TEST);
    gl.disable(GL_SCISSOR_TEST);
    gl.disable(GL_CULL_FACE);
    gl.disable(GL_LIGHTING);
    gl.disable(GL_FOG);
    gl.disable(GL_COLOR_LOGIC_OP);
    gl.polygonMode(GL_FRONT_AND_BACK, GL_FILL);
    gl.colorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
    gl.enable(GL_BLEND);
    gl.blendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    drawArrows(gl, viewport[2], viewport[3], true, [&](float x, float y) {
        Vec p = project(x,y);
        gl.vertex4f(p.x,p.y,0,p.z);
    });
    gl.popMatrix();
    gl.matrixMode(GL_PROJECTION);
    gl.popMatrix();
    gl.popAttrib();
    gl.matrixMode(mode);
}
}  // namespace gplvr
