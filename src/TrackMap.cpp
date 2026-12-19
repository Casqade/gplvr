#include "TrackMap.h"

#include "DataRebase.h"
#include "GlInterop.h"
#include "Log.h"
#include "SegmentSearch.h"
#include "Stereo.h"

#include <cmath>
#include <cstring>

namespace gplvr {
namespace {

struct Point { float x, y; };
struct Car { Point position, forward; bool viewed; };
struct Map {
    const float* rows = nullptr;
    int segments = 0;
    float lastStart = 0;
    Point path[16384];
    int points = 0;
    Point centre = {};
    float extent = 0;
    Car cars[20];
    int count = 0;
    bool ready = false;
    bool sampled = false;
    int builds = 0;
    int lastCount = -1;
    int reports = 0;
    int failures = 0;
};
Map map;

template<class T>
T read(uintptr_t address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    return value;
}

bool reject(const char* reason, unsigned at, unsigned value) {
    if (map.failures++ < 8)
        logf("track map: skipped %s (at %08X, value %08X)", reason, at, value);
    return false;
}

// gpl_trackSegmentsBuild and gpl_trackToWorld. A straight stores its start and
// left normal. An arc stores its centre, unit radial vector, radius and signed sweep.
bool build(const float* rows, int count) {
    map.rows = nullptr;
    map.points = 0;
    Point low = {1e9f, 1e9f}, high = {-1e9f, -1e9f};
    for (int i = 0; i < count; ++i) {
        auto r = rows + i * kSegmentRowWords;
        int kind = read<int>(reinterpret_cast<uintptr_t>(r));
        if ((kind != 1 && kind != 2) || !(r[2] > 0 && r[2] < 200000))
            return reject("segment type or length", i, kind);
        float sweep = kind == 2 ? r[16] : 0;
        if (!(std::fabs(sweep) < 6.29f)) return reject("arc sweep", i, kind);
        int steps = 1 + static_cast<int>(std::fabs(sweep) * 20);
        if (map.points + steps + 1 > 16384) return reject("polyline capacity", i, map.points);
        for (int j = 0; j <= steps; ++j) {
            float t = static_cast<float>(j) / steps;
            Point p;
            if (kind == 1) {
                p = {r[9] + r[14] * r[2] * t, r[10] - r[13] * r[2] * t};
            } else {
                float c = std::cos(sweep * t), s = std::sin(sweep * t);
                p = {r[9] + r[13] * (c * r[11] - s * r[12]),
                     r[10] + r[13] * (s * r[11] + c * r[12])};
            }
            if (!(std::fabs(p.x) < 200000 && std::fabs(p.y) < 200000))
                return reject("segment coordinates", i, kind);
            if (i && !j) {
                Point prev = map.path[map.points - 1];
                if (std::fabs(prev.x - p.x) > 2 || std::fabs(prev.y - p.y) > 2)
                    return reject("discontinuous segments", i, kind);
                continue;
            }
            map.path[map.points++] = p;
            if (p.x < low.x) low.x = p.x;
            if (p.y < low.y) low.y = p.y;
            if (p.x > high.x) high.x = p.x;
            if (p.y > high.y) high.y = p.y;
        }
    }
    map.centre = {(high.x + low.x) / 2, (high.y + low.y) / 2};
    map.extent = std::fmax(high.x - low.x, high.y - low.y);
    if (map.extent < 1) return reject("empty circuit", count, map.points);
    map.rows = rows;
    map.segments = count;
    map.lastStart = rows[(count - 1) * kSegmentRowWords + 1];
    map.lastCount = -1;
    if (map.builds++ < 32)
        logf("track map: %d segments, %d points, %.1f x %.1f m", count, map.points,
             high.x - low.x, high.y - low.y);
    return true;
}

void disc(const GlFunctions& gl, Point p, float radius) {
    gl.begin(GL_TRIANGLE_FAN);
    gl.vertex2f(p.x, p.y);
    for (int i = 0; i <= 12; ++i) {
        float a = i * 0.52359878f;
        gl.vertex2f(p.x + radius * std::cos(a), p.y + radius * std::sin(a));
    }
    gl.end();
}
}  // namespace

void trackMapSample(const SceneParams* scene) {
    map.ready = false;
    // gpl_simFrameSetup publishes a packed scene. Verify the scene and list
    // identities before reading any of its entries. Other objects share this list.
    uintptr_t base = reinterpret_cast<uintptr_t>(scene);
    uintptr_t expected = rebase(0x00776169);
    if (!expected || base != expected) {
        reject("scene address", base, expected);
        return;
    }
    uintptr_t list = read<uintptr_t>(base + 89 * 4);
    int n = read<int>(base + 88 * 4);
    if (!list || list != rebase(0x00775910) || n < 0 || n > 512) {
        reject("object list or count", list, n);
        return;
    }
    int live = read<unsigned char>(base - 1);
    uintptr_t cars = rebase(live ? 0x006BF080 : 0x00790848);
    if (live > 1 || !cars) {
        reject("car array", cars, live);
        return;
    }
    int count = 0;
    auto rows = trackSegmentRows(count);
    if (!rows) {
        reject("segment table or count", 0, count);
        return;
    }
    if ((map.rows != rows || map.segments != count ||
         map.lastStart != rows[(count - 1) * kSegmentRowWords + 1]) && !build(rows, count))
        return;
    map.sampled = true;

    // The viewed car is separate at p[86]. Only accept exact render-record
    // addresses with the matching back-pointer written by gpl_carLatchRenderRecord.
    bool seen[20] = {};
    map.count = 0;
    for (int i = -1; i < n; ++i) {
        uintptr_t record = read<uintptr_t>(i < 0 ? base + 86 * 4 : list + i * 4);
        uintptr_t offset = record - cars - 0x4FC;
        if (offset >= 20 * 1544 || offset % 1544 || seen[offset / 1544]) continue;
        if (read<uintptr_t>(record + 8) != cars + offset) continue;
        Point p = read<Point>(record + 16);
        if (!(std::fabs(p.x - map.centre.x) < map.extent &&
              std::fabs(p.y - map.centre.y) < map.extent)) continue;
        seen[offset / 1544] = true;
        map.cars[map.count++] = {p, {read<float>(record + 56), read<float>(record + 68)}, i < 0};
    }
    map.ready = true;
    if (map.lastCount != map.count && map.reports < 40) {
        ++map.reports;
        map.lastCount = map.count;
        logf("track map: %s, %d cars including %d viewed, %d scene objects",
             live ? "live" : "replay", map.count, map.count && map.cars[0].viewed, n);
    }
}

bool trackMapReady() { return map.ready; }
void trackMapEndFrame() {
    if (!map.sampled) map.rows = nullptr;
    map.sampled = false;
    map.ready = false;
}

// Pixel coordinates, Y down. Use filled geometry for consistent widths across drivers.
void trackMapDraw(const GlFunctions& gl, int width, int height, int x, int y, int side) {
    if (!map.ready || side < 16) return;
    static int lastSide = 0;
    static int reports = 0;
    if (side != lastSide && reports < 12) {
        ++reports;
        lastSide = side;
        logf("track map: drawing %d px at %d,%d on %dx%d", side, x, y, width, height);
    }
    float scale = side * 0.87f / map.extent;
    float unit = std::fmax(1.0f, side / 180.0f);
    auto pixel = [&](Point p) {
        return Point{x + side * 0.5f + (p.x - map.centre.x) * scale,
                     y + side * 0.5f - (p.y - map.centre.y) * scale};
    };
    for (int pass = 0; pass < 2; ++pass) {
        float shade = pass ? 0.95f : 0.06f;
        gl.color4f(shade, shade, shade, 1);
        float half = unit * (pass ? 1.1f : 2.2f);
        gl.begin(GL_QUADS);
        Point a = pixel(map.path[0]);
        for (int i = 1; i < map.points; ++i) {
            Point b = pixel(map.path[i]);
            float dx = b.x - a.x, dy = b.y - a.y;
            float length = std::sqrt(dx * dx + dy * dy);
            if (length < 0.01f) continue;
            dx *= half / length;
            dy *= half / length;
            gl.vertex2f(a.x - dy - dx, a.y + dx - dy);
            gl.vertex2f(b.x - dy + dx, b.y + dx + dy);
            gl.vertex2f(b.x + dy + dx, b.y - dx + dy);
            gl.vertex2f(a.x + dy - dx, a.y - dx - dy);
            a = b;
        }
        gl.end();
    }
    gl.color4f(0.2f, 0.75f, 1, 1);
    disc(gl, pixel(map.path[0]), 3 * unit);
    for (int i = map.count - 1; i >= 0; --i) {
        Car car = map.cars[i];
        Point p = pixel(car.position);
        gl.color4f(0.04f, 0.04f, 0.04f, 1);
        disc(gl, p, (car.viewed ? 6 : 4) * unit);
        if (!car.viewed) {
            gl.color4f(1, 0.52f, 0.12f, 1);
            disc(gl, p, 3 * unit);
            continue;
        }
        gl.color4f(0.15f, 1, 0.45f, 1);
        disc(gl, p, 4.6f * unit);
        float dx = car.forward.x * unit, dy = -car.forward.y * unit;
        if (!(dx * dx + dy * dy <= 1.01f * unit * unit)) continue;
        gl.begin(GL_TRIANGLES);
        gl.vertex2f(p.x + 10 * dx, p.y + 10 * dy);
        gl.vertex2f(p.x - 4 * dy, p.y + 4 * dx);
        gl.vertex2f(p.x + 4 * dy, p.y - 4 * dx);
        gl.end();
    }
}
}  // namespace gplvr
