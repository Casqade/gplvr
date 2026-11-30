#include "baked_gpl/CarPoseWrapper.h"

#include "Pe.h"

#include <windows.h>

#include <cstring>

namespace gplvr {
namespace {

constexpr unsigned char kPoseWrapperHead[] = {0x55, 0x8B, 0xEC,        // push ebp; mov ebp, esp
                                              0x56, 0x8B, 0x75, 0x0C,  // push esi; mov esi, [ebp+12]
                                              0xD9, 0x05};             // fld dword [data]
constexpr unsigned char kPoseWrapperBody[] = {0xD9, 0x9E, 0xF8, 0x00, 0x00, 0x00,  // fstp [esi+248]
                                              0x56, 0xFF, 0x75, 0x08};  // push esi; push [ebp+8]
// After the inner call: pop ecx; pop ecx; pop esi; pop ebp; ret.
constexpr unsigned char kPoseWrapperTail[] = {0x59, 0x59, 0x5E, 0x5D, 0xC3};
constexpr unsigned kPoseWrapperData = sizeof(kPoseWrapperHead);
constexpr unsigned kPoseWrapperBodyAt = kPoseWrapperData + 4;
constexpr unsigned kPoseWrapperCall = kPoseWrapperBodyAt + sizeof(kPoseWrapperBody);
constexpr unsigned kPoseWrapperTailAt = kPoseWrapperCall + 5;
constexpr unsigned kPoseWrapperSize = kPoseWrapperTailAt + sizeof(kPoseWrapperTail);

// THE SHAPE. `push ebp; mov ebp, esp` in either encoding, then `push esi; mov esi, [ebp+12]`
// (esi = R); the one call, behind `push esi; push [ebp+8]` (R and I, the wrapper's own two
// arguments); and `pop esi; pop ebp; ret` soon after it.
constexpr unsigned char kPrologueA[] = {0x55, 0x8B, 0xEC};
constexpr unsigned char kPrologueB[] = {0x55, 0x89, 0xE5};
constexpr unsigned char kTakeRecord[] = {0x56, 0x8B, 0x75, 0x0C};
constexpr unsigned char kPassArguments[] = {0x56, 0xFF, 0x75, 0x08};
constexpr unsigned char kEpilogue[] = {0x5E, 0x5D, 0xC3};
constexpr unsigned      kShapeWindow = 160;   // bytes searched for the call
constexpr unsigned      kEpilogueWithin = 24; // bytes after the call the epilogue must start in

template <typename T>
T at(uintptr_t address) {
    T value{};
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}

uintptr_t rel32Target(uintptr_t call) {
    return call + 5 + static_cast<uintptr_t>(at<int32_t>(call + 1));
}

bool inCode(const ModuleImage& image, uintptr_t address) {
    for (const Section& section : image.sections) {
        auto begin = reinterpret_cast<uintptr_t>(section.begin);
        auto end = reinterpret_cast<uintptr_t>(section.end);
        if (section.executable && section.hasRawData && address >= begin && address < end)
            return true;
    }
    return false;
}

// The known wrapper, byte for byte but for its data address. 0 with `why` when it is not.
uintptr_t knownWrapperData(const ModuleImage& image, uintptr_t target, uintptr_t poseFunction,
                           const char*& why) {
    auto bytes = reinterpret_cast<const unsigned char*>(target);
    if (std::memcmp(bytes, kPoseWrapperHead, sizeof(kPoseWrapperHead)) != 0 ||
        std::memcmp(bytes + kPoseWrapperBodyAt, kPoseWrapperBody, sizeof(kPoseWrapperBody)) != 0 ||
        std::memcmp(bytes + kPoseWrapperTailAt, kPoseWrapperTail, sizeof(kPoseWrapperTail)) != 0) {
        why = "its bytes are not the known pose wrapper's";
        return 0;
    }
    uintptr_t call = target + kPoseWrapperCall;
    if (at<uint8_t>(call) != 0xE8 || rel32Target(call) != poseFunction) {
        why = "the known pose wrapper's inner call does not reach it";
        return 0;
    }
    uintptr_t data = at<uint32_t>(target + kPoseWrapperData);
    if (!isWritable(image, reinterpret_cast<const void*>(data)) ||
        !isWritable(image, reinterpret_cast<const void*>(data + 3))) {
        why = "the known pose wrapper's data operand is not a global of the game";
        return 0;
    }
    return data;
}

// A wrapper of the shape described in the header, searched in `size` bytes. False with `why`.
bool shapeMatches(const ModuleImage& image, uintptr_t target, unsigned size,
                  uintptr_t poseFunction, const char*& why) {
    auto bytes = reinterpret_cast<const unsigned char*>(target);
    bool prologue = std::memcmp(bytes, kPrologueA, sizeof(kPrologueA)) == 0 ||
                    std::memcmp(bytes, kPrologueB, sizeof(kPrologueB)) == 0;
    if (!prologue || std::memcmp(bytes + 3, kTakeRecord, sizeof(kTakeRecord)) != 0) {
        why = "it does not open as a pose wrapper does (push ebp; mov ebp, esp; push esi; "
              "mov esi, [ebp+12])";
        return false;
    }

    // Every E8 whose rel32 lands in code counts as a call; exactly one may, and it must be the
    // pose function behind the two pushes of the wrapper's own arguments.
    unsigned poseCall = 0;
    int      poseCalls = 0;
    int      otherCalls = 0;
    unsigned end = size;
    for (unsigned i = 7; i + 5 <= end; ++i) {
        if (bytes[i] != 0xE8) continue;
        uintptr_t to = rel32Target(target + i);
        if (to == poseFunction) {
            ++poseCalls;
            poseCall = i;
            // The function ends at the first epilogue after its call.
            for (unsigned k = i + 5; k + sizeof(kEpilogue) <= size && k <= i + 5 + kEpilogueWithin;
                 ++k) {
                if (std::memcmp(bytes + k, kEpilogue, sizeof(kEpilogue)) == 0) {
                    end = k + sizeof(kEpilogue);
                    break;
                }
            }
            i += 4;  // its operand is not an instruction
        } else if (inCode(image, to)) {
            ++otherCalls;
            i += 4;
        }
    }
    if (poseCalls != 1) {
        why = poseCalls ? "it calls the pose function more than once"
                        : "it does not call the pose function";
        return false;
    }
    if (end == size) {
        why = "no `pop esi; pop ebp; ret` follows its call of the pose function";
        return false;
    }
    if (otherCalls) {
        why = "it calls something besides the pose function";
        return false;
    }
    if (poseCall < 7 + sizeof(kPassArguments) ||
        std::memcmp(bytes + poseCall - sizeof(kPassArguments), kPassArguments,
                    sizeof(kPassArguments)) != 0) {
        why = "its call of the pose function is not behind push esi; push [ebp+8] -- the "
              "arguments it passes are not its own";
        return false;
    }
    return true;
}

}  // namespace

bool carPoseWrapperAccepted(uintptr_t target, uintptr_t poseFunction, uintptr_t& data,
                            const char*& shape, const char*& why) {
    data = 0;
    shape = nullptr;
    ModuleImage image;
    if (!getModuleImage(GetModuleHandleA(nullptr), image)) {
        why = "the game's image could not be read";
        return false;
    }
    unsigned room = 0;
    for (const Section& section : image.sections) {
        auto begin = reinterpret_cast<uintptr_t>(section.begin);
        auto end = reinterpret_cast<uintptr_t>(section.end);
        if (section.executable && section.hasRawData && target >= begin && target < end)
            room = static_cast<unsigned>(end - target);
    }
    if (room < kPoseWrapperSize) {
        why = "it is not in a code section of the game's image";
        return false;
    }

    const char* knownWhy = nullptr;
    data = knownWrapperData(image, target, poseFunction, knownWhy);
    if (data) {
        shape = "the known pose wrapper";
        return true;
    }
    const char* shapeWhy = nullptr;
    if (shapeMatches(image, target, room < kShapeWindow ? room : kShapeWindow, poseFunction,
                     shapeWhy)) {
        shape = "a pose wrapper of the known shape";
        return true;
    }
    why = shapeWhy;
    return false;
}

}  // namespace gplvr
