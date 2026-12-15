#include "DamagePhysics.h"

#include "CodeProbe.h"
#include "Log.h"
#include "TaskRate.h"

#include <windows.h>

#include <cmath>
#include <cstring>

namespace gplvr {
namespace {

// gplc67.exe addresses, report 114. What each probe's operand names:
enum Slot {
    kAtSetup = 0,      // the player's setup object, whose fields the garage edits
    kAtToe,            // float[4], radians
    kAtCamber,         // float*[4], radians: handles of the physics' own variables
    kAtSpringRate,     // float[4]
    kAtSpringTravel,   // float[4]: where the spring runs out
    kAtSpringRubber,   // float[4]: the bump rubber's length
    kAtSpringStop,     // float[4]: the bump rubber's force
    kAtSpringCurve,    // float*[4]: the force curve the physics reads
    kAtDamperRebound,  // float[4]
    kAtDamperCurve,    // float*[4]
    kAtDamperShape,    // the lookup table both damper curves are built from
    kAtCount,
};

// One instruction run of gpl_physBreakSpring that names five of them.
constexpr const char* kSpringBytes =
    "8B 0C 85 ?? ?? ?? ?? 8B 14 85 ?? ?? ?? ?? D9 04 85 ?? ?? ?? ?? 51 8B 0C 85 ?? ?? ?? ?? 52 "
    "8B 14 85 ?? ?? ?? ?? D8 C9";

constexpr CodeProbe kOperands[kAtCount] = {
    {0x0049EAD8, "gpl_physCarSetup's camber loop (the setup object)",
     "56 B9 ?? ?? ?? ?? E8 ?? ?? ?? ?? 51 8D 04 B5 ?? ?? ?? ?? D9 1C 24 50 E8", 2, 0x00775408, 0},
    {0x0049E6C0, "gpl_physBendToe",
     "E8 ?? ?? ?? ?? DC 1D ?? ?? ?? ?? D9 44 24 08 DF E0 F6 C4 41 75 02 D9 E0 D8 0D ?? ?? ?? ?? "
     "8B 44 24 04 D8 2C 85 ?? ?? ?? ?? D9 1C 85 ?? ?? ?? ?? C3",
     37, 0x0078AB78, 0},
    {0x0049E700, "gpl_physBendCamber", "8B 44 24 04 8B 0C 85 ?? ?? ?? ?? D9 01", 7, 0x0078A9B0, 0},
    {0x0049E778, "gpl_physBreakSpring's rate", kSpringBytes, 17, 0x0055C988, 0},
    {0x0049E778, "gpl_physBreakSpring's travel", kSpringBytes, 25, 0x0055C998, 0},
    {0x0049E778, "gpl_physBreakSpring's bump rubber", kSpringBytes, 10, 0x0055C9A8, 0},
    {0x0049E778, "gpl_physBreakSpring's bump stop", kSpringBytes, 3, 0x0055C9B8, 0},
    {0x0049E778, "gpl_physBreakSpring's curves", kSpringBytes, 33, 0x0055CB68, 0},
    {0x0049E7EC, "gpl_physWeakenDamper's rebound",
     "D9 80 ?? ?? ?? ?? D8 25 ?? ?? ?? ?? D9 80 ?? ?? ?? ?? D8 25", 2, 0x0055C9D8, 0},
    {0x0049E821, "gpl_physWeakenDamper's curves", "8B 88 ?? ?? ?? ?? 51 D9 1C 24 51 DD D8 E8", 2,
     0x0055D088, 0},
    {0x0049E608, "gpl_physDamperCurveBuild's shape table",
     "D9 44 24 0C D8 0D ?? ?? ?? ?? 51 D9 E0 D9 1C 24 68 ?? ?? ?? ?? E8 ?? ?? ?? ?? D8 4C 24 24",
     17, 0x0055CB78, 0},
};

// The functions called and the offsets read, each at its own bytes.
constexpr uintptr_t kPhysBreakSpring = 0x0049E740;
constexpr uintptr_t kPhysWeakenDamper = 0x0049E7B0;
constexpr uintptr_t kTyreReset = 0x004A1B10;
constexpr uintptr_t kCurveLookup = 0x004A7FEB;

constexpr CodeProbe kLayout[] = {
    {kPhysBreakSpring, "gpl_physBreakSpring",
     "D9 05 ?? ?? ?? ?? D8 64 24 08 D8 15 ?? ?? ?? ?? DF E0 F6 C4 41 75 08 DD D8 D9 05 ?? ?? ?? ?? "
     "D8 15 ?? ?? ?? ?? DF E0 F6 C4 01 74 08 DD D8 D9 05 ?? ?? ?? ?? 8B 44 24 04",
     -1, 0, 0},
    {kPhysWeakenDamper, "gpl_physWeakenDamper",
     "D9 05 ?? ?? ?? ?? D8 64 24 08 D8 15 ?? ?? ?? ?? DF E0 F6 C4 41 75 08 DD", -1, 0, 0},
    // The tyre reset names the same setup object, for the new tyre's pressure.
    {kTyreReset, "gpl_tyreReset", "56 8B 74 24 08 56 B9 ?? ?? ?? ?? E8 ?? ?? ?? ?? 8B C6 D9 05", 7,
     0x00775408, 0},
    {kCurveLookup, "gpl_curveLookup",
     "55 8B EC 83 EC 04 52 8B 45 08 D9 45 0C D8 20 D8 48 04 DB 55 FC 8B 55 FC 0B D2 79 06", -1, 0,
     0},
    {0x00488C90, "gpl_setupCamberRadGet (setup +0x166)",
     "8B 44 24 04 D9 84 81 66 01 00 00 C2 04 00", -1, 0, 0},
    {0x00488CC0, "gpl_setupToeGet (setup +0x2AF)",
     "8B 44 24 04 D9 84 81 AF 02 00 00 D8 0D ?? ?? ?? ?? C2 04 00", -1, 0, 0},
    {0x0049E9A2, "gpl_physCarSetup (the car's dimensions at car +0x2F4)",
     "8B B8 F4 02 00 00 83 C4 04 B9", -1, 0, 0},
    {0x0049EFDA, "gpl_physCarSetup's rear hub angle (dimensions +0x3C and +0x68)",
     "D9 47 3C D8 0D ?? ?? ?? ?? D9 47 68 D9 C9 D9 F3", -1, 0, 0},
    {0x0046C161, "gpl_carUpdateDerivedState (speed at car +0x4F8)", "D9 FA DD D9 D9 9E F8 04 00 00",
     -1, 0, 0},
};

typedef int(__cdecl* BendFn)(int wheel, float severity);
typedef void(__cdecl* TyreResetFn)(int wheel);
typedef double(__cdecl* CurveLookupFn)(const void* table, float at);

constexpr uintptr_t kSetupCamber = 0x166;  // float[4], radians, static deflection included
constexpr uintptr_t kSetupToe = 0x2AF;     // float[2], per axle
constexpr uintptr_t kCarDimensions = 0x2F4;
constexpr uintptr_t kCarSpeed = 0x4F8;  // m/s
constexpr int       kCurveFirst = 3;    // a curve's floats start 12 bytes into it

constexpr float kDegrees = 57.295779513f;
constexpr float kMaxDamperDamage = 0.95f;  // gpl_physWeakenDamper leaves a twentieth

// gpl_carStoppedInStall asks for a squared speed under 6.
constexpr float kStandingSpeed = 2.449f;

// What the arithmetic may be off by on an undamaged car: a hundredth of a degree, a hundredth of
// a spring.
constexpr float  kAngleTolerance = 0.01f;
constexpr float  kShareTolerance = 0.01f;
constexpr double kMismatchSeconds = 2.0;

const char* const kBendNames[kBendCount] = {
    "LF toe",    "RF toe",    "LF camber", "RF camber", "LR camber", "RR camber", "LF spring",
    "RF spring", "LR spring", "RR spring", "LF damper", "RF damper", "LR damper", "RR damper",
};

struct Physics {
    bool      tried = false;
    bool      resolved = false;
    uintptr_t at[kAtCount] = {};

    // The setup arithmetic has agreed with an undamaged car.
    bool     verified = false;
    LONGLONG mismatchSince = 0;
    bool     reportedMismatch = false;

    // The player's car and record, set by the render thread's sample.
    uintptr_t car = 0;
    uint32_t* record = nullptr;

    // Left by the render thread, taken by the sim thread. The value is written before its flag.
    float         bend[kBendCount] = {};
    volatile LONG bendWaiting[kBendCount] = {};
    int           refitLevel[4] = {};
    volatile LONG refitWaiting[4] = {};
    // Anything waiting at all, so an idle tick costs one read.
    volatile LONG waiting = 0;

    volatile LONG applied = 0;
    volatile LONG dropped = 0;
};

Physics g_physics;

float floatAt(uintptr_t address) { return *reinterpret_cast<const volatile float*>(address); }

void resolve() {
    Physics& p = g_physics;
    if (p.tried) return;
    p.tried = true;

    char why[512];
    for (const CodeProbe& probe : kLayout) {
        uintptr_t unused = 0;
        if (codeProbeRead(probe, unused, why, sizeof(why))) continue;
        logf("damage: toe, camber, spring, damper and wheel refits are off -- %s", why);
        return;
    }
    for (int slot = 0; slot < kAtCount; ++slot) {
        if (codeProbeRead(kOperands[slot], p.at[slot], why, sizeof(why))) continue;
        logf("damage: toe, camber, spring, damper and wheel refits are off -- %s", why);
        return;
    }
    if (!taskRateBgHooked()) {
        logf("damage: toe, camber, spring, damper and wheel refits are off -- bgSleep is not "
             "redirected (see the tick: lines), and they are applied from there");
        return;
    }
    p.resolved = true;
    logf("damage: suspension physics found -- setup 0x%08X, toe 0x%08X, camber 0x%08X, spring "
         "curves 0x%08X, damper curves 0x%08X; edits are applied on the sim thread",
         static_cast<unsigned>(p.at[kAtSetup]), static_cast<unsigned>(p.at[kAtToe]),
         static_cast<unsigned>(p.at[kAtCamber]), static_cast<unsigned>(p.at[kAtSpringCurve]),
         static_cast<unsigned>(p.at[kAtDamperCurve]));
}

// -- what gpl_physCarSetup writes -------------------------------------------------------------------

// Radians, the same for both front wheels: half the axle's toe at 0.04 a unit.
float setupToe() { return floatAt(g_physics.at[kAtSetup] + kSetupToe) * 0.04f * 0.5f; }

// Radians. The rear hubs' own lean is taken off the setup's camber.
bool setupCamber(int wheel, float& value) {
    const Physics& p = g_physics;
    value = floatAt(p.at[kAtSetup] + kSetupCamber + 4 * wheel);
    if (wheel < 2) return true;
    uintptr_t dimensions = *reinterpret_cast<const uintptr_t*>(p.car + kCarDimensions);
    if (!dimensions) return false;
    value -= std::atan2(floatAt(dimensions + 0x68), floatAt(dimensions + 0x3C) * 0.5f);
    return true;
}

// The spring curve's second float is the force a centimetre in: the rate's share, which damage
// scales, and the bump rubber's, which it does not.
bool springDamage(int wheel, float& value) {
    const Physics& p = g_physics;
    uintptr_t      curve = reinterpret_cast<const uintptr_t*>(p.at[kAtSpringCurve])[wheel];
    float          rate = floatAt(p.at[kAtSpringRate] + 4 * wheel);
    float          rubber = floatAt(p.at[kAtSpringRubber] + 4 * wheel);
    if (!curve || rate == 0.0f) return false;
    float at = 0.01f;
    float contact = floatAt(p.at[kAtSpringTravel] + 4 * wheel) - rubber;
    float stop = 0.0f;
    if (at > contact) {
        if (rubber == 0.0f) return false;
        float share = (at - contact) / rubber;
        stop = share * share * share * floatAt(p.at[kAtSpringStop] + 4 * wheel);
    }
    value = 1.0f - (floatAt(curve + 4 * (kCurveFirst + 1)) - stop) / (at * rate);
    return true;
}

// The damper curve's first float: the shape table at its far end, times the rebound setting.
bool damperDamage(int wheel, float& value) {
    const Physics& p = g_physics;
    uintptr_t      curve = reinterpret_cast<const uintptr_t*>(p.at[kAtDamperCurve])[wheel];
    if (!curve) return false;
    auto  lookup = reinterpret_cast<CurveLookupFn>(kCurveLookup);
    float shape = static_cast<float>(
        lookup(reinterpret_cast<const void*>(p.at[kAtDamperShape]), 0.35f * 0.7f));
    float force = (floatAt(p.at[kAtDamperRebound] + 4 * wheel) + 37.5f) * 0.004f;
    float whole = shape * force * 0.7f;
    if (whole == 0.0f) return false;
    value = 1.0f - floatAt(curve + 4 * kCurveFirst) / whole;
    return true;
}

uintptr_t camberVariable(int wheel) {
    return reinterpret_cast<const uintptr_t*>(g_physics.at[kAtCamber])[wheel];
}

// The bend as the physics has it now.
bool readBend(int bend, float& value) {
    const Physics& p = g_physics;
    bool           read = false;
    if (bend >= kBendDamper) {
        read = damperDamage(bend - kBendDamper, value);
    } else if (bend >= kBendSpring) {
        read = springDamage(bend - kBendSpring, value);
    } else if (bend >= kBendCamber) {
        int       wheel = bend - kBendCamber;
        uintptr_t variable = camberVariable(wheel);
        float     healthy = 0.0f;
        read = variable && setupCamber(wheel, healthy);
        if (read) value = (floatAt(variable) - healthy) * kDegrees;
    } else {
        value = (floatAt(p.at[kAtToe] + 4 * bend) - setupToe()) * kDegrees;
        read = true;
    }
    return read && std::isfinite(value);
}

// On the sim thread.
bool applyBend(int bend, float value) {
    const Physics& p = g_physics;
    if (bend >= kBendDamper) {
        reinterpret_cast<BendFn>(kPhysWeakenDamper)(bend - kBendDamper, value);
        return true;
    }
    if (bend >= kBendSpring) {
        reinterpret_cast<BendFn>(kPhysBreakSpring)(bend - kBendSpring, value);
        return true;
    }
    if (bend >= kBendCamber) {
        int       wheel = bend - kBendCamber;
        uintptr_t variable = camberVariable(wheel);
        float     healthy = 0.0f;
        if (!variable || !setupCamber(wheel, healthy)) return false;
        *reinterpret_cast<volatile float*>(variable) = healthy + value / kDegrees;
        return true;
    }
    *reinterpret_cast<volatile float*>(p.at[kAtToe] + 4 * bend) = setupToe() + value / kDegrees;
    return true;
}

int tyreState(const uint32_t* record, int wheel) { return (record[2] >> (8 + 2 * wheel)) & 3; }

bool standing() { return floatAt(g_physics.car + kCarSpeed) < kStandingSpeed; }

// On the sim thread: what the pit crew does (gpl_pitCrewWheelStep), in its order.
bool applyRefit(int wheel, int level) {
    const Physics& p = g_physics;
    if (tyreState(p.record, wheel) != 3 || !standing()) return false;
    reinterpret_cast<TyreResetFn>(kTyreReset)(wheel);
    auto*    word = reinterpret_cast<volatile LONG*>(p.record + 2);
    int      shift = 8 + 2 * wheel;
    uint32_t mask = 3u << shift;
    for (;;) {
        LONG old = *word;
        LONG next = static_cast<LONG>((static_cast<uint32_t>(old) & ~mask) |
                                      (static_cast<uint32_t>(level) << shift));
        if (InterlockedCompareExchange(word, next, old) == old) return true;
    }
}

}  // namespace

void damagePhysicsSample(uintptr_t car, uint32_t* record, bool suspensionUndamaged) {
    Physics& p = g_physics;
    resolve();
    p.car = car;
    p.record = record;
    // Nothing can have been edited before this has held, so a bend on a car without suspension
    // damage is the arithmetic's own error.
    if (!p.resolved || p.verified || !suspensionUndamaged) {
        p.mismatchSince = 0;
        return;
    }

    for (int bend = 0; bend < kBendCount; ++bend) {
        float value = 0.0f;
        float tolerance = bend < kBendSpring ? kAngleTolerance : kShareTolerance;
        bool  read = readBend(bend, value);
        if (read && std::fabs(value) <= tolerance) continue;

        // The setup may not have reached the physics yet on the first frames of a drive.
        LARGE_INTEGER now;
        LARGE_INTEGER frequency;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&frequency);
        if (!p.mismatchSince) p.mismatchSince = now.QuadPart;
        double waited = static_cast<double>(now.QuadPart - p.mismatchSince) /
                        static_cast<double>(frequency.QuadPart);
        if (waited >= kMismatchSeconds && !p.reportedMismatch) {
            p.reportedMismatch = true;
            logf("damage: suspension bends cannot be edited -- the car has no suspension damage, "
                 "and its %s reads %s%.4f away from its setup. gplvr's arithmetic for it is not "
                 "this executable's; it goes on checking.",
                 kBendNames[bend], read ? "" : "unreadable, ", value);
        }
        return;
    }
    p.verified = true;
    logf("damage: the undamaged car's toe, camber, springs and dampers match its setup -- front "
         "toe %.3f deg, camber variables %08X %08X %08X %08X; bends can be edited",
         setupToe() * kDegrees, static_cast<unsigned>(camberVariable(0)),
         static_cast<unsigned>(camberVariable(1)), static_cast<unsigned>(camberVariable(2)),
         static_cast<unsigned>(camberVariable(3)));
}

const char* damageBendRefusal() {
    const Physics& p = g_physics;
    if (!p.resolved) return "Suspension bends can't be edited in this GPL executable, see gplvr.log";
    if (!p.verified) return "Suspension bends can be edited once the car has driven out undamaged";
    return nullptr;
}

bool damageBendRead(int bend, float& value) {
    const Physics& p = g_physics;
    if (bend < 0 || bend >= kBendCount || damageBendRefusal()) return false;
    if (p.bendWaiting[bend]) {
        value = p.bend[bend];
        return true;
    }
    return readBend(bend, value);
}

void damageBendWrite(int bend, float value) {
    Physics& p = g_physics;
    if (bend < 0 || bend >= kBendCount || damageBendRefusal()) return;
    if (bend >= kBendSpring) {
        float most = bend >= kBendDamper ? kMaxDamperDamage : 1.0f;
        if (value < 0.0f) value = 0.0f;
        if (value > most) value = most;
    }
    p.bend[bend] = value;
    InterlockedExchange(&p.bendWaiting[bend], 1);
    InterlockedExchange(&p.waiting, 1);
}

const char* damageRefitRefusal() {
    if (!g_physics.resolved)
        return "A lost wheel can't be fitted in this GPL executable, see gplvr.log";
    if (!g_physics.car || !standing()) return "Stop the car to fit the wheel back";
    return nullptr;
}

void damageWheelRefit(int wheel, int level) {
    Physics& p = g_physics;
    if (wheel < 0 || wheel > 3 || damageRefitRefusal()) return;
    p.refitLevel[wheel] = level < 0 ? 0 : (level > 2 ? 2 : level);
    InterlockedExchange(&p.refitWaiting[wheel], 1);
    InterlockedExchange(&p.waiting, 1);
}

int damageWheelRefitPending(int wheel) {
    const Physics& p = g_physics;
    return wheel >= 0 && wheel < 4 && p.refitWaiting[wheel] ? p.refitLevel[wheel] : -1;
}

void damageSimTick() {
    Physics& p = g_physics;
    if (!p.waiting || !InterlockedExchange(&p.waiting, 0)) return;
    for (int wheel = 0; wheel < 4; ++wheel) {
        if (!InterlockedExchange(&p.refitWaiting[wheel], 0)) continue;
        InterlockedIncrement(applyRefit(wheel, p.refitLevel[wheel]) ? &p.applied : &p.dropped);
    }
    for (int bend = 0; bend < kBendCount; ++bend) {
        if (!InterlockedExchange(&p.bendWaiting[bend], 0)) continue;
        InterlockedIncrement(applyBend(bend, p.bend[bend]) ? &p.applied : &p.dropped);
    }
}

void damagePhysicsCounts(unsigned& applied, unsigned& dropped) {
    applied = static_cast<unsigned>(InterlockedExchange(&g_physics.applied, 0));
    dropped = static_cast<unsigned>(InterlockedExchange(&g_physics.dropped, 0));
}

}  // namespace gplvr
