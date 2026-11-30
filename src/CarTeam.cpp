#include "CarTeam.h"

#include "DataRebase.h"
#include "Log.h"
#include "Pe.h"
#include "baked_gpl/CarWalkAddresses.h"

#include <windows.h>

#include <cstdio>
#include <cstring>

namespace gplvr {
namespace {

// gpl_driverGetTeamIndex: push [esp+4]; call gpl_driverRecordOf; push eax; call
// mod_driverRecordTeamIndex; pop ecx; pop ecx; ret.
constexpr uintptr_t     kDriverGetTeamIndex = 0x00985AA6;
constexpr unsigned char kDriverGetTeamIndexCode[18] = {0xFF, 0x74, 0x24, 0x04, 0xE8, 0x31,
                                                       0x95, 0xAE, 0xFF, 0x50, 0xE8, 0x0A,
                                                       0xFB, 0xFF, 0xFF, 0x59, 0x59, 0xC3};

// gpl_driverDataOf: mov eax, [esp+4]; push eax; call gpl_driverRecordOf; mov eax, [eax+6Ch];
// add esp, 4; ret. No data operand, so the same bytes on every link.
constexpr uintptr_t     kDriverDataOf = 0x004A5A30;
constexpr unsigned char kDriverDataOfCode[17] = {0x8B, 0x44, 0x24, 0x04, 0x50, 0xE8, 0xA6,
                                                 0x95, 0xFC, 0xFF, 0x8B, 0x40, 0x6C, 0x83,
                                                 0xC4, 0x04, 0xC3};

// gpl_carRecordDraw up to the model lookup: sub esp, 14h; push ebx; push ebp; push esi; push edi;
// mov edi, ecx; mov eax, [edi+<field>]; push eax; call.
constexpr unsigned char kDrawHead[] = {0x83, 0xEC, 0x14, 0x53, 0x55, 0x56,
                                       0x57, 0x8B, 0xF9, 0x8B, 0x47};
constexpr int kGemField = 0x20;
constexpr int kStockField = 0x2C;

// Stock 0x4064A0: mov eax, [esp+4]; lea eax, [eax+eax*4]; lea eax, [eax+eax*8];
// lea eax, [eax*8+base]; ret -- 360 * team + base.
constexpr unsigned char kStockLookupHead[] = {0x8B, 0x44, 0x24, 0x04, 0x8D, 0x04, 0x80,
                                              0x8D, 0x04, 0xC0, 0x8D, 0x04, 0xC5};
constexpr uintptr_t kGemRecords = 0x01784AA0;
constexpr int       kGemRecordCount = 50;
constexpr int       kStockRecordCount = 7;
constexpr int       kMaxRecordCount = 256;
constexpr int       kRecordBytes = 360;

// GEM's record step, `imul eax, eax, 168h`, then `add eax, <base>; ret` (69x puts `pop ecx`
// between them). gplc67, ca66 and gt bound the index first with `cmp eax, [<count>]`.
constexpr unsigned char kRecordStep[] = {0x69, 0xC0, 0x68, 0x01, 0x00, 0x00};
// GEM's lookup when it calls a record function of its own: push [esp+4]; call <team>; push eax;
// call <record>; add esp, 8; ret.
constexpr int kLookupSecondCall = 10;

using LookupFn = int(__cdecl*)(int);

enum class Layer { Undecided, Gem, Stock, Unknown };
enum class Route { None, TeamIndex, ModelLookup, DriverData };

struct State {
    Layer       layer = Layer::Undecided;
    bool        routeDecided = false;
    Route       route = Route::None;
    uintptr_t   lookup = 0;
    int         field = 0;
    uintptr_t   records = 0;
    int         recordCount = 0;      // when recordCountAt is 0
    uintptr_t   recordCountAt = 0;    // the mod layer's own team count, read on each ask
    const char* why = nullptr;  // why the layer is Unknown
    bool        faultSaid = false;
    bool        strangeSaid = false;
};

State g_team;

// No C++ objects in here, so structured exception handling is allowed. `faulted` when it threw.
int callGuarded(uintptr_t function, int argument, bool& faulted) {
    faulted = false;
    __try {
        return reinterpret_cast<LookupFn>(function)(argument);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        faulted = true;
        return 0;
    }
}

bool inCode(uintptr_t address, uintptr_t bytes) {
    ModuleImage image;
    if (!getModuleImage(GetModuleHandleA(nullptr), image)) return false;
    for (const Section& section : image.sections) {
        auto begin = reinterpret_cast<uintptr_t>(section.begin);
        auto end = reinterpret_cast<uintptr_t>(section.end);
        if (section.executable && section.hasRawData && address >= begin && address + bytes <= end)
            return true;
    }
    return false;
}

bool matches(uintptr_t address, const unsigned char* code, size_t size) {
    return std::memcmp(reinterpret_cast<const void*>(address), code, size) == 0;
}

// Inside any section of the game's image, .bss-like ones included.
bool inImage(uintptr_t address, uintptr_t bytes) {
    ModuleImage image;
    if (!getModuleImage(GetModuleHandleA(nullptr), image)) return false;
    for (const Section& section : image.sections) {
        auto begin = reinterpret_cast<uintptr_t>(section.begin);
        auto end = reinterpret_cast<uintptr_t>(section.end);
        if (address >= begin && address + bytes <= end) return true;
    }
    return false;
}

uint32_t readU32(uintptr_t address) {
    uint32_t value = 0;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    return value;
}

// The record base and the team count's address out of a function whose first 40 bytes hold GEM's
// record step.
bool recordStep(uintptr_t function, uintptr_t& base, uintptr_t& countAt) {
    constexpr int kScan = 40;
    if (!inCode(function, kScan)) return false;
    auto code = reinterpret_cast<const uint8_t*>(function);
    countAt = 0;
    for (int i = 0; i + static_cast<int>(sizeof(kRecordStep)) + 6 <= kScan; ++i) {
        if (code[i] == 0x3B && code[i + 1] == 0x05) countAt = readU32(function + i + 2);
        if (std::memcmp(code + i, kRecordStep, sizeof(kRecordStep)) != 0) continue;
        int add = i + static_cast<int>(sizeof(kRecordStep));
        if (code[add] == 0x59) ++add;
        if (code[add] != 0x05 || code[add + 5] != 0xC3) return false;
        base = readU32(function + add + 1);
        if (countAt && !inImage(countAt, sizeof(uint32_t))) countAt = 0;
        return inImage(base, kRecordBytes);
    }
    return false;
}

// GEM's records, from the lookup's own step or from the record function its second call reaches.
bool gemRecords(uintptr_t lookup, uintptr_t& base, uintptr_t& countAt) {
    if (recordStep(lookup, base, countAt)) return true;
    if (!inCode(lookup, kLookupSecondCall + 5)) return false;
    auto code = reinterpret_cast<const uint8_t*>(lookup);
    if (code[kLookupSecondCall - 1] != 0x50 || code[kLookupSecondCall] != 0xE8) return false;
    int32_t rel = 0;
    std::memcpy(&rel, code + kLookupSecondCall + 1, sizeof(rel));
    uintptr_t record = lookup + kLookupSecondCall + 5 + static_cast<uintptr_t>(rel);
    return recordStep(record, base, countAt);
}

int recordCountOf(const State& s) {
    if (!s.recordCountAt) return s.recordCount;
    auto count = static_cast<int>(readU32(s.recordCountAt));
    return count < 0 ? 0 : (count > kMaxRecordCount ? kMaxRecordCount : count);
}

void decideLayer() {
    using namespace carwalk;
    State& s = g_team;
    s.layer = Layer::Unknown;

    auto draw = reinterpret_cast<const uint8_t*>(kCarRecordDraw);
    if (!matches(kCarRecordDraw, kDrawHead, sizeof(kDrawHead)) ||
        draw[sizeof(kDrawHead) + 1] != 0x50 || draw[sizeof(kDrawHead) + 2] != 0xE8 ||
        kCarRecordDraw + sizeof(kDrawHead) + 2 != kTeamInstanceCall) {
        s.why = "gpl_carRecordDraw does not start as studied";
    } else {
        s.field = draw[sizeof(kDrawHead)];
        int32_t rel = 0;
        std::memcpy(&rel, draw + sizeof(kDrawHead) + 3, sizeof(rel));
        s.lookup = kTeamInstanceCall + 5 + static_cast<uintptr_t>(rel);
        if (!inCode(s.lookup, 1)) {
            s.why = "gpl_carRecordDraw's team model lookup does not reach code in the game's image";
        } else if (s.field == kGemField) {
            s.layer = Layer::Gem;
            s.recordCount = kGemRecordCount;
            if (!gemRecords(s.lookup, s.records, s.recordCountAt)) {
                s.records = rebase(kGemRecords);
                s.recordCountAt = 0;
                logf("car team: the team model lookup %08X does not end in GEM's `360 * index + "
                     "base` as studied, so the records are taken to be gplc67's, at %08X",
                     static_cast<unsigned>(s.lookup), static_cast<unsigned>(s.records));
            }
        } else if (s.field == kStockField) {
            uint32_t base = 0;
            if (inCode(s.lookup, sizeof(kStockLookupHead) + 5) &&
                matches(s.lookup, kStockLookupHead, sizeof(kStockLookupHead)) &&
                reinterpret_cast<const uint8_t*>(s.lookup)[sizeof(kStockLookupHead) + 4] == 0xC3) {
                std::memcpy(&base, reinterpret_cast<const void*>(s.lookup + sizeof(kStockLookupHead)),
                            sizeof(base));
                s.layer = Layer::Stock;
                s.records = base;
                s.recordCount = kStockRecordCount;
            } else {
                s.why = "gpl_carRecordDraw passes the car's team, but its lookup is not stock "
                        "GPL's `base + 360 * team`";
            }
        } else {
            s.why = "gpl_carRecordDraw passes a render-record field that is neither the driver "
                    "(+0x20) nor the team (+0x2C)";
        }
    }

    if (s.layer == Layer::Unknown) {
        logf("car team: the team model layer is not known -- %s", s.why);
        return;
    }
    char count[96];
    if (s.recordCountAt)
        std::snprintf(count, sizeof(count), "as many as the layer's own count at %08X (%d now)",
                      static_cast<unsigned>(s.recordCountAt), recordCountOf(s));
    else
        std::snprintf(count, sizeof(count), "%d", s.recordCount);
    logf("car team: %s -- gpl_carRecordDraw asks %08X for a car's model with R+0x%02X; team model "
         "records at %08X, %s",
         s.layer == Layer::Gem ? "GEM's team-model layer" : "stock GPL's team-model layer",
         static_cast<unsigned>(s.lookup), static_cast<unsigned>(s.field),
         static_cast<unsigned>(s.records), count);
}

void decideRoute() {
    State& s = g_team;
    s.routeDecided = true;
    if (s.layer == Layer::Undecided) decideLayer();

    if (s.layer == Layer::Stock) {
        if (matches(kDriverDataOf, kDriverDataOfCode, sizeof(kDriverDataOfCode))) {
            s.route = Route::DriverData;
            logf("car team: a car's team is gpl_driverDataOf %08X, the value GPL latches into its "
                 "render record and passes to the lookup",
                 static_cast<unsigned>(kDriverDataOf));
        } else {
            logf("car team: NO car can be identified -- stock layer, but gpl_driverDataOf %08X "
                 "does not hold the code studied",
                 static_cast<unsigned>(kDriverDataOf));
        }
        return;
    }
    if (matches(kDriverGetTeamIndex, kDriverGetTeamIndexCode, sizeof(kDriverGetTeamIndexCode))) {
        s.route = Route::TeamIndex;
        logf("car team: from gpl_driverGetTeamIndex %08X, which holds the code studied",
             static_cast<unsigned>(kDriverGetTeamIndex));
        return;
    }
    if (s.layer == Layer::Gem) {
        s.route = Route::ModelLookup;
        logf("car team: gpl_driverGetTeamIndex %08X does not hold the code studied, so a car's "
             "team is the index of the team model record that gpl_carRecordDraw's own lookup "
             "%08X returns for its driver -- the model GPL draws for it",
             static_cast<unsigned>(kDriverGetTeamIndex), static_cast<unsigned>(s.lookup));
        return;
    }
    logf("car team: NO car can be identified -- gpl_driverGetTeamIndex %08X does not hold the "
         "code studied, and %s. Mirror aims and camera positions are not loaded or saved, and "
         "every car shows GPL's own mirror",
         static_cast<unsigned>(kDriverGetTeamIndex), s.why);
}

}  // namespace

bool carTeamModelLookup(uintptr_t& lookup, int& recordField, const char*& why) {
    State& s = g_team;
    if (s.layer == Layer::Undecided) decideLayer();
    if (s.layer == Layer::Unknown) {
        why = s.why;
        return false;
    }
    lookup = s.lookup;
    recordField = s.field;
    return true;
}

uintptr_t carTeamRecord(int team) {
    State& s = g_team;
    if (s.layer == Layer::Undecided) decideLayer();
    // An unknown layer keeps GEM's records, which is where every studied executable keeps them.
    uintptr_t records = s.records ? s.records : rebase(kGemRecords);
    int       count = s.records ? recordCountOf(s) : kGemRecordCount;
    if (!records || team < 0 || team >= count) return 0;
    return records + static_cast<uintptr_t>(kRecordBytes) * static_cast<uintptr_t>(team);
}

int carTeamOfRecord(uintptr_t record) {
    State& s = g_team;
    if (s.layer == Layer::Undecided) decideLayer();
    uintptr_t records = s.records ? s.records : rebase(kGemRecords);
    int       count = s.records ? recordCountOf(s) : kGemRecordCount;
    if (!records || record < records) return -1;
    uintptr_t offset = record - records;
    if (offset % kRecordBytes != 0) return -1;
    uintptr_t team = offset / kRecordBytes;
    return team < static_cast<uintptr_t>(count) ? static_cast<int>(team) : -1;
}

int carTeamOfDriver(int driver, const char*& why) {
    State& s = g_team;
    why = nullptr;
    if (!s.routeDecided) decideRoute();

    bool faulted = false;
    switch (s.route) {
        case Route::TeamIndex: {
            int team = callGuarded(kDriverGetTeamIndex, driver, faulted);
            if (faulted) {
                why = "gpl_driverGetTeamIndex faulted";
                return -1;
            }
            if (team < 0) why = "gpl_driverGetTeamIndex returned no team";
            return team < 0 ? -1 : team;
        }
        case Route::DriverData: {
            int team = callGuarded(kDriverDataOf, driver, faulted);
            if (faulted) {
                why = "gpl_driverDataOf faulted";
                return -1;
            }
            if (!carTeamRecord(team)) {
                if (!s.strangeSaid) {
                    s.strangeSaid = true;
                    logf("car team: gpl_driverDataOf returned %d for driver %d, outside the %d "
                         "team model records",
                         team, driver, s.recordCount);
                }
                why = "gpl_driverDataOf returned a team outside the team model records";
                return -1;
            }
            return team;
        }
        case Route::ModelLookup: {
            auto record = static_cast<uintptr_t>(
                static_cast<uint32_t>(callGuarded(s.lookup, driver, faulted)));
            if (faulted) {
                if (!s.faultSaid) {
                    s.faultSaid = true;
                    logf("car team: the team model lookup %08X faulted for driver %d",
                         static_cast<unsigned>(s.lookup), driver);
                }
                why = "the team model lookup faulted";
                return -1;
            }
            int team = carTeamOfRecord(record);
            if (team < 0) {
                if (!s.strangeSaid) {
                    s.strangeSaid = true;
                    logf("car team: the team model lookup %08X returned %08X for driver %d, which "
                         "is not a team model record",
                         static_cast<unsigned>(s.lookup), static_cast<unsigned>(record), driver);
                }
                why = "the team model lookup returned something that is not a team model record";
            }
            return team;
        }
        case Route::None:
            break;
    }
    why = "this executable's team model layer is not one gplvr knows";
    return -1;
}

}  // namespace gplvr
