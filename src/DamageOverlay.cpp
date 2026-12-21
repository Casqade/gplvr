#include "DamageOverlay.h"

#include "CodeProbe.h"
#include "DamagePhysics.h"
#include "TrackMap.h"
#include "Proximity.h"
#include "FlatTarget.h"
#include "Hooks.h"
#include "Log.h"
#include "MenuScale.h"
#include "Pribluda.h"
#include "QuickMenu.h"
#include "TaskRate.h"
#include "VrText.h"

#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace gplvr {
namespace {

// -- where the record is -------------------------------------------------------------------------
//
// gplc67.exe addresses, report 114.

// The record's layout: every accessor the table depends on, checked up to the shift and mask that
// fix its bits. None of these reads anything; a mismatch means the bits are not where report 114
// put them.
constexpr CodeProbe kLayout[] = {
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

constexpr CodeProbe kOperands[kAtCount] = {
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

// A TYRE AT 3 IS A WHEEL THAT IS OFF, and the record alone decides it: gpl_physWheelsOffFromDamage
// copies "state is 3" onto each of the physics' wheels every tick, and gpl_carModelApplyWheelLoss
// takes the wheel out of the drawn car from the same bits. The pit crew takes wheels off this way.
bool isTyre(int field) { return field >= kDamageTyre && field < kDamageTyre + 4; }
constexpr int kWheelOff = 3;

const char* const kWheelNames[4] = {"LF", "RF", "LR", "RR"};

// The table's row names, and with the items below the names an edit is logged by.
const char* const kItemNames[kItemCount] = {
    "Engine",        "Oil leak",      "Coolant leak",  "Fuel leak",     "Electrics",
    "Fuel system",   "LF tyre",       "RF tyre",       "LR tyre",       "RR tyre",
    "LF suspension", "RF suspension", "LR suspension", "RR suspension", "LF brakes",
    "RF brakes",     "LR brakes",     "RR brakes",     "LF body",       "RF body",
    "LR body",       "RR body",       "LF toe",        "RF toe",        "LF camber",
    "RF camber",     "LR camber",     "RR camber",     "LF spring",     "RF spring",
    "LR spring",     "RR spring",     "LF damper",     "RF damper",     "LR damper",
    "RR damper",     "Fire",          "Out of fuel",   "Clutch",        "Radiator",
    "Gearbox",
};

const char* flagName(int flag) { return kItemNames[kItemFlag + flag]; }

// Where a flag is. The gearbox is a byte of eight flags of which the pit crew clears only bit 7
// (gpl_damageGearboxFlagSet), so that one stands for a failed gearbox when an edit sets it, and the
// whole byte is read and cleared.
struct FlagBits {
    int      word;
    uint32_t read;
    uint32_t set;
};

FlagBits flagBits(int flag) {
    switch (flag) {
        case kFlagFire: return {3, 1u << 16, 1u << 16};
        case kFlagOutOfFuel: return {3, 1u << 20, 1u << 20};
        case kFlagClutch: return {3, 1u << 18, 1u << 18};
        case kFlagRadiator: return {3, 1u << 19, 1u << 19};
        case kFlagGearbox: return {2, 0xFFu, 1u << 7};
        default: return {0, 0, 0};
    }
}

bool flagOf(const uint32_t* record, int flag) {
    FlagBits b = flagBits(flag);
    return (record[b.word] & b.read) != 0;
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
    Heat wheels[4];  // Only transitions into or out of the wheel-off state.
    Heat bendHeat[kBendCount];
    int bends[kBendCount] = {};  // Signed tenths of a degree or whole percent lost.
    bool bendValid[kBendCount] = {};
    Heat flags[kFlagCount];

    // A held stick on the engine, whose steps are whole: what it has gathered, and when last.
    float  pending = 0.0f;
    double nudgedAt = 0.0;

    // Record edits left by the render thread and taken by the sim thread, by DamageItem: the level
    // plus one, 0 for none, so a value and its flag are one word. `waiting` is whether there is
    // any, so an idle tick costs one read.
    volatile LONG queued[kItemCount] = {};
    volatile LONG waiting = 0;
    volatile LONG applied = 0;
    volatile LONG dropped = 0;

    // Why the last sample was not live, logged when it changes.
    const char* notLive = nullptr;

    // For the once-a-second line.
    unsigned worse = 0;
    unsigned better = 0;
    unsigned edits = 0;
    int      lastEdit = -1;  // the DamageItem, or kItemCount for a whole-car repair
    float    lastEditValue = 0.0f;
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

void resolve() {
    State& s = g_state;
    if (s.tried) return;
    s.tried = true;

    char why[512];
    for (const CodeProbe& probe : kLayout) {
        uintptr_t unused = 0;
        if (codeProbeRead(probe, unused, why, sizeof(why))) continue;
        logf("damage: not installed -- %s. The record's bits may be elsewhere in this "
             "executable, so the overlay and the VR menu's Car damage stay off.",
             why);
        return;
    }
    for (int slot = 0; slot < kAtCount; ++slot) {
        if (codeProbeRead(kOperands[slot], s.at[slot], why, sizeof(why))) continue;
        logf("damage: not installed -- %s", why);
        return;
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

uint32_t* recordAt(int car) {
    const State& s = g_state;
    return reinterpret_cast<uint32_t*>(s.at[kAtLiveCars] + car * kCarStride + s.at[kAtRecordOffset]);
}

int recordOwner(const uint32_t* record) { return static_cast<int>((record[0] >> 6) & 63); }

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
    uint32_t* record = recordAt(index);
    // gpl_damageInit writes the car's index into d0 6..11, and the GEM+ getters find the car from
    // it, so a record that does not carry the player's index is not the player's.
    int owner = recordOwner(record);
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

// On the sim thread, between two steps: one edit into the record. GPL's own setters read a dword,
// change it and store it without a lock, so an edit from any other thread could be overwritten by
// one of them. False when the edit no longer fits the car.
bool applyRecordEdit(uint32_t* record, int item, int level) {
    if (item >= kItemFlag) {
        FlagBits b = flagBits(item - kItemFlag);
        record[b.word] = (record[b.word] & ~b.read) | (level ? b.set : 0);
        return true;
    }
    // A wheel that is off gets a new tyre before its state says it is on, as in the pits.
    if (isTyre(item) && level != kWheelOff && fieldOf(record, item) == kWheelOff &&
        !damageNewTyre(item - kDamageTyre))
        return false;
    Bits b = bitsOf(item);
    record[b.word] = (record[b.word] & ~(b.mask << b.shift)) | (static_cast<uint32_t>(level) << b.shift);
    return true;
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

// Colour scales in tenths of a degree or percent lost.
int bendScale(int bend) {
    if (bend < kBendCamber) return 120;
    return bend < kBendSpring ? 200 : 100;
}

// Compare the displayed precision so setup rounding noise cannot keep a row lit.
void sampleBends(bool continuous, double now) {
    State& s = g_state;
    for (int bend = 0; bend < kBendCount; ++bend) {
        float raw = 0.0f;
        bool angle = bend < kBendSpring;
        bool valid = damageBendActual(bend, raw) &&
                     (angle ? std::fabs(raw) < 99.95f : raw >= -0.01f && raw <= 1.01f);
        if (!valid || !continuous || !s.bendValid[bend]) s.bendHeat[bend] = Heat{};
        if (valid) {
            int value = static_cast<int>(std::round(raw * (angle ? 10.0f : 100.0f)));
            if (!angle) value = value < 0 ? 0 : (value > 100 ? 100 : value);
            if (continuous && s.bendValid[bend]) {
                int delta = std::abs(value) - std::abs(s.bends[bend]);
                if (delta) {
                    addHeat(s.bendHeat[bend], delta > 0 ? 1 : -1,
                            kHeatPerRange * std::abs(delta) / bendScale(bend), now);
                }
            }
            s.bends[bend] = value;
        }
        s.bendValid[bend] = valid;
    }
}

// Heat every field and flag that moved between two reads.
void heatChanges(const uint32_t* before, const uint32_t* after, double now) {
    State& s = g_state;
    for (int field = 0; field < kDamageFieldCount; ++field) {
        int was = fieldOf(before, field);
        int is = fieldOf(after, field);
        if (was == is) continue;
        // The crew takes each wheel off before fitting a new one: neither is damage.
        if (isTyre(field) && is == kWheelOff && s.crewState != 0) continue;
        int   direction = is > was ? 1 : -1;
        float range = static_cast<float>(bitsOf(field).mask);
        float amount = kHeatPerRange * static_cast<float>(is > was ? is - was : was - is) / range;
        addHeat(s.fields[field], direction, amount, now);
        if (isTyre(field) && (was == kWheelOff || is == kWheelOff))
            addHeat(s.wheels[field - kDamageTyre], direction, 1.0f, now);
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
constexpr int kCellChars = 6;
constexpr int kMarkerChars = 2;
constexpr int kTableChars = kNameChars + 4 * kCellChars + kMarkerChars;
constexpr int kBendRows = 4;
constexpr int kTableLines = 14 + kBendRows;
constexpr int kCompactLines = 9 + kBendRows;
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

int enginePercent(int value) {
    int percent = (value * 100 + 31) / 63;
    return value > 0 && percent < 1 ? 1 : percent;
}

void formatValue(int field, int value, char* out, size_t size) {
    if (value <= 0) {
        _snprintf_s(out, size, _TRUNCATE, "-");
    } else if (field == kDamageEngine) {
        _snprintf_s(out, size, _TRUNCATE, "%d%%", enginePercent(value));
    } else if (isTyre(field) && value == kWheelOff) {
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

void drawBends(const Layout& l, int line) {
    const State& s = g_state;
    struct Row { const char* name; int first; int count; };
    static constexpr Row rows[kBendRows] = {
        {"Toe deg", kBendToe, 2}, {"Camber deg", kBendCamber, 4},
        {"Damper loss", kBendDamper, 4}, {"Spring loss", kBendSpring, 4},
    };
    for (const Row& row : rows) {
        auto heats = &s.bendHeat[row.first];
        text(l, l.left, line, labelColour(heats, row.count, l.now), row.name);
        for (int wheel = 0; wheel < row.count; ++wheel) {
            int bend = row.first + wheel;
            if (!s.bendValid[bend]) {
                cell(l, wheel, line, kHealthy, "?");
                continue;
            }
            int v = s.bends[bend];
            char value[16];
            if (bend < kBendSpring)
                _snprintf_s(value, sizeof(value), _TRUNCATE, v ? "%+.1f" : "%.1f", v / 10.0);
            else
                _snprintf_s(value, sizeof(value), _TRUNCATE, "%d%%", v);
            Rgb colour = severity(std::abs(v), bendScale(bend));
            cell(l, wheel, line, heated(colour, heats[wheel], l.now), value);
        }
        marker(l, line++, markerOf(heats, row.count, l.now));
    }
}

void drawContent(const Layout& l, const uint32_t* record, bool full) {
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

    int last = full ? kDamageFuelSystem : kDamageElectrics;
    for (int field = kDamageEngine; field <= last; ++field) {
        int line = 1 + field;
        int v = fieldOf(record, field);
        text(l, l.left, line, labelColour(&s.fields[field], 1, now), kItemNames[field]);
        formatValue(field, v, value, sizeof(value));
        cell(l, 0, line, heated(severity(v, static_cast<int>(bitsOf(field).mask)), s.fields[field], now),
             value);
        marker(l, line, markerOf(&s.fields[field], 1, now));
    }

    // The per-wheel block: a header, then one line per kind.
    int header = last + 2;
    for (int wheel = 0; wheel < 4; ++wheel) cell(l, wheel, header, kHealthy, kWheelNames[wheel]);
    drawBends(l, header + 1);
    int firstWheelLine = header + 1 + kBendRows;
    if (!full) {
        int line = firstWheelLine;
        text(l, l.left, line, labelColour(s.wheels, 4, now), "Wheel");
        for (int wheel = 0; wheel < 4; ++wheel) {
            bool off = fieldOf(record, kDamageTyre + wheel) == kWheelOff;
            cell(l, wheel, line, heated(off ? kBad : kHealthy, s.wheels[wheel], now),
                 off ? "OFF" : "OK");
        }
        marker(l, line, markerOf(s.wheels, 4, now));
        Rgb fire = flagOf(record, kFlagFire) ? kBad : kHealthy;
        text(l, l.left, line + 1, heated(fire, s.flags[kFlagFire], now), flagName(kFlagFire));
        marker(l, line + 1, markerOf(&s.flags[kFlagFire], 1, now));
        return;
    }
    static const char* const kKinds[4] = {"Tyre", "Suspension", "Brakes", "Body"};
    static const int         kFirst[4] = {kDamageTyre, kDamageSuspension, kDamageBrakes, kDamageBody};
    for (int kind = 0; kind < 4; ++kind) {
        int line = firstWheelLine + kind;
        int first = kFirst[kind];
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
    int   line = kTableLines - 2;
    for (int flag = 0; flag < kFlagCount; ++flag) {
        if (flag == kFlagClutch) {
            x = l.left;
            ++line;
        }
        Rgb colour = flagOf(record, flag) ? kBad : kHealthy;
        text(l, x, line, heated(colour, s.flags[flag], now), flagName(flag));
        x += l.charWidth * static_cast<float>(std::strlen(flagName(flag)) + 2);
    }
    marker(l, kTableLines - 2, markerOf(&s.flags[kFlagFire], 2, now));
    marker(l, kTableLines - 1, markerOf(&s.flags[kFlagClutch], 3, now));
}

bool tableMetrics(int slot, float& charWidth, float& lineHeight, float& ascent) {
    int height = vrTextHeight(slot);
    if (height <= 0) return false;
    charWidth = static_cast<float>(vrTextWidth(slot, "M"));
    lineHeight = static_cast<float>(static_cast<int>(height * kLineSpacing + 0.5f));
    ascent = static_cast<float>(vrTextAscent(slot));
    return charWidth > 0.0f;
}

// The size the table takes in the font `slot` points at. False without that font.
bool tableSize(int slot, bool full, float& width, float& height) {
    float charWidth = 0.0f;
    float lineHeight = 0.0f;
    float ascent = 0.0f;
    if (!tableMetrics(slot, charWidth, lineHeight, ascent)) return false;
    width = charWidth * kTableChars;
    height = lineHeight * (full ? kTableLines : kCompactLines);
    return true;
}

// The table on a canvas already set up top-down in pixels, over a backdrop of its own.
void drawTable(const GlFunctions& gl, int slot, float left, float top, float backdropOpacity,
               bool full, float& width, float& height) {
    const State& s = g_state;
    float        charWidth = 0.0f;
    float        lineHeight = 0.0f;
    float        ascent = 0.0f;
    if (!s.live || !tableMetrics(slot, charWidth, lineHeight, ascent) ||
        !tableSize(slot, full, width, height)) {
        width = 0.0f;
        height = 0.0f;
        return;
    }
    if (backdropOpacity > 0.0f) {
        float pad = charWidth * 0.5f;
        gl.color4f(0.0f, 0.0f, 0.0f, backdropOpacity);
        quad(gl, left - pad, top - pad, left + width + pad, top + height + pad);
    }
    Layout l = {&gl, slot, left, top, charWidth, lineHeight, ascent, nowSeconds()};
    drawContent(l, s.record, full);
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

    bool continuous = s.haveLast && now - s.lastSampleAt <= kResumeSeconds;
    if (continuous)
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

    bool bent = false;
    for (int wheel = 0; wheel < 4; ++wheel)
        bent = bent || fieldOf(record, kDamageSuspension + wheel) != 0;
    damagePhysicsSample(reinterpret_cast<uintptr_t>(live) - s.at[kAtRecordOffset], !bent);
    sampleBends(continuous, now);
}

void damageSimTick() {
    State& s = g_state;
    damagePhysicsSimTick();
    if (!s.waiting || !InterlockedExchange(&s.waiting, 0)) return;

    // Asked again here, because the render thread's answer is up to a tick old: the car may have
    // left, or the crew may have started on it.
    int       index = *reinterpret_cast<const int*>(s.at[kAtPlayerIndex]);
    uint32_t* record = index >= 0 && index < kLiveCarCount ? recordAt(index) : nullptr;
    bool      writable = record && recordOwner(record) == index &&
                    *reinterpret_cast<const int*>(s.at[kAtCrewState]) == 0;
    for (int item = 0; item < kItemCount; ++item) {
        LONG taken = InterlockedExchange(&s.queued[item], 0);
        if (!taken) continue;
        bool done = writable && applyRecordEdit(record, item, static_cast<int>(taken) - 1);
        InterlockedIncrement(done ? &s.applied : &s.dropped);
    }
}

bool damageOverlayDrawPanel(const GlFunctions& gl, int panelWidth, int panelHeight, int x, int y,
                            int fontPixels, float backdropOpacity, bool full, int& width, int& height) {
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
    drawTable(gl, kVrTextOverlay, static_cast<float>(x), static_cast<float>(y), backdropOpacity,
              full, w, h);
    width = static_cast<int>(w + 0.5f);
    height = static_cast<int>(h + 0.5f);
    ++s.panelDraws;
    return width > 0;
}

void trackMapDrawPanel(const GlFunctions& gl, int width, int height) {
    if (!glUsable(gl)) return;
    int x, y, side;
    pribludaMapBox(width, height, x, y, side);
    gl.viewport(0, 0, width, height);
    gl.matrixMode(GL_PROJECTION);
    gl.loadIdentity();
    gl.ortho(0.0, width, height, 0.0, -1.0, 1.0);
    gl.matrixMode(GL_MODELVIEW);
    gl.loadIdentity();
    plainState(gl);
    gl.disable(GL_BLEND);
    trackMapDraw(gl, width, height, x, y, side);
}

void drawFlatWidgets() {
    State& s = g_state;
    if (g_options.vr) return;
    static int show = pribludaReadDamageShow();
    bool damage = g_options.flatDamageOverlay && s.live && show;
    if (!damage && !trackMapReady() && !proximityReady()) return;
    bool full = show == 2;
    GlFunctions gl;
    if (!glResolve(gl) || !glUsable(gl)) return;

    int width = 0;
    int height = 0;
    bool sized = flatTargetActive() ? flatTargetFrameSize(width, height)
                                    : glDrawableSize(gl, width, height);
    if (!sized || width <= 0 || height <= 0) return;

    // Whatever roglv2 still holds in its bins is drawn before the table, not over it.
    rasterFlushPending();

    // A fiftieth of the frame's height at size 1: 22 pixels at 1080.
    int font = static_cast<int>(height * g_options.flatDamageOverlaySize / 50.0f + 0.5f);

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
    float left = 0.0f;
    float top = 0.0f;
    if (damage && vrTextEnsure(gl, kVrTextOverlay, font) && tableSize(kVrTextOverlay, full, w, h)) {
        // Kept on the frame, so 1, 1 is the bottom-right corner at any size. A line whose left end
        // is off the frame would not be drawn at all: glRasterPos refuses a clipped position.
        left = g_options.flatDamageOverlayX * width;
        top = g_options.flatDamageOverlayY * height;
        if (left > width - w) left = width - w;
        if (top > height - h) top = height - h;
        if (left < 0.0f) left = 0.0f;
        if (top < 0.0f) top = 0.0f;
        drawTable(gl, kVrTextOverlay, left, top, 0.45f, full, w, h);
    }
    if (trackMapReady()) trackMapDrawPanel(gl, width, height);
    if (proximityReady()) {
        // The map restores the full viewport and leaves blending disabled.
        plainState(gl);
        gl.enable(GL_BLEND);
        gl.blendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        proximityDraw(gl, width, height);
    }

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
            logf("damage: table drawn on the %dx%d %s, font %d px, %.0fx%.0f at %.0f,%.0f", width,
                 height, flatTargetActive() ? "off-screen frame" : "window", font, w, h, left, top);
        }
    }
}

// -- the editor --------------------------------------------------------------------------------------

const char* damageEditRefusal() {
    const char* why = nullptr;
    if (!playerRecord(why)) return "Car damage can only be edited while driving";
    if (!quickMenuOffline()) return "Car damage can't be edited in multiplayer";
    return nullptr;
}

bool damageEditAvailable() { return !damageEditRefusal(); }

static_assert(kItemFlag - kItemToe == kBendCount && kItemCamber - kItemToe == kBendCamber &&
                  kItemSpring - kItemToe == kBendSpring && kItemDamper - kItemToe == kBendDamper,
              "the bends must sit in the item list in DamageBend's order");

// Whether a value is damage. A bend is read back out of the physics, so a straight one is a
// rounding error away from zero: half the step a drag moves it by.
static bool damaged(int item, float value) {
    if (item < kItemToe || item >= kItemFlag) return value != 0.0f;
    DamageItemRange range;
    damageItemRange(item, range);
    return std::fabs(value) >= range.step * 0.5f;
}

bool damageItemRange(int item, DamageItemRange& range) {
    range = DamageItemRange{};
    if (item < 0 || item >= kItemCount) return false;
    if (item >= kItemFlag) {
        range.high = 1.0f;
        range.toggle = true;
    } else if (item >= kItemSpring) {
        range.high = item >= kItemDamper ? 0.95f : 1.0f;
        range.step = 0.05f;
        range.sweeps = true;
    } else if (item >= kItemToe) {
        // One of GPL's hits bends a toe by up to 11 degrees and a camber by up to 18.
        range.high = item >= kItemCamber ? 20.0f : 12.0f;
        range.low = -range.high;
        range.step = 0.1f;
        range.sweeps = true;
    } else {
        range.high = static_cast<float>(bitsOf(item).mask);
        range.sweeps = item == kDamageEngine;
    }
    return true;
}

bool damageItemValue(int item, float& value) {
    if (item < 0 || item >= kItemCount) return false;
    const char*     why = nullptr;
    const uint32_t* record = playerRecord(why);
    if (!record) return false;
    if (item >= kItemToe && item < kItemFlag) return damageBendRead(item - kItemToe, value);

    // An edit still on its way is what the car is about to have.
    if (LONG waiting = g_state.queued[item]) {
        value = static_cast<float>(waiting - 1);
        return true;
    }
    uint32_t copy[kRecordWords];
    if (!readRecord(record, copy)) std::memcpy(copy, g_state.record, sizeof(copy));
    if (item >= kItemFlag) {
        value = flagOf(copy, item - kItemFlag) ? 1.0f : 0.0f;
        return true;
    }
    value = static_cast<float>(fieldOf(copy, item));
    return true;
}

void damageItemText(int item, char* out, size_t size) {
    float value = 0.0f;
    if (!damageItemValue(item, value)) {
        _snprintf_s(out, size, _TRUNCATE, "?");
    } else if (item >= kItemFlag) {
        _snprintf_s(out, size, _TRUNCATE, "%s", value != 0.0f ? "yes" : "no");
    } else if (item >= kItemSpring) {
        int percent = static_cast<int>(value * 100.0f + 0.5f);
        _snprintf_s(out, size, _TRUNCATE, "%d%%", percent > 0 ? percent : 0);
    } else if (item >= kItemToe) {
        // Under half a tenth of a degree reads as straight, without a sign that flickers.
        if (value > -0.05f && value < 0.05f) value = 0.0f;
        _snprintf_s(out, size, _TRUNCATE, value != 0.0f ? "%+.1f" : "%.1f", value);
    } else if (item == kDamageEngine) {
        _snprintf_s(out, size, _TRUNCATE, "%d%%", enginePercent(static_cast<int>(value)));
    } else if (isTyre(item) && value >= kWheelOff) {
        _snprintf_s(out, size, _TRUNCATE, "Off");
    } else {
        _snprintf_s(out, size, _TRUNCATE, "%d", static_cast<int>(value));
    }
}

const char* damageItemRefusal(int item) {
    if (item < 0 || item >= kItemCount) return "There is no such part";
    if (const char* refusal = damageEditRefusal()) return refusal;
    const char*     why = nullptr;
    const uint32_t* record = playerRecord(why);
    if (!record) return "Car damage can only be edited while driving";
    // Every edit is applied from that hook.
    if (!taskRateBgHooked()) return "Car damage can't be edited: no hook on GPL's physics, see gplvr.log";
    if (*reinterpret_cast<const int*>(g_state.at[kAtCrewState]) != 0)
        return "The pit crew is working on the car";
    if (item >= kItemToe && item < kItemFlag) return damageBendRefusal();
    if (isTyre(item) && fieldOf(record, item) == kWheelOff) return damageRefitRefusal();
    return nullptr;
}

bool damageItemSet(int item, float value) {
    State&          s = g_state;
    DamageItemRange range;
    if (!damageItemRange(item, range) || damageItemRefusal(item)) {
        ++s.refusedEdits;
        return false;
    }
    if (value < range.low) value = range.low;
    if (value > range.high) value = range.high;

    bool bend = item >= kItemToe && item < kItemFlag;
    if (!bend)
        value = static_cast<float>(static_cast<int>(value + 0.5f));
    else if (std::fabs(value) < range.step * 0.01f)
        value = 0.0f;  // a drag's rounding is not a bend
    float now = 0.0f;
    if (damageItemValue(item, now) && now == value) return false;

    if (bend) {
        damageBendWrite(item - kItemToe, value);
    } else {
        InterlockedExchange(&s.queued[item], static_cast<LONG>(value) + 1);
        InterlockedExchange(&s.waiting, 1);
    }
    ++s.edits;
    s.lastEdit = item;
    s.lastEditValue = value;
    return true;
}

bool damageItemSweep(int item, float amount) {
    State& s = g_state;
    float  current = 0.0f;
    if (amount == 0.0f || !damageItemValue(item, current)) return false;
    if (item >= kItemToe) return damageItemSet(item, current + amount);

    double now = nowSeconds();
    if (now - s.nudgedAt > kNudgeGapSeconds) s.pending = amount > 0.0f ? 0.999f : -0.999f;
    s.nudgedAt = now;
    s.pending += amount;
    int steps = static_cast<int>(s.pending);
    if (!steps) return false;
    s.pending -= static_cast<float>(steps);
    if (damageItemSet(item, current + static_cast<float>(steps))) return true;
    // At a limit, or refused: nothing carries over to the next push.
    s.pending = 0.0f;
    return false;
}

bool damageRepairAll(const char*& left) {
    State& s = g_state;
    left = nullptr;
    bool changed = false;
    for (int item = 0; item < kItemCount; ++item) {
        float value = 0.0f;
        // A wheel that is off on a moving car, a bend gplvr cannot reach, or the pit crew at work.
        // The retirement reason is not on the list: clearing the damage does not bring a retired
        // car back.
        bool        read = damageItemValue(item, value);
        const char* why = damageItemRefusal(item);
        if (why && !left && (!read || damaged(item, value))) left = why;
        if (!why && read && damaged(item, value)) changed = damageItemSet(item, 0.0f) || changed;
    }
    if (changed) {
        s.lastEdit = kItemCount;
        logf("damage: the whole car repaired by the VR menu%s%s", left ? " -- except: " : "",
             left ? left : "");
    }
    return changed;
}

bool damageFormatStatus(char* out, size_t size) {
    State&   s = g_state;
    unsigned applied = 0;
    unsigned dropped = 0;
    damagePhysicsCounts(applied, dropped);
    applied += static_cast<unsigned>(InterlockedExchange(&s.applied, 0));
    dropped += static_cast<unsigned>(InterlockedExchange(&s.dropped, 0));
    if (!s.worse && !s.better && !s.edits && !s.refusedEdits && !applied && !dropped) return false;
    char last[64] = "";
    if (s.edits && s.lastEdit == kItemCount)
        _snprintf_s(last, sizeof(last), _TRUNCATE, " (last: whole car repaired)");
    else if (s.edits && s.lastEdit >= 0)
        _snprintf_s(last, sizeof(last), _TRUNCATE, " (last: %s to %.2f)", kItemNames[s.lastEdit],
                    s.lastEditValue);
    _snprintf_s(out, size, _TRUNCATE,
                "damage: %u change%s worse, %u better, %u edit%s%s, %u refused, %u applied on the "
                "sim thread, %u dropped there; drawn %u on the panel, %u flat; record d1 %08X d2 "
                "%08X d3 %08X",
                s.worse, s.worse == 1 ? "" : "s", s.better, s.edits, s.edits == 1 ? "" : "s", last,
                s.refusedEdits, applied, dropped, s.panelDraws, s.flatDraws, s.record[1],
                s.record[2], s.record[3]);
    s.worse = 0;
    s.better = 0;
    s.edits = 0;
    s.refusedEdits = 0;
    s.panelDraws = 0;
    s.flatDraws = 0;
    return true;
}

}  // namespace gplvr
