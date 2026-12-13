#include "baked_gpl/TrackBake.h"

#include "AddressSpace.h"
#include "DataRebase.h"
#include "Hooks.h"
#include "Log.h"
#include "Pe.h"
#include "presenter/Producer.h"

#include "baked/Assets.h"
#include "baked/BakedLog.h"
#include "baked/Scene.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <vector>

namespace gplvr {
namespace {

// The season patch's extension table, "367\0s67\0m67\0" when it is installed (report 28 1.1).
// Past the end of `.data`, so rebase() gives it back unchanged when the image holds it.
constexpr uintptr_t kSeasonExtensions = 0x00A030A4;

// Obj3d (report 26 section 2): the XYZS array and its count, the PRIM payload and its size.
constexpr unsigned kObjXyzs = 0x00;
constexpr unsigned kObjXyzsCount = 0x04;
constexpr unsigned kObjPrim = 0x30;
constexpr unsigned kObjPrimSize = 0x34;

constexpr int kVertexSamples = 64;

// The surface classes GPL uses for decals painted onto the ground: 20 the racing groove ("Racing
// groove in forward view" in the graphics menu), 10 the start grid and the start/finish line
// (report 61, report 59 section 6). Both track compilers mark these two and nothing else.
constexpr uint32_t kDecalSurfaceClasses = (1u << 20) | (1u << 10);

// How much of the process's own address space the bake may commit. What failed at Isle of Man was
// contiguity, not total free bytes, so half of what is free when the bake starts is the honest
// share (report 60 section 10). How much that is depends on gplc67.exe being /LARGEADDRESSAWARE,
// which a regenerated executable loses (report 105 section 4.15); logAddressSpace logs the total.
size_t bakeMemoryBudget(uint64_t available) {
    if (!available) return 512u << 20;
    uint64_t half = available / 2;
    uint64_t ceiling = static_cast<uint64_t>(SIZE_MAX);
    if (half > ceiling) half = ceiling;
    size_t budget = static_cast<size_t>(half);
    if (budget < (256u << 20)) budget = 256u << 20;
    return budget;
}

// The largest free region of the address space: what a big array's one block must fit in. Report
// 60 section 10's crash had 243 MB free in all and 45.9 MB in one piece.
uint64_t largestFreeRegion() { return addressSpaceLargestFree(); }

bool readable(const void* address, size_t bytes) {
    MEMORY_BASIC_INFORMATION info = {};
    if (!address || !VirtualQuery(address, &info, sizeof(info))) return false;
    if (info.State != MEM_COMMIT) return false;
    if (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    DWORD readableFlags = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                          PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (!(info.Protect & readableFlags)) return false;
    auto begin = reinterpret_cast<uintptr_t>(info.BaseAddress);
    auto want = reinterpret_cast<uintptr_t>(address);
    return want >= begin && want + bytes <= begin + info.RegionSize;
}

template <typename T>
T readValue(uintptr_t address) {
    T value{};
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}

void logSink(const char* line) { logf("%s", line); }

// -- the name GPL loads the track by --------------------------------------------------------------

// gpl_trackLoad_fgAction(int* ok, const char* name) changes to tracks\<name> and loads <name>.3do
// into the track object; the name is an argument and no global keeps it. gpl_sessionLoadTrack
// hands it to bgRequestFGAction with `push offset gpl_trackLoad_fgAction`, the action's one
// reference in the image, and that push is redirected to recordTrackLoad. Day and night versions
// of one circuit (bhmsprix, bhmsnite) share a .3do, so the name is the only thing that tells
// their directories, and so their textures, apart.
using FgActionFn = void(__cdecl*)(void*, void*);

// GPL builds "<name>.3do" in a 32-byte stack buffer.
constexpr size_t kTrackNameBytes = 32;

struct LoadName {
    SRWLOCK    lock = SRWLOCK_INIT;
    FgActionFn original = nullptr;
    std::atomic<bool> installed{false};
    char       name[kTrackNameBytes] = {};  // the last track GPL loaded; empty before the first
    uint32_t   loads = 0;                   // successful loads seen
};

LoadName g_load;

// GPL's foreground thread, inside bgRequestFGAction.
void __cdecl recordTrackLoad(void* ok, void* name) {
    g_load.original(ok, name);
    if (!ok || *static_cast<const int*>(ok) != 1) {
        logf("track load: GPL's load of a track failed -- the name is not recorded");
        return;
    }
    auto   text = static_cast<const char*>(name);
    size_t length = text ? strnlen(text, kTrackNameBytes) : 0;
    if (!length || length >= kTrackNameBytes) {
        logf("track load: GPL loaded a track under a name that is empty or over %u characters -- "
             "the name is not recorded",
             static_cast<unsigned>(kTrackNameBytes - 1));
        return;
    }
    AcquireSRWLockExclusive(&g_load.lock);
    std::memcpy(g_load.name, text, length);
    g_load.name[length] = '\0';
    uint32_t loads = ++g_load.loads;
    ReleaseSRWLockExclusive(&g_load.lock);
    logf("track load: GPL loaded tracks\\%.*s (load %u since start)", static_cast<int>(length), text,
         loads);
}

// The name of the last track GPL loaded, or empty with the reason in `why`.
std::string loadedTrackName(std::string& why) {
    if (!g_load.installed.load()) {
        why = "the track-load hook is not installed (see the 'track load:' lines at startup)";
        return {};
    }
    AcquireSRWLockShared(&g_load.lock);
    std::string name = g_load.name;
    ReleaseSRWLockShared(&g_load.lock);
    if (name.empty()) why = "no track load has been seen since the hook went in";
    return name;
}

uintptr_t callTarget(const uint8_t* call) {
    int32_t rel = 0;
    std::memcpy(&rel, call + 1, sizeof(rel));
    return reinterpret_cast<uintptr_t>(call) + 5 + rel;
}

bool inImage(const ModuleImage& image, uintptr_t address, size_t bytes) {
    auto begin = reinterpret_cast<uintptr_t>(image.base);
    return address >= begin && address + bytes <= begin + image.size;
}

// Whether `action` opens as gpl_trackLoad_fgAction does: within its first 0x40 bytes, a call to
// fileGetHomeDir, then `push offset "tracks"`, then a call to fileChDir.
bool isTrackLoadAction(const ModuleImage& image, uintptr_t action, uintptr_t homeDir,
                       uintptr_t chDir) {
    constexpr size_t kWindow = 0x40;
    if (!image.inText(reinterpret_cast<const void*>(action)) ||
        !image.inText(reinterpret_cast<const void*>(action + kWindow + 5)))
        return false;
    auto bytes = reinterpret_cast<const uint8_t*>(action);
    int  stage = 0;
    for (size_t i = 0; i < kWindow && stage < 3; ++i) {
        const uint8_t* at = bytes + i;
        if (stage == 0 && at[0] == 0xE8 && callTarget(at) == homeDir) {
            stage = 1;
        } else if (stage == 1 && at[0] == 0x68) {
            uintptr_t text = 0;
            std::memcpy(&text, at + 1, sizeof(text));
            if (inImage(image, text, 7) && std::memcmp(reinterpret_cast<const void*>(text),
                                                       "tracks", 7) == 0)
                stage = 2;
        } else if (stage == 2 && at[0] == 0xE8 && callTarget(at) == chDir) {
            stage = 3;
        }
    }
    return stage == 3;
}

// -- the bake job ---------------------------------------------------------------------------------

struct Job {
    std::atomic<bool> cancel{false};
    std::atomic<bool> done{false};

    std::string        gameDirectory;
    std::string        season;
    std::string        loadedName;  // tracks\<loadedName>, as GPL loaded it; empty when unknown
    std::string        noNameReason;  // why loadedName is empty
    uint32_t           primSize = 0;
    uint32_t           vertexCount = 0;
    std::vector<float> samples;  // the first and last kVertexSamples vertices GPL holds

    std::unique_ptr<baked::Scene> scene;
    std::string                   result;
    double                        milliseconds = 0.0;
    size_t                        freedBytes = 0;  // the previous scene's, added to the budget
    uint64_t                      freeAtStart = 0;  // address space, when the last bake started
    uint64_t                      largestAtStart = 0;  // its largest free region then
    size_t                        budget = 0;
};

bool samplesMatch(const std::vector<float>& vertices, const std::vector<float>& samples,
                  uint32_t vertexCount) {
    int count = static_cast<int>(samples.size() / 6);
    if (vertices.size() != static_cast<size_t>(vertexCount) * 3) return false;
    for (int i = 0; i < count; ++i) {
        if (std::memcmp(vertices.data() + i * 3, samples.data() + i * 3, 12) != 0) return false;
        size_t tail = (vertexCount - count + i) * 3;
        if (std::memcmp(vertices.data() + tail, samples.data() + (count + i) * 3, 12) != 0)
            return false;
    }
    return true;
}

// Whether tracks\<name>\<name>.3do has the PRIM size and vertex count GPL holds; `why` says
// what differs when not.
bool sizesMatch(const std::string& tracks, const std::string& name, const Job& job,
                std::string& why) {
    baked::TrackAssets assets;
    if (!assets.open(tracks + "\\" + name, job.season)) {
        why = "the directory cannot be opened";
        return false;
    }
    baked::Model3doSizes sizes;
    if (!assets.probe3do(name + ".3do", sizes, nullptr)) {
        why = name + ".3do cannot be read";
        return false;
    }
    if (sizes.primSize != job.primSize || sizes.vertexCount != job.vertexCount) {
        char text[160];
        std::snprintf(text, sizeof(text),
                      "its .3do has PRIM %u bytes and %u vertices where GPL holds %u and %u",
                      sizes.primSize, sizes.vertexCount, job.primSize, job.vertexCount);
        why = text;
        return false;
    }
    return true;
}

// Every tracks\<dir> whose <dir>.3do has the PRIM size and vertex count GPL holds, in directory
// order. Directories that share a .3do all pass, and so does the vertex compare after the bake.
std::vector<std::string> findBySizes(const std::string& tracks, const Job& job) {
    WIN32_FIND_DATAA         found = {};
    HANDLE                   search = FindFirstFileA((tracks + "\\*").c_str(), &found);
    std::vector<std::string> candidates;
    if (search == INVALID_HANDLE_VALUE) return candidates;
    do {
        if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (found.cFileName[0] == '.') continue;
        std::string why;
        if (sizesMatch(tracks, found.cFileName, job, why)) candidates.push_back(found.cFileName);
    } while (!job.cancel.load() && FindNextFileA(search, &found));
    FindClose(search);
    return candidates;
}

void bakeOneTrack(const std::shared_ptr<Job>& job) {
    LARGE_INTEGER frequency, start, end;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);

    std::string              tracks = job->gameDirectory + "\\tracks";
    std::vector<std::string> candidates;
    if (!job->loadedName.empty()) {
        std::string why;
        if (sizesMatch(tracks, job->loadedName, *job, why)) {
            candidates.push_back(job->loadedName);
            logf("baked: GPL loaded the track as tracks\\%s, whose .3do has the PRIM size and "
                 "vertex count GPL holds",
                 job->loadedName.c_str());
        } else {
            logf("baked: GPL loaded the track as tracks\\%s, but %s -- looking for the file by "
                 "its sizes instead",
                 job->loadedName.c_str(), why.c_str());
        }
    } else {
        logf("baked: the name GPL loaded the track by is unknown -- %s; looking for the file by "
             "its sizes",
             job->noNameReason.c_str());
    }
    if (candidates.empty()) {
        candidates = findBySizes(tracks, *job);
        std::string list;
        for (const std::string& name : candidates) list += " " + name;
        logf("baked: %zu directories hold a .3do of these sizes:%s%s", candidates.size(),
             list.c_str(),
             candidates.size() > 1
                 ? " -- the first whose vertices match is taken, and directories that share "
                   "one .3do cannot be told apart this way"
                 : "");
    }

    if (candidates.empty())
        job->result = "no tracks\\<dir>\\<dir>.3do has the PRIM size and vertex count GPL loaded";

    for (const std::string& name : candidates) {
        if (job->cancel.load()) break;
        baked::TrackAssets assets;
        assets.open(tracks + "\\" + name, job->season);
        auto        scene = std::make_unique<baked::Scene>();
        std::string error;
        logf("baked: loading %s from %s", name.c_str(), assets.directory().c_str());
        baked::BakeOptions options;
        options.decalClasses = kDecalSurfaceClasses;
        job->freeAtStart = trackBakeFreeAddressSpace();
        job->largestAtStart = largestFreeRegion();
        job->budget = bakeMemoryBudget(job->freeAtStart) + job->freedBytes;
        options.memoryBudgetBytes = job->budget;
        if (!baked::bakeTrack(assets, name + ".3do", options, *scene, error, &job->cancel)) {
            job->result = name + ": " + error;
            continue;
        }
        if (!samplesMatch(scene->trackVertices, job->samples, job->vertexCount)) {
            job->result = name + ": sizes match but the vertices differ from GPL's";
            continue;
        }
        // Read by nothing once the track is identified: 4.3 MiB at Isle of Man.
        std::vector<float>().swap(scene->trackVertices);
        job->scene = std::move(scene);
        job->result = name;
        break;
    }

    QueryPerformanceCounter(&end);
    job->milliseconds = 1000.0 * static_cast<double>(end.QuadPart - start.QuadPart) /
                        static_cast<double>(frequency.QuadPart);
}

// std::thread calls std::terminate on an exception that reaches the top of the thread function,
// which aborts the game. The bake is an addition, so anything thrown below here drops the scene
// and leaves the track to GPL (report 60 section 10). baked::bakeTrack catches the common case
// itself; this is the backstop for everything outside it.
void runJob(std::shared_ptr<Job> job) {
    try {
        bakeOneTrack(job);
    } catch (const std::bad_alloc&) {
        job->scene.reset();
        job->result = "out of memory -- too large for this process";
    } catch (const std::exception& thrown) {
        job->scene.reset();
        job->result = std::string("the bake failed: ") + thrown.what();
    } catch (...) {
        job->scene.reset();
        job->result = "the bake failed with an unknown exception";
    }
    job->done.store(true);
}

// -- state ---------------------------------------------------------------------------------------

// The longest a bake waits for a presenter that has not reported its runtime yet. The wait for
// race entry itself has no limit: the images are made when the car is entered, and the bake is
// only drawn from in a race. A presenter that never comes up must not keep the renderer off.
constexpr DWORD kPresenterWaitMs = 20000;

struct State {
    bool        bound = false;
    std::string gameDirectory;
    std::string season;

    // The track the scene belongs to, as GPL holds it.
    void*    trackObject = nullptr;
    uint8_t* prim = nullptr;
    uint32_t primSize = 0;
    bool     trackFailed = false;
    // Why this track has no scene, for the VR menu; empty while it is baking or baked.
    std::string failure;

    // A bake waits to start until the headset's images are settled for the race
    // (presenterHeadsetMemory), so it cannot take the address space they need; it then works in
    // what they leave, by its own budget rule: the job is made, and started by a later main walk.
    // While the presenter has not reported, not past kPresenterWaitMs.
    bool          jobWaiting = false;
    DWORD         waitingSince = 0;
    DWORD         presenterWaitSince = 0;  // 0 when not waiting on the presenter
    HeadsetMemory waitReported = HeadsetMemory::Ready;  // the last wait logged for this job

    std::shared_ptr<Job>          job;
    std::unique_ptr<baked::Scene> scene;
    uint32_t                      generation = 0;  // scenes landed so far
};

State g_state;

void bind(State& s) {
    if (s.bound) return;
    s.bound = true;
    baked::setLogSink(&logSink);

    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    if (char* slash = strrchr(exe, '\\')) *slash = '\0';
    s.gameDirectory = exe;

    auto season = reinterpret_cast<const char*>(rebase(kSeasonExtensions));
    if (season && readable(season, 12) && season[0] == '3' && season[3] == '\0' &&
        season[4] == 's' && season[8] == 'm' && season[1] == season[5] &&
        season[2] == season[6] && season[1] == season[9] && season[2] == season[10])
        s.season.assign(season + 1, 2);

    logf("baked: game directory %s, season patch %s", s.gameDirectory.c_str(),
         s.season.empty() ? "not installed" : s.season.c_str());
}

// What a scene holds in the heap: its vertex and index arrays. Texture pixels are not held
// (baked/SceneMemory.h).
size_t sceneBytes(const baked::Scene& scene) {
    return scene.vertices.capacity() * sizeof(scene.vertices[0]) +
           scene.indices.capacity() * sizeof(scene.indices[0]);
}

// Returns the bytes the dropped scene held. Most of its blocks stay in the CRT heap's segments
// once freed, which GlobalMemoryStatusEx does not count as available, yet the next bake reuses
// them: a second race on spa67 measured 423 MiB against 611 at the first and refused itself.
size_t resetScene(State& s) {
    if (s.job) s.job->cancel.store(true);
    s.job.reset();
    s.jobWaiting = false;
    s.failure.clear();
    size_t freed = s.scene ? sceneBytes(*s.scene) : 0;
    s.scene.reset();
    return freed;
}

void logBake(const Job& job, const baked::Scene& scene) {
    const baked::BakeStats& stats = scene.stats;
    size_t opaque = 0, cutout = 0, translucent = 0, decal = 0, upright = 0, textureBytes = 0;
    for (const baked::Batch& batch : scene.batches) {
        if (batch.decal) ++decal;
        if (batch.upright) ++upright;
        if (batch.pass == baked::kPassOpaque) ++opaque;
        if (batch.pass == baked::kPassCutout) ++cutout;
        if (batch.pass == baked::kPassTranslucent) ++translucent;
    }
    for (const baked::Texture& texture : scene.textures) textureBytes += texture.pixelBytes;
    logf("baked: track %s matched and baked in %.0f ms -- items %u (track %u, object instances "
         "%u), polygons %u, corners %u, batches %zu (opaque %zu, cutout %zu, translucent %zu, of "
         "them decal %zu, upright cutout %zu), textures %zu (%.1f MiB, missing %u), objects %u",
         job.result.c_str(), job.milliseconds, stats.trackItems + stats.instanceItems,
         stats.trackItems, stats.instanceItems, stats.polygons, stats.corners,
         scene.batches.size(), opaque, cutout, translucent, decal, upright, scene.textures.size(),
         textureBytes / 1048576.0, stats.texturesMissing, stats.modelsLoaded);
    logf("baked: copies -- %u items are exact copies of an earlier one (the same geometry in the "
         "same place, %u polygons not baked again); each marks its original, drawn once at the "
         "place GPL reaches last",
         stats.copyItems, stats.copyPolygons);

    const baked::OverlayStats& overlay = stats.overlay;
    logf("baked: overlays -- accepted %u (same item %u, GROUP child order %u, swept plane %u, "
         "containment %u), rejected %u (view-dependent plane %u, never drawn together %u, "
         "cross-segment %u, cross-band %u, other ancestor %u, edge sliver %u); %u polygons over "
         "another, deepest level %u",
         overlay.sameItem + overlay.groupAncestor + overlay.sweptPlane + overlay.containment,
         overlay.sameItem, overlay.groupAncestor, overlay.sweptPlane, overlay.containment,
         overlay.viewDependent + overlay.neverTogether + overlay.crossSegment + overlay.crossBand +
             overlay.otherAncestor + overlay.smallArea,
         overlay.viewDependent, overlay.neverTogether, overlay.crossSegment, overlay.crossBand,
         overlay.otherAncestor, overlay.smallArea, overlay.overlayPolygons, overlay.maxLevel);
    logf("baked: overlays -- two-sided panels: %u pairs of opposite faces of one item lying on "
         "each other; %u pairs (%u polygons) drawn one-sided, each face only while it faces the "
         "eye, because GPL orders them by the eye's side of their splitting node and paints the "
         "face turned to the eye last; left as before: %u in GPL's walk order already, %u with a "
         "decal, %u cut onto a road, %u never drawn together, %u in one order from everywhere, "
         "%u under a splitting plane not theirs, %u where GPL paints the face turned away last",
         overlay.twinPairs, overlay.twinOneSided, overlay.twinPolygons, overlay.twinWalkOrdered,
         overlay.twinDecal, overlay.twinCut, overlay.twinNever, overlay.twinFixed,
         overlay.twinOffPlane, overlay.twinAway);
    logf("baked: decals -- classes %08X: %u polygons in %u ranges, %u found by coverage, %u "
         "translucent object polygons on the track (shadows), %u decal levels; road under %u "
         "ground polygons: by GROUP child order %u, by the geometric search only %u, none %u; "
         "%u decals promoted onto an overlay road; %u with a piece over 30 cm from its road",
         scene.decalClasses, overlay.decalPolygons, overlay.decalRanges, overlay.coverageDecals,
         overlay.objectDecals, overlay.decalMaxLevel + 1, overlay.cutPolygons,
         overlay.baseAncestry, overlay.baseGeometry, overlay.baseNone, overlay.promotedDecals,
         overlay.wrongRoad);
    logf("baked: decals -- cut into %u pieces, %u triangles where there were %u; gap to the road "
         "per corner (mm) min %.1f median %.2f p99 %.1f max %.1f, %u of %u under their road; "
         "skirts sunk %u over %.1f m2",
         overlay.pieces, overlay.trianglesAfter, overlay.trianglesBefore, overlay.gapMinMm,
         overlay.gapMedianMm, overlay.gapP99Mm, overlay.gapMaxMm, overlay.gapPositive,
         overlay.gapVertices, overlay.sunkSkirts, overlay.sunkArea);
    if (overlay.reachKnown)
        logf("baked: decals -- segment reach: %u segments over %.0f m, GPL draws at most %.0f m "
             "ahead or behind its camera, so segments over %.0f m apart along the lap are never in "
             "one pass: %u polygons kept as surfaces that their cover from such segments would "
             "have made decals, %u decals and overlays lost a road of such a segment",
             overlay.reachSegments, overlay.reachLapMetres, overlay.reachMetres,
             2.0f * overlay.reachMetres, overlay.coverageApart, overlay.roadsApart);
    else
        logf("baked: decals -- segment reach UNKNOWN: cover and roads taken from every segment");

    const baked::ObjectStats& objects = stats.objects;
    logf("baked: objects -- %u sprites (%u sized by the node, %u tinted, %u screen-aligned) from "
         "%u .srb files (%u missing), %u lines, %u SELECTORs over 64 cases (%u cases, %u children "
         "baked once per window)",
         objects.sprites, objects.spritesScaled, objects.spritesShaded, objects.spritesFacing,
         objects.spriteFiles, objects.spriteFilesMissing, objects.lines, objects.wideSelectors,
         objects.wideSelectorCases, objects.wideRepeats);
    logf("baked: walk order -- %u items hold geometry roglv2 paints without depth: %u triangles "
         "in %u runs over %u leaves, ordered per pass by %u splitting and SORTGROUP nodes",
         objects.orderedItems, objects.orderTriangles, objects.orderRuns, objects.orderLeaves,
         objects.orderNodes);

    if (stats.refused.empty()) {
        logf("baked: refused -- nothing; every item is baked");
        return;
    }
    for (const auto& refusal : stats.refused)
        logf("baked: refused %u items -- %s (left to GPL)", refusal.second, refusal.first.c_str());
}

// The address space around the bake, so a refusal or a later shortage reads against it
// (report 105 section 4.15). `scene` is null when nothing was baked.
void logAddressSpace(const Job& job, const baked::Scene* scene) {
    MEMORYSTATUSEX status = {};
    status.dwLength = sizeof(status);
    GlobalMemoryStatusEx(&status);
    logf("baked: address space -- the process has %.0f MiB (4096 when gplc67.exe is "
         "/LARGEADDRESSAWARE, 2048 when not); %.0f MiB free when the bake started, %.0f in one "
         "piece (budget %.0f MiB: half of the free, at least 256, plus %.0f MiB credited for the "
         "previous scene); %.0f MiB free now, %.0f in one piece; the scene keeps %.1f MiB of "
         "vertices and indices and no texture pixels",
         status.ullTotalVirtual / 1048576.0, job.freeAtStart / 1048576.0,
         job.largestAtStart / 1048576.0, job.budget / 1048576.0, job.freedBytes / 1048576.0,
         status.ullAvailVirtual / 1048576.0, largestFreeRegion() / 1048576.0,
         scene ? sceneBytes(*scene) / 1048576.0 : 0.0);
}

// Starts the waiting job once the headset's images are settled for the race (report 113). Each
// kind of wait is logged when it begins, and the start says what ended it.
void startWhenHeadsetSettled(State& s) {
    HeadsetMemory memory = presenterHeadsetMemory();
    DWORD         now = GetTickCount();
    DWORD         waited = now - s.waitingSince;
    if (memory == HeadsetMemory::AwaitingPresenter) {
        if (!s.presenterWaitSince) s.presenterWaitSince = now;
        if (now - s.presenterWaitSince < kPresenterWaitMs) {
            if (s.waitReported != memory) {
                s.waitReported = memory;
                logf("baked: the bake waits for the presenter to report its runtime, so the "
                     "headset's images can be settled first (at most %lu s)",
                     static_cast<unsigned long>(kPresenterWaitMs / 1000));
            }
            return;
        }
    } else {
        s.presenterWaitSince = 0;
    }
    if (memory == HeadsetMemory::AwaitingRaceEntry) {
        if (s.waitReported != memory) {
            s.waitReported = memory;
            logf("baked: the bake waits for race entry, where the headset's images are settled "
                 "first; it then works in what they leave (no time limit: the scene is drawn "
                 "only in a race)");
        }
        return;
    }

    s.jobWaiting = false;
    if (memory == HeadsetMemory::Ready) {
        logf("baked: the headset's images are settled for this race after %lu ms -- the bake "
             "starts in what they left, %.0f MiB free",
             static_cast<unsigned long>(waited), trackBakeFreeAddressSpace() / 1048576.0);
    } else {
        logf("baked: the presenter has not reported its runtime after %lu s -- the bake starts "
             "anyway with %.0f MiB free; the headset's images will be sized to what it leaves",
             static_cast<unsigned long>(kPresenterWaitMs / 1000),
             trackBakeFreeAddressSpace() / 1048576.0);
    }
    std::thread(runJob, s.job).detach();
}

}  // namespace

void trackBakeMainWalk(void* sceneParams) {
    if (rendererType() == 0 || !sceneParams) return;
    State& s = g_state;
    bind(s);

    void* object = nullptr;
    std::memcpy(&object, sceneParams, sizeof(object));
    if (!object || !readable(object, 0x3C)) return;
    auto at = reinterpret_cast<uintptr_t>(object);
    auto prim = readValue<uint8_t*>(at + kObjPrim);
    auto primSize = readValue<uint32_t>(at + kObjPrimSize);
    auto xyzs = readValue<uintptr_t>(at + kObjXyzs);
    auto vertexCount = readValue<uint32_t>(at + kObjXyzsCount);

    if (object != s.trackObject || prim != s.prim || primSize != s.primSize) {
        size_t freed = resetScene(s);
        s.trackObject = object;
        s.prim = prim;
        s.primSize = primSize;
        s.trackFailed = false;

        // First and last bytes of each block: a heap block can straddle VirtualQuery regions.
        uintptr_t base = (xyzs + 15) & ~static_cast<uintptr_t>(15);
        uintptr_t xyzsEnd = base + static_cast<uintptr_t>(vertexCount) * 16;
        if (!prim || primSize < 16 || !readable(prim, 16) || !readable(prim + primSize - 16, 16) ||
            !xyzs || vertexCount < kVertexSamples ||
            !readable(reinterpret_cast<const void*>(base), 16) ||
            !readable(reinterpret_cast<const void*>(xyzsEnd - 16), 16)) {
            s.trackFailed = true;
            s.failure = "the game's track object could not be read";
            logf("baked: the track object %p is not readable as an Obj3d -- nothing baked",
                 object);
            return;
        }

        auto job = std::make_shared<Job>();
        job->gameDirectory = s.gameDirectory;
        job->season = s.season;
        job->loadedName = loadedTrackName(job->noNameReason);
        job->primSize = primSize;
        job->vertexCount = vertexCount;
        job->freedBytes = freed;
        job->samples.resize(kVertexSamples * 6);
        for (int i = 0; i < kVertexSamples; ++i) {
            std::memcpy(job->samples.data() + i * 3,
                        reinterpret_cast<const void*>(base + 16 * i + 4), 12);
            std::memcpy(job->samples.data() + (kVertexSamples + i) * 3,
                        reinterpret_cast<const void*>(
                            base + 16 * (vertexCount - kVertexSamples + i) + 4),
                        12);
        }
        logf("baked: new track object %p (PRIM %u bytes, %u vertices) -- finding and baking its "
             "file on a worker thread; the game draws the track meanwhile (the previous scene's "
             "%.0f MiB freed and added to the budget)",
             object, primSize, vertexCount, freed / 1048576.0);
        s.job = job;
        s.jobWaiting = true;
        s.waitingSince = GetTickCount();
        s.presenterWaitSince = 0;
        s.waitReported = HeadsetMemory::Ready;
        startWhenHeadsetSettled(s);
        return;
    }

    if (s.jobWaiting) {
        startWhenHeadsetSettled(s);
        return;
    }

    if (s.trackFailed || !s.job || !s.job->done.load()) return;
    std::shared_ptr<Job> job = std::move(s.job);
    if (!job->scene) {
        s.trackFailed = true;
        s.failure = job->result;
        logf("baked: nothing baked after %.0f ms -- %s; left to the game's own renderer",
             job->milliseconds, job->result.c_str());
        logAddressSpace(*job, nullptr);
        return;
    }
    s.scene = std::move(job->scene);
    ++s.generation;
    logBake(*job, *s.scene);
    logAddressSpace(*job, s.scene.get());
}

const baked::Scene* trackBakeScene() { return g_state.scene.get(); }

const char* trackBakeFailure() {
    return g_state.failure.empty() ? nullptr : g_state.failure.c_str();
}

uint32_t trackBakeSceneGeneration() { return g_state.generation; }

bool trackBakePrim(const unsigned char*& prim, unsigned& size) {
    if (!g_state.scene) return false;
    prim = g_state.prim;
    size = g_state.primSize;
    return true;
}

void trackBakeDropGeometry() {
    State& s = g_state;
    if (!s.scene || (s.scene->vertices.empty() && s.scene->indices.empty())) return;
    size_t bytes = sceneBytes(*s.scene);
    std::vector<baked::Vertex>().swap(s.scene->vertices);
    std::vector<uint32_t>().swap(s.scene->indices);
    logf("baked: the scene's vertices and indices (%.1f MiB) freed -- they are on the GPU; a new GL "
         "context bakes the track again",
         bytes / 1048576.0);
}

bool trackBakeHoldsGeometry() {
    const State& s = g_state;
    return s.scene && !s.scene->vertices.empty();
}

void trackBakeRebake() {
    State& s = g_state;
    resetScene(s);
    // The next main walk takes the same object as a new one and starts the job.
    s.trackObject = nullptr;
    s.prim = nullptr;
    s.primSize = 0;
}

uint64_t trackBakeFreeAddressSpace() {
    MEMORYSTATUSEX status = {};
    status.dwLength = sizeof(status);
    if (!GlobalMemoryStatusEx(&status)) return 0;
    return status.ullAvailVirtual;
}

bool trackBakeRunning() {
    const State& s = g_state;
    return s.job && !s.jobWaiting && !s.job->done.load();
}

void trackBakeInstall() {
    if (g_load.installed.load()) return;
    HMODULE     exe = GetModuleHandleA(nullptr);
    ModuleImage image;
    if (!getModuleImage(exe, image)) {
        logf("track load: the game's image cannot be read -- not installed; the bake finds the "
             "track by its sizes");
        return;
    }
    struct Export {
        const char* name;
        uintptr_t   address;
    } exports[3] = {{"?bgRequestFGAction@@YAXP6AXPAX0@Z00@Z", 0},
                    {"?fileGetHomeDir@@YAPBDXZ", 0},
                    {"?fileChDir@@YA?AW4success@@PBD@Z", 0}};
    for (Export& e : exports) {
        e.address = reinterpret_cast<uintptr_t>(GetProcAddress(exe, e.name));
        if (!e.address) {
            logf("track load: gplc67.exe does not export %s -- not installed; the bake finds the "
                 "track by its sizes",
                 e.name);
            return;
        }
    }
    uintptr_t request = exports[0].address;

    // `push offset <action>; call bgRequestFGAction`, the action opening as the track load does.
    std::vector<uintptr_t> sites = findCallSites(image, request);
    size_t                 pushed = 0;
    std::vector<uintptr_t> matches;
    for (uintptr_t site : sites) {
        auto push = reinterpret_cast<const uint8_t*>(site - 5);
        if (!image.inText(push) || push[0] != 0x68) continue;
        ++pushed;
        uintptr_t action = 0;
        std::memcpy(&action, push + 1, sizeof(action));
        if (!isTrackLoadAction(image, action, exports[1].address, exports[2].address)) continue;
        matches.push_back(site - 5);
        logf("track load: candidate push at %08X names the action %08X, which opens with "
             "fileGetHomeDir, push \"tracks\", fileChDir",
             static_cast<unsigned>(site - 5), static_cast<unsigned>(action));
    }
    logf("track load: bgRequestFGAction %08X has %zu calls, %zu after a push of a constant, %zu "
         "of them naming a track load",
         static_cast<unsigned>(request), sites.size(), pushed, matches.size());
    if (matches.size() != 1) {
        logf("track load: expected exactly one track-load push -- not installed; the bake finds "
             "the track by its sizes");
        return;
    }

    auto      operand = reinterpret_cast<uint8_t*>(matches[0] + 1);
    uintptr_t action = 0;
    std::memcpy(&action, operand, sizeof(action));
    g_load.original = reinterpret_cast<FgActionFn>(action);
    auto thunk = reinterpret_cast<uintptr_t>(&recordTrackLoad);
    if (!patchBytes(operand, &thunk, sizeof(thunk))) {
        logf("track load: the push at %08X could not be written -- not installed; the bake finds "
             "the track by its sizes",
             static_cast<unsigned>(matches[0]));
        return;
    }
    uintptr_t written = 0;
    std::memcpy(&written, operand, sizeof(written));
    if (written != thunk) {
        logf("track load: the push at %08X reads back %08X after writing %08X -- not installed",
             static_cast<unsigned>(matches[0]), static_cast<unsigned>(written),
             static_cast<unsigned>(thunk));
        return;
    }
    g_load.installed.store(true);
    logf("track load: installed at %08X -- each track GPL loads is recorded by its tracks\\ name, "
         "which the bake opens instead of searching by sizes",
         static_cast<unsigned>(matches[0]));
}

}  // namespace gplvr
