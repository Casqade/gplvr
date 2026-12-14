#include "DamageOverlay.h"

#include "DataRebase.h"
#include "FlatTarget.h"
#include "Hooks.h"
#include "Log.h"
#include "MenuScale.h"
#include "QuickMenu.h"
#include "VrText.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gplvr {
namespace {

// -- where the record is -------------------------------------------------------------------------
//
// gplc67.exe addresses (IDA primary), report 114. Code does not move between the known links of
// 1.2.0.2 (DataRebase.h), so the functions are read where the IDB has them; the globals they name
// are taken from their own operands and checked against rebase() of the IDB's address.

constexpr uintptr_t kImageBase = 0x00400000;

struct Probe {
    uintptr_t   at;
    const char* name;
    // The bytes as IDA shows them, `??` for the operand being read.
    const char* bytes;
    // Where the imm32 sits in them, or -1 for a layout check that reads nothing.
    int         operand;
    // The IDB's address for what the operand names: rebase() of it must agree. 0 for an operand
    // that is a plain number, which is then compared with `expected`.
    uintptr_t   reference;
    uintptr_t   expected;
};

// The record's layout: every accessor the table depends on, checked up to the shift and mask that
// fix its bits. None of these reads anything; a mismatch means the bits are not where report 114
// put them.
constexpr Probe kLayout[] = {
    {0x0044ED30, "gpl_damageEngineGet (d3 0..5)",
     "83 EC 08 8B 44 24 0C C7 44 24 04 00 00 00 00 8B 48 0C 83 E1 3F", -1, 0, 0},
    {0x0044EE70, "gpl_damageBodyGet (d1 0..25, 2 bits each)",
     "8B 44 24 04 8B 4C 24 08 03 C9 8B 40 04 25 FF FF FF 03 D3 E8 83 E0 03 C3", -1, 0, 0},
    {0x0044F020, "gpl_damageOilLeakGet (d1 26..27)",
     "83 EC 08 8B 44 24 0C C7 44 24 04 00 00 00 00 8B 48 04 C1 E9 1A 83 E1 03", -1, 0, 0},
    {0x0044F080, "gpl_damageCoolantLeakGet (d1 28..29)",
     "83 EC 08 8B 44 24 0C C7 44 24 04 00 00 00 00 8B 48 04 C1 E9 1C 83 E1 03", -1, 0, 0},
    {0x0044EF00, "gpl_damageFuelLeakGet (d1 30..31)",
     "83 EC 08 8B 44 24 0C C7 44 24 04 00 00 00 00 8B 48 04 C1 E9 1E", -1, 0, 0},
    {0x0044EF60, "gpl_damageElectricsGet (d3 8..9)",
     "83 EC 08 8B 44 24 0C C7 44 24 04 00 00 00 00 8B 48 0C C1 E9 08 83 E1 03", -1, 0, 0},
    {0x0044EFC0, "gpl_damageFuelSystemGet (d3 6..7)",
     "83 EC 08 8B 44 24 0C C7 44 24 04 00 00 00 00 8B 48 0C C1 E9 06 83 E1 03", -1, 0, 0},
    {0x0044F140, "gpl_carWheelStateGet (d2 byte 1)",
     "8B 44 24 08 8B 54 24 04 8D 0C 00 33 C0 8A 42 09 D3 E8 83 E0 03 C3", -1, 0, 0},
    {0x0044F200, "gpl_damageBrakesGet (d2 byte 2)",
     "83 EC 08 8B 4C 24 0C 8B 54 24 10 33 C0 C7 44 24 04 00 00 00 00 8A 41 0A 8D 0C 12 D3 E8 "
     "83 E0 03",
     -1, 0, 0},
    {0x0044F1A0, "gpl_damageSuspensionGet (d2 byte 3)",
     "8B 44 24 08 8B 54 24 04 8D 0C 00 8B 42 08 C1 E8 18 D3 E8 83 E0 03 C3", -1, 0, 0},
    {0x0044E9C0, "gpl_damageRetireReasonGet (d3 10..15)", "8B 44 24 04 8B 40 0C C1 E8 0A 83 E0 3F C3",
     -1, 0, 0},
    {0x0044EDF0, "gpl_damageOutOfFuelGet (d3 20)", "8B 44 24 04 8B 40 0C C1 E8 14 83 E0 01 C3", -1,
     0, 0},
    {0x0044E980, "gpl_damageAccidentGet (d3 17)", "8B 44 24 04 8B 40 0C C1 E8 11 83 E0 01 C3", -1, 0,
     0},
    {0x0044EED0, "gpl_damageFireSet (d3 16)",
     "8A 54 24 08 8B 44 24 04 33 C9 84 D2 8B 50 0C 0F 95 C1 83 E1 01 81 E2 FF FF FE FF C1 E1 10 "
     "0B CA",
     -1, 0, 0},
};

// The five addresses, each read out of the function that uses it.
enum ResolvedSlot {
    kAtLiveCars = 0,
    kAtRecordOffset,
    kAtPlayerIndex,
    kAtDamageScale,
    kAtCrewState,
    kAtCount,
};

constexpr Probe kOperands[kAtCount] = {
    // (i*3*64 + i)*8 = i*1544: the stride is in the shape of the code, not in an operand.
    {0x0046B990, "gpl_carLiveGet", "8B 44 24 04 8D 0C 40 C1 E1 06 03 C8 8D 04 CD ?? ?? ?? ?? C3", 15,
     0x006BF080, 0},
    {0x0049D7E0, "gpl_carDamageRecord", "8B 44 24 04 05 ?? ?? ?? ?? C3", 5, 0, 0x43C},
    {0x00451540, "gpl_playerCarIndexGet", "A1 ?? ?? ?? ?? C3", 1, 0x005FCB5A, 0},
    {0x0044E8D0, "gpl_damageModelSelect", "8B 44 24 04 D9 04 85 ?? ?? ?? ?? D9 1D ?? ?? ?? ?? C3",
     13, 0x005F8E88, 0},
    {0x004B5F20, "gpl_pitCrewBusy", "8B 0D ?? ?? ?? ?? 33 C0 85 C9 0F 95 C0 C3", 2, 0x007BF260, 0},
};

constexpr uintptr_t kCarStride = 1544;
constexpr int       kLiveCarCount = 20;
constexpr int       kRecordWords = 4;

// -- the fields ------------------------------------------------------------------------------------

struct Bits {
    int      word;
    int      shift;
    uint32_t mask;
};

Bits bitsOf(int field) {
    if (field >= kDamageBody) return {1, 2 * (2 + (field - kDamageBody)), 3};
    if (field >= kDamageBrakes) return {2, 16 + 2 * (field - kDamageBrakes), 3};
    if (field >= kDamageSuspension) return {2, 24 + 2 * (field - kDamageSuspension), 3};
    if (field >= kDamageTyre) return {2, 8 + 2 * (field - kDamageTyre), 3};
    switch (field) {
        case kDamageEngine: return {3, 0, 63};
        case kDamageOilLeak: return {1, 26, 3};
        case kDamageCoolantLeak: return {1, 28, 3};
        case kDamageFuelLeak: return {1, 30, 3};
        case kDamageElectrics: return {3, 8, 3};
        case kDamageFuelSystem: return {3, 6, 3};
        default: return {0, 0, 0};
    }
}

int fieldOf(const uint32_t* record, int field) {
    Bits b = bitsOf(field);
    return static_cast<int>((record[b.word] >> b.shift) & b.mask);
}

// The highest value an edit may write. A tyre at 3 is a wheel that has come off, which the physics
// does separately (gpl_carModelApplyWheelLoss detaches the hub); writing 3 would leave the wheel on
// a car whose record says it is gone.
int editMaximum(int field) {
    if (field >= kDamageTyre && field < kDamageSuspension) return 2;
    return static_cast<int>(bitsOf(field).mask);
}

const char* const kWheelNames[4] = {"LF", "RF", "LR", "RR"};

const char* const kFieldNames[kDamageFieldCount] = {
    "Engine",        "Oil leak",      "Coolant leak",  "Fuel leak",     "Electrics",
    "Fuel system",   "LF tyre",       "RF tyre",       "LR tyre",       "RR tyre",
    "LF suspension", "RF suspension", "LR suspension", "RR suspension", "LF brakes",
    "RF brakes",     "LR brakes",     "RR brakes",     "LF body",       "RF body",
    "LR body",       "RR body",
};

// The flags, read only: d3 bits, and the gearbox's whole byte.
enum Flag {
    kFlagFire = 0,
    kFlagOutOfFuel,
    kFlagClutch,
    kFlagRadiator,
    kFlagGearbox,
    kFlagCount,
};

const char* const kFlagNames[kFlagCount] = {"Fire", "Out of fuel", "Clutch", "Radiator",
                                            "Gearbox"};

bool flagOf(const uint32_t* record, int flag) {
    switch (flag) {
        case kFlagFire: return (record[3] >> 16) & 1;
        case kFlagOutOfFuel: return (record[3] >> 20) & 1;
        case kFlagClutch: return (record[3] >> 18) & 1;
        case kFlagRadiator: return (record[3] >> 19) & 1;
        case kFlagGearbox: return (record[2] & 0xFF) != 0;
        default: return false;
    }
}

// GPL's own retirement words: resource strings 20046 + code for 0..28, 20077 for 29
// (gpl_retireReasonStringIds, read from .rsrc of gplc67.exe).
const char* const kReasons[30] = {
    "Ok",       "Brakes",   "Coolant",  "Radiator", "Engine",   "Header",   "Valve",
    "Piston",   "Gearbox",  "Clutch",   "Camshaft", "Ignition", "Fire",     "Electr",
    "Fuel Lk",  "Fuel Inj", "Fuel Pmp", "Fuel Ln",  "Oil Leak", "Oil Line", "Oil Pump",
    "Oil Pres", "Susp",     "Puncture", "Tire",     "Wheel",    "Accident", "Retired",
    "DQ",       "No Fuel",
};

// -- the heat ---------------------------------------------------------------------------------------
//
// A change heats its cell by how much of the field's range it covered, three times over, so one
// level of a 0..3 field is full heat and one step of the engine's 63 is a twentieth. The heat fades
// linearly to nothing over kHeatSeconds. A change too small to see in the colour still shows its
// marker beside the row for kMarkerSeconds: `-` red when the part got worse, `+` green when better.
constexpr double kHeatSeconds = 2.5;
constexpr double kMarkerSeconds = 1.0;
constexpr float  kHeatPerRange = 3.0f;
// A sample later than this after the last one starts over without heat: entering a race, leaving
// the garage, coming back from a replay all change the record wholesale and none of it is news.
constexpr double kResumeSeconds = 0.5;
// A stick push that starts after this long without a nudge steps a whole level at once.
constexpr double kNudgeGapSeconds = 0.15;

struct Heat {
    float  amount = 0.0f;
    double at = -1e9;
    int    direction = 0;  // +1 worse, -1 better
};

float heatNow(const Heat& heat, double now) {
    double age = now - heat.at;
    if (age < 0.0 || age >= kHeatSeconds) return 0.0f;
    return heat.amount * static_cast<float>(1.0 - age / kHeatSeconds);
}

void addHeat(Heat& heat, int direction, float amount, double now) {
    float left = heat.direction == direction ? heatNow(heat, now) : 0.0f;
    heat.amount = left + amount > 1.0f ? 1.0f : left + amount;
    heat.direction = direction;
    heat.at = now;
}

// -- state ------------------------------------------------------------------------------------------

struct State {
    bool      tried = false;
    bool      resolved = false;
    uintptr_t at[kAtCount] = {};

    // The last good read, and whether it is current.
    bool     live = false;
    bool     haveLast = false;
    uint32_t record[kRecordWords] = {};
    double   lastSampleAt = 0.0;
    int      playerIndex = -1;
    int      recordOwner = -1;
    float    damageScale = 1.0f;
    int      crewState = 0;

    Heat fields[kDamageFieldCount];
    Heat flags[kFlagCount];

    int    selected = 0;
    float  pending[kDamageFieldCount] = {};
    double nudgedAt[kDamageFieldCount] = {};

    // Why the last sample was not live, logged when it changes.
    const char* notLive = nullptr;

    // For the once-a-second line.
    unsigned worse = 0;
    unsigned better = 0;
    unsigned edits = 0;
    int      lastEdit = -1;  // the field, or kDamageFieldCount for a whole-car repair
    int      lastEditValue = 0;
    unsigned refusedEdits = 0;
    unsigned flatDraws = 0;
    unsigned panelDraws = 0;
    bool     reportedFlat = false;
};

State g_state;

double nowSeconds() {
    static LONGLONG frequency = 0;
    if (!frequency) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        frequency = f.QuadPart;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) / static_cast<double>(frequency);
}

// -- discovery --------------------------------------------------------------------------------------

bool imageRange(uintptr_t at, size_t length) {
    auto base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    if (base != kImageBase) return false;
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    uintptr_t end = base + nt->OptionalHeader.SizeOfImage;
    return at >= base && at + length <= end;
}

int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

// The bytes at `probe.at` against its pattern. `operand` gets the imm32 at probe.operand. `found`
// is filled with what was there, for the refusal line.
bool probeMatches(const Probe& probe, uint32_t& operand, char* found, size_t foundSize) {
    unsigned char expected[64];
    bool          wild[64];
    size_t        length = 0;
    for (const char* p = probe.bytes; *p && length < sizeof(expected);) {
        while (*p == ' ') ++p;
        if (!p[0] || !p[1]) break;
        if (p[0] == '?' && p[1] == '?') {
            wild[length] = true;
            expected[length++] = 0;
        } else {
            int high = hexDigit(p[0]);
            int low = hexDigit(p[1]);
            if (high < 0 || low < 0) {
                _snprintf_s(found, foundSize, _TRUNCATE, "a pattern gplvr cannot parse ");
                return false;
            }
            wild[length] = false;
            expected[length++] = static_cast<unsigned char>(high * 16 + low);
        }
        p += 2;
    }
    found[0] = '\0';
    if (!imageRange(probe.at, length)) {
        _snprintf_s(found, foundSize, _TRUNCATE, "outside the image (base not 0x%08X)",
                    static_cast<unsigned>(kImageBase));
        return false;
    }
    const auto* code = reinterpret_cast<const unsigned char*>(probe.at);
    size_t      used = 0;
    for (size_t i = 0; i < length && used + 4 < foundSize; ++i) {
        int added = _snprintf_s(found + used, foundSize - used, _TRUNCATE, "%02X ", code[i]);
        if (added < 0) break;
        used += static_cast<size_t>(added);
    }
    for (size_t i = 0; i < length; ++i)
        if (!wild[i] && code[i] != expected[i]) return false;
    if (probe.operand >= 0) std::memcpy(&operand, code + probe.operand, sizeof(operand));
    return true;
}

void resolve() {
    State& s = g_state;
    if (s.tried) return;
    s.tried = true;

    char found[256];
    for (const Probe& probe : kLayout) {
        uint32_t unused = 0;
        if (!probeMatches(probe, unused, found, sizeof(found))) {
            logf("damage: not installed -- %s at 0x%08X is not the code report 114 read: %s"
                 "(expected %s). The record's bits may be elsewhere in this executable, so the "
                 "overlay and the VR menu's Car damage stay off.",
                 probe.name, static_cast<unsigned>(probe.at), found, probe.bytes);
            return;
        }
    }
    for (int slot = 0; slot < kAtCount; ++slot) {
        const Probe& probe = kOperands[slot];
        uint32_t     operand = 0;
        if (!probeMatches(probe, operand, found, sizeof(found))) {
            logf("damage: not installed -- %s at 0x%08X reads %s(expected %s)", probe.name,
                 static_cast<unsigned>(probe.at), found, probe.bytes);
            return;
        }
        if (probe.reference) {
            uintptr_t rebased = rebase(probe.reference);
            if (operand != rebased) {
                logf("damage: not installed -- %s names 0x%08X, and rebase(0x%08X) is 0x%08X "
                     "(deltas %s); the two must agree",
                     probe.name, operand, static_cast<unsigned>(probe.reference),
                     static_cast<unsigned>(rebased), rebaseSummary());
                return;
            }
        } else if (operand != probe.expected) {
            logf("damage: not installed -- %s holds 0x%X where report 114 read 0x%X", probe.name,
                 operand, static_cast<unsigned>(probe.expected));
            return;
        }
        s.at[slot] = operand;
    }
    s.resolved = true;
    logf("damage: record found -- live cars 0x%08X stride %u, record at +0x%X, player index at "
         "0x%08X, damage-model scale at 0x%08X, pit crew state at 0x%08X; %d accessor layouts "
         "match report 114",
         static_cast<unsigned>(s.at[kAtLiveCars]), static_cast<unsigned>(kCarStride),
         static_cast<unsigned>(s.at[kAtRecordOffset]), static_cast<unsigned>(s.at[kAtPlayerIndex]),
         static_cast<unsigned>(s.at[kAtDamageScale]), static_cast<unsigned>(s.at[kAtCrewState]),
         static_cast<int>(sizeof(kLayout) / sizeof(kLayout[0])));
}

// The player's record, or null with `why`.
uint32_t* playerRecord(const char*& why) {
    State& s = g_state;
    why = nullptr;
    if (!s.resolved) {
        why = "the record was not found (see the damage: line at the first race)";
        return nullptr;
    }
    if (!quickMenuDrivingScreenShown()) {
        why = "not on the driving screen";
        return nullptr;
    }
    int index = *reinterpret_cast<const int*>(s.at[kAtPlayerIndex]);
    if (index < 0 || index >= kLiveCarCount) {
        why = "the player car index is out of range";
        s.playerIndex = index;
        return nullptr;
    }
    s.playerIndex = index;
    auto* record = reinterpret_cast<uint32_t*>(s.at[kAtLiveCars] + index * kCarStride +
                                               s.at[kAtRecordOffset]);
    // gpl_damageInit writes the car's index into d0 6..11, and the GEM+ getters find the car from
    // it, so a record that does not carry the player's index is not the player's.
    int owner = static_cast<int>((record[0] >> 6) & 63);
    s.recordOwner = owner;
    if (owner != index) {
        why = "the record at the player's car carries another car's index";
        return nullptr;
    }
    return record;
}

// Sixteen bytes the sim thread writes while this reads them: two copies that agree, or none.
bool readRecord(const uint32_t* record, uint32_t (&out)[kRecordWords]) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        uint32_t first[kRecordWords];
        uint32_t second[kRecordWords];
        std::memcpy(first, const_cast<const uint32_t*>(record), sizeof(first));
        std::memcpy(second, const_cast<const uint32_t*>(record), sizeof(second));
        if (std::memcmp(first, second, sizeof(first)) == 0) {
            std::memcpy(out, first, sizeof(out));
            return true;
        }
    }
    return false;
}

void noteNotLive(const char* why) {
    State& s = g_state;
    s.live = false;
    s.haveLast = false;
    if (why == s.notLive) return;
    s.notLive = why;
    // Leaving the driving screen is ordinary and says nothing worth a line.
    if (why && std::strcmp(why, "not on the driving screen") != 0)
        logf("damage: no table -- %s (player index %d, record owner %d)", why, s.playerIndex,
             s.recordOwner);
}

bool crewTouchesTyres(const State& s) { return s.crewState != 0; }

// Heat every field and flag that moved between two reads.
void heatChanges(const uint32_t* before, const uint32_t* after, double now) {
    State& s = g_state;
    for (int field = 0; field < kDamageFieldCount; ++field) {
        int was = fieldOf(before, field);
        int is = fieldOf(after, field);
        if (was == is) continue;
        bool tyre = field >= kDamageTyre && field < kDamageSuspension;
        // The crew takes each wheel off (3) before fitting a new one (0): neither is damage.
        if (tyre && is == 3 && crewTouchesTyres(s)) continue;
        int   direction = is > was ? 1 : -1;
        float range = static_cast<float>(bitsOf(field).mask);
        float amount = kHeatPerRange * static_cast<float>(is > was ? is - was : was - is) / range;
        addHeat(s.fields[field], direction, amount, now);
        if (direction > 0)
            ++s.worse;
        else
            ++s.better;
    }
    for (int flag = 0; flag < kFlagCount; ++flag) {
        bool was = flagOf(before, flag);
        bool is = flagOf(after, flag);
        if (was == is) continue;
        addHeat(s.flags[flag], is ? 1 : -1, 1.0f, now);
        if (is)
            ++s.worse;
        else
            ++s.better;
    }
}

// -- the drawing ------------------------------------------------------------------------------------

struct Rgb {
    float r, g, b;
};

constexpr Rgb kLabel = {0.86f, 0.89f, 0.95f};
constexpr Rgb kHealthy = {0.52f, 0.57f, 0.65f};
constexpr Rgb kDamaged = {1.0f, 0.80f, 0.32f};
constexpr Rgb kBad = {1.0f, 0.45f, 0.18f};
constexpr Rgb kWorse = {1.0f, 0.12f, 0.08f};
constexpr Rgb kBetter = {0.25f, 1.0f, 0.45f};

Rgb mix(Rgb a, Rgb b, float t) {
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}

Rgb heated(Rgb base, const Heat& heat, double now) {
    float h = heatNow(heat, now);
    if (h <= 0.0f) return base;
    return mix(base, heat.direction > 0 ? kWorse : kBetter, h);
}

// The steady colour of a value: grey at 0, amber to orange as it rises.
Rgb severity(int value, int maximum) {
    if (value <= 0 || maximum <= 0) return kHealthy;
    return mix(kDamaged, kBad, static_cast<float>(value) / static_cast<float>(maximum));
}

void quad(const GlFunctions& gl, float x0, float y0, float x1, float y1) {
    gl.begin(GL_QUADS);
    gl.vertex2f(x0, y0);
    gl.vertex2f(x1, y0);
    gl.vertex2f(x1, y1);
    gl.vertex2f(x0, y1);
    gl.end();
}

// Columns, in characters of the monospaced font.
constexpr int kNameChars = 13;
constexpr int kCellChars = 4;
constexpr int kMarkerChars = 2;
constexpr int kTableChars = kNameChars + 4 * kCellChars + kMarkerChars;
constexpr int kTableLines = 14;
constexpr float kLineSpacing = 1.12f;

struct Layout {
    const GlFunctions* gl;
    int                slot;
    float              left, top, charWidth, lineHeight, ascent;
    double             now;
};

float lineBaseline(const Layout& l, int line) {
    return static_cast<float>(static_cast<int>(l.top + l.lineHeight * line + l.ascent));
}

void text(const Layout& l, float x, int line, Rgb colour, const char* s) {
    l.gl->color4f(colour.r, colour.g, colour.b, 1.0f);
    vrTextDraw(*l.gl, l.slot, static_cast<float>(static_cast<int>(x)), lineBaseline(l, line), s);
}

// Right-aligned in a cell.
void cell(const Layout& l, int column, int line, Rgb colour, const char* s) {
    int   length = static_cast<int>(std::strlen(s));
    float right = l.left + l.charWidth * (kNameChars + kCellChars * (column + 1) - 1);
    text(l, right - l.charWidth * length, line, colour, s);
}

void highlightCell(const Layout& l, int column, int line) {
    float x0 = l.left + l.charWidth * (kNameChars + kCellChars * column) - l.charWidth * 0.3f;
    float x1 = l.left + l.charWidth * (kNameChars + kCellChars * (column + 1)) - l.charWidth * 0.7f;
    float y0 = l.top + l.lineHeight * line;
    l.gl->color4f(0.22f, 0.45f, 0.78f, 0.95f);
    quad(*l.gl, x0, y0, x1, y0 + l.lineHeight);
}

void highlightName(const Layout& l, int line) {
    float y0 = l.top + l.lineHeight * line;
    l.gl->color4f(0.16f, 0.30f, 0.52f, 0.85f);
    quad(*l.gl, l.left - l.charWidth * 0.3f, y0, l.left + l.charWidth * (kNameChars - 1), y0 + l.lineHeight);
}

void formatValue(int field, int value, char* out, size_t size) {
    if (value <= 0) {
        _snprintf_s(out, size, _TRUNCATE, "-");
    } else if (field == kDamageEngine) {
        int percent = (value * 100 + 31) / 63;
        _snprintf_s(out, size, _TRUNCATE, "%d%%", percent < 1 ? 1 : percent);
    } else if (field >= kDamageTyre && field < kDamageSuspension && value == 3) {
        _snprintf_s(out, size, _TRUNCATE, "OFF");
    } else {
        _snprintf_s(out, size, _TRUNCATE, "%d", value);
    }
}

// The newest change among `count` heats within kMarkerSeconds: +1 worse, -1 better, 0 none.
int markerOf(const Heat* heats, int count, double now) {
    double newest = -1e9;
    int    direction = 0;
    for (int i = 0; i < count; ++i) {
        if (now - heats[i].at < kMarkerSeconds && heats[i].at > newest) {
            newest = heats[i].at;
            direction = heats[i].direction;
        }
    }
    return direction;
}

void marker(const Layout& l, int line, int direction) {
    if (!direction) return;
    float x = l.left + l.charWidth * (kNameChars + 4 * kCellChars);
    text(l, x, line, direction > 0 ? kWorse : kBetter, direction > 0 ? "-" : "+");
}

float strongest(const Heat* heats, int count, double now, int& direction) {
    float best = 0.0f;
    direction = 0;
    for (int i = 0; i < count; ++i) {
        float h = heatNow(heats[i], now);
        if (h > best) {
            best = h;
            direction = heats[i].direction;
        }
    }
    return best;
}

Rgb labelColour(const Heat* heats, int count, double now) {
    int   direction = 0;
    float h = strongest(heats, count, now, direction);
    if (h <= 0.0f) return kLabel;
    return mix(kLabel, direction > 0 ? kWorse : kBetter, h);
}

void drawContent(const Layout& l, const uint32_t* record, int highlight) {
    const State& s = g_state;
    const double now = l.now;
    char         value[16];

    // The title, and what is going on with the car as a whole.
    char title[96];
    int  reason = static_cast<int>((record[3] >> 10) & 63);
    _snprintf_s(title, sizeof(title), _TRUNCATE, "Car damage%s%s%s%s",
                s.damageScale == 0.0f ? "  (damage off)" : "", s.crewState ? "  PIT" : "",
                reason > 0 && reason < 30 ? "  Out: " : "",
                reason > 0 && reason < 30 ? kReasons[reason] : "");
    text(l, l.left, 0, kLabel, title);

    // The six single fields, one line each.
    for (int field = kDamageEngine; field <= kDamageFuelSystem; ++field) {
        int line = 1 + field;
        if (field == highlight) {
            highlightName(l, line);
            highlightCell(l, 0, line);
        }
        int v = fieldOf(record, field);
        text(l, l.left, line, labelColour(&s.fields[field], 1, now), kFieldNames[field]);
        formatValue(field, v, value, sizeof(value));
        cell(l, 0, line, heated(severity(v, static_cast<int>(bitsOf(field).mask)), s.fields[field], now),
             value);
        marker(l, line, markerOf(&s.fields[field], 1, now));
    }

    // The per-wheel block: a header, then one line per kind.
    for (int wheel = 0; wheel < 4; ++wheel) cell(l, wheel, 7, kHealthy, kWheelNames[wheel]);
    static const char* const kKinds[4] = {"Tyre", "Suspension", "Brakes", "Body"};
    static const int         kFirst[4] = {kDamageTyre, kDamageSuspension, kDamageBrakes, kDamageBody};
    for (int kind = 0; kind < 4; ++kind) {
        int line = 8 + kind;
        int first = kFirst[kind];
        if (highlight >= first && highlight < first + 4) {
            highlightName(l, line);
            highlightCell(l, highlight - first, line);
        }
        text(l, l.left, line, labelColour(&s.fields[first], 4, now), kKinds[kind]);
        for (int wheel = 0; wheel < 4; ++wheel) {
            int field = first + wheel;
            int v = fieldOf(record, field);
            formatValue(field, v, value, sizeof(value));
            cell(l, wheel, line, heated(severity(v, 3), s.fields[field], now), value);
        }
        marker(l, line, markerOf(&s.fields[first], 4, now));
    }

    // The flags, on two lines, dim when off.
    float x = l.left;
    int   line = 12;
    for (int flag = 0; flag < kFlagCount; ++flag) {
        if (flag == kFlagClutch) {
            x = l.left;
            line = 13;
        }
        Rgb colour = flagOf(record, flag) ? kBad : kHealthy;
        text(l, x, line, heated(colour, s.flags[flag], now), kFlagNames[flag]);
        x += l.charWidth * static_cast<float>(std::strlen(kFlagNames[flag]) + 2);
    }
    marker(l, 12, markerOf(&s.flags[kFlagFire], 2, now));
    marker(l, 13, markerOf(&s.flags[kFlagClutch], 3, now));
}

bool tableMetrics(int slot, float& charWidth, float& lineHeight, float& ascent) {
    int height = vrTextHeight(slot);
    if (height <= 0) return false;
    charWidth = static_cast<float>(vrTextWidth(slot, "M"));
    lineHeight = static_cast<float>(static_cast<int>(height * kLineSpacing + 0.5f));
    ascent = static_cast<float>(vrTextAscent(slot));
    return charWidth > 0.0f;
}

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

bool glUsable(const GlFunctions& gl) {
    return gl.begin && gl.end && gl.vertex2f && gl.color4f && gl.viewport && gl.matrixMode &&
           gl.loadIdentity && gl.ortho && gl.pushMatrix && gl.popMatrix && gl.pushAttrib &&
           gl.popAttrib && gl.getIntegerv && gl.disable && gl.enable && gl.blendFunc &&
           gl.colorMask;
}

}  // namespace

// -- the sample --------------------------------------------------------------------------------------

void damageOverlaySample() {
    State& s = g_state;
    resolve();

    const char* why = nullptr;
    uint32_t*   live = playerRecord(why);
    if (!live) {
        noteNotLive(why);
        return;
    }
    uint32_t record[kRecordWords];
    if (!readRecord(live, record)) return;  // three torn reads in a row: keep the last one

    double now = nowSeconds();
    std::memcpy(&s.damageScale, reinterpret_cast<const void*>(s.at[kAtDamageScale]),
                sizeof(s.damageScale));
    s.crewState = *reinterpret_cast<const int*>(s.at[kAtCrewState]);

    if (s.haveLast && now - s.lastSampleAt <= kResumeSeconds)
        heatChanges(s.record, record, now);
    else if (!s.live)
        logf("damage: reading player car %d's record -- d1 %08X d2 %08X d3 %08X, damage-model "
             "scale %.2f",
             s.playerIndex, record[1], record[2], record[3], s.damageScale);
    std::memcpy(s.record, record, sizeof(record));
    s.haveLast = true;
    s.live = true;
    s.notLive = nullptr;
    s.lastSampleAt = now;
}

void damageOverlayDrawTable(const GlFunctions& gl, int slot, float left, float top, int highlight,
                            float backdropOpacity, float& width, float& height) {
    const State& s = g_state;
    width = 0.0f;
    height = 0.0f;
    float charWidth = 0.0f;
    float lineHeight = 0.0f;
    float ascent = 0.0f;
    if (!s.live || !tableMetrics(slot, charWidth, lineHeight, ascent)) return;

    width = charWidth * kTableChars;
    height = lineHeight * kTableLines;
    if (backdropOpacity > 0.0f) {
        float pad = charWidth * 0.5f;
        gl.color4f(0.0f, 0.0f, 0.0f, backdropOpacity);
        quad(gl, left - pad, top - pad, left + width + pad, top + height + pad);
    }
    Layout l = {&gl, slot, left, top, charWidth, lineHeight, ascent, nowSeconds()};
    drawContent(l, s.record, highlight);
}

bool damageOverlayDrawPanel(const GlFunctions& gl, int panelWidth, int panelHeight, int x, int y,
                            int fontPixels, float backdropOpacity, int& width, int& height) {
    State& s = g_state;
    width = 0;
    height = 0;
    if (!s.live || !glUsable(gl)) return false;
    if (!vrTextEnsure(gl, kVrTextOverlay, fontPixels)) return false;

    gl.viewport(0, 0, panelWidth, panelHeight);
    gl.matrixMode(GL_PROJECTION);
    gl.loadIdentity();
    gl.ortho(0.0, panelWidth, panelHeight, 0.0, -1.0, 1.0);
    gl.matrixMode(GL_MODELVIEW);
    gl.loadIdentity();
    plainState(gl);
    // The panel keeps coverage in alpha and pribluda draws it unblended, so the backdrop's alpha
    // is written as it is and the text over it is opaque.
    gl.disable(GL_BLEND);

    float w = 0.0f;
    float h = 0.0f;
    damageOverlayDrawTable(gl, kVrTextOverlay, static_cast<float>(x), static_cast<float>(y), -1,
                           backdropOpacity, w, h);
    width = static_cast<int>(w + 0.5f);
    height = static_cast<int>(h + 0.5f);
    ++s.panelDraws;
    return width > 0;
}

void damageOverlayDrawFlat() {
    State& s = g_state;
    if (g_options.vr || !g_options.flatDamageOverlay || !s.live) return;
    GlFunctions gl;
    if (!glResolve(gl) || !glUsable(gl)) return;

    int width = 0;
    int height = 0;
    bool sized = flatTargetActive() ? flatTargetFrameSize(width, height)
                                    : glDrawableSize(gl, width, height);
    if (!sized || width <= 0 || height <= 0) return;

    // Whatever roglv2 still holds in its bins is drawn before the table, not over it.
    rasterFlushPending();

    int font = height / 60;
    if (font < 12) font = 12;
    if (font > 40) font = 40;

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
    gl.enable(GL_BLEND);
    gl.blendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    float w = 0.0f;
    float h = 0.0f;
    if (vrTextEnsure(gl, kVrTextOverlay, font))
        damageOverlayDrawTable(gl, kVrTextOverlay, width * 0.01f, height * 0.33f, -1, 0.45f, w, h);

    gl.matrixMode(GL_MODELVIEW);
    gl.popMatrix();
    gl.matrixMode(GL_PROJECTION);
    gl.popMatrix();
    gl.popAttrib();
    gl.matrixMode(static_cast<GLenum>(savedMode));

    if (w > 0.0f) {
        ++s.flatDraws;
        if (!s.reportedFlat) {
            s.reportedFlat = true;
            logf("damage: table drawn on the %dx%d %s, font %d px, %.0fx%.0f at the left edge",
                 width, height, flatTargetActive() ? "off-screen frame" : "window", font, w, h);
        }
    }
}

// -- the editor --------------------------------------------------------------------------------------

bool damageEditAvailable() {
    const char* why = nullptr;
    return playerRecord(why) != nullptr;
}

const char* damageFieldName(int field) {
    return field >= 0 && field < kDamageFieldCount ? kFieldNames[field] : "";
}

int damageFieldMax(int field) {
    return field >= 0 && field < kDamageFieldCount ? editMaximum(field) : 0;
}

int damageFieldValue(int field) {
    if (field < 0 || field >= kDamageFieldCount) return -1;
    const char* why = nullptr;
    const uint32_t* record = playerRecord(why);
    if (!record) return -1;
    uint32_t copy[kRecordWords];
    if (!readRecord(record, copy)) return fieldOf(g_state.record, field);
    return fieldOf(copy, field);
}

const char* damageFieldRefusal(int field) {
    if (field < 0 || field >= kDamageFieldCount) return "there is no such part";
    const char* why = nullptr;
    const uint32_t* record = playerRecord(why);
    if (!record) return why;
    if (*reinterpret_cast<const int*>(g_state.at[kAtCrewState]) != 0)
        return "the pit crew is working on the car";
    if (field >= kDamageTyre && field < kDamageSuspension && fieldOf(record, field) == 3)
        return "the wheel is off -- a pit stop or Reset car fits it back";
    return nullptr;
}

bool damageFieldSet(int field, int value) {
    State& s = g_state;
    if (damageFieldRefusal(field)) {
        ++s.refusedEdits;
        return false;
    }
    const char* why = nullptr;
    uint32_t*   record = playerRecord(why);
    if (!record) return false;
    int maximum = editMaximum(field);
    if (value < 0) value = 0;
    if (value > maximum) value = maximum;

    Bits           b = bitsOf(field);
    auto*          word = reinterpret_cast<volatile LONG*>(record + b.word);
    const uint32_t mask = b.mask << b.shift;
    for (;;) {
        LONG     old = *word;
        uint32_t next = (static_cast<uint32_t>(old) & ~mask) | (static_cast<uint32_t>(value) << b.shift);
        if (next == static_cast<uint32_t>(old)) return false;
        if (InterlockedCompareExchange(word, static_cast<LONG>(next), old) == old) break;
    }
    ++s.edits;
    s.lastEdit = field;
    s.lastEditValue = value;
    return true;
}

bool damageFieldNudge(int field, float amount) {
    State& s = g_state;
    if (field < 0 || field >= kDamageFieldCount || amount == 0.0f) return false;
    double now = nowSeconds();
    if (now - s.nudgedAt[field] > kNudgeGapSeconds) s.pending[field] = amount > 0.0f ? 0.999f : -0.999f;
    s.nudgedAt[field] = now;
    s.pending[field] += amount;
    int steps = static_cast<int>(s.pending[field]);
    if (!steps) return false;
    s.pending[field] -= static_cast<float>(steps);
    int current = damageFieldValue(field);
    if (current < 0) return false;
    if (!damageFieldSet(field, current + steps)) {
        // At a limit, or refused: nothing carries over to the next push.
        s.pending[field] = 0.0f;
        return false;
    }
    return true;
}

bool damageRepairAll() {
    State& s = g_state;
    if (!damageEditAvailable()) return false;
    bool changed = false;
    for (int field = 0; field < kDamageFieldCount; ++field) {
        if (damageFieldRefusal(field)) continue;  // a wheel that is off stays off
        changed = damageFieldSet(field, 0) || changed;
    }
    // The flags: fire, out of fuel, clutch, radiator and the gearbox byte. The retirement reason
    // stays: clearing the damage does not bring a retired car back.
    const char* why = nullptr;
    uint32_t*   record = playerRecord(why);
    if (record && !damageFieldRefusal(kDamageEngine)) {
        auto* d3 = reinterpret_cast<volatile LONG*>(record + 3);
        for (;;) {
            LONG     old = *d3;
            uint32_t next = static_cast<uint32_t>(old) & ~((1u << 16) | (1u << 18) | (1u << 19) | (1u << 20));
            if (next == static_cast<uint32_t>(old)) break;
            if (InterlockedCompareExchange(d3, static_cast<LONG>(next), old) == old) {
                changed = true;
                break;
            }
        }
        auto* d2 = reinterpret_cast<volatile LONG*>(record + 2);
        for (;;) {
            LONG     old = *d2;
            uint32_t next = static_cast<uint32_t>(old) & ~0xFFu;
            if (next == static_cast<uint32_t>(old)) break;
            if (InterlockedCompareExchange(d2, static_cast<LONG>(next), old) == old) {
                changed = true;
                break;
            }
        }
    }
    if (changed) {
        ++s.edits;
        s.lastEdit = kDamageFieldCount;
        logf("damage: the whole car repaired by the VR menu (a wheel that is off stays off)");
    }
    return changed;
}

int damageSelected() { return g_state.selected; }

void damageSelect(int field) {
    if (field >= 0 && field < kDamageFieldCount) g_state.selected = field;
}

int damageSelectStep(int step) {
    State& s = g_state;
    s.selected = ((s.selected + step) % kDamageFieldCount + kDamageFieldCount) % kDamageFieldCount;
    return s.selected;
}

unsigned damageOverlayPictureVersion(int ticksPerSecond) {
    const State& s = g_state;
    unsigned hash = 2166136261u;
    auto mixIn = [&](uint32_t value) { hash = (hash ^ value) * 16777619u; };
    for (uint32_t word : s.record) mixIn(word);
    mixIn(static_cast<uint32_t>(s.crewState != 0));
    mixIn(static_cast<uint32_t>(s.live));
    double now = nowSeconds();
    bool   fading = false;
    for (const Heat& heat : s.fields) fading = fading || now - heat.at < kHeatSeconds;
    for (const Heat& heat : s.flags) fading = fading || now - heat.at < kHeatSeconds;
    if (fading && ticksPerSecond > 0) mixIn(static_cast<uint32_t>(now * ticksPerSecond));
    return hash;
}

bool damageFormatStatus(char* out, size_t size) {
    State& s = g_state;
    if (!s.worse && !s.better && !s.edits && !s.refusedEdits) return false;
    char last[64] = "";
    if (s.edits && s.lastEdit == kDamageFieldCount)
        _snprintf_s(last, sizeof(last), _TRUNCATE, " (last: whole car repaired)");
    else if (s.edits && s.lastEdit >= 0)
        _snprintf_s(last, sizeof(last), _TRUNCATE, " (last: %s to %d)", kFieldNames[s.lastEdit],
                    s.lastEditValue);
    _snprintf_s(out, size, _TRUNCATE,
                "damage: %u change%s worse, %u better, %u edit%s%s, %u refused; drawn %u on the "
                "panel, %u flat; record d1 %08X d2 %08X d3 %08X",
                s.worse, s.worse == 1 ? "" : "s", s.better, s.edits, s.edits == 1 ? "" : "s", last,
                s.refusedEdits, s.panelDraws, s.flatDraws, s.record[1], s.record[2], s.record[3]);
    s.worse = 0;
    s.better = 0;
    s.edits = 0;
    s.refusedEdits = 0;
    s.panelDraws = 0;
    s.flatDraws = 0;
    return true;
}

}  // namespace gplvr
