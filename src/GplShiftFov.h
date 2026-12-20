#pragma once

#include "Log.h"
#include "Pe.h"

#include <cstring>

namespace gplvr {
namespace {

// GPLshift 0.7.9.0 sets a byte when its resolution handler enters TripleHead2Go
// mode and clears it on exit. Follow both branches and require the same writable byte.
struct ShiftFov {
    const volatile uint8_t* triple = nullptr;
    const volatile uint8_t* fullHd = nullptr;
    const volatile uint8_t* zoomOff = nullptr;
};

static ShiftFov shiftFovFlags(HMODULE module) {
    ModuleImage image;
    if (!getModuleImage(module, image)) {
        logf("window: GPLshift image unavailable, keeping widescreenFix");
        return {};
    }
    constexpr uint8_t ratio[] = {0xDB, 0x44, 0x24, 0x08, 0xDA, 0x74, 0x24, 0x0C, 0xDB, 0x1D};
    constexpr uint8_t branch[] = {0x03, 0x73, 0x6C, 0x80, 0x3D};
    constexpr uint8_t clear[] = {1, 0x0F, 0x85, 0xAB, 0, 0, 0, 0xC6, 0x05};
    constexpr uint8_t maximum[] = {0, 0, 0x22, 0x40};
    auto hits = findAll(image.textBegin, image.textEnd, ratio, sizeof(ratio));
    const uint8_t* flag = nullptr;
    int matches = 0;
    for (auto p : hits) {
        logf("window: GPLshift aspect ratio candidate %p", p);
        if (image.textEnd - p < 154 || p[14] != 0x83 || p[15] != 0x3D ||
            std::memcmp(p + 10, p + 16, 4) || std::memcmp(p + 20, branch, sizeof(branch)) ||
            std::memcmp(p + 29, clear, sizeof(clear)) || p[42] != 0) continue;
        auto enter = p + 23 + p[22];
        if (enter[0] != 0xC6 || enter[1] != 5 || enter[6] != 1 ||
            enter[7] != 0xC7 || enter[8] != 5 ||
            std::memcmp(enter + 13, maximum, sizeof(maximum))) continue;
        std::memcpy(&flag, p + 25, sizeof(flag));
        logf("window: GPLshift TripleHead2Go flag candidate %p", flag);
        if (std::memcmp(p + 25, p + 38, 4) || std::memcmp(p + 25, enter + 2, 4) ||
            !isWritable(image, flag)) continue;
        ++matches;
    }
    if (matches != 1 || hits.size() != 1) {
        logf("window: GPLshift aspect candidates %u, verified %d, keeping widescreenFix",
             static_cast<unsigned>(hits.size()), matches);
        return {};
    }
    ShiftFov result;
    result.triple = flag;

    // At 1920x1080 GPLshift also scales zoom. With zoom off its input handler restores
    // the original FOV unless the TripleHead2Go byte is set.
    constexpr uint8_t hd[] = {0x81, 0x7C, 0x24, 0x0C, 0x38, 4, 0, 0, 0x75, 0x3C,
                              0x81, 0x7C, 0x24, 8, 0x80, 7, 0, 0, 0x75, 0x32};
    auto sizes = findAll(image.textBegin, image.textEnd, hd, sizeof(hd));
    auto uses = findAll(image.textBegin, image.textEnd, &flag, sizeof(flag));
    int gates = 0;
    const uint8_t* off = nullptr;
    constexpr uint8_t test[] = {1, 0x75, 0x0D, 0x80, 0x3D};
    constexpr uint8_t restore[] = {1, 0x0F, 0x85, 0x82, 1, 0, 0};
    for (auto ref : uses) {
        if (ref - image.textBegin < 11 || image.textEnd - ref < 11 ||
            ref[-11] != 0x80 || ref[-10] != 0x3D ||
            std::memcmp(ref - 5, test, sizeof(test)) ||
            std::memcmp(ref + 4, restore, sizeof(restore))) continue;
        std::memcpy(&off, ref - 9, sizeof(off));
        ++gates;
    }
    if (sizes.size() == 1 && image.textEnd - sizes.front() >= 86 && gates == 1) {
        auto p = sizes.front();
        const uint8_t* full = nullptr;
        std::memcpy(&full, p + 42, sizeof(full));
        logf("window: GPLshift 1080p candidate %p, flag %p, zoom off %p", p, full, off);
        if (p[40] == 0xC6 && p[41] == 5 && p[46] == 1 && p[70] == 0x80 && p[71] == 0x3D &&
            p[79] == 0xC6 && p[80] == 5 && !p[85] && !std::memcmp(p + 42, p + 72, 4) &&
            !std::memcmp(p + 42, p + 81, 4) && isWritable(image, full) && isWritable(image, off)) {
            result.fullHd = full;
            result.zoomOff = off;
            return result;
        }
    }
    logf("window: GPLshift 1080p detection unavailable (%u sizes, %d gates), checking triples only",
         static_cast<unsigned>(sizes.size()), gates);
    return result;
}

static bool shiftFovActive(float fov) {
    static ShiftFov flags = []() -> ShiftFov {
        HMODULE module = GetModuleHandleA("GPLshift.dll");
        if (!module) {
            logf("window: GPLshift.dll absent, keeping widescreenFix");
            return {};
        }
        return shiftFovFlags(module);
    }();
    if (!flags.triple) return false;
    int triple = *flags.triple;
    int full = flags.fullHd ? *flags.fullHd : -1;
    int off = flags.zoomOff ? *flags.zoomOff : -1;
    bool active = triple == 1 || (full == 1 && off == 0);
    int state = (triple << 18) + ((full + 1) << 9) + off + 1;
    static int last = -1, reports = 0;
    if (state != last && reports < 12) {
        ++reports;
        last = state;
        logf("window: GPLshift TripleHead2Go=%d 1080p=%d zoomOff=%d, cockpit %.1f degrees, "
             "widescreenFix %s", triple, full, off, fov * 57.29578, active ? "skipped" : "enabled");
    }
    return active;
}

}  // namespace
}  // namespace gplvr
