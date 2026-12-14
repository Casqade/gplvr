#include "MemoryWalkGuard.h"

#include "Log.h"
#include "Pe.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace gplvr {
namespace {

// void __cdecl memTouchMemory(bool all). The decoration encodes the signature.
constexpr const char* kTouchExport = "?memTouchMemory@@YAX_N@Z";

// The caller pops the one argument after the call (sub_4D8DC0: `call memTouchMemory` then
// `add esp, 4`). Checked, so the wrapper's __cdecl matches the call site it is put into.
constexpr unsigned char kCallerCleanup[3] = {0x83, 0xC4, 0x04};

// The range memTouchMemory(true) hands gpl_memSumCommittedRw, and its filter.
constexpr uintptr_t kWalkBegin = 0x00400000;
constexpr uintptr_t kWalkEnd = 0x80000000;

constexpr int kGuardedAttempts = 4;

using TouchFn = void(__cdecl*)(bool);

TouchFn       g_touch = nullptr;
bool          g_installed = false;
HANDLE        g_walked = nullptr;  // manual reset: set once, every waiter passes
volatile LONG g_walkSeen = 0;

// -- the regions as they were when the walk started ---------------------------------

struct Region {
    uintptr_t base;
    uint32_t  size;
    uint32_t  type;
    uint32_t  protect;
    int       name;  // index into g_names, or -1
};

constexpr int kMaxRegions = 1024;
constexpr int kMaxNames = 128;

Region g_regions[kMaxRegions];
int    g_regionCount = 0;
int    g_regionsWalked = 0;  // of g_regions, the ones the game's filter keeps
bool   g_regionsTruncated = false;
char   g_names[kMaxNames][MAX_PATH];
int    g_nameCount = 0;

using MappedFileNameFn = DWORD(WINAPI*)(HANDLE, LPVOID, LPSTR, DWORD);
MappedFileNameFn g_mappedFileName = nullptr;

bool walkedByGame(const MEMORY_BASIC_INFORMATION& info) {
    return info.State == MEM_COMMIT &&
           (info.Protect == PAGE_READONLY || info.Protect == PAGE_READWRITE);
}

// The regions the walk reads, by the game's own filter, with the mapped file of image and mapped
// ones: once the region is gone, so is its name. The game keeps at most 512.
void takeSnapshot() {
    g_regionCount = 0;
    g_regionsWalked = 0;
    g_regionsTruncated = false;
    g_nameCount = 0;

    uintptr_t address = kWalkBegin;
    while (address < kWalkEnd) {
        MEMORY_BASIC_INFORMATION info = {};
        if (VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) != sizeof(info))
            break;
        uintptr_t next = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
        if (walkedByGame(info)) {
            ++g_regionsWalked;
            if (g_regionCount == kMaxRegions) {
                g_regionsTruncated = true;
            } else {
                Region& region = g_regions[g_regionCount++];
                region.base = reinterpret_cast<uintptr_t>(info.BaseAddress);
                region.size = static_cast<uint32_t>(info.RegionSize);
                region.type = info.Type;
                region.protect = info.Protect;
                region.name = -1;
                if ((info.Type == MEM_MAPPED || info.Type == MEM_IMAGE) && g_mappedFileName &&
                    g_nameCount < kMaxNames &&
                    g_mappedFileName(GetCurrentProcess(), info.BaseAddress, g_names[g_nameCount],
                                     MAX_PATH)) {
                    region.name = g_nameCount++;
                }
            }
        }
        if (next <= address) break;
        address = next;
    }
}

const char* typeName(DWORD type) {
    switch (type) {
        case MEM_PRIVATE: return "private";
        case MEM_MAPPED: return "mapped";
        case MEM_IMAGE: return "image";
        default: return "untyped";
    }
}

void describeBefore(uintptr_t address, char* out, size_t size) {
    for (int i = 0; i < g_regionCount; ++i) {
        const Region& region = g_regions[i];
        if (address < region.base || address - region.base >= region.size) continue;
        std::snprintf(out, size, "%s %08X+%X, protect %X%s%s", typeName(region.type),
                      static_cast<unsigned>(region.base), region.size, region.protect,
                      region.name >= 0 ? ", file " : "",
                      region.name >= 0 ? g_names[region.name] : "");
        return;
    }
    std::snprintf(out, size, "not in any region of the snapshot%s",
                  g_regionsTruncated ? " (the snapshot was cut at 1024 regions)" : "");
}

void describeNow(uintptr_t address, char* out, size_t size) {
    MEMORY_BASIC_INFORMATION info = {};
    if (VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) != sizeof(info)) {
        std::snprintf(out, size, "unreadable by VirtualQuery (error %lu)", GetLastError());
        return;
    }
    const char* state = info.State == MEM_FREE      ? "free"
                        : info.State == MEM_RESERVE ? "reserved, not committed"
                                                    : "committed";
    std::snprintf(out, size, "%s %08X+%X, %s, protect %lX", typeName(info.Type),
                  static_cast<unsigned>(reinterpret_cast<uintptr_t>(info.BaseAddress)),
                  static_cast<unsigned>(info.RegionSize), state,
                  info.State == MEM_COMMIT ? info.Protect : 0ul);
}

// -- the guarded walk ----------------------------------------------------------------

struct Fault {
    uintptr_t instruction;
    uintptr_t data;
    ULONG_PTR access;  // 0 read, 1 write, 8 execute
};

int accessViolationOnly(EXCEPTION_POINTERS* pointers, Fault& fault) {
    const EXCEPTION_RECORD* record = pointers->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    fault.instruction = reinterpret_cast<uintptr_t>(record->ExceptionAddress);
    fault.access = record->NumberParameters >= 2 ? record->ExceptionInformation[0] : 0;
    fault.data = record->NumberParameters >= 2 ? record->ExceptionInformation[1] : 0;
    return EXCEPTION_EXECUTE_HANDLER;
}

// No C++ objects, so __try is legal. memTouchMemory holds no lock and nothing of its own to
// release: the list is complete before the first read, so unwinding out of it loses only the
// statistics of this pass, and the next pass makes the list again.
bool touchOnce(bool all, Fault& fault) {
    __try {
        g_touch(all);
        return true;
    } __except (accessViolationOnly(GetExceptionInformation(), fault)) {
        return false;
    }
}

void markWalked() {
    InterlockedExchange(&g_walkSeen, 1);
    SetEvent(g_walked);
}

double millisecondsSince(const LARGE_INTEGER& start) {
    LARGE_INTEGER now;
    LARGE_INTEGER frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return 1000.0 * static_cast<double>(now.QuadPart - start.QuadPart) /
           static_cast<double>(frequency.QuadPart);
}

// Called by GPL's memBegin, on the game's thread, through the redirected call.
void __cdecl memoryWalkGuarded(bool all) {
    LARGE_INTEGER start;
    QueryPerformanceCounter(&start);

    for (int attempt = 1; attempt <= kGuardedAttempts; ++attempt) {
        takeSnapshot();
        Fault fault = {};
        if (touchOnce(all, fault)) {
            logf("memory walk: GPL's memTouchMemory(%s) finished through gplvr in %.1f ms, "
                 "attempt %d; %d regions of its kind (committed, read-only or read-write) when "
                 "the pass began",
                 all ? "true" : "false", millisecondsSince(start), attempt, g_regionsWalked);
            markWalked();
            return;
        }

        char before[MAX_PATH + 96];
        char now[128];
        describeBefore(fault.data, before, sizeof(before));
        describeNow(fault.data, now, sizeof(now));
        logf("memory walk: ACCESS VIOLATION at %08X %s %08X, attempt %d of %d. When the pass "
             "began that address was in: %s. Now it is: %s. Another thread changed the memory "
             "during the walk; walking again on a fresh list",
             static_cast<unsigned>(fault.instruction),
             fault.access == 1 ? "writing" : fault.access == 8 ? "executing" : "reading",
             static_cast<unsigned>(fault.data), attempt, kGuardedAttempts, before, now);
    }

    logf("memory walk: faulted %d times in a row -- running it once more unguarded, as the game "
         "would; a crash at 004D8EE6 from here is GPL's own",
         kGuardedAttempts);
    g_touch(all);
    markWalked();
}

}  // namespace

void memoryWalkGuardInstall() {
    g_walked = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_walked) {
        logf("memory walk: CreateEvent failed (error %lu) -- not guarding GPL's startup memory "
             "walk, and nothing waits for it",
             GetLastError());
        return;
    }

    HMODULE kernel = GetModuleHandleA("kernel32.dll");
    g_mappedFileName = kernel ? reinterpret_cast<MappedFileNameFn>(
                                    GetProcAddress(kernel, "K32GetMappedFileNameA"))
                              : nullptr;
    if (!g_mappedFileName)
        logf("memory walk: kernel32 has no K32GetMappedFileNameA -- a fault will be reported "
             "without the mapped file's name");

    HMODULE exe = GetModuleHandleA(nullptr);
    auto touch = reinterpret_cast<uintptr_t>(GetProcAddress(exe, kTouchExport));
    if (!touch) {
        logf("memory walk: the exe does not export %s -- not guarding GPL's startup memory walk",
             kTouchExport);
        return;
    }

    ModuleImage image;
    if (!getModuleImage(exe, image)) {
        logf("memory walk: could not read the exe's sections -- not guarding GPL's startup "
             "memory walk");
        return;
    }
    if (!image.inText(reinterpret_cast<const void*>(touch))) {
        logf("memory walk: %s resolves to %08X, outside .text -- not guarding GPL's startup "
             "memory walk",
             kTouchExport, static_cast<unsigned>(touch));
        return;
    }

    std::vector<uintptr_t> sites = findCallSites(image, touch);
    for (uintptr_t site : sites) {
        auto after = reinterpret_cast<const unsigned char*>(site + 5);
        logf("memory walk: call to memTouchMemory (%08X) at %08X, followed by %02X %02X %02X",
             static_cast<unsigned>(touch), static_cast<unsigned>(site), after[0], after[1],
             after[2]);
    }
    if (sites.size() != 1) {
        logf("memory walk: expected exactly 1 call to memTouchMemory, found %u -- not guarding "
             "GPL's startup memory walk",
             static_cast<unsigned>(sites.size()));
        return;
    }

    uintptr_t site = sites[0];
    if (std::memcmp(reinterpret_cast<const void*>(site + 5), kCallerCleanup,
                    sizeof(kCallerCleanup)) != 0) {
        logf("memory walk: the call at %08X is not followed by `add esp, 4`, so its caller does "
             "not pop one argument -- not guarding GPL's startup memory walk",
             static_cast<unsigned>(site));
        return;
    }

    g_touch = reinterpret_cast<TouchFn>(touch);
    int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&memoryWalkGuarded) -
                                       (site + 5));
    if (!patchBytes(reinterpret_cast<void*>(site + 1), &rel, sizeof(rel))) {
        logf("memory walk: could not write the call at %08X -- not guarding GPL's startup memory "
             "walk",
             static_cast<unsigned>(site));
        return;
    }
    int32_t readBack = 0;
    std::memcpy(&readBack, reinterpret_cast<const void*>(site + 1), sizeof(readBack));
    if (readBack != rel) {
        logf("memory walk: the call at %08X reads back %08X after writing %08X -- not waiting "
             "for GPL's startup memory walk",
             static_cast<unsigned>(site), static_cast<unsigned>(readBack),
             static_cast<unsigned>(rel));
        return;
    }

    g_installed = true;
    logf("memory walk: memBegin's call at %08X goes through gplvr -- GPL's startup memory walk "
         "runs with access violations caught, and the install thread starts nothing before it "
         "has finished",
         static_cast<unsigned>(site));
}

bool memoryWalkWait(DWORD milliseconds) {
    if (!g_installed) return true;
    return WaitForSingleObject(g_walked, milliseconds) == WAIT_OBJECT_0;
}

void memoryWalkRelease(const char* where) {
    if (!g_installed || g_walkSeen) return;
    if (InterlockedExchange(&g_walkSeen, 1)) return;
    logf("memory walk: the game reached %s without its startup memory walk passing through "
         "gplvr -- gplvr was loaded after memBegin ran. Nothing waits for it any more",
         where);
    SetEvent(g_walked);
}

}  // namespace gplvr
