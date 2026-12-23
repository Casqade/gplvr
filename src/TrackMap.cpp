#include "TrackMap.h"
#include "Proximity.h"

#include "CodeProbe.h"
#include "DataRebase.h"
#include "GlInterop.h"
#include "HudOverlay.h"
#include "Log.h"
#include "Pe.h"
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
    int laps = -1;
    bool retired = false;
};
struct Car {
    Point position, forward;
    bool viewed, stopped;
    Standing standing;
    float distance, lateral;
    uintptr_t body;
    int slot;
};
struct Hazard {
    Point point;
    bool incident;
};
struct Motion {
    bool valid = false, spin = false, wrongWay = false;
    float along = 0;
};
constexpr int kPosts = 127;
struct Landmark { Point position, forward; };
struct PitLane {
    Landmark path[257];
    int steps = 0;
    float start = 0, end = 0, offset = 0;
};
struct Progress {
    int laps = -1;
    float distance = 0;
    std::chrono::steady_clock::time_point sampled{}, mismatch{};
};
struct GapSample {
    std::chrono::steady_clock::time_point time{};
    float viewed = 0, other = 0;
};
struct Approach {
    GapSample samples[6];
    int count = 0, next = 0;
    bool closing = false;
    float seconds = 0;
};
struct Recovery {
    Approach traffic[20];
    uintptr_t record = 0;
    int session = -1;
    bool eligible = false, active = false, pit = false;
    std::chrono::steady_clock::time_point pitExitUntil{};
    float slowTime = 0, movingTime = 0, centreWeight = 0, extraSpan = 0;
    std::chrono::steady_clock::time_point sampled{};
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
    float adaptiveSpan = 300;
    Recovery recovery;
    std::chrono::steady_clock::time_point headingTime{};
    Car cars[20];
    int count = 0;
    float length = 0;
    float splitLength = 0;
    Landmark sectors[4];
    bool sectorsReady = false;
    PitLane lanes[32];
    Progress progress[20];
    int laneCount = 0;
    Hazard hazards[kPosts + 20];
    int hazardsCount = 0;
    bool ready = false;
    bool replay = false;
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

// gplc67's session accessor (458220) selects one of four timing blocks.
// Check the dimensions and embedded array pointers set by 402D40 / 45B070.
void readLaps(uintptr_t timing, int session, Standing (&out)[20]) {
    if (session >= 4) {
        reject("lap timing session", timing, session);
        return;
    }
    uintptr_t block = timing + 2052 + 11128 * session;
    uintptr_t stamps = block + 56;
    uintptr_t counters = read<uintptr_t>(block + 16);
    if (read<int>(block) != 20 || read<int>(block + 4) != 128 ||
        read<int>(block + 8) != 7 || read<uintptr_t>(block + 12) != stamps ||
        counters != stamps + 20 * 128 * 4 || read<uintptr_t>(block + 20) != counters + 320) {
        reject("lap timing block", block, counters);
        return;
    }
    for (int i = 0; i < 20; ++i) {
        int laps = read<int>(counters + 16 * i);
        if (laps >= 0 && laps < 128) out[i].laps = laps;
    }
}

// The render record and timing table are sampled separately. Carry a crossing
// through a short disagreement in either direction, then trust GPL's score.
void alignCrossing(int index, Car& car, std::chrono::steady_clock::time_point now) {
    auto& last = map.progress[index];
    int& laps = car.standing.laps;
    float d = car.distance, length = map.length;
    if (laps < 0 || !(length > 100 && d >= 0 && d <= length)) {
        last = {};
        return;
    }
    bool adjusting = false;
    if (last.laps >= 0 && now - last.sampled < std::chrono::milliseconds(500)) {
        float diff = d - last.distance;
        int wrap = diff < -length / 2 ? 1 : diff > length / 2 ? -1 : 0;
        int expected = last.laps + wrap;
        float window = std::fmin(300.0f, length * 0.2f);
        if (expected >= 0 && std::abs(expected - laps) == 1 &&
            std::fabs(diff + wrap * length) < 100 && (d < window || d > length - window)) {
            if (last.mismatch == std::chrono::steady_clock::time_point{}) {
                last.mismatch = now;
                static int reports = 0;
                if (reports < 48) {
                    ++reports;
                    logf("track map: car %d crossing %.1f -> %.1f m, timing %d, continuous %d",
                         index, last.distance, d, laps, expected);
                }
            }
            adjusting = now - last.mismatch < std::chrono::seconds(2);
            if (adjusting) laps = expected;
        }
    }
    if (!adjusting) last.mismatch = {};
    last.sampled = now;
    last.distance = d;
    last.laps = laps;
}

// Round the signed race distance to the nearest lap. Two nearby cars
// straddling the line have opposite lap and distance deltas that cancel.
int relativeLaps(const Car& car, const Car& viewed) {
    if (!viewed.viewed || viewed.standing.laps < 0 || car.standing.laps < 0 ||
        !(map.length > 100 && map.length < 200000 &&
          car.distance >= 0 && car.distance <= map.length &&
          viewed.distance >= 0 && viewed.distance <= map.length)) return 0;
    return static_cast<int>(std::round(car.standing.laps - viewed.standing.laps +
                                      (car.distance - viewed.distance) / map.length));
}

void standings(Standing (&out)[20], int& sessionKey) {
    uintptr_t index = rebase(0x005FCA50);
    uintptr_t types = rebase(0x005FCBD3);
    uintptr_t timing = rebase(0x00593150);
    uintptr_t published = rebase(0x00615AEC);
    if (!index || !types || !timing || !published || read<uintptr_t>(published) != timing) {
        reject("session timing object", timing, published ? read<uintptr_t>(published) : 0);
        return;
    }
    int session = read<int>(index);
    if (session < 0 || session >= 8) return;
    int type = read<short>(types + 8 * session);
    sessionKey = session * 65536 + static_cast<unsigned short>(type);
    if (type != 7) return;
    readLaps(timing, session, out);
    if (read<int>(index) != session) {
        for (auto& row : out) row.laps = -1;
        return;
    }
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
        rows[car] = {count + 1, out[car].laps, reason > 0 && reason < 30};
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

// Pribluda's session hook takes its sector distances from gpl_trackLengthGet.
// Keep the segment-derived length for geometry, lap gaps and pit bounds.
float sectorLength(float geometry) {
    static constexpr CodeProbe getter = {
        0x00464170, "gpl_trackLengthGet", "D9 05 ?? ?? ?? ?? C3", 2, 0x006AFB04, 0
    };
    uintptr_t address = 0;
    char why[256] = {};
    if (codeProbeRead(getter, address, why, sizeof(why)) && address) {
        float length = read<float>(address);
        if (length > 100 && length < 200000 && std::fabs(length - geometry) <= 1.0f) {
            if (map.builds < 32)
                logf("track map: GPL length %.3f m (geometry %.3f), Pribluda splits %.3f %.3f %.3f m",
                     length, geometry, length * 0.25, length * 0.5, length * 0.75);
            return length;
        }
        if (map.builds < 32)
            logf("track map: GPL length %.3f m disagrees with geometry, using %.3f m for splits",
                 length, geometry);
    } else if (map.builds < 32) {
        logf("track map: %s, using geometry %.3f m for splits", why, geometry);
    }
    return geometry;
}

// gpl_trackSegmentsBuild and gpl_trackToWorld. A straight stores its start and
// left normal. An arc stores its centre, unit radial vector, radius and signed sweep.
bool build(const float* rows, int count) {
    for (auto& p : map.progress) p = {};
    for (auto& lane : map.lanes) lane.steps = 0;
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
    auto last = rows + (count - 1) * kSegmentRowWords;
    map.length = last[3] > 0 ? map.lastStart + last[4] / last[3] : 0;
    map.splitLength = sectorLength(map.length);
    map.lastCount = -1;
    if (map.builds++ < 32)
        logf("track map: %d segments, %d points, %.1f x %.1f m", count, map.points,
             high.x - low.x, high.y - low.y);
    return true;
}

bool writableSpan(uintptr_t address, size_t size) {
    static ModuleImage image;
    if (!image.base && !getModuleImage(GetModuleHandleA(nullptr), image)) return false;
    for (auto& section : image.sections) {
        uintptr_t end = reinterpret_cast<uintptr_t>(section.end);
        if (section.writable && address >= reinterpret_cast<uintptr_t>(section.begin) &&
            address < end && size <= end - address) return true;
    }
    return false;
}

// Match GPL's pit rectangles, including a lane that spans the timing line.
bool inPits(const Car& car, uintptr_t pits, int count) {
    for (int i = 0; i < count; ++i) {
        uintptr_t r = pits + 19 + 471 * i;
        float start = read<float>(r), end = read<float>(r + 4);
        bool inside = read<unsigned char>(r - 1) == 1
            ? car.distance > start || car.distance < end
            : car.distance > start && car.distance < end;
        if (inside && car.lateral > read<float>(r + 8) && car.lateral < read<float>(r + 12))
            return true;
    }
    return false;
}

// Evaluate the same centreline as build(), at an exact distance along the lap.
bool trackPoint(float distance, Point& p, Point& tangent) {
    int segment = segmentForDlong(distance);
    if (segment < 0 || segment >= map.segments) return false;
    auto r = map.rows + segment * kSegmentRowWords;
    float t = (distance - r[1]) * r[3] / r[4];
    if (!(t >= 0 && t <= 1)) return false;
    if (read<int>(reinterpret_cast<uintptr_t>(r)) == 1) {
        tangent = {r[14], -r[13]};
        p = {r[9] + tangent.x * r[2] * t, r[10] + tangent.y * r[2] * t};
    } else {
        float c = std::cos(r[16] * t), s = std::sin(r[16] * t);
        float x = c * r[11] - s * r[12], y = s * r[11] + c * r[12];
        p = {r[9] + r[13] * x, r[10] + r[13] * y};
        tangent = r[16] * r[13] < 0 ? Point{y, -x} : Point{-y, x};
    }
    return true;
}

bool landmark(float distance, Landmark& mark) {
    if (!trackPoint(distance, mark.position, mark.forward)) return false;
    float norm = std::sqrt(mark.forward.x * mark.forward.x + mark.forward.y * mark.forward.y);
    if (!(norm > 0.001f && norm < 200000)) return false;
    mark.forward.x /= norm;
    mark.forward.y /= norm;
    return true;
}

void sampleLandmarks() {
    map.laneCount = 0;
    map.sectorsReady = map.length > 100 && map.length < 200000;
    for (int i = 0; map.sectorsReady && i < 4; ++i)
        map.sectorsReady = landmark(map.splitLength * (i * 0.25f), map.sectors[i]);
    uintptr_t pits = rebase(0x006C6C20);
    int count = pits && writableSpan(pits, 4) ? read<int>(pits) : -1;
    if (map.sectorsReady && count > 0 && count <= 32 && writableSpan(pits, 471 * count)) {
        for (int i = 0; i < count; ++i) {
            uintptr_t r = pits + 19 + 471 * i;
            float start = read<float>(r), end = read<float>(r + 4);
            float right = read<float>(r + 8), left = read<float>(r + 12);
            if (!(start >= 0 && start < map.length && end >= 0 && end <= map.length &&
                  start != end && right < left && right > -200 && left < 200)) continue;
            auto& lane = map.lanes[map.laneCount];
            if (!lane.steps || start != lane.start || end != lane.end) {
                float span = end - start;
                if (span < 0) span += map.length;
                if (!(span > 0 && span < map.length)) continue;
                lane.start = start;
                lane.end = end;
                lane.steps = static_cast<int>(std::fmin(256.0f, std::ceil(span / 5.0f)));
                for (int j = 0; j <= lane.steps; ++j) {
                    float d = j == lane.steps ? end : start + span * j / lane.steps;
                    if (d >= map.length) d -= map.length;
                    if (!landmark(d, lane.path[j])) {
                        lane.steps = 0;
                        break;
                    }
                }
                if (!lane.steps) continue;
            }
            lane.offset = (right + left) * 0.5f;
            ++map.laneCount;
        }
    }
    static int previous = -1, reports = 0;
    int state = map.sectorsReady ? map.laneCount : -2;
    if (previous != state && reports < 32) {
        previous = state;
        ++reports;
        logf("track map: %.1f m, %d quarter-lap markers including finish, %d/%d pit lanes",
             map.length, map.sectorsReady ? 4 : 0, map.laneCount, count);
    }
}

Motion carMotion(const Car& car) {
    if (!writableSpan(car.body, 76)) {
        reject("live car body", car.body, 76);
        return {};
    }
    float along = read<float>(car.body + 68), across = read<float>(car.body + 72);
    float gap = std::fabs(read<float>(car.body + 60) - car.distance);
    if (!(std::fabs(along) < 200 && std::fabs(across) < 200 &&
          (gap < 30 || std::fabs(gap - map.length) < 30))) return {};
    Point p, tangent;
    bool spin = false;
    float facingLength = car.forward.x * car.forward.x + car.forward.y * car.forward.y;
    if (facingLength > 0.5f && facingLength < 1.1f &&
        std::fabs(across) > 6 && std::fabs(across) > std::fabs(along) &&
        trackPoint(car.distance, p, tangent)) {
        float facing = car.forward.x * tangent.x + car.forward.y * tangent.y;
        spin = std::fabs(facing) < 0.5f;
    }
    return {true, spin, along < -4.47f, along};
}

// The client publishes 127 pointers to consecutive 69-byte marshal objects.
// The scene's packed copy has room for only the first 55 flag words.
void sampleHazards(Motion (&motion)[20]) {
    uintptr_t published = rebase(0x00615B04);
    uintptr_t posts = published ? read<uintptr_t>(published) : 0;
    uintptr_t pits = rebase(0x006C6C20);
    int lanes = pits ? read<int>(pits) : -1;
    if (!(map.length > 100 && map.length < 200000) || lanes < 0 || lanes > 32 ||
        !writableSpan(posts, kPosts * 4)) {
        reject("marshal table or pit count", posts, lanes);
        return;
    }
    uintptr_t first = read<uintptr_t>(posts);
    if (!writableSpan(first, kPosts * 69)) {
        reject("marshal client records", first, posts);
        return;
    }
    int independent = 0;
    for (int i = 0; i < map.count; ++i) {
        auto& car = map.cars[i];
        if (inPits(car, pits, lanes)) {
            motion[i] = {};
            continue;
        }
        if (!car.viewed && (motion[i].spin || motion[i].wrongWay))
            map.hazards[independent++] = {car.position, true};
    }
    int used = independent, active = 0, red = 0, white = 0, fallback = 0;
    for (int i = 0; i < kPosts; ++i) {
        uintptr_t post = read<uintptr_t>(posts + i * 4);
        if (post != first + 69 * i || read<int>(post + 36) != i) {
            reject("marshal slot", post, i);
            return;
        }
        if (read<int>(post + 40) != 2) continue;
        ++active;
        unsigned flags = read<unsigned short>(post + 44);
        bool incident = (flags & 0x108) != 0;
        if (!incident && !(flags & 2)) continue;
        if (incident) ++red;
        else ++white;
        float start = read<float>(post + 46), end = read<float>(post + 50);
        if (!(start >= 0 && start <= map.length && end >= 0 && end <= map.length)) {
            reject("marshal bounds", post, i);
            continue;
        }
        int best = -1;
        float slowest = 1e6f, second = 1e6f;
        bool alreadyMarked = false;
        for (int j = 0; j < map.count; ++j) {
            auto& car = map.cars[j];
            float d = car.distance;
            if (!motion[j].valid || !(start < end ? d > start && d <= end : d > start || d <= end))
                continue;
            if (motion[j].wrongWay || motion[j].spin) {
                alreadyMarked = true;
                continue;
            }
            float speed = motion[j].along;
            if (incident ? speed >= 4.47f : speed < 4.47f) continue;
            if (speed < slowest) {
                second = slowest;
                slowest = speed;
                best = j;
            } else if (speed < second) second = speed;
        }
        if (incident && alreadyMarked) continue;
        // A flag identifies a section. Avoid assigning it to one of several
        // similarly slow cars, or to a fast car left there after a hazard moved.
        if (best >= 0 && second - slowest > 3 && (incident || slowest < 25)) {
            if (!map.cars[best].viewed) map.hazards[used++] = {map.cars[best].position, incident};
        } else {
            float middle = (start + end + (end <= start ? map.length : 0)) * 0.5f;
            if (middle >= map.length) middle -= map.length;
            Point p, tangent;
            if (trackPoint(middle, p, tangent)) {
                map.hazards[used++] = {p, incident};
                ++fallback;
            }
        }
    }
    map.hazardsCount = used;
    static int64_t last = -1;
    static int reports = 0;
    int64_t state = active | (red << 7) | (white << 14) | (independent << 21) |
                    (int64_t(fallback) << 26) | (int64_t(used) << 33);
    if (last != state && reports < 60) {
        ++reports;
        last = state;
        logf("track map: %d marshal sections, %d yellow flags, %d white flags, "
             "%d spins/wrong way, %d warnings (%d section markers)",
             active, red, white, independent, used, fallback);
    }
}

float localSpan() {
    return g_mapZoom == kMapAdaptiveZoom ? map.adaptiveSpan : float(g_mapZoom);
}

// Signed travel over a short interval, including a crossing of the timing line.
float trackTravel(float from, float to) {
    float delta = to - from;
    if (delta > map.length * 0.5f) delta -= map.length;
    if (delta < -map.length * 0.5f) delta += map.length;
    return delta;
}

void sampleApproach(Approach& a, float viewed, float other,
                    std::chrono::steady_clock::time_point now) {
    // Six samples about 100 ms apart smooth stepped network updates.
    // Allow a short burst of catch-up but discard jumps and stale history.
    if (a.count) {
        const GapSample& last = a.samples[(a.next + 5) % 6];
        float dt = std::chrono::duration<float>(now - last.time).count();
        float limit = 120 * dt + 15;
        if (dt > 0.35f || std::fabs(trackTravel(last.viewed, viewed)) > limit ||
            std::fabs(trackTravel(last.other, other)) > limit) {
            a = Approach{};
        } else if (dt < 0.09f) return;
    }
    a.samples[a.next] = {now, viewed, other};
    a.next = (a.next + 1) % 6;
    if (a.count < 6) ++a.count;
    if (a.count < 6) return;

    const GapSample& first = a.samples[a.next];
    float elapsed = std::chrono::duration<float>(now - first.time).count();
    float advance = trackTravel(first.other, other);
    float gain = advance - trackTravel(first.viewed, viewed);
    float gap = viewed - other;
    if (gap < 0) gap += map.length;
    a.seconds = advance > 0 && gain > 0 ? gap * elapsed / gain : 0;
    if (gap > 750 || gap > map.length * 0.5f) a.seconds = 0;
}

// Search along the circuit, then fit the markers in world space. A hairpin
// can put cars hundreds of metres apart on the road next to each other.
float trafficSpan(const Car& car, float& nearestSeconds) {
    if (!(car.distance >= 0 && car.distance <= map.length)) return 0;
    float behind = std::fmin(750.0f, map.length * 0.5f);
    bool heading = g_mapOrientation && map.viewedRecord;
    Point up = heading ? map.up : Point{0, 1};
    float span = localSpan();
    float extent = 0;
    bool outside = false;
    for (int i = 1; i < map.count; ++i) {
        const Car& other = map.cars[i];
        if (other.standing.retired ||
            !(other.distance >= 0 && other.distance <= map.length)) continue;
        float gap = car.distance - other.distance;
        if (gap < 0) gap += map.length;
        if (gap > behind) continue;
        Approach& a = map.recovery.traffic[other.slot];
        a.closing = a.seconds > 0 && a.seconds < (a.closing ? 25.0f : 20.0f);
        if (!a.closing) continue;
        if (!nearestSeconds || a.seconds < nearestSeconds) nearestSeconds = a.seconds;
        float dx = other.position.x - car.position.x;
        float dy = other.position.y - car.position.y;
        float across = std::fabs(dx * up.y - dy * up.x);
        float along = dx * up.x + dy * up.y;
        // Always compare with the ordinary view, including its rear quarter.
        // Leave room for the marker at each edge.
        if (across > 0.45f * span || along < -(heading ? 0.20f : 0.45f) * span ||
            along > (heading ? 0.70f : 0.45f) * span) outside = true;
        extent = std::fmax(extent, std::fmax(across, std::fabs(along)));
    }
    return outside ? extent * 2.25f : 0;
}

void updateRecovery(uintptr_t record, int session, float speed, bool spin, bool live,
                    std::chrono::steady_clock::time_point now) {
    const Car& car = map.cars[0];
    Recovery& r = map.recovery;
    float dt = std::chrono::duration<float>(now - r.sampled).count();
    // A reposition can break heading continuity while the same driver is
    // still recovering. Keep the view through brief gaps in scene samples.
    if (record != r.record || dt > 3 || (session >= 0 && session != r.session)) {
        r = Recovery{};
        r.record = record;
        dt = 0;
    }
    if (session >= 0) r.session = session;
    r.sampled = now;
    if (dt >= 0.25f) dt = 0;
    bool local = live && g_mapZoom != kMapFullZoom;
    // Gather history before a spin or stop. The scene list can change order.
    if (local && car.distance >= 0 && car.distance <= map.length) {
        for (int i = 1; i < map.count; ++i) {
            const Car& other = map.cars[i];
            if (other.standing.retired || !(other.distance >= 0 && other.distance <= map.length)) continue;
            sampleApproach(r.traffic[other.slot], car.distance, other.distance, now);
        }
    }
    uintptr_t pits = rebase(0x006C6C20);
    int lanes = local && pits && writableSpan(pits, 4) ? read<int>(pits) : 0;
    bool pit = lanes > 0 && lanes <= 32 && writableSpan(pits, lanes * 471) &&
               inPits(car, pits, lanes);
    // Continue checking for traffic during the merge, even at racing speed.
    if (!local || pit) r.pitExitUntil = {};
    else if (r.pit) r.pitExitUntil = now + std::chrono::seconds(3);
    bool merging = now < r.pitExitUntil;
    bool wasRecovering = r.active;
    if (!local || pit) {
        r.slowTime = r.movingTime = 0;
        r.eligible = false;
    } else {
        r.slowTime = speed >= 0 && speed < 20 / 3.6f ? r.slowTime + dt : 0;
        if (spin) r.eligible = true;
        r.movingTime = r.eligible && !spin && speed > 50 / 3.6f ? r.movingTime + dt : 0;
        if (r.movingTime >= 2) r.eligible = false;
    }
    float nearestSeconds = 0;
    bool recovery = r.eligible || r.slowTime >= 0.5f;
    float needed = pit || merging || recovery ? trafficSpan(car, nearestSeconds) : 0;
    r.active = needed > 0;
    if (!r.active)
        for (auto& approach : r.traffic) approach.closing = false;
    if (r.active && recovery) r.eligible = true;
    bool centre = r.active;
    float extra = std::fmax(0.0f, needed - localSpan());
    // Reach 95% of the change in 0.5 s for centring, 0.8 s for
    // widening and 1.2 s for the return to the selected view.
    float anchor = centre ? 1.0f : 0.0f;
    r.centreWeight = anchor + (r.centreWeight - anchor) * std::exp(-3 * dt / (centre ? 0.5f : 1.2f));
    r.extraSpan = extra + (r.extraSpan - extra) * std::exp(-3 * dt / (extra > r.extraSpan ? 0.8f : 1.2f));
    if (!local) r.centreWeight = r.extraSpan = 0;
    static int reports = 0;
    bool mergeEnded = !merging && r.pitExitUntil != std::chrono::steady_clock::time_point{};
    if (mergeEnded) r.pitExitUntil = {};
    if ((wasRecovering != r.active || pit != r.pit || mergeEnded) && reports < 60) {
        ++reports;
        logf("track map: recovery=%d pits=%d merging=%d speed=%.1f km/h zoom=%d traffic span=%.0f m TTC=%.1f s (0 unavailable)",
             r.active, pit, merging, speed * 3.6f, mapZoomIniValue(g_mapZoom), needed, nearestSeconds);
    }
    r.pit = pit;
}

void updateMapView(uintptr_t record, Car car, float speed) {
    auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - map.headingTime).count();
    float dx = car.position.x - map.cars[0].position.x;
    float dy = car.position.y - map.cars[0].position.y;
    bool continuous = record == map.viewedRecord && dt < 0.25f && dx * dx + dy * dy < 2500;
    // Smooth once per scene so both eyes use the same span. Keep more
    // of the approach in view during braking than during acceleration.
    float target = 300 + 16 * std::fmin(75.0f, std::fmax(0.0f, speed));
    float tau = target > map.adaptiveSpan ? 0.4f : 1.2f;
    map.adaptiveSpan = record == map.recovery.record && dt < 3
        ? target + (map.adaptiveSpan - target) * std::exp(-dt / tau) : target;
    Point f = car.forward;
    float length = std::sqrt(f.x * f.x + f.y * f.y);
    if (!(length > 0.05f && length < 1.1f)) {
        if (map.viewedRecord != record) map.viewedRecord = 0;
        return;
    }
    f = {f.x / length, f.y / length};
    if (continuous && f.x * map.up.x + f.y * map.up.y > 0.5f) {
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

void warning(const GlFunctions& gl, Point p, float unit, bool incident) {
    gl.color4f(1, incident ? 0.16f : 0.88f, 0.06f, 1);
    gl.begin(GL_TRIANGLE_STRIP);
    for (int i = 0; i <= 32; ++i) {
        float angle = i * (6.2831853f / 32);
        float dx = std::cos(angle) * unit, dy = std::sin(angle) * unit;
        gl.vertex2f(p.x + 5.8f * dx, p.y + 5.8f * dy);
        gl.vertex2f(p.x + 7.0f * dx, p.y + 7.0f * dy);
    }
    gl.end();
    gl.begin(GL_QUADS);
    gl.vertex2f(p.x - 1.6f * unit, p.y - 4.5f * unit);
    gl.vertex2f(p.x + 1.6f * unit, p.y - 4.5f * unit);
    gl.vertex2f(p.x + unit, p.y + 1.3f * unit);
    gl.vertex2f(p.x - unit, p.y + 1.3f * unit);
    gl.end();
    disc(gl, {p.x, p.y + 3.6f * unit}, 1.25f * unit);
}
}  // namespace

void sampleSceneCars(const SceneParams* scene, bool showMap, bool arrows, bool radar) {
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
    // The viewed car is separate at p[86]. Accept each slot once, with
    // the back-pointer written by gpl_carLatchRenderRecord.
    SceneCar records[20];
    int total = 0;
    bool seen[20] = {};
    for (int i = -1; i < n; ++i) {
        uintptr_t record = read<uintptr_t>(i < 0 ? base + 86 * 4 : list + i * 4);
        uintptr_t offset = record - cars - 0x4FC;
        if (offset >= 20 * 1544 || offset % 1544 || seen[offset / 1544]) continue;
        if (read<uintptr_t>(record + 8) != cars + offset) continue;
        seen[offset / 1544] = true;
        records[total++] = {record, static_cast<int>(offset / 1544), i < 0};
    }
    if ((arrows || radar) && live && total && records[0].viewed)
        proximitySample(records, total, arrows);
    if (!showMap) return;
    int count = 0;
    auto rows = trackSegmentRows(count);
    if (!rows) {
        reject("segment table or count", 0, count);
        return;
    }
    if ((map.rows != rows || map.segments != count ||
         map.lastStart != rows[(count - 1) * kSegmentRowWords + 1]) && !build(rows, count))
        return;
    sampleLandmarks();
    map.sampled = true;

    Standing ranks[20] = {};
    int session = -1;
    if (live && g_mapOpponents) standings(ranks, session);
    uintptr_t viewedRecord = 0;
    float viewedSpeed = 0;
    auto now = std::chrono::steady_clock::now();
    map.count = 0;
    for (int i = 0; i < total; ++i) {
        if (!g_mapOpponents && !records[i].viewed) continue;
        uintptr_t record = records[i].record;
        int slot = records[i].slot;
        Point p = read<Point>(record + 16);
        if (!(std::fabs(p.x - map.centre.x) < map.extent &&
              std::fabs(p.y - map.centre.y) < map.extent)) continue;
        float speed = read<float>(record - 4);  // car + 0x4F8, metres per second
        Car car = {p, {read<float>(record + 56), read<float>(record + 68)}, records[i].viewed,
                   live && speed >= 0 && speed < 0.5f, ranks[slot],
                   read<float>(record + 12), read<float>(record + 36),
                   live ? read<uintptr_t>(cars + slot * 1544 + 780) : 0, slot};
        alignCrossing(slot, car, now);
        if (car.viewed) {
            viewedRecord = record;
            viewedSpeed = speed;
            updateMapView(record, car, speed);
        }
        map.cars[map.count++] = car;
    }
    Motion motion[20] = {};
    if (live && g_mapOpponents) {
        for (int i = 0; i < map.count; ++i) {
            const Car& car = map.cars[i];
            if (car.distance >= 0 && car.distance <= map.length) motion[i] = carMotion(car);
        }
    }
    if (!viewedRecord) map.viewedRecord = 0;
    if (!live || !g_mapOpponents) {
        map.recovery = Recovery{};
        // Adaptive zoom uses the previous car identity for speed smoothing.
        map.recovery.record = viewedRecord;
    } else if (viewedRecord) {
        updateRecovery(viewedRecord, session, viewedSpeed, motion[0].spin, live != 0, now);
    }
    map.hazardsCount = 0;
    if (live && g_mapOpponents) sampleHazards(motion);
    static int lastRank = -1, lastLaps = -1, rankReports = 0;
    Standing viewed = map.count && map.cars[0].viewed ? map.cars[0].standing : Standing{};
    if ((lastRank != viewed.position || lastLaps != viewed.laps) && rankReports < 40) {
        ++rankReports;
        lastRank = viewed.position;
        lastLaps = viewed.laps;
        logf("track map: viewed race position %d (0 unavailable), completed laps %d (-1 unavailable)",
             lastRank, lastLaps);
    }
    map.ready = true;
    bool changedScene = map.replay != !live;
    map.replay = !live;
    if ((changedScene || map.lastCount != map.count) && map.reports < 40) {
        ++map.reports;
        map.lastCount = map.count;
        logf("track map: %s, %d cars including %d viewed, %d scene objects",
             live ? "live" : "replay", map.count, map.count && map.cars[0].viewed, n);
    }
}

bool trackMapReady() { return map.ready; }
bool trackMapReplayReady() { return map.ready && map.replay; }
void trackMapEndFrame() {
    if (!map.sampled) map.rows = nullptr;
    map.sampled = false;
    map.ready = false;
}

// Pixel coordinates, Y down. Use filled geometry for consistent widths across drivers.
void trackMapDrawPanel(const GlFunctions& gl, int width, int height) {
    if (!hudGlUsable(gl)) return;
    int x, y, side;
    pribludaMapBox(width, height, x, y, side);
    hudProjection(gl, width, height);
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
             side, x, y, width, height, lastOrientation, mapZoomIniValue(lastZoom));
    }
    bool heading = g_mapOrientation && map.viewedRecord;
    float span = localSpan() + map.recovery.extraSpan;
    bool local = g_mapZoom != kMapFullZoom && map.count && map.cars[0].viewed;
    Point centre = local ? map.cars[0].position : map.centre;
    Point up = heading ? map.up : Point{0, 1};
    float scale = local ? float(side) / span :
                          side * 0.87f / (heading ? map.diameter : map.extent);
    float anchorY = y + side * (local && heading ? 0.75f - 0.25f * map.recovery.centreWeight : 0.5f);
    // The square viewport clips both the road and partially visible markers.
    gl.viewport(x, height - y - side, side, side);
    gl.matrixMode(GL_PROJECTION);
    gl.loadIdentity();
    gl.ortho(x, x + side, y + side, y, -1, 1);
    gl.matrixMode(GL_MODELVIEW);
    float background = pribludaMapBackground();
    if (background > 0) {
        gl.enable(GL_BLEND);
        gl.blendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        gl.color4f(0, 0, 0, background);
        gl.begin(GL_QUADS);
        gl.vertex2f(x, y);
        gl.vertex2f(x + side, y);
        gl.vertex2f(x + side, y + side);
        gl.vertex2f(x, y + side);
        gl.end();
        gl.disable(GL_BLEND);
    }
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
    // Keep the symbols aligned to the road as the heading-up map rotates.
    auto frame = [&](Landmark mark) {
        Point p = pixel(mark.position);
        Point f = {(mark.forward.x * up.y - mark.forward.y * up.x) * unit,
                   -(mark.forward.x * up.x + mark.forward.y * up.y) * unit};
        return [p, f](float along, float left) {
            return Point{p.x + along * f.x + left * f.y, p.y + along * f.y - left * f.x};
        };
    };
    auto vertex = [&](Point p) { gl.vertex2f(p.x, p.y); };
    gl.begin(GL_QUADS);
    for (int i = 0; i < map.laneCount; ++i) {
        auto& lane = map.lanes[i];
        float sign = lane.offset < 0 ? -1.0f : 1.0f;
        float offset = sign * std::fmax(6.0f, std::fabs(lane.offset) * scale / unit);
        for (int pass = 0; pass < 2; ++pass) {
            float w = pass ? 0.8f : 1.5f;
            if (pass) gl.color4f(1, 0.8f, 0.3f, 1);
            else gl.color4f(0.04f, 0.04f, 0.04f, 1);
            Point a{}, b{};
            for (int j = -1; j <= lane.steps + 1; ++j) {
                bool entry = j < 0, exit = j > lane.steps;
                auto at = frame(lane.path[entry ? 0 : exit ? lane.steps : j]);
                float shift = entry || exit ? sign * 2 : offset;
                float along = entry ? -6 : exit ? 6 : 0;
                Point c = at(along, shift - w), d = at(along, shift + w);
                if (!entry) {
                    vertex(a); vertex(c); vertex(d); vertex(b);
                }
                a = c;
                b = d;
            }
        }
    }
    for (int i = 3; map.sectorsReady && i >= 0; --i) {
        auto at = frame(map.sectors[i]);
        auto rect = [&](float a, float b, float c, float d) {
            vertex(at(a, b)); vertex(at(c, b)); vertex(at(c, d)); vertex(at(a, d));
        };
        gl.color4f(0.04f, 0.04f, 0.04f, 1);
        if (i) {
            rect(-2, -5, 2, 5);
            gl.color4f(1, 0.3f, 0.9f, 1);
            rect(-1, -4, 1, 4);
        } else {
            rect(-3, -7, 3, 7);
            gl.color4f(1, 1, 1, 1);
            for (int j = 0; j < 6; ++j) {
                float a = j % 2 ? 0 : -2;
                rect(a, j * 2 - 6, a + 2, j * 2 - 4);
            }
            for (int pass = 0; pass < 2; ++pass) {
                float w = pass ? 1 : 2;
                if (pass) gl.color4f(0.15f, 0.9f, 1, 1);
                else gl.color4f(0.04f, 0.04f, 0.04f, 1);
                for (int sign = -1; sign <= 1; sign += 2) {
                    vertex(at(5 - w, sign * (3 + w))); vertex(at(8 - w, 0));
                    vertex(at(8 + w, 0)); vertex(at(5 + w, sign * (3 + w)));
                }
            }
        }
    }
    gl.end();
    for (int i = map.count - 1; i >= 0; --i) {
        Car car = map.cars[i];
        Point p = pixel(car.position);
        bool label = g_mapOpponents == 2 && car.standing.position;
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
        int gap = relativeLaps(car, map.cars[0]);
        if (car.viewed) gl.color4f(0.15f, 1, 0.45f, 1);
        else if (car.stopped || car.standing.retired) gl.color4f(0.7f, 0.7f, 0.7f, 1);
        else if (gap < 0)
            gl.color4f(0.25f, 0.55f, 1, 1);
        else if (gap > 0)
            gl.color4f(1, 0.25f, 0.23f, 1);
        else gl.color4f(1, 0.52f, 0.12f, 1);
        marker(gl, p, direction, radius, tip);
        if (label) drawRank(gl, p, car.standing.position, 1.2f * unit);
    }
    // Give a pile-up one readable warning at the current map scale.
    Point badges[kPosts + 20];
    int drawn = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < map.hazardsCount; ++i) {
            auto hazard = map.hazards[i];
            if (hazard.incident != (pass == 0)) continue;
            Point p = pixel(hazard.point);
            if (p.x < x || p.x > x + side || p.y < y || p.y > y + side) continue;
            float offset = (g_mapOpponents == 2 ? 13 : 11) * unit;
            p.x += p.x + offset + 7 * unit <= x + side ? offset : -offset;
            p.y += p.y - offset - 7 * unit >= y ? -offset : offset;
            bool overlap = false;
            for (int j = 0; j < drawn; ++j) {
                float dx = badges[j].x - p.x, dy = badges[j].y - p.y;
                if (dx * dx + dy * dy < 196 * unit * unit) {
                    overlap = true;
                    break;
                }
            }
            if (overlap) continue;
            badges[drawn++] = p;
            warning(gl, p, unit, hazard.incident);
        }
    }
    gl.matrixMode(GL_PROJECTION);
    gl.loadIdentity();
    gl.ortho(0, width, height, 0, -1, 1);
    gl.matrixMode(GL_MODELVIEW);
    gl.viewport(0, 0, width, height);
}
}  // namespace gplvr
