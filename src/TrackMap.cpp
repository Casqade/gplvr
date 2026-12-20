#include "TrackMap.h"

#include "DataRebase.h"
#include "GlInterop.h"
#include "Log.h"
#include "Pribluda.h"
#include "SegmentSearch.h"
#include "Stereo.h"

#include <chrono>
#include <cmath>
#include <cstring>

namespace gplvr {
namespace {

struct Point { float x, y; };
struct Standing {
    int position = 0;
    int lapsDown = 0;
    bool retired = false;
};
struct Car {
    Point position, forward;
    bool viewed, stopped;
    Standing standing;
};
struct Map {
    const float* rows = nullptr;
    int segments = 0;
    float lastStart = 0;
    Point path[16384];
    int points = 0;
    Point centre = {};
    float extent = 0;
    float diameter = 0;
    uintptr_t viewedRecord = 0;
    Point up = {0, 1};
    std::chrono::steady_clock::time_point headingTime{};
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

// GPL ranks the entire field at the timing line. Its lap deficit already
// accounts for drivers who have yet to cross the line after the leader.
void standings(Standing (&out)[20]) {
    uintptr_t index = rebase(0x005FCA50);
    uintptr_t types = rebase(0x005FCBD3);
    uintptr_t timing = rebase(0x00593150);
    uintptr_t published = rebase(0x00615AEC);
    if (!index || !types || !timing || !published || read<uintptr_t>(published) != timing) {
        reject("session timing object", timing, published ? read<uintptr_t>(published) : 0);
        return;
    }
    int session = read<int>(index);
    if (session < 0 || session >= 8 || read<short>(types + 8 * session) != 7) return;
    uintptr_t table = timing + 44 + 222 * session;
    int stamp = read<int>(table + 210);
    if (stamp != session) {
        if (stamp != -1) reject("standings session index", table, stamp);
        return;
    }
    Standing rows[20] = {};
    int count = 0;
    for (; count < 20; ++count) {
        uintptr_t row = table + count * 10;
        unsigned car = read<unsigned char>(row + 9);
        if (car == 255) break;
        if (car >= 20 || rows[car].position) {
            reject("standings car index", row, car);
            return;
        }
        unsigned flags = read<unsigned>(row + 4);
        int reason = (flags >> 20) & 63;
        rows[car] = {count + 1, int(flags & 1023), reason > 0 && reason < 30};
    }
    if (!count || read<int>(table + 210) != session || read<int>(index) != session) return;
    static int lastSession = -1, lastCount = -1, reports = 0;
    if ((session != lastSession || count != lastCount) && reports < 24) {
        ++reports;
        lastSession = session;
        lastCount = count;
        logf("track map: race session %d, %d ranked cars at %08X", session, count, unsigned(table));
    }
    std::memcpy(out, rows, sizeof(rows));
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
    map.viewedRecord = 0;
    float radiusSquared = 0;
    for (int i = 0; i < map.points; ++i) {
        float dx = map.path[i].x - map.centre.x, dy = map.path[i].y - map.centre.y;
        radiusSquared = std::fmax(radiusSquared, dx * dx + dy * dy);
    }
    map.diameter = 2 * std::sqrt(radiusSquared);
    map.rows = rows;
    map.segments = count;
    map.lastStart = rows[(count - 1) * kSegmentRowWords + 1];
    map.lastCount = -1;
    if (map.builds++ < 32)
        logf("track map: %d segments, %d points, %.1f x %.1f m", count, map.points,
             high.x - low.x, high.y - low.y);
    return true;
}

void updateHeading(uintptr_t record, Car car) {
    Point f = car.forward;
    float length = std::sqrt(f.x * f.x + f.y * f.y);
    if (!(length > 0.05f && length < 1.1f)) {
        if (map.viewedRecord != record) map.viewedRecord = 0;
        return;
    }
    f = {f.x / length, f.y / length};
    auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - map.headingTime).count();
    float dx = car.position.x - map.cars[0].position.x;
    float dy = car.position.y - map.cars[0].position.y;
    if (record == map.viewedRecord && dt < 0.25f && dx * dx + dy * dy < 2500 &&
        f.x * map.up.x + f.y * map.up.y > 0.5f) {
        float keep = std::exp(-dt / 0.065f);
        f.x += keep * (map.up.x - f.x);
        f.y += keep * (map.up.y - f.y);
        length = std::sqrt(f.x * f.x + f.y * f.y);
        f = {f.x / length, f.y / length};
    }
    map.up = f;
    map.headingTime = now;
    map.viewedRecord = record;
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

// Three by five pixel digits scale with the map and stay upright as it rotates.
void drawRank(const GlFunctions& gl, Point p, int rank, float dot) {
    static constexpr unsigned char digits[10][5] = {
        {7,5,5,5,7}, {2,6,2,2,7}, {7,1,7,4,7}, {7,1,7,1,7}, {5,5,7,1,1},
        {7,4,7,1,7}, {7,4,7,5,7}, {7,1,2,2,2}, {7,5,7,5,7}, {7,5,7,1,7}
    };
    int count = rank >= 10 ? 2 : 1;
    float left = p.x - (count * 2 - 0.5f) * dot;
    gl.color4f(0.04f, 0.04f, 0.04f, 1);
    gl.begin(GL_QUADS);
    for (int i = 0; i < count; ++i) {
        int digit = i + 1 == count ? rank % 10 : rank / 10;
        for (int row = 0; row < 5; ++row) {
            for (int col = 0; col < 3; ++col) {
                if (!(digits[digit][row] & (4 >> col))) continue;
                float x = left + (4 * i + col) * dot, y = p.y + (row - 2.5f) * dot;
                gl.vertex2f(x, y);
                gl.vertex2f(x + dot, y);
                gl.vertex2f(x + dot, y + dot);
                gl.vertex2f(x, y + dot);
            }
        }
    }
    gl.end();
}

void marker(const GlFunctions& gl, Point p, Point direction, float radius, float tip) {
    if (direction.x || direction.y) {
        float dx = direction.x * radius, dy = direction.y * radius;
        gl.begin(GL_TRIANGLES);
        gl.vertex2f(p.x + direction.x * tip, p.y + direction.y * tip);
        gl.vertex2f(p.x - dy, p.y + dx);
        gl.vertex2f(p.x + dy, p.y - dx);
        gl.end();
    }
    disc(gl, p, radius);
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
    Standing ranks[20] = {};
    if (live) standings(ranks);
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
        float speed = read<float>(record - 4);  // car + 0x4F8, metres per second
        Car car = {p, {read<float>(record + 56), read<float>(record + 68)}, i < 0,
                   live && speed >= 0 && speed < 0.5f, ranks[offset / 1544]};
        if (car.viewed) updateHeading(record, car);
        map.cars[map.count++] = car;
    }
    if (!map.count || !map.cars[0].viewed) map.viewedRecord = 0;
    static int lastRank = -1, lastGap = -1, rankReports = 0;
    Standing viewed = map.count && map.cars[0].viewed ? map.cars[0].standing : Standing{};
    if ((lastRank != viewed.position || lastGap != viewed.lapsDown) && rankReports < 40) {
        ++rankReports;
        lastRank = viewed.position;
        lastGap = viewed.lapsDown;
        logf("track map: viewed race position %d (0 unavailable), %d laps down",
             lastRank, lastGap);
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
    static int lastZoom = -1, lastOrientation = -1;
    static int reports = 0;
    if ((side != lastSide || lastZoom != g_mapZoom || lastOrientation != g_mapOrientation) &&
        reports < 40) {
        ++reports;
        lastSide = side;
        lastZoom = g_mapZoom;
        lastOrientation = g_mapOrientation;
        logf("track map: drawing %d px at %d,%d on %dx%d, orientation=%d zoom=%d",
             side, x, y, width, height, lastOrientation, lastZoom);
    }
    bool heading = g_mapOrientation && map.viewedRecord;
    bool local = g_mapZoom && map.count && map.cars[0].viewed;
    Point centre = local ? map.cars[0].position : map.centre;
    Point up = heading ? map.up : Point{0, 1};
    float scale = local ? float(side) / g_mapZoom :
                          side * 0.87f / (heading ? map.diameter : map.extent);
    float anchorY = y + side * (local && heading ? 0.75f : 0.5f);
    // The square viewport clips both the road and partially visible markers.
    gl.viewport(x, height - y - side, side, side);
    gl.matrixMode(GL_PROJECTION);
    gl.loadIdentity();
    gl.ortho(x, x + side, y + side, y, -1, 1);
    gl.matrixMode(GL_MODELVIEW);
    float unit = std::fmax(1.0f, side / 180.0f);
    auto pixel = [&](Point p) {
        float dx = p.x - centre.x, dy = p.y - centre.y;
        return Point{x + side * 0.5f + (dx * up.y - dy * up.x) * scale,
                     anchorY - (dx * up.x + dy * up.y) * scale};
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
    gl.color4f(0.1f, 0.9f, 1, 1);
    disc(gl, pixel(map.path[0]), 3 * unit);
    Standing reference = map.count && map.cars[0].viewed ? map.cars[0].standing : Standing{};
    for (int i = map.count - 1; i >= 0; --i) {
        Car car = map.cars[i];
        Point p = pixel(car.position);
        bool label = g_mapPositions && car.standing.position;
        float radius = (label ? 6.0f : car.viewed ? 4.6f : 3.0f) * unit;
        float tip = radius + (car.viewed ? 6 : 5) * unit;
        float margin = tip + 2 * unit;
        if (p.x < x - margin || p.x > x + side + margin ||
            p.y < y - margin || p.y > y + side + margin) continue;
        Point f = car.forward, direction = {};
        float length = std::sqrt(f.x * f.x + f.y * f.y);
        if (heading && car.viewed) direction = {0, -1};
        else if (length > 0.05f && length < 1.1f)
            direction = {(f.x * up.y - f.y * up.x) / length,
                         -(f.x * up.x + f.y * up.y) / length};
        gl.color4f(0.04f, 0.04f, 0.04f, 1);
        marker(gl, p, direction, radius + unit, tip + 2 * unit);
        bool ranked = reference.position && car.standing.position;
        if (car.viewed) gl.color4f(0.15f, 1, 0.45f, 1);
        else if (car.stopped || car.standing.retired) gl.color4f(0.7f, 0.7f, 0.7f, 1);
        else if (ranked && car.standing.lapsDown > reference.lapsDown)
            gl.color4f(0.25f, 0.55f, 1, 1);
        else if (ranked && car.standing.lapsDown < reference.lapsDown)
            gl.color4f(1, 0.25f, 0.23f, 1);
        else gl.color4f(1, 0.52f, 0.12f, 1);
        marker(gl, p, direction, radius, tip);
        if (label) drawRank(gl, p, car.standing.position, 1.2f * unit);
    }
    gl.matrixMode(GL_PROJECTION);
    gl.loadIdentity();
    gl.ortho(0, width, height, 0, -1, 1);
    gl.matrixMode(GL_MODELVIEW);
    gl.viewport(0, 0, width, height);
}
}  // namespace gplvr
