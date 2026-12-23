#include "Pribluda.h"

#include "DamageOverlay.h"
#include "PedalMeters.h"
#include "ProximityRadar.h"
#include "TrackMap.h"
#include "FrameBudget.h"
#include "GlInterop.h"
#include "Hooks.h"
#include "DataRebase.h"
#include "Log.h"
#include "Paths.h"
#include "QuickMenu.h"
#include "ReplayPanel.h"
#include "HotkeyBind.h"
#include "VrMenu.h"
#include "presenter/Producer.h"

#include <windows.h>

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

namespace gplvr {
int g_mapOrientation = 1;
int g_mapZoom = kMapFullZoom;
int g_mapOpponents = kMapDefaultOpponents;
float g_radarBackgroundOpacity = kWidgetBackgroundDefault;
float g_mapBackgroundOpacity = kWidgetBackgroundDefault;
namespace {
int savedMapOpponents = kMapDefaultOpponents;
int savedMapOrientation = 1;
int savedMapZoom = kMapFullZoom;

// Offsets into pribluda.dll, read out of the IDB. There has only ever been one build of
// this DLL -- 1.1.2.1, "Jul  3 2010 11:18:21" -- and the build-date string is checked
// below before a single one of these is dereferenced.
constexpr DWORD kRvaHudDraw = 0x00010830;         // prib_hudDraw
constexpr DWORD kRvaConfig = 0x0003A348;          // panel flags, positions, colours, keys
constexpr DWORD kRvaSession = 0x0003BBB8;         // race timing
constexpr DWORD kRvaContext = 0x0003A2C0;         // GPL window, paths, version flags
constexpr DWORD kRvaScreenHeight = 0x0003A318;
constexpr DWORD kRvaScreenWidth = 0x0003A31C;
constexpr DWORD kRvaFontListsReady = 0x0003A254;  // 0 until the display lists exist
constexpr DWORD kRvaRasterizerKind = 0x00039FFC;  // 1 rastogl, 2 rd3d7v2, 3 roglv2
constexpr DWORD kRvaGameState = 0x00038044;       // -> gplc67 0x4EF190
constexpr DWORD kRvaBuildDate = 0x000311D8;       // "Jul  3 2010"
constexpr DWORD kRvaFontSize = 0x00038344;        // outlineOpenglFontSize, as a float
constexpr DWORD kRvaClearBars = 0x0003A174;       // byte: repaint the letterbox bars
constexpr DWORD kRvaFpsFirstCall = 0x000385B0;    // prib_sampleFps: byte, 1 until sampled
constexpr DWORD kRvaFpsWindowStart = 0x0003BE64;  // GetTickCount when the window began
constexpr DWORD kRvaFpsValue = 0x0003BE68;        // float, the readout
constexpr DWORD kRvaFpsCalls = 0x0003BE6C;        // calls counted in this window
constexpr DWORD kRvaSampleFps = 0x00006570;       // prib_sampleFps: no arguments, fps in ST0
// In prib_rasterHook_drawsHud (RVA 0x11950), after prib_pollHotkeys, prib_buildFontLists and
// the frame counter: `E8 rel32`, the call of prib_hudDraw that draws the MONITOR HUD.
constexpr DWORD kRvaMonitorDrawCall = 0x000119B7;

// The backdrop boxes' sizes. Every box is filled BEFORE its text is drawn, at the width and
// height the previous draw measured its text to, and each draw stores its own measurement
// back. Widths only ever grow.
struct IntRange {
    DWORD rva;
    int   count;
};
constexpr IntRange kBoxSizeRanges[] = {
    {0x0003BE70, 6},   // tyres, tyre patch, fps
    {0x0003BE94, 10},  // sector times in both formats, track position, leader, player boards
    {0x0003A274, 6},   // the dash's speed, oil and fuel boxes
};
constexpr int kBoxSizeCount = 22;

constexpr const char* kBuildDate = "Jul  3 2010";

// The first six bytes of prib_hudDraw: push ebp / mov ebp, esp / and esp, 0FFFFFFC0h.
// Stopping at six is deliberate -- the seventh byte begins `mov eax, ds:...`, whose
// operand moves if the module is relocated.
constexpr unsigned char kHudDrawPrologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xC0};

// pribluda's own name for the OpenGL rasterizer. It selects the GL text path; the D3D7
// build draws with GDI into an HDC instead, which is not something gplvr can put on a panel.
constexpr int kRasterizerRoglv2 = 3;

// gpl_fgCurrentState while a race is on screen. pribluda applies the same two-value test
// at the top of both of its own hooks, and it is the reason the overlay is absent in
// menus. Out of a race the config object still holds enabled panels, so calling the draw
// without this test would paint a board full of stale rows over the front end.
// Reference-link addresses, so they go through DataRebase. Leaving them raw is worse than a
// miss on a shifted image: the two objects are 8 bytes apart, so the other link puts the
// SECOND one where the first is named here and the test accepts the wrong state.
constexpr uintptr_t kRetailStateRaceA = 0x005B7410;
constexpr uintptr_t kRetailStateRaceB = 0x005B7418;

// prib_config ends where the driver table begins, at +0x228.
constexpr size_t kConfigSize = 0x228;

// Fields of prib_config, read off pribluda's settings loader (sub_10014540) and checked
// against each panel's draw function. The draw path reads every one of them through its
// config ARGUMENT -- the DLL's .text holds no absolute reference to any of them -- so a
// copy passed in place of the live object is honoured in full, while pribluda's own call
// goes on drawing the monitor from the original.
//
// VISIBILITY IS THE EXCEPTION: the copy always takes the live object's show flags. The
// telemetry tick (prib_gplHook_telemetryTick, on the sim task) builds the three boards' rows
// only while the LIVE object shows them -- absolute reads at +0x12C99, +0x12D94, +0x12DFB and
// +0x12E67 -- so a board the copy showed and the live object hid was drawn with rows nobody
// rebuilt, and stood still. gplvr_pribluda.ini's `show` lines are written into the live flags
// once instead (applyStartState), and from there pribluda's hotkeys own them.
constexpr int kOffDashShow = 64;
constexpr int kOffOverlayBoards = 180;  // byte, [global] overlayBoards: one board at a time
constexpr int kOffBarRatio = 184;       // double, [global] blackBarRatio

struct Panel {
    const char* section;
    const char* showKey;
    const char* xKey;
    const char* yKey;
    int         show;  // byte
    int         x;     // int
    int         y;     // int
};

// Pribluda lays out its dash from screen dimensions. We capture it separately.
constexpr Panel kPanels[] = {
    {"times", "show", "X", "Y", 312, 316, 320},
    {"tyres", "show", "X", "Y", 240, 244, 248},
    {"tyres", "showPatch", "patchX", "patchY", 252, 256, 260},
    {"playerboard", "show", "X", "Y", 344, 348, 352},
    {"leaderboard", "show", "X", "Y", 408, 412, 416},
    {"trackpositionboard", "show", "X", "Y", 472, 476, 480},
    {"fps", "show", "X", "Y", 536, 540, 544},
};
constexpr int kPanelCount = sizeof(kPanels) / sizeof(kPanels[0]);

// playerboard, leaderboard, trackpositionboard: the three overlayBoards makes exclusive.
constexpr int kBoardPanels[] = {3, 4, 5};

constexpr const char* kLayoutFile = "gplvr_pribluda.ini";
constexpr int         kUnset = INT_MIN;

// THE PANEL'S TEXT IS ITS OWN SIZE: a share of the panel's width, whatever pribluda.ini's
// outlineOpenglFontSize and the monitor say. That key is in monitor pixels and was multiplied
// by panel texels per monitor pixel, so the text shrank as the monitor grew -- half size on a
// 5120x1440 screen, a third bigger on 1920x1080, where the boards grew into each other. The
// share is the look the shipped gplvr_pribluda.ini was laid out with: outlineOpenglFontSize 9,
// doubled, on a 2560-wide monitor, which is 14.4 texels of the 2048. Not a setting -- the
// panel's own width already scales everything on it together.
constexpr float kPanelFontShare = 9.0f * 2.0f / 2560.0f;

// The file's coordinate system spans one 16:9 dashboard. The OpenXR panel
// stacks two such areas and the stereo widget scratch buffer uses one.
constexpr int kPanelAspectWidth = 16;
constexpr int kPanelAspectHeight = 9;

// Written into gplvr's own folder when it is missing, and by Reset Pribluda layout. The same
// text as the shipped config/gplvr_pribluda.ini, so a reset gives back the shipped layout; keep
// the two identical.
constexpr const char* kDefaultLayout =
    "; gplvr_pribluda.ini -- HUD layout.\r\n"
    "; In [gplvr_*], show/X/Y/size control VR. flatShow/flatX/flatY/flatSize control monitors.\r\n"
    "; Flat X/Y run from 0 to 1. Size ranges from 0.5 to 4. Flat damage size 1 = 2% of screen height.\r\n"
    ";\r\n"
    "; X runs from 0 (left) to 1 (right). Y runs from -1 (top) through 0 (middle)\r\n"
    "; to 1 (bottom). Existing positions occupy the lower half of the OpenXR panel.\r\n"
    "; X and Y place the widget's top-left corner.\r\n"
    ";\r\n"
    "; Oil, speed, gear, rpm and fuel each have their own position, size and visibility.\r\n"
    "; Colours, driver counts and key bindings still come from PRIBLUDA.INI.\r\n"
    "; `show` is what a widget starts as in VR. Pribluda's hotkeys and the VR menu switch it\r\n"
    "; from there, and saving the layout keeps what is on. Delete a line to let PRIBLUDA.INI decide.\r\n"
    "\r\n"
    "[times]\r\nshow = 1\r\nX =0.3483\r\nY =0.2707\r\n\r\n"
    "[playerboard]\r\nshow = 1\r\nX =0.7935\r\nY =0.2867\r\n\r\n"
    "[leaderboard]\r\nshow = 1\r\nX =0.8225\r\nY =0.0555\r\n\r\n"
    "[trackpositionboard]\r\nshow = 1\r\nX =0.0225\r\nY =0.0681\r\n\r\n"
    "[tyres]\r\n"
    "; pribluda's quirk: with show = 0 and showPatch = 1 the patch is drawn at X/Y.\r\n"
    "show = 1\r\nX =0.4305\r\nY =0.4582\r\nshowPatch = 1\r\npatchX =0.4296\r\npatchY =0.3817\r\n\r\n"
    "[fps]\r\nshow = 1\r\nX =0.4837\r\nY =0.0000\r\n\r\n"
    "[dash_oil]\r\nshow = 1\r\nX =0.0288\r\nY =0.2270\r\nsize =1.00\r\n\r\n"
    "[dash_speed]\r\nshow = 1\r\nX =0.4507\r\nY =0.2270\r\nsize =1.00\r\n\r\n"
    "[dash_gear]\r\nshow = 1\r\nX =0.4985\r\nY =0.2270\r\nsize =1.00\r\n\r\n"
    "[dash_rpm]\r\nshow = 1\r\nX =0.5122\r\nY =0.2270\r\nsize =1.00\r\n\r\n"
    "[dash_fuel]\r\nshow = 1\r\nX =0.7959\r\nY =0.2270\r\nsize =1.00\r\n\r\n"
    "[gplvr_damage]\r\n"
    "; show and flatShow = 0 off, 1 driving effects, 2 full.\r\n"
    "; gplvr's own widget: the player car's damage table. X and Y are its top-left corner, size its\r\n"
    "; text against the other widgets', 0.5 to 4.\r\n"
    "show = 1\r\nX =0.0225\r\nY =0.6000\r\nsize =1.50\r\n"
    "flatShow = 0\r\nflatX =0.01\r\nflatY =0.33\r\nflatSize =0.5\r\n"
    "\r\n[gplvr_pedals]\r\n"
    "; Clutch (blue), brake (red), throttle (green). Size 1 = 13% of the shorter side.\r\n"
    "; White lines show effective pedal travel after driving aids and automatic controls.\r\n"
    "show = 1\r\nX =0.9200\r\nY =0.7800\r\nsize =1.00\r\n"
    "flatShow = 1\r\nflatX =0.92\r\nflatY =0.78\r\nflatSize =1.00\r\n"
    "\r\n[gplvr_radar]\r\n"
    "; 0 off, 1 automatic, 2 always. Size 1 = 20% of the shorter side. Range in metres (6-30).\r\n"
    "show = 1\r\nX =0.4400\r\nY =0.7200\r\nsize =1.00\r\n"
    "; Black disc behind the rings, 0 transparent to 1 opaque.\r\nbackgroundOpacity = 0.45\r\n"
    "flatShow = 1\r\nflatX =0.44\r\nflatY =0.72\r\nflatSize =1.00\r\nflatBackgroundOpacity = 0.45\r\nrange =15\r\n"
    "\r\n[gplvr_map]\r\n"
    "; X/Y position, size 1 = 30% of the shorter side.\r\n"
    "show = 1\r\nX =0.8000\r\nY =0.0500\r\nsize =1.00\r\n"
    "; Black square behind the map, 0 transparent to 1 opaque.\r\nbackgroundOpacity = 0.45\r\n"
    "flatShow = 1\r\nflatX =0.80\r\nflatY =0.05\r\nflatSize =1.00\r\nflatBackgroundOpacity = 0.45\r\n"
    "; 0 north-up, 1 heading-up.\r\norientationMode = 1\r\n"
    "; 0 = no opponents or traffic zoom, 1 = markers, 2 = markers with race positions.\r\nshowOpponents = 2\r\n"
    "; -1 adaptive (300-1500 m), 0 full circuit, 1-5000 vertical metres.\r\nscale = 0\r\n";

// gplvr's own widget on the panel, the damage table (DamageOverlay.h). It is not pribluda's, so it
// has no field in pribluda's config: its show flag is gplvr's, and its place is where a file
// written before it existed would not have one, so it gets this one until the layout is saved.
constexpr int    kPanelDamage = -2;
constexpr int    kPanelMap = -3;
constexpr int    kPanelPedals = -4;
constexpr int    kPanelRadar = -5;
enum DashPart { Oil, Speed, Gear, Rpm, Fuel, DashCount };
constexpr int dashPanel(int part) { return kPanelRadar - 1 - part; }
constexpr int dashPart(int panel) { return kPanelRadar - 1 - panel; }
constexpr const char* kDashSections[] = {
    "dash_oil", "dash_speed", "dash_gear", "dash_rpm", "dash_fuel"};
constexpr const char* kDashNames[] = {"oil", "speed", "gear", "rpm", "fuel"};
unsigned char g_dashShown[DashCount];
bool g_dashMaster = false;
constexpr double kDamageDefaultX = 0.0225;
constexpr double kDamageDefaultY = 0.6000;
constexpr double kDamageDefaultSize = 1.5;
constexpr double kDamageMinSize = 0.5;
constexpr double kDamageMaxSize = 4.0;

typedef unsigned(__cdecl* HudDrawFn)(void*, void*, void*);
typedef int(__cdecl* GameStateFn)();
typedef float(__cdecl* SampleFpsFn)();

// prib_sampleFps's state. Its readout is calls to prib_hudDraw per second, so every draw
// gplvr adds is counted as a frame.
struct FpsSampler {
    unsigned char* firstCall = nullptr;
    DWORD*         windowStart = nullptr;
    float*         value = nullptr;
    int*           calls = nullptr;
};

struct Binding {
    HMODULE        module = nullptr;
    HudDrawFn      draw = nullptr;
    void*          config = nullptr;
    void*          session = nullptr;
    void*          context = nullptr;
    int*           screenWidth = nullptr;
    int*           screenHeight = nullptr;
    const int*     fontListsReady = nullptr;
    const int*     rasterizerKind = nullptr;
    float*         fontSize = nullptr;
    const int*     charWidth = nullptr;
    unsigned char* clearBars = nullptr;
    FpsSampler     fps;
    GameStateFn    gameState = nullptr;
};

// A fraction of the panel, or nothing. Nothing means "whatever pribluda.ini said", which
// for a position is monitor pixels and therefore rarely right on a panel -- the file gplvr
// writes sets them all.
struct Fraction {
    bool   set = false;
    double value = 0.0;
};

struct Override {
    int      show = kUnset;  // the VR start state, written into pribluda's own flag once
    Fraction x;
    Fraction y;
};

struct Layout {
    bool     present = false;
    Override panel[kPanelCount];
    Override dash[DashCount];
    double   dashSize[DashCount];
    bool     migrateDash = false;
    Override damage;
    Override circuit;
    Override pedals;
    Override radar;
    double   radarSize = 1;
    double   radarRange = 15;
    float    radarBackground = kWidgetBackgroundDefault;
    float    mapBackground = kWidgetBackgroundDefault;
    double   pedalSize = 1;
    double   mapSize = 1;
    double   damageSize = kDamageDefaultSize;  // its text, in the panel's own text size
};

struct Box {
    int x, y, width, height;
};
Box g_dashBoxes[DashCount] = {};

Binding g_prib;
bool    g_examined = false;  // the module is tested once, not once a frame
bool    g_reportedNoGl = false;

// True while the optional DLL can supply widgets for the driving screen.
bool g_pribWidgets = false;

// The monitor HUD redirect: prib_sampleFps, and whether the monitor draw's call now lands in
// pribludaMonitorDraw.
SampleFpsFn g_sampleFps = nullptr;
bool        g_monitorRedirected = false;

// pribludaUpdateInterval counts frames, so this is the frame number the modulo is taken of.
unsigned g_panelFrame = 0;
bool     g_reportedPanelRate = false;

// Stands in for prib_rasterHook_drawsHud's call of prib_hudDraw -- the monitor HUD -- inside
// roglv2's present. On a frame gplvr drew the headset panel over the monitor picture the draw
// is skipped. prib_sampleFps is called in its place because prib_hudDraw is its only caller
// and the readout is calls per second. prib_paintLetterboxBars' flag stays raised until a
// monitor draw runs again, which is the draw it is meant for. Every other frame calls
// prib_hudDraw exactly as the hook did.
//
// PRIBLUDA'S OWN DRAW GOES BACK INSIDE A PUSH/POP. Its text routine (0x100066B0) pushes only
// GL_LIST_BIT and its box routine (0x10006760) only GL_COLOR_BUFFER_BIT, so it leaves
// GL_TEXTURE_2D off after an untextured box, depth testing off, and its own texture bound.
// roglv2 keeps a copy of the texture-2D enable and the bound texture (display +0x36/+0x38) and
// calls glEnable/glBindTexture only when its copy says the state is wrong; the copy is reset
// only at a mode change. With GL off and the copy on, the next flush draws every opaque
// textured polygon untextured -- the white left eye on the first frames of a race, before
// gplvr takes this draw over, when the next flush is eye 0's.
unsigned __cdecl pribludaMonitorDraw(void* config, void* session, void* context) {
    if (presenterMonitorHudTaken()) {
        g_sampleFps();
        return 0;
    }
    static GlFunctions gl;
    static bool        haveGl = glResolve(gl) && gl.pushAttrib && gl.popAttrib;
    if (!haveGl) return g_prib.draw(config, session, context);
    gl.pushAttrib(GL_ENABLE_BIT | GL_TEXTURE_BIT | GL_DEPTH_BUFFER_BIT);
    unsigned result = g_prib.draw(config, session, context);
    gl.popAttrib();
    return result;
}

Layout g_layout;
char   g_layoutPath[MAX_PATH] = {};

// The two configs the panel is drawn from, rebuilt from the live object every frame so a
// hotkey toggle on the monitor reaches the headset too. One carries every panel but the
// dash, the other the dash alone.
unsigned char g_panels[kConfigSize];
unsigned char g_dash[kConfigSize];

// The panel's own box sizes. The monitor draw and the panel draw run one after the other
// every frame at different text sizes, so with one shared set each would fill its boxes to
// the other's text. They are exchanged with the live set around the panel draw.
int g_panelBoxSizes[kBoxSizeCount] = {};

// The damage table's show flag, gplvr's own (pribluda has none for it), and the size its last
// draw measured in panel texels, for the layout mode's outline.
unsigned char g_damageShow = 1;
unsigned char g_mapShow = 0;
unsigned char g_pedalShow = 0;
unsigned char g_radarShow = 0;
int           g_damageWidth = 0;
int           g_damageHeight = 0;

int   g_reportedWidth = -1;
int   g_reportedHeight = -1;
float g_reportedFont = -1.0f;

typedef BOOL(WINAPI* GetClientRectFn)(HWND, LPRECT);
GetClientRectFn g_getClientRect = nullptr;

// Nonzero while the panel draw holds the panel's size in pribluda's screen globals.
// Written on the render task, read by the telemetry tick on the sim task.
LONG g_drawingHud = 0;

// pribluda's own GetClientRect import.
//
// Its telemetry tick runs inside gpl_simStep, on the sim task, and begins with
// prib_ctx_pollClientRect: the window's client size against prib_screenWidth/Height, a
// difference treated as a resize -- both globals rewritten, and the letterbox-bar repaint
// raised. The panel draw puts the panel's size in those same globals for a moment every
// frame, and the sim task is not gated against the render task, so a tick can land inside
// it: the rest of the draw would come out at the monitor's scale with black bars across
// the panel. For that window the call answers with the size the globals already hold, so
// the tick sees no change. The flag is raised before the first write and dropped only
// after the globals are put back, so the tick never compares a real size against a
// borrowed one.
BOOL WINAPI pribludaGetClientRect(HWND window, LPRECT rect) {
    BOOL ok = g_getClientRect ? g_getClientRect(window, rect) : FALSE;
    if (ok && rect && g_drawingHud && g_prib.screenWidth) {
        rect->left = 0;
        rect->top = 0;
        rect->right = *g_prib.screenWidth;
        rect->bottom = *g_prib.screenHeight;
    }
    return ok;
}

typedef void(WINAPI* BlendFuncFn)(GLenum, GLenum);
typedef void(WINAPI* Color4dFn)(GLdouble, GLdouble, GLdouble, GLdouble);
BlendFuncFn g_blendFunc = nullptr;
Color4dFn   g_color4d = nullptr;

// pribluda's glBlendFunc import, called only by prib_drawQuad. The backdrop boxes multiply
// what is under them by their shade: glBlendFunc(GL_DST_COLOR, GL_ONE_MINUS_SRC_ALPHA) with
// an opaque grey. On the monitor that darkens the game; on the panel, cleared to transparent
// black, it multiplies zero and leaves alpha zero, so the box vanishes. For the panel draw
// the same darkening is written as premultiplied alpha instead -- black at some coverage,
// blended "over" -- which the compositor then applies to the game image behind the quad.
//
// EVERY BOX TAKES ITS COVERAGE FROM vrHudBackdropOpacity, the dash included. It used to
// branch on the shade pribluda chose -- grey boxes translucent, the dash's black box left
// solid -- which faithfully reproduced what pribluda's monitor HUD looks like. In a headset
// that faithfulness is the wrong goal: an opaque black slab is a hole in the world where a
// translucent one is a readout laid over it, and there was no way to ask for the latter.
void WINAPI pribludaBlendFunc(GLenum source, GLenum destination) {
    if (g_drawingHud && g_color4d && source == GL_DST_COLOR &&
        destination == GL_ONE_MINUS_SRC_ALPHA) {
        double coverage = g_options.vrHudBackdropOpacity;
        g_color4d(0.0, 0.0, 0.0, coverage);
        g_blendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        return;
    }
    g_blendFunc(source, destination);
}

template <typename T>
T* at(HMODULE module, DWORD rva) {
    return reinterpret_cast<T*>(reinterpret_cast<unsigned char*>(module) + rva);
}

int readInt(const char* section, const char* key) {
    return static_cast<int>(GetPrivateProfileIntA(section, key, kUnset, g_layoutPath));
}

Fraction readFraction(const char* section, const char* key) {
    Fraction f;
    char text[64] = {};
    GetPrivateProfileStringA(section, key, "", text, sizeof(text), g_layoutPath);
    if (text[0]) {
        f.set = true;
        f.value = atof(text);
    }
    return f;
}

Fraction mapFraction(const char* key, double fallback, double low, double high,
                     const char* section = "gplvr_map") {
    Fraction f = readFraction(section, key);
    if (!f.set || !(f.value >= low && f.value <= high)) return {true, fallback};
    return f;
}

void loadNativeWidgets() {
    auto load = [](const char* section, Override& widget, double& size, double x, double y,
                   int defaultShow, int maxShow, double defaultSize = 1.0) {
        bool vr = g_options.vr;
        int show = readInt(section, vr ? "show" : "flatShow");
        widget.show = show >= 0 && show <= maxShow ? show : defaultShow;
        widget.x = mapFraction(vr ? "X" : "flatX", x, 0, 1, section);
        widget.y = mapFraction(vr ? "Y" : "flatY", y, vr ? -1 : 0, 1, section);
        size = mapFraction(vr ? "size" : "flatSize", defaultSize, 0.5, 4, section).value;
    };
    if (!g_options.vr) {
        load("gplvr_damage", g_layout.damage, g_layout.damageSize, 0.01, 0.33, 0, 2, 0.5);
        g_damageShow = static_cast<unsigned char>(g_layout.damage.show);
    }
    load("gplvr_radar", g_layout.radar, g_layout.radarSize, 0.44, 0.72, 1, 2);
    g_radarShow = static_cast<unsigned char>(g_layout.radar.show);
    g_layout.radarRange = mapFraction("range", 15, 6, 30, "gplvr_radar").value;
    load("gplvr_pedals", g_layout.pedals, g_layout.pedalSize, 0.92, 0.78, 1, 1);
    g_pedalShow = static_cast<unsigned char>(g_layout.pedals.show);
    load("gplvr_map", g_layout.circuit, g_layout.mapSize, 0.8, 0.05, 1, 1);
    auto opacityKey = g_options.vr ? "backgroundOpacity" : "flatBackgroundOpacity";
    g_radarBackgroundOpacity = g_layout.radarBackground =
        static_cast<float>(mapFraction(opacityKey, kWidgetBackgroundDefault, 0, 1, "gplvr_radar").value);
    g_mapBackgroundOpacity = g_layout.mapBackground =
        static_cast<float>(mapFraction(opacityKey, kWidgetBackgroundDefault, 0, 1).value);
    int opponents = readInt("gplvr_map", "showOpponents");
    savedMapOpponents = g_mapOpponents = opponents >= 0 && opponents <= 2 ? opponents : kMapDefaultOpponents;
    savedMapOrientation = g_mapOrientation = readInt("gplvr_map", "orientationMode") != 0;
    int zoom = static_cast<int>(mapFraction("scale", 0, -1, kMapMaxZoomMetres).value);
    savedMapZoom = g_mapZoom = zoom == -1 ? kMapAdaptiveZoom : zoom == 0 ? kMapFullZoom : zoom;
    g_mapShow = g_layout.circuit.show ? 1 : 0;
}

// The damage table's text size as the file has it, or the default for a file without the line.
double readDamageSize() {
    Fraction size = readFraction("gplvr_damage", "size");
    if (!size.set) return kDamageDefaultSize;
    if (size.value < kDamageMinSize) return kDamageMinSize;
    return size.value > kDamageMaxSize ? kDamageMaxSize : size.value;
}

int toPixels(const Fraction& f, int size) {
    return static_cast<int>(f.value * size + (f.value < 0 ? -0.5 : 0.5));
}

// Layout files use the original panel height as a unit. Y=0 is the seam,
// Y=-1 the new top. Flat mode can also have a 2048 x 2304 drawable.
int panelExtension(int width, int height) {
    return g_options.vr && extendedHud(width, height) ? height / 2 : 0;
}

int panelY(const Fraction& y, int width, int height) {
    int extra = panelExtension(width, height);
    return extra + toPixels(y, height - extra);
}

// Write gplvr_pribluda.ini with the default layout. CREATE_NEW, so an existing file is
// never overwritten. Returns 0 or the Windows error.
DWORD writeDefaultLayout(const char* path) {
    HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD length = static_cast<DWORD>(strlen(kDefaultLayout));
    DWORD written = 0;
    BOOL ok = WriteFile(file, kDefaultLayout, length, &written, nullptr);
    DWORD error = ok ? 0 : GetLastError();
    CloseHandle(file);
    if (!error && written != length) error = ERROR_WRITE_FAULT;
    return error;
}

void loadWidgetPoses();
void loadDash();

// Read gplvr_pribluda.ini once, writing the default first if it is not there.
void loadLayout() {
    pathsOwnFile(g_layoutPath, sizeof(g_layoutPath), kLayoutFile);

    if (GetFileAttributesA(g_layoutPath) == INVALID_FILE_ATTRIBUTES) {
        DWORD error = writeDefaultLayout(g_layoutPath);
        if (error) {
            logf("pribluda: %s is missing and could not be written (error %lu) -- the "
                 "panel shows pribluda.ini's own layout",
                 g_layoutPath, error);
            return;
        }
        logf("pribluda: %s was missing, so gplvr wrote one with the default panel layout",
             g_layoutPath);
    }

    for (int i = 0; i < kPanelCount; ++i) {
        g_layout.panel[i].show = readInt(kPanels[i].section, kPanels[i].showKey);
        g_layout.panel[i].x = readFraction(kPanels[i].section, kPanels[i].xKey);
        g_layout.panel[i].y = readFraction(kPanels[i].section, kPanels[i].yKey);
    }
    loadDash();

    // The damage table, with its default place when the file predates it. Saving the layout
    // writes the section in.
    int damage = readInt("gplvr_damage", "show");
    g_layout.damage.show = damage >= 0 && damage <= 2 ? damage : 1;
    g_damageShow = static_cast<unsigned char>(g_layout.damage.show);
    g_layout.damage.x = readFraction("gplvr_damage", "X");
    g_layout.damage.y = readFraction("gplvr_damage", "Y");
    if (!g_layout.damage.x.set) g_layout.damage.x = {true, kDamageDefaultX};
    if (!g_layout.damage.y.set) g_layout.damage.y = {true, kDamageDefaultY};
    g_layout.damageSize = readDamageSize();
    loadNativeWidgets();
    loadWidgetPoses();

    g_layout.present = true;
    logf("pribluda: panel layout read from %s -- positions are fractions of the panel",
         g_layoutPath);
}

// Point the monitor draw's call at pribludaMonitorDraw. pribluda's DllMain has already patched
// roglv2+0x9B83 to reach the hook by the time bind() runs, and both run on the render thread,
// so the four bytes cannot change under a call in progress. The call is checked to be exactly
// `E8` to prib_hudDraw first.
void redirectMonitorDraw(HMODULE module) {
    if (!g_options.vr) return;
    if (*g_prib.rasterizerKind != kRasterizerRoglv2) {
        logf("pribluda: monitor HUD redirect not engaged -- pribluda reports rasterizer %d, and only "
             "roglv2's present hook is redirected",
             *g_prib.rasterizerKind);
        return;
    }
    unsigned char* site = at<unsigned char>(module, kRvaMonitorDrawCall);
    int32_t        displacement = 0;
    std::memcpy(&displacement, site + 1, sizeof(displacement));
    unsigned char* target = site + 5 + displacement;
    if (site[0] != 0xE8 || target != at<unsigned char>(module, kRvaHudDraw)) {
        logf("pribluda: monitor HUD redirect not engaged -- +0x%05X holds %02X %02X %02X %02X %02X, not "
             "a call of the draw at +0x%05X; pribluda keeps drawing its monitor HUD",
             kRvaMonitorDrawCall, site[0], site[1], site[2], site[3], site[4], kRvaHudDraw);
        return;
    }
    DWORD protection = 0;
    if (!VirtualProtect(site + 1, sizeof(displacement), PAGE_EXECUTE_READWRITE, &protection)) {
        logf("pribluda: monitor HUD redirect not engaged -- VirtualProtect on +0x%05X failed (error %lu)",
             kRvaMonitorDrawCall, GetLastError());
        return;
    }
    g_sampleFps = reinterpret_cast<SampleFpsFn>(at<void>(module, kRvaSampleFps));
    int32_t replacement = static_cast<int32_t>(
        reinterpret_cast<intptr_t>(reinterpret_cast<void*>(&pribludaMonitorDraw)) -
        reinterpret_cast<intptr_t>(site + 5));
    std::memcpy(site + 1, &replacement, sizeof(replacement));
    VirtualProtect(site + 1, sizeof(displacement), protection, &protection);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    g_monitorRedirected = true;
    logf("pribluda: its monitor HUD call at +0x%05X now goes through gplvr -- skipped on frames "
         "the headset panel is drawn over the monitor, hotkeys and fps readout "
         "unchanged",
         kRvaMonitorDrawCall);
}

void applyStartState();

// Resolve pribluda once it is loaded. gpl_rasterBegin loads it with LoadLibraryA long
// after gplvr attaches, and a player who has not installed it never loads it at all, so
// this keeps looking until it finds the module and then stops for good.
bool bind() {
    if (g_prib.draw) return true;

    HMODULE module = GetModuleHandleA("pribluda");
    if (!module) return false;

    if (g_examined) return false;  // tested once, rejected once, never tested again
    g_examined = true;

    const char* build = at<const char>(module, kRvaBuildDate);
    if (memcmp(build, kBuildDate, sizeof("Jul  3 2010") - 1) != 0) {
        char seen[16] = {};
        memcpy(seen, build, sizeof(seen) - 1);
        for (char& c : seen) {
            if (c && (c < 0x20 || c > 0x7E)) c = '?';
        }
        logf("pribluda: loaded, but this is not the build gplvr knows -- expected \"%s\" "
             "at +0x%05X, found \"%s\". Only GPLVR widgets are available in VR.",
             kBuildDate, kRvaBuildDate, seen);
        return false;
    }

    const unsigned char* entry = at<const unsigned char>(module, kRvaHudDraw);
    if (memcmp(entry, kHudDrawPrologue, sizeof(kHudDrawPrologue)) != 0) {
        logf("pribluda: build date matches but +0x%05X does not begin with the draw "
             "entry's prologue (%02X %02X %02X %02X %02X %02X). Not calling it.",
             kRvaHudDraw, entry[0], entry[1], entry[2], entry[3], entry[4], entry[5]);
        return false;
    }

    // Cross-check the space advance written by prib_hudDraw against both
    // reads in prib_drawDash (row origin and gear placement).
    auto store = at<unsigned char>(module, 0x108AF);
    auto row = at<unsigned char>(module, 0xB09E);
    auto gear = at<unsigned char>(module, 0xB2C8);
    int *measured, *origin, *middle;
    std::memcpy(&measured, store + 2, sizeof(measured));
    std::memcpy(&origin, row + 2, sizeof(origin));
    std::memcpy(&middle, gear + 1, sizeof(middle));
    if (store[0] == 0x89 && store[1] == 0x0D && row[0] == 0x8B && row[1] == 0x1D &&
        gear[0] == 0xA1 && measured == origin && measured == middle &&
        measured == at<int>(module, 0x3A170))
        g_prib.charWidth = measured;
    else
        logf("pribluda: dash font advance operands %p %p %p, expected %p. Using outline metrics",
             measured, origin, middle, at<int>(module, 0x3A170));

    g_prib.module = module;
    g_prib.draw = reinterpret_cast<HudDrawFn>(at<void>(module, kRvaHudDraw));
    g_prib.config = at<void>(module, kRvaConfig);
    g_prib.session = at<void>(module, kRvaSession);
    g_prib.context = at<void>(module, kRvaContext);
    g_prib.screenWidth = at<int>(module, kRvaScreenWidth);
    g_prib.screenHeight = at<int>(module, kRvaScreenHeight);
    g_prib.fontListsReady = at<const int>(module, kRvaFontListsReady);
    g_prib.rasterizerKind = at<const int>(module, kRvaRasterizerKind);
    g_prib.fontSize = at<float>(module, kRvaFontSize);
    g_prib.clearBars = at<unsigned char>(module, kRvaClearBars);
    g_prib.fps.firstCall = at<unsigned char>(module, kRvaFpsFirstCall);
    g_prib.fps.windowStart = at<DWORD>(module, kRvaFpsWindowStart);
    g_prib.fps.value = at<float>(module, kRvaFpsValue);
    g_prib.fps.calls = at<int>(module, kRvaFpsCalls);
    g_prib.gameState = *at<GameStateFn>(module, kRvaGameState);

    logf("pribluda: bound at %p -- draw +0x%05X, screen %dx%d, rasterizer %d, fonts %s",
         module, kRvaHudDraw, *g_prib.screenWidth, *g_prib.screenHeight,
         *g_prib.rasterizerKind, *g_prib.fontListsReady > 0 ? "built" : "not built yet");

    if (g_layout.migrateDash) loadDash();
    applyStartState();

    if (!patchModuleImport(module, "GetClientRect",
                           reinterpret_cast<void*>(&pribludaGetClientRect),
                           reinterpret_cast<void**>(&g_getClientRect))) {
        logf("pribluda: its GetClientRect import could not be redirected -- a telemetry "
             "tick that lands inside the panel draw will still read as a resize and flash "
             "letterbox bars across the panel");
    }

    HMODULE opengl = GetModuleHandleA("opengl32.dll");
    g_color4d = opengl ? reinterpret_cast<Color4dFn>(GetProcAddress(opengl, "glColor4d"))
                       : nullptr;
    // glColor3d was hooked too, to remember the shade pribluda gave each box so the dash's
    // black one could be left opaque. Every box takes the same coverage now, so there is
    // nothing to remember and the hook went with the branch that used it.
    void* blendFunc = nullptr;
    bool  blendHooked =
        g_color4d && patchModuleImport(module, "glBlendFunc",
                                       reinterpret_cast<void*>(&pribludaBlendFunc), &blendFunc);
    if (blendHooked && blendFunc) g_blendFunc = reinterpret_cast<BlendFuncFn>(blendFunc);
    if (!g_blendFunc) {
        logf("pribluda: its glBlendFunc import could not be redirected (glColor4d %s) -- the "
             "backdrop boxes stay invisible on the HUD panel",
             g_color4d ? "found" : "missing");
    }

    redirectMonitorDraw(module);
    return true;
}

// THE LETTERBOX BARS PRIBLUDA REPAINTS. prib_hudDraw opens with
//     +0x108C8  cmp prib_repaintBars, 0
//     +0x108CF  jz  +0x108D6
//     +0x108D1  call prib_paintLetterboxBars (+0x97D0)
// and prib_paintLetterboxBars fills two OPAQUE black boxes the full screen width, blackBarRatio
// of its height tall, at the top and the bottom, for six draws, then clears the flag.
// prib_pollHotkeys sets the flag on every widget hotkey (F4 and the rest), and the telemetry
// tick on a client-rect change: pribluda repaints GPL's letterbox bars over whatever HUD text it
// drew into them. With the letterbox removed (enableLetterbox = 0) the boxes land on the 3D view
// and read as the letterbox flashing back. So the jz becomes a jmp, in either mode; the flag is
// read nowhere else in the draw, and the VR panel already holds it down around its own call.
constexpr DWORD         kRvaBarRepaintJump = 0x000108CF;
constexpr DWORD         kRvaPaintLetterboxBars = 0x000097D0;
constexpr unsigned char kBarRepaintJz = 0x74;
constexpr unsigned char kBarRepaintJmp = 0xEB;

void suppressBarRepaint() {
    static bool settled = false;
    if (settled || g_options.enableLetterbox) return;
    HMODULE module = GetModuleHandleA("pribluda");
    if (!module) return;
    settled = true;

    const char* build = at<const char>(module, kRvaBuildDate);
    if (memcmp(build, kBuildDate, sizeof("Jul  3 2010") - 1) != 0) {
        logf("pribluda: not the build gplvr knows -- its letterbox bar repaint after a hotkey "
             "stays, and flashes the bars gplvr removed");
        return;
    }
    unsigned char* site = at<unsigned char>(module, kRvaBarRepaintJump);
    int32_t        displacement = 0;
    std::memcpy(&displacement, site + 3, sizeof(displacement));
    unsigned char* target = site + 7 + displacement;
    if (site[0] != kBarRepaintJz || site[1] != 0x05 || site[2] != 0xE8 ||
        target != at<unsigned char>(module, kRvaPaintLetterboxBars)) {
        logf("pribluda: +0x%05X holds %02X %02X %02X, not the jz around prib_paintLetterboxBars "
             "-- its letterbox bar repaint after a hotkey stays",
             kRvaBarRepaintJump, site[0], site[1], site[2]);
        return;
    }
    DWORD protection = 0;
    if (!VirtualProtect(site, 1, PAGE_EXECUTE_READWRITE, &protection)) {
        logf("pribluda: VirtualProtect on +0x%05X failed (error %lu) -- its letterbox bar "
             "repaint after a hotkey stays",
             kRvaBarRepaintJump, GetLastError());
        return;
    }
    *site = kBarRepaintJmp;
    VirtualProtect(site, 1, protection, &protection);
    FlushInstructionCache(GetCurrentProcess(), site, 1);
    logf("pribluda: its letterbox bar repaint (after a hotkey or a window resize) is skipped -- "
         "enableLetterbox = 0, so there are no bars to repaint");
}

bool inRace() {
    if (!g_prib.gameState) return false;
    uintptr_t a = rebase(kRetailStateRaceA);
    uintptr_t b = rebase(kRetailStateRaceB);
    if (!a || !b) return false;
    auto state = static_cast<uintptr_t>(static_cast<unsigned>(g_prib.gameState()));
    return state == a || state == b;
}

void swapBoxSizes() {
    int* stored = g_panelBoxSizes;
    for (const IntRange& range : kBoxSizeRanges) {
        int* live = at<int>(g_prib.module, range.rva);
        for (int i = 0; i < range.count; ++i, ++stored) {
            int value = live[i];
            live[i] = *stored;
            *stored = value;
        }
    }
}

void setFlag(unsigned char* config, int offset, int value) {
    config[offset] = value ? 1 : 0;
}

void setInt(unsigned char* config, int offset, int value) {
    std::memcpy(config + offset, &value, sizeof(value));
}

// pribluda's own show flag for a panel (-1 for the dash), or null before bind(). The damage
// table's is gplvr's.
unsigned char* liveShow(int panel) {
    if (panel == kPanelRadar) return &g_radarShow;
    if (panel == kPanelPedals) return &g_pedalShow;
    if (panel == kPanelMap) return &g_mapShow;
    if (panel == kPanelDamage) return &g_damageShow;
    if (!g_prib.config) return nullptr;
    if (dashPart(panel) >= 0) return &g_dashShown[dashPart(panel)];
    unsigned char* config = static_cast<unsigned char*>(g_prib.config);
    return config + (panel < 0 ? kOffDashShow : kPanels[panel].show);
}

int& layoutShow(int panel) {
    if (panel == kPanelRadar) return g_layout.radar.show;
    if (panel == kPanelPedals) return g_layout.pedals.show;
    if (dashPart(panel) >= 0) return g_layout.dash[dashPart(panel)].show;
    if (panel == kPanelMap) return g_layout.circuit.show;
    if (panel == kPanelDamage) return g_layout.damage.show;
    return g_layout.panel[panel].show;
}

bool isBoard(int panel) {
    for (int board : kBoardPanels) {
        if (board == panel) return true;
    }
    return false;
}

// Switch a widget the way its hotkey does (prib_pollHotkeys): with overlayBoards set, a board
// turned on turns the other two off, and every toggle raises prib_repaintBars.
bool setLiveShow(int panel, int show) {
    unsigned char* flag = liveShow(panel);
    if (!flag) return false;
    unsigned char value = (panel == kPanelDamage || panel == kPanelRadar) && show == 2
                              ? 2 : (show ? 1 : 0);
    if (*flag == value) return false;
    *flag = value;
    if (dashPart(panel) >= 0) {
        bool any = false;
        for (auto on : g_dashShown) any |= on != 0;
        g_dashMaster = any;
        setLiveShow(-1, any);
        return true;
    }
    if (panel <= kPanelDamage) return true;
    unsigned char* config = static_cast<unsigned char*>(g_prib.config);
    if (value && isBoard(panel) && config[kOffOverlayBoards]) {
        for (int board : kBoardPanels) {
            if (board != panel) *liveShow(board) = 0;
        }
    }
    *g_prib.clearBars = 1;
    return true;
}

// The `show` lines of gplvr_pribluda.ini are what each widget starts as in VR: written into
// pribluda's own flags when gplvr binds, as pribluda's loader writes PRIBLUDA.INI's, and again
// when the layout is reset. A widget without a line keeps PRIBLUDA.INI's state.
void applyStartState() {
    if (!g_layout.present) return;
    if (!g_prib.config) return;
    char text[256] = {};
    int  used = 0;
    g_dashMaster = false;
    for (int i = 0; i < DashCount; ++i) {
        g_dashShown[i] = g_layout.dash[i].show != 0;
        g_dashMaster |= g_dashShown[i] != 0;
    }
    *liveShow(-1) = g_dashMaster;
    for (int panel = 0; panel < kPanelCount; ++panel) {
        int show = layoutShow(panel);
        if (show == kUnset) continue;
        *liveShow(panel) = show ? 1 : 0;
        const char* name = kPanels[panel].section;
        const char* key = kPanels[panel].showKey;
        int length = _snprintf_s(text + used, sizeof(text) - used, _TRUNCATE, " %s.%s=%d",
                                 name, key, show ? 1 : 0);
        if (length < 0) break;
        used += length;
    }
    logf("pribluda: VR start state from %s:%s -- pribluda's hotkeys and the VR menu switch "
         "them from here",
         g_layoutPath, used ? text : " none (no show lines)");
}

void buildCopies(int width, int height) {
    std::memcpy(g_panels, g_prib.config, kConfigSize);
    for (int i = 0; i < kPanelCount; ++i) {
        const Override& o = g_layout.panel[i];
        if (o.x.set) setInt(g_panels, kPanels[i].x, toPixels(o.x, width));
        if (o.y.set) setInt(g_panels, kPanels[i].y, panelY(o.y, width, height));
    }

    // Pribluda uses this ratio times screen height as a minimum board height.
    if (panelExtension(width, height)) {
        double ratio;
        std::memcpy(&ratio, g_panels + kOffBarRatio, sizeof(ratio));
        ratio *= 0.5;
        std::memcpy(g_panels + kOffBarRatio, &ratio, sizeof(ratio));
    }

    // Keep the native hotkey as a group switch.
    bool master = g_panels[kOffDashShow] != 0;
    if (g_dashMaster != master) {
        for (auto& on : g_dashShown) on = master;
        g_dashMaster = master;
    }
    // A bar ratio of 1 places the row two texels below the top.
    std::memcpy(g_dash, g_panels, kConfigSize);
    double rowAtTop = 1.0;
    std::memcpy(g_dash + kOffBarRatio, &rowAtTop, sizeof(rowAtTop));
    for (int i = 0; i < kPanelCount; ++i) setFlag(g_dash, kPanels[i].show, 0);
    setFlag(g_panels, kOffDashShow, 0);
}

// prib_hudDraw measures a space by truncating the outline font size.
// prib_drawDash centres the gear and starts RPM 20 pixels past its glyph.
// Split the centre box in the gaps so adjacent crops reconstruct the row.
int dashLeft(int part, int width, int advance) {
    int gear = width / 2 - advance / 2;
    switch (part) {
        case Oil: return 0;
        case Speed: return width / 2 - 6 * advance - 25;
        case Gear: return gear - 4;
        case Rpm: return gear + advance + 10;
        default: return width - 25 * (advance + 1);
    }
}

double dashScale(int part) {
    auto f = readFraction(kDashSections[part], "size");
    return f.set && f.value >= 0.5 && f.value <= 4 ? f.value : 1;
}

void loadDash(int advance) {
    char keys[16] = {};
    bool legacy = GetPrivateProfileStringA("dash", nullptr, "", keys, sizeof(keys), g_layoutPath) != 0;
    g_layout.migrateDash = legacy;
    int show = readInt("dash", "show");
    if (show == kUnset) show = legacy && g_prib.config ? *liveShow(-1) : 1;
    auto x = readFraction("dash", "X");
    auto y = readFraction("dash", "Y");
    auto span = readFraction("dash", "width");
    if (!x.set) x = {true, legacy ? 0 : 0.029};
    if (!y.set) y = {true, legacy ? 0 : 0.227};
    if (!span.set) span = {true, legacy ? 1 : 0.95};
    int width = toPixels(span, kHudLayoutWidth);
    if (width < 1) width = 1;
    for (int i = 0; i < DashCount; ++i) {
        auto& d = g_layout.dash[i];
        d.show = readInt(kDashSections[i], "show");
        d.show = (d.show == kUnset ? show : d.show) != 0;
        d.x = readFraction(kDashSections[i], "X");
        d.y = readFraction(kDashSections[i], "Y");
        if (!d.x.set) {
            int left = toPixels(x, kHudLayoutWidth) + dashLeft(i, width, advance);
            d.x = {true, static_cast<double>(left) / kHudLayoutWidth};
        }
        if (!d.y.set) {
            int top = toPixels(y, kHudLayoutHeight);
            d.y = {true, static_cast<double>(top) / kHudLayoutHeight};
        }
        g_layout.dashSize[i] = dashScale(i);
    }
}

void loadDash() {
    loadDash(static_cast<int>(kPanelFontShare * kHudLayoutWidth));
}

// One call of pribluda's draw. The viewport is what puts its ortho where we want it, and
// the two screen globals are what its negative anchors resolve against.
void drawPass(const GlFunctions& gl, void* config, int x, int y, int width, int height,
              int screenWidth, int screenHeight) {
    *g_prib.screenWidth = screenWidth;
    *g_prib.screenHeight = screenHeight;
    gl.viewport(x, y, width, height);
    g_prib.draw(config, g_prib.session, g_prib.context);
}

// -- HUD tweak mode ------------------------------------------------------------------------
//
// Places the panel's elements from the headset. Positions are edited in g_layout, so a move
// reaches the next frame's buildCopies, and leaving the mode writes them back to the file.

struct Element {
    const char* name;
    int         panel;        // index into kPanels or a negative widget ID
    int         width;        // indices into g_panelBoxSizes
    int         height;
    int         otherWidth;   // the other sector-times format, -1 for none
    int         otherHeight;
};

// In Page Down order.
constexpr Element kElements[] = {
    {"times", 0, 6, 7, 8, 9},
    {"playerboard", 3, 14, 15, -1, -1},
    {"leaderboard", 4, 12, 13, -1, -1},
    {"trackpositionboard", 5, 10, 11, -1, -1},
    {"tyres", 1, 0, 1, -1, -1},
    {"tyre patch", 2, 2, 3, -1, -1},
    {"fps", 6, 5, 4, -1, -1},
    {"oil", dashPanel(Oil), -1, -1, -1, -1},
    {"speed", dashPanel(Speed), -1, -1, -1, -1},
    {"gear", dashPanel(Gear), -1, -1, -1, -1},
    {"rpm", dashPanel(Rpm), -1, -1, -1, -1},
    {"fuel", dashPanel(Fuel), -1, -1, -1, -1},
    {"damage", kPanelDamage, -1, -1, -1, -1},
    {"track map", kPanelMap, -1, -1, -1, -1},
    {"pedals", kPanelPedals, -1, -1, -1, -1},
    {"radar", kPanelRadar, -1, -1, -1, -1},
};
constexpr int kElementCount = sizeof(kElements) / sizeof(kElements[0]);
static_assert(kElementCount <= kHudWidgetCapacity);
WidgetPose g_poses[kElementCount];
bool g_poseDirty[kElementCount] = {};

const char* widgetKey(int index) {
    const Element& element = kElements[index];
    if (element.panel == kPanelMap) return "track_map";
    if (element.panel == 2) return "tyre_patch";
    return element.name;
}

float bounded(float value, float low, float high) {
    return value >= low ? (value > high ? high : value) : low;
}

WidgetPose checkedPose(WidgetPose p) {
    p.yaw = bounded(p.yaw, -170, 170);
    p.pitch = bounded(p.pitch, -100, 100);
    p.depth = bounded(p.depth, -2, 4);
    p.scale = bounded(p.scale, 0.25f, 4);
    if (p.space < 0 || p.space > 2) p.space = 0;
    return p;
}

constexpr char kStereoSection[] = "stereo_widgets";

bool readWidgetPose(const char* key, char* text, DWORD size) {
    return GetPrivateProfileStringA(kStereoSection, key, "", text, size, g_layoutPath) != 0;
}

void loadWidgetPoses() {
    for (int i = 0; i < kElementCount; ++i) {
        char text[128] = {};
        if (!readWidgetPose(widgetKey(i), text, sizeof(text)) &&
            dashPart(kElements[i].panel) >= 0)
            readWidgetPose("dash", text, sizeof(text));
        WidgetPose p;
        if (sscanf_s(text, "%f %f %f %f %d", &p.yaw, &p.pitch, &p.depth, &p.scale,
                     &p.space) != 5) p = {};
        g_poses[i] = checkedPose(p);
        g_poseDirty[i] = false;
    }
}
constexpr int kPanelTyres = 1;
constexpr int kPanelPatch = 2;

constexpr unsigned kTweakKeys[] = {VK_LEFT, VK_RIGHT, VK_UP, VK_DOWN, VK_PRIOR, VK_NEXT};

constexpr double kPanelLiveSeconds = 0.25;  // the panel counts as on screen this long
constexpr double kMaxStepSeconds = 0.1;     // the most one poll moves after a stall
constexpr double kColourSeconds = 0.25;     // outline red, green, yellow, this long each
constexpr int    kOutlineGap = 3;           // texels between an element and its outline
constexpr int    kOutlineTexels = 3;
constexpr int    kOutlineMinSize = 8;       // for an element not measured yet

struct Tweak {
    bool     active = false;
    bool     moved = false;
    int      selected = 0;
    bool     previousLast = false;
    bool     nextLast = false;
    LONGLONG frequency = 0;
    LONGLONG lastPoll = 0;
    LONGLONG drawnAt = 0;  // when the panel was last drawn
    int      panelWidth = 0;
    int      panelHeight = 0;
};

Tweak g_tweak;

LONGLONG qpcNow() {
    if (!g_tweak.frequency) {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        g_tweak.frequency = frequency.QuadPart;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

bool keyHeld(int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; }

// The position an element is drawn at. pribluda draws the tyre patch at the tyres' X/Y
// when the tyres themselves are hidden, so the patch then moves that pair.
bool elementPosition(int element, Fraction*& x, Fraction*& y) {
    int panel = kElements[element].panel;
    if (panel == kPanelDamage) {
        x = &g_layout.damage.x;
        y = &g_layout.damage.y;
    } else if (panel == kPanelRadar) {
        x = &g_layout.radar.x;
        y = &g_layout.radar.y;
    } else if (panel == kPanelPedals) {
        x = &g_layout.pedals.x;
        y = &g_layout.pedals.y;
    } else if (panel == kPanelMap) {
        x = &g_layout.circuit.x;
        y = &g_layout.circuit.y;
    } else if (dashPart(panel) >= 0) {
        x = &g_layout.dash[dashPart(panel)].x;
        y = &g_layout.dash[dashPart(panel)].y;
    } else {
        unsigned char* tyresShown = liveShow(kPanelTyres);
        if (panel == kPanelPatch && tyresShown && !*tyresShown) panel = kPanelTyres;
        x = &g_layout.panel[panel].x;
        y = &g_layout.panel[panel].y;
    }
    return x->set && y->set;
}

// Shown by pribluda's own flag, which is what both its draw and its tick go by.
bool elementShown(int element) {
    unsigned char* flag = liveShow(kElements[element].panel);
    return flag && *flag != 0;
}

// A HIDDEN ELEMENT IS STILL SELECTABLE, and that is the whole point.
//
// This used to require `shown`, so a hidden element could not be reached -- which meant the
// one thing that could not be done to a hidden element was turn it back on. Hiding one was a
// one-way door, and the only way out was editing gplvr_pribluda.ini by hand.
//
// What it needs is a POSITION, because that is what the outline is drawn round and what the
// stick moves. An element never drawn has no measured size either, so its box falls back to
// kOutlineMinSize -- small, but the tweak mode crosses hidden ones out, which is what makes
// it findable.
bool elementSelectable(int element) {
    int panel = kElements[element].panel;
    if (!g_pribWidgets && (panel > kPanelDamage || dashPart(panel) >= 0))
        return false;
    Fraction* x = nullptr;
    Fraction* y = nullptr;
    return elementPosition(element, x, y);
}

// The element on the panel, in texels from its top-left corner: where it is placed, at the
// size pribluda measured when it last drew it there.
bool elementBox(int element, int width, int height, Box& box) {
    const Element& e = kElements[element];
    if (e.panel == kPanelRadar) {
        pribludaRadarBox(width, height, box.x, box.y, box.width);
        if (g_options.vrHudPlacementMode && g_layout.radar.y.value < 0)
            box.y = toPixels(g_layout.radar.y, height);
        box.height = box.width;
        return true;
    }
    if (e.panel == kPanelPedals) {
        pribludaPedalBox(width, height, box.x, box.y, box.width, box.height);
        if (g_options.vrHudPlacementMode && g_layout.pedals.y.value < 0)
            box.y = toPixels(g_layout.pedals.y, height);
        return true;
    }
    if (e.panel == kPanelMap) {
        pribludaMapBox(width, height, box.x, box.y, box.width);
        if (g_options.vrHudPlacementMode && g_layout.circuit.y.value < 0)
            box.y = toPixels(g_layout.circuit.y, height);
        box.height = box.width;
        return true;
    }
    if (e.panel == kPanelDamage) {
        Fraction* x = nullptr;
        Fraction* y = nullptr;
        if (!elementPosition(element, x, y)) return false;
        box.x = toPixels(*x, width);
        box.y = panelY(*y, width, height);
        box.width = g_damageWidth > kOutlineMinSize ? g_damageWidth : kOutlineMinSize;
        box.height = g_damageHeight > kOutlineMinSize ? g_damageHeight : kOutlineMinSize;
        return true;
    }
    if (dashPart(e.panel) >= 0) {
        int part = dashPart(e.panel);
        auto& d = g_layout.dash[part];
        auto source = g_dashBoxes[part];
        double scale = g_layout.dashSize[part];
        box = {toPixels(d.x, width), panelY(d.y, width, height),
               static_cast<int>((source.width ? source.width : 64) * scale + 0.5),
               static_cast<int>((source.height ? source.height : 28) * scale + 0.5)};
        return true;
    }
    Fraction* x = nullptr;
    Fraction* y = nullptr;
    if (!elementPosition(element, x, y)) return false;
    box.x = toPixels(*x, width);
    box.y = panelY(*y, width, height);
    box.width = g_panelBoxSizes[e.width];
    box.height = g_panelBoxSizes[e.height];
    if (e.otherWidth >= 0 && g_panelBoxSizes[e.otherWidth] > box.width)
        box.width = g_panelBoxSizes[e.otherWidth];
    if (e.otherHeight >= 0 && g_panelBoxSizes[e.otherHeight] > box.height)
        box.height = g_panelBoxSizes[e.otherHeight];
    if (box.width < kOutlineMinSize) box.width = kOutlineMinSize;
    if (box.height < kOutlineMinSize) box.height = kOutlineMinSize;
    return true;
}

void selectNext(int step) {
    for (int i = 1; i <= kElementCount; ++i) {
        int element = ((g_tweak.selected + step * i) % kElementCount + kElementCount) %
                      kElementCount;
        if (elementSelectable(element)) {
            g_tweak.selected = element;
            return;
        }
    }
}

// One axis of the selected element. It is kept on the panel in the direction it is moving,
// and never pulled back from where the file already put it.
void moveAxis(Fraction& position, double delta, int extent, int size, double minimum = 0) {
    double limit = size > 0 ? 1.0 - static_cast<double>(extent) / size : 1.0;
    if (limit < 0.0) limit = 0.0;
    double value = position.value + delta;
    if (delta > 0.0 && value > limit) value = position.value > limit ? position.value : limit;
    if (delta < 0.0 && value < minimum)
        value = position.value < minimum ? position.value : minimum;
    if (value != position.value) {
        position.value = value;
        g_tweak.moved = true;
    }
}

// WritePrivateProfileString keeps the text left of the `=` exactly as the file has it and
// replaces everything right of it, so a value passed as "0.3483" turns a hand-written
// `X = 0.3483` into `X =0.3483`. The space belongs to the value here, which is why every
// one of these formats starts with one; GetPrivateProfile* skips it on the way back in.
void writeValue(const char* section, const char* key, const char* text, int& written,
                int& failed, DWORD& error) {
    if (WritePrivateProfileStringA(section, key, text, g_layoutPath)) {
        ++written;
    } else {
        ++failed;
        error = GetLastError();
    }
}

void writeFraction(const char* section, const char* key, const Fraction& f, int& written,
                   int& failed, DWORD& error) {
    if (!f.set) return;
    char text[32] = {};
    _snprintf_s(text, sizeof(text), _TRUNCATE, " %.4f", f.value);
    writeValue(section, key, text, written, failed, error);
}

// What is on now becomes the start state. An element with no `show` line starts as
// PRIBLUDA.INI says, which the file's header offers as a thing to arrange by deleting the
// line. Writing one in would take that away, so an unset flag stays unset.
void writeShow(const char* section, const char* key, int panel, int& written, int& failed,
               DWORD& error) {
    int&           show = layoutShow(panel);
    unsigned char* flag = liveShow(panel);
    if (show == kUnset || !flag) return;
    show = (panel == kPanelDamage || panel == kPanelRadar) ? *flag : (*flag ? 1 : 0);
    writeValue(section, key, show == 2 ? " 2" : (show ? " 1" : " 0"), written, failed, error);
}

void writeDash(bool positions, int& written, int& failed, DWORD& error) {
    for (int i = 0; i < DashCount; ++i) {
        auto name = kDashSections[i];
        auto& d = g_layout.dash[i];
        writeShow(name, "show", dashPanel(i), written, failed, error);
        if (!positions) continue;
        writeFraction(name, "X", d.x, written, failed, error);
        writeFraction(name, "Y", d.y, written, failed, error);
        writeFraction(name, "size", {true, g_layout.dashSize[i]}, written, failed, error);
    }
}

void migrateDash() {
    if (!g_layout.migrateDash) return;
    g_layout.migrateDash = false;
    int written = 0, failed = 0;
    DWORD error = 0;
    writeDash(true, written, failed, error);
    char pose[128] = {};
    if (readWidgetPose("dash", pose, sizeof(pose))) {
        for (auto name : kDashNames) {
            char existing[128];
            if (!readWidgetPose(name, existing, sizeof(existing)))
                writeValue(kStereoSection, name, pose, written, failed, error);
        }
    }
    // Keep the old section recoverable on a partial write or a read-only file.
    for (int i = 0; i < DashCount && !failed; ++i) {
        auto x = readFraction(kDashSections[i], "X");
        auto y = readFraction(kDashSections[i], "Y");
        auto& d = g_layout.dash[i];
        if (!x.set || !y.set || readInt(kDashSections[i], "show") != d.show ||
            toPixels(x, kHudLayoutWidth) != toPixels(d.x, kHudLayoutWidth) ||
            toPixels(y, kHudLayoutHeight) != toPixels(d.y, kHudLayoutHeight)) {
            ++failed;
            error = ERROR_INVALID_DATA;
        }
    }
    if (!failed && pose[0]) writeValue(kStereoSection, "dash", nullptr, written, failed, error);
    if (!failed) writeValue("dash", nullptr, nullptr, written, failed, error);
    if (failed)
        logf("pribluda: dash migration incomplete (error %lu), keeping [dash] in %s",
             error, g_layoutPath);
    else
        logf("pribluda: migrated [dash] to five dash_* sections in %s", g_layoutPath);
}

// True when a widget with a `show` line is not in its start state: a hotkey or the VR menu
// switched it, which is a change to save as much as a move is.
bool startStateChanged() {
    for (int i = 0; g_pribWidgets && i < DashCount; ++i)
        if (g_dashShown[i] != g_layout.dash[i].show) return true;
    for (int panel = 0; g_pribWidgets && panel < kPanelCount; ++panel) {
        int            show = layoutShow(panel);
        unsigned char* flag = liveShow(panel);
        if (show != kUnset && flag && (*flag ? 1 : 0) != show) return true;
    }
    return g_damageShow != g_layout.damage.show || g_mapShow != g_layout.circuit.show ||
           g_pedalShow != g_layout.pedals.show || g_radarShow != g_layout.radar.show;
}

// WritePrivateProfileString replaces each value in place, so the file's comments and order
// survive.
void saveLayout() {
    if (!g_tweak.moved && !startStateChanged()) {
        logf("pribluda: nothing was moved, %s left as it was", g_layoutPath);
        return;
    }
    int   written = 0;
    int   failed = 0;
    DWORD error = 0;
    for (int i = 0; g_pribWidgets && i < kPanelCount; ++i) {
        if (!g_options.vrHudPlacementMode) {
            writeFraction(kPanels[i].section, kPanels[i].xKey, g_layout.panel[i].x, written,
                          failed, error);
            writeFraction(kPanels[i].section, kPanels[i].yKey, g_layout.panel[i].y, written,
                          failed, error);
        }
        writeShow(kPanels[i].section, kPanels[i].showKey, i, written, failed, error);
    }
    if (!g_options.vrHudPlacementMode) {
        writeFraction("gplvr_damage", "X", g_layout.damage.x, written, failed, error);
        writeFraction("gplvr_damage", "Y", g_layout.damage.y, written, failed, error);
        char size[32] = {};
        _snprintf_s(size, sizeof(size), _TRUNCATE, " %.2f", g_layout.damageSize);
        writeValue("gplvr_damage", "size", size, written, failed, error);
        writeFraction("gplvr_map", "X", g_layout.circuit.x, written, failed, error);
        writeFraction("gplvr_map", "Y", g_layout.circuit.y, written, failed, error);
        _snprintf_s(size, sizeof(size), _TRUNCATE, " %.2f", g_layout.mapSize);
        writeValue("gplvr_map", "size", size, written, failed, error);
        writeFraction("gplvr_pedals", "X", g_layout.pedals.x, written, failed, error);
        writeFraction("gplvr_pedals", "Y", g_layout.pedals.y, written, failed, error);
        _snprintf_s(size, sizeof(size), _TRUNCATE, " %.2f", g_layout.pedalSize);
        writeValue("gplvr_pedals", "size", size, written, failed, error);
        writeFraction("gplvr_radar", "X", g_layout.radar.x, written, failed, error);
        writeFraction("gplvr_radar", "Y", g_layout.radar.y, written, failed, error);
        _snprintf_s(size, sizeof(size), _TRUNCATE, " %.2f", g_layout.radarSize);
        writeValue("gplvr_radar", "size", size, written, failed, error);
    }
    if (g_pribWidgets) writeDash(!g_options.vrHudPlacementMode, written, failed, error);
    writeShow("gplvr_damage", "show", kPanelDamage, written, failed, error);
    writeShow("gplvr_map", "show", kPanelMap, written, failed, error);
    writeShow("gplvr_pedals", "show", kPanelPedals, written, failed, error);
    writeShow("gplvr_radar", "show", kPanelRadar, written, failed, error);
    for (int i = 0; i < kElementCount; ++i) {
        if (!g_poseDirty[i]) continue;
        auto p = g_poses[i];
        char text[128];
        _snprintf_s(text, sizeof(text), _TRUNCATE, " %.3f %.3f %.4f %.4f %d",
                    p.yaw, p.pitch, p.depth, p.scale, p.space);
        int before = failed;
        writeValue(kStereoSection, widgetKey(i), text, written, failed, error);
        g_poseDirty[i] = before != failed;
    }
    g_tweak.moved = failed != 0;
    if (failed) {
        logf("pribluda: %d of %d HUD values could not be written to %s (error %lu) -- the "
             "panel keeps them until the game exits",
             failed, written + failed, g_layoutPath, error);
    } else {
        logf("pribluda: %d HUD values written to %s -- positions, widget sizes, "
             "and what is on now as the VR start state of every widget the file has a show line "
             "for",
             written, g_layoutPath);
    }
}

void enterTweak() {
    // The headset's own HUD mode moves the same fractions through TweakApi. One owner at
    // a time, and the one that got there first keeps it.
    if (vrMenuActive()) {
        logf("pribluda: HUD tweak mode not entered -- the VR menu has the panel; close it "
             "first");
        return;
    }
    if (!elementSelectable(g_tweak.selected)) selectNext(1);
    if (!elementSelectable(g_tweak.selected)) {
        logf("pribluda: HUD tweak mode not entered -- no element on the panel is both shown "
             "and placed by %s", g_layoutPath);
        return;
    }
    mirrorTweakExit(" -- HUD tweak mode entered", false);
    g_tweak.active = true;
    logf("pribluda: HUD tweak mode on, %s selected -- arrows move it, Page Up/Down select "
         "another, key 0x%02X again saves",
         kElements[g_tweak.selected].name, g_options.vrHudTweakKey);
}

// ONLY THE TWEAK KEY WRITES THE FILE. Leaving the race, switching to the mirror tweak, or
// anything else that ends tweak mode without being asked to save leaves the layout exactly where
// it was put -- in memory, unwritten. A save key that is also what happens when you walk away is
// not a save key.
//
// It does NOT revert. The layout is one global arrangement with nothing it can stop belonging
// to, so the same rule the VR menu's settings follow applies: an edit lives until it is saved or
// the process ends. Reverting on the way out of a race would throw away work the player is in
// the middle of merely because they looked at the standings.
void exitTweak(const char* why, bool save) {
    g_tweak.active = false;
    if (save) {
        logf("pribluda: HUD tweak mode off%s", why);
        saveLayout();
        return;
    }
    logf("pribluda: HUD tweak mode off%s -- NOT saved. The layout stays where you left it for "
         "the rest of this run; %s is unchanged, so a restart brings back what is in the file.",
         why, g_layoutPath);
}

// A line loop a few texels outside the selected element, after pribluda's passes, in the
// panel's own top-down texel space. The caller holds every attribute and both matrices.
void drawTweakOutline(const GlFunctions& gl, int width, int height) {
    if (!g_tweak.active || !gl.begin || !gl.end || !gl.vertex2f || !gl.color4f ||
        !gl.loadIdentity || !gl.ortho)
        return;
    Box box;
    if (!elementBox(g_tweak.selected, width, height, box)) return;

    static const GLfloat kColours[3][3] = {
        {1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {1.0f, 1.0f, 0.0f}};
    LONGLONG now = qpcNow();
    LONGLONG period = static_cast<LONGLONG>(g_tweak.frequency * kColourSeconds);
    const GLfloat* colour = kColours[period > 0 ? (now / period) % 3 : 0];

    gl.viewport(0, 0, width, height);
    gl.matrixMode(GL_PROJECTION);
    gl.loadIdentity();
    gl.ortho(0.0, width, height, 0.0, -1.0, 1.0);
    gl.matrixMode(GL_MODELVIEW);
    gl.loadIdentity();
    gl.disable(GL_TEXTURE_2D);
    gl.disable(GL_DEPTH_TEST);
    gl.disable(GL_ALPHA_TEST);
    gl.disable(GL_BLEND);
    gl.disable(GL_LIGHTING);
    gl.disable(GL_FOG);
    gl.disable(GL_CULL_FACE);
    gl.disable(GL_LINE_STIPPLE);
    gl.color4f(colour[0], colour[1], colour[2], 1.0f);
    for (int ring = 0; ring < kOutlineTexels; ++ring) {
        int   out = kOutlineGap + ring;
        float left = static_cast<float>(box.x - out) + 0.5f;
        float top = static_cast<float>(box.y - out) + 0.5f;
        float right = static_cast<float>(box.x + box.width + out) - 0.5f;
        float bottom = static_cast<float>(box.y + box.height + out) - 0.5f;
        gl.begin(GL_LINE_LOOP);
        gl.vertex2f(left, top);
        gl.vertex2f(right, top);
        gl.vertex2f(right, bottom);
        gl.vertex2f(left, bottom);
        gl.end();
    }
}

// The damage table at its place on the panel, its text the layout's multiple of the panel's, on the
// same backdrop opacity as pribluda's boxes. Only with the layout file, whose fractions are what
// place it.
bool drawDamage(const GlFunctions& gl, int width, int height) {
    if (!g_layout.present || !g_damageShow) return false;
    int x = g_options.vrHudPlacementMode ? 4 : toPixels(g_layout.damage.x, width);
    int y = g_options.vrHudPlacementMode ? 4 : panelY(g_layout.damage.y, width, height);
    int font = static_cast<int>(kPanelFontShare * width * g_layout.damageSize + 0.5);
    int drawnWidth = 0;
    int drawnHeight = 0;
    if (damageOverlayDrawPanel(gl, width, height, x, y, font, g_options.vrHudBackdropOpacity,
                               g_damageShow == 2, drawnWidth, drawnHeight)) {
        g_damageWidth = drawnWidth;
        g_damageHeight = drawnHeight;
        return true;
    }
    return false;
}

// Isolate each readout before copying it. Two overlapping positions in the old
// layout can then move apart without either carrying pixels from its neighbour.
void clearWidget(const GlFunctions& gl) {
    gl.disable(GL_SCISSOR_TEST);
    gl.colorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    gl.clearColor(0, 0, 0, 0);
    gl.clear(GL_COLOR_BUFFER_BIT);
}

// A full-width source keeps the crops separate even for narrow legacy layouts.
void captureDash(const GlFunctions& gl, int width, int height) {
    if (!g_dash[kOffDashShow] && !g_layout.migrateDash) return;
    g_dash[kOffDashShow] = 1;
    drawPass(gl, g_dash, 0, 0, width, height, width, height);
    int advance = static_cast<int>(*g_prib.fontSize);
    if (g_prib.charWidth && *g_prib.charWidth > 0 && *g_prib.charWidth < 32) {
        if (g_layout.migrateDash && advance != *g_prib.charWidth)
            loadDash(*g_prib.charWidth);
        advance = *g_prib.charWidth;
    }
    int* sizes = at<int>(g_prib.module, kBoxSizeRanges[2].rva);
    int centreEnd = dashLeft(Speed, width, advance) + sizes[0];
    static int previousAdvance = 0, reports = 0;
    if (advance != previousAdvance && reports < 8) {
        previousAdvance = advance;
        ++reports;
        logf("pribluda: dash split, advance %d, centre %dx%d, oil %dx%d, fuel %dx%d",
             advance, sizes[0], sizes[1], sizes[2], sizes[3], sizes[4], sizes[5]);
    }
    for (int i = 0; i < kElementCount; ++i) {
        int part = dashPart(kElements[i].panel);
        if (part < 0) continue;
        int left = dashLeft(part, width, advance);
        int pair = part == Oil ? 2 : part == Fuel ? 4 : 0;
        int right = part == Speed || part == Gear ? dashLeft(part + 1, width, advance)
                    : part == Rpm ? centreEnd : left + sizes[pair];
        if (right > width) right = width;
        auto& b = g_dashBoxes[part];
        b = {left, 0, right - left, sizes[pair + 1] + 4};
        if (elementShown(i)) presenterCaptureWidget(i, b.x, b.y, b.width, b.height);
    }
    if (!g_options.vrHudPlacementMode) clearWidget(gl);
}

void drawLayout(const GlFunctions& gl, int width, int height) {
    drawPass(gl, g_panels, 0, 0, width, height, width, height);
    for (int i = 0; i < kElementCount; ++i) {
        if (dashPart(kElements[i].panel) < 0 || !elementShown(i)) continue;
        Box b;
        if (elementBox(i, width, height, b))
            presenterDrawHudWidget(i, b.x, b.y, b.width, b.height);
    }
}

void drawWidgetSources(const GlFunctions& gl, int width, int height) {
    for (int i = 0; i < kElementCount; ++i) {
        int panel = kElements[i].panel;
        if (panel < 0 || !elementShown(i) || !elementSelectable(i)) continue;
        clearWidget(gl);
        unsigned char config[kConfigSize];
        std::memcpy(config, g_panels, sizeof(config));
        for (int j = 0; j < kPanelCount; ++j) {
            if (j != panel) setFlag(config, kPanels[j].show, 0);
            setInt(config, kPanels[j].x, 4);
            setInt(config, kPanels[j].y, 4);
        }
        drawPass(gl, config, 0, 0, width, height, width, height);
        // The live box globals belong to the panel inside this pass.
        swapBoxSizes();
        Box box = {};
        bool measured = elementBox(i, width, height, box);
        swapBoxSizes();
        if (measured)
            presenterCaptureWidget(i, 0, 0, box.width < width - 8 ? box.width + 8 : width,
                                   box.height < height - 8 ? box.height + 8 : height);
    }
}

void drawOwnWidgets(const GlFunctions& gl, int width, int height, bool replay) {
    for (int i = 0; i < kElementCount; ++i) {
        int panel = kElements[i].panel;
        if (replay && panel != kPanelMap) continue;
        if (panel == kPanelDamage && g_damageShow) {
            clearWidget(gl);
            if (drawDamage(gl, width, height))
                presenterCaptureWidget(i, 0, 0, g_damageWidth < width - 8 ? g_damageWidth + 8 : width,
                                       g_damageHeight < height - 8 ? g_damageHeight + 8 : height);
        } else if (panel == kPanelRadar && radarReady()) {
            clearWidget(gl);
            int x, y, side;
            pribludaRadarBox(width, height, x, y, side);
            if (radarDraw(gl, width, height)) presenterCaptureWidget(i, x, y, side, side);
        } else if (panel == kPanelPedals && g_pedalShow) {
            clearWidget(gl);
            int x, y, w, h;
            pribludaPedalBox(width, height, x, y, w, h);
            if (drawPedalMeters(gl, width, height))
                presenterCaptureWidget(i, x, y, w, h);
        } else if (panel == kPanelMap && g_mapShow && trackMapReady()) {
            clearWidget(gl);
            trackMapDrawPanel(gl, width, height);
            int x, y, side;
            pribludaMapBox(width, height, x, y, side);
            presenterCaptureWidget(i, x, y, side, side);
        }
    }
}

}  // namespace

bool pribludaSaveWidgetSettings() {
    if (!g_options.vr) return true;
    int written = 0, failed = 0;
    DWORD error = 0;
    char text[32];
    if (savedMapOrientation != g_mapOrientation || savedMapZoom != g_mapZoom ||
        savedMapOpponents != g_mapOpponents) {
        _snprintf_s(text, sizeof(text), _TRUNCATE, " %d", mapZoomIniValue(g_mapZoom));
        writeValue("gplvr_map", "orientationMode", g_mapOrientation ? " 1" : " 0", written, failed, error);
        writeValue("gplvr_map", "scale", text, written, failed, error);
        _snprintf_s(text, sizeof(text), _TRUNCATE, " %d", g_mapOpponents);
        writeValue("gplvr_map", "showOpponents", text, written, failed, error);
    }
    auto saveOpacity = [&](const char* section, float value, float saved) {
        if (value == saved) return;
        _snprintf_s(text, sizeof(text), _TRUNCATE, " %.2f", value);
        writeValue(section, "backgroundOpacity", text, written, failed, error);
    };
    saveOpacity("gplvr_map", g_mapBackgroundOpacity, g_layout.mapBackground);
    saveOpacity("gplvr_radar", g_radarBackgroundOpacity, g_layout.radarBackground);
    if (failed) {
        logf("HUD: could not save widget settings to %s (error %lu)", g_layoutPath, error);
        return false;
    }
    savedMapOrientation = g_mapOrientation;
    savedMapOpponents = g_mapOpponents;
    savedMapZoom = g_mapZoom;
    g_layout.mapBackground = g_mapBackgroundOpacity;
    g_layout.radarBackground = g_radarBackgroundOpacity;
    return true;
}

static void ensureFlatLayout() {
    if (g_options.vr || g_layoutPath[0]) return;
    pathsOwnFile(g_layoutPath, sizeof(g_layoutPath), kLayoutFile);
    if (GetFileAttributesA(g_layoutPath) == INVALID_FILE_ATTRIBUTES) {
        DWORD error = writeDefaultLayout(g_layoutPath);
        if (error) logf("HUD: could not create %s (error %lu), using flat defaults", g_layoutPath, error);
    }
    loadNativeWidgets();
    logf("HUD: flat layout from %s (damage %d, pedals %d, radar %d, map %d)",
         g_layoutPath, g_damageShow, g_pedalShow, g_radarShow, g_mapShow);
}

bool pribludaMapEnabled() {
    ensureFlatLayout();
    return g_mapShow && (!g_options.vr || hudLayer() != 0);
}

bool pribludaRadarEnabled() {
    ensureFlatLayout();
    return g_radarShow && (!g_options.vr || hudLayer() != 0);
}

int pribludaRadarMode() { return g_radarShow; }
float pribludaRadarRange() { return static_cast<float>(g_layout.radarRange); }

void pribludaRadarBox(int width, int height, int& x, int& y, int& side) {
    int original = height - panelExtension(width, height);
    int limit = width < original ? width : original;
    side = static_cast<int>(limit * 0.20 * g_layout.radarSize + 0.5);
    x = toPixels(g_layout.radar.x, width);
    y = panelY(g_layout.radar.y, width, height);
    if (y < 0) y = 0;
    if (x > width - side) x = width - side;
    if (y > height - side) y = height - side;
}

bool pribludaPedalsEnabled() {
    ensureFlatLayout();
    return g_pedalShow != 0;
}

void pribludaPedalBox(int width, int height, int& x, int& y, int& w, int& h) {
    int original = height - panelExtension(width, height);
    int limit = width < original ? width : original;
    h = static_cast<int>(limit * 0.13 * g_layout.pedalSize + 0.5);
    w = (h * 13 + 10) / 20;
    x = toPixels(g_layout.pedals.x, width);
    y = panelY(g_layout.pedals.y, width, height);
    if (y < 0) y = 0;
    if (x > width - w) x = width - w;
    if (y > height - h) y = height - h;
}

void pribludaMapBox(int width, int height, int& x, int& y, int& side) {
    int original = height - panelExtension(width, height);
    int limit = width < original ? width : original;
    side = static_cast<int>(limit * 0.30 * g_layout.mapSize + 0.5);
    if (side > limit) side = limit;
    x = toPixels(g_layout.circuit.x, width);
    y = panelY(g_layout.circuit.y, width, height);
    if (y < 0) y = 0;
    if (x > width - side) x = width - side;
    if (y > height - side) y = height - side;
}

int pribludaFlatDamage(float& x, float& y, float& size) {
    ensureFlatLayout();
    x = static_cast<float>(g_layout.damage.x.value);
    y = static_cast<float>(g_layout.damage.y.value);
    size = static_cast<float>(g_layout.damageSize);
    return g_damageShow;
}

void pribludaDrawHud() {
    suppressBarRepaint();
    if (!g_options.vr) return;
    if (!g_layoutPath[0]) loadLayout();
    if (!hudLayer()) return;
    bool replay = gplReplayScreenShown();
    if (replay ? !trackMapReplayReady() : !quickMenuDrivingScreenShown()) return;
    bool bound = !replay && bind();

    bool ready = bound && *g_prib.rasterizerKind == kRasterizerRoglv2 &&
                 *g_prib.fontListsReady > 0 && inRace() &&
                 *g_prib.screenWidth > 0 && *g_prib.screenHeight > 0;
    g_pribWidgets = ready;
    if (!ready && !g_layout.present) return;
    if (!replay && !elementSelectable(g_tweak.selected)) selectNext(1);
    int monitorWidth = ready ? *g_prib.screenWidth : 0;
    int monitorHeight = ready ? *g_prib.screenHeight : 0;

    // pribludaUpdateInterval: ONE FRAME IN N, counted in frames rather than in hertz.
    //
    // It was a rate in redraws per second, which meant the panel's cadence and the frame's
    // drifted against each other and a redraw could land on any frame. Counting frames says
    // the same thing in the units the driver actually has -- 1, 1/2, 1/3 -- reads the same
    // way as the mirror's setting next to it in the menu, and is one modulo instead of a
    // period and a slack window. A skipped frame returns before any GL call and before
    // pribluda is touched, so the headset and the monitor keep the last image and none of
    // the protections below come into play.
    ++g_panelFrame;
    unsigned every = g_options.pribludaUpdateInterval > 1
                         ? static_cast<unsigned>(g_options.pribludaUpdateInterval)
                         : 1u;
    if (every > 1 && (g_panelFrame % every) != 0) return;

    GlFunctions gl;
    if (!glResolve(gl) || !gl.viewport || !gl.pushAttrib || !gl.popAttrib ||
        !gl.matrixMode || !gl.pushMatrix || !gl.popMatrix || !gl.getIntegerv ||
        !gl.disable || !gl.colorMask || !gl.clear || !gl.clearColor) {
        if (!g_reportedNoGl) {
            g_reportedNoGl = true;
            logf("HUD: GL did not resolve, so there is no "
                 "HUD panel.");
        }
        return;
    }

    // Everything pribluda touches goes back. It enables depth testing, sets a depth
    // function, clears the depth buffer and leaves the matrix mode on MODELVIEW, and
    // roglv2's own drawing depends on the mode it left behind. The panel starts from a
    // known state: no scissor clipping the clear, no blending folding the text into the
    // transparent background, every channel written.
    GLint savedViewport[4] = {};
    GLint savedMode = GL_MODELVIEW;
    gl.getIntegerv(GL_VIEWPORT, savedViewport);
    gl.getIntegerv(GL_MATRIX_MODE, &savedMode);
    gl.pushAttrib(GL_ALL_ATTRIB_BITS);
    gl.matrixMode(GL_PROJECTION);
    gl.pushMatrix();
    gl.matrixMode(GL_MODELVIEW);
    gl.pushMatrix();
    gl.disable(GL_SCISSOR_TEST);
    gl.disable(GL_BLEND);
    gl.colorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    int width = 0;
    int height = 0;
    // Without the layout file pribluda's own monitor layout is mapped onto the panel, so the
    // panel keeps the monitor's shape for it.
    bool drawn = g_layout.present
                     ? presenterHudBegin(kPanelAspectWidth,
                                         kPanelAspectHeight * (g_options.vrHudPlacementMode ? 1 : 2),
                                         width, height)
                     : presenterHudBegin(monitorWidth, monitorHeight, width, height);
    float savedFont = ready ? *g_prib.fontSize : 0.0f;
    float font = savedFont;

    if (drawn) {
        frameBudgetSwitch(kSpanPanelDraw);
        if (ready) {
            InterlockedExchange(&g_drawingHud, 1);

            // prib_hudDraw opens with `if (prib_repaintBars) prib_paintLetterboxBars()`: two
            // OPAQUE black quads the full width of pribluda's screen, blackBarRatio tall, at
            // its top and bottom, for five draws after a hotkey or a client-rect change. They
            // repaint GPL's letterbox bars on the monitor; on the panel they are black stripes.
            // The flag is a global rather than a config field, so it is held down for this
            // draw and handed back to pribluda's own call, which still consumes it.
            unsigned char savedClearBars = *g_prib.clearBars;
            *g_prib.clearBars = 0;

            // prib_hudDraw samples the fps on every call, as calls per second. The sampler's
            // whole state goes back afterwards, so its one-second window, and the rollover at
            // the end of it, only ever see pribluda's own call.
            unsigned char savedFpsFirstCall = *g_prib.fps.firstCall;
            DWORD         savedFpsWindowStart = *g_prib.fps.windowStart;
            float         savedFpsValue = *g_prib.fps.value;
            int           savedFpsCalls = *g_prib.fps.calls;

            swapBoxSizes();

            // The font is in the units pribluda draws in: the panel's texels with the layout file,
            // monitor pixels without it, where pribluda's monitor-sized space is mapped onto the
            // panel. Either way it comes out the same share of the panel's width.
            font = kPanelFontShare * static_cast<float>(g_layout.present ? width : monitorWidth);
            *g_prib.fontSize = font;

            if (g_layout.present) {
                buildCopies(width, height);
                captureDash(gl, width, height);
            }
            if (g_options.vrHudPlacementMode && g_layout.present) {
                drawWidgetSources(gl, width, height);
            } else if (g_layout.present) {
                drawLayout(gl, width, height);
            } else {
                drawPass(gl, g_prib.config, 0, 0, width, height, monitorWidth, monitorHeight);
            }

            // Put the globals back for pribluda's own call, which happens later this frame
            // inside roglv2's present and draws the monitor.
            *g_prib.screenWidth = monitorWidth;
            *g_prib.screenHeight = monitorHeight;
            *g_prib.fontSize = savedFont;
            *g_prib.clearBars = savedClearBars;
            *g_prib.fps.firstCall = savedFpsFirstCall;
            *g_prib.fps.windowStart = savedFpsWindowStart;
            *g_prib.fps.value = savedFpsValue;
            *g_prib.fps.calls = savedFpsCalls;
            swapBoxSizes();
            InterlockedExchange(&g_drawingHud, 0);
        }

        // gplvr's own widget, after pribluda's passes so it sits over them, and before the
        // outline, which is drawn round what it measured.
        if (g_options.vrHudPlacementMode) {
            drawOwnWidgets(gl, width, height, replay);
        } else {
            if (!replay) drawDamage(gl, width, height);
            if (g_mapShow && trackMapReady()) trackMapDrawPanel(gl, width, height);
            if (!replay && g_pedalShow) drawPedalMeters(gl, width, height);
            if (!replay && radarReady()) radarDraw(gl, width, height);
        }

        // After the swap back, so g_panelBoxSizes holds what this draw measured.
        frameBudgetSwitch(kSpanPanelOutline);
        if (!replay && !g_options.vrHudPlacementMode) drawTweakOutline(gl, width, height);
        g_tweak.drawnAt = qpcNow();
        g_tweak.panelWidth = width;
        g_tweak.panelHeight = height;

        presenterHudEnd();
        if (ready) migrateDash();

        if (!g_reportedPanelRate) {
            g_reportedPanelRate = true;
            if (every > 1)
                logf("pribluda: the HUD panel is redrawn on one frame in %u "
                     "(pribludaUpdateInterval); between redraws the last image stays up",
                     every);
            else
                logf("pribluda: the HUD panel is redrawn on every frame "
                     "(pribludaUpdateInterval = 1)");
        }
    }

    frameBudgetSwitch(kSpanPanelRestore);
    gl.matrixMode(GL_MODELVIEW);
    gl.popMatrix();
    gl.matrixMode(GL_PROJECTION);
    gl.popMatrix();
    gl.popAttrib();
    gl.matrixMode(static_cast<GLenum>(savedMode));
    gl.viewport(savedViewport[0], savedViewport[1], savedViewport[2], savedViewport[3]);

    if (drawn && (width != g_reportedWidth || height != g_reportedHeight ||
                  font != g_reportedFont)) {
        g_reportedWidth = width;
        g_reportedHeight = height;
        g_reportedFont = font;
        if (!ready) {
            logf("HUD: native widgets only on %dx%d panel (%s)", width, height,
                 replay ? "replay map" : "Pribluda unavailable");
            return;
        }
        logf("pribluda: drawn onto the %dx%d HUD panel %s, font %.2f (gplvr's own; "
             "pribluda.ini's %.2f is for the %dx%d monitor and is not used in the headset)",
             width, height,
             g_layout.present ? "from gplvr_pribluda.ini"
                              : "with pribluda.ini's own monitor layout",
             font, savedFont, monitorWidth, monitorHeight);
    }
}

void pribludaPollTweak() {
    if (!g_options.vr || !g_options.debugKeys || !g_layout.present) return;

    LONGLONG now = qpcNow();
    double seconds = g_tweak.lastPoll ? static_cast<double>(now - g_tweak.lastPoll) /
                                            static_cast<double>(g_tweak.frequency)
                                      : 0.0;
    g_tweak.lastPoll = now;
    if (seconds > kMaxStepSeconds) seconds = kMaxStepSeconds;

    // Its key or its button (HotkeyBind.h).
    bool togglePressed = hotkeyActionPressed(&g_options.vrHudTweakKey);
    bool previous = keyHeld(VK_PRIOR);
    bool next = keyHeld(VK_NEXT);
    bool previousPressed = previous && !g_tweak.previousLast;
    bool nextPressed = next && !g_tweak.nextLast;
    g_tweak.previousLast = previous;
    g_tweak.nextLast = next;

    // The panel has to be on screen -- a race, with the panel on -- and keys typed into
    // another window are not for it.
    bool live = g_tweak.drawnAt &&
                now - g_tweak.drawnAt <
                    static_cast<LONGLONG>(g_tweak.frequency * kPanelLiveSeconds);
    bool focused = GetForegroundWindow() == gameWindow();

    if (!g_tweak.active) {
        if (togglePressed && live && focused) enterTweak();
        return;
    }
    if (!live) {
        exitTweak(" -- the panel is no longer drawn", false);
        return;
    }
    if (!focused) return;
    if (togglePressed) {
        // The key IS the save. Nothing else writes.
        exitTweak("", true);
        return;
    }

    if (previousPressed) selectNext(-1);
    if (nextPressed) selectNext(1);

    int dx = (keyHeld(VK_RIGHT) ? 1 : 0) - (keyHeld(VK_LEFT) ? 1 : 0);
    int dy = (keyHeld(VK_DOWN) ? 1 : 0) - (keyHeld(VK_UP) ? 1 : 0);
    if ((!dx && !dy) || !elementSelectable(g_tweak.selected)) return;

    Fraction* x = nullptr;
    Fraction* y = nullptr;
    Box       box;
    if (!elementPosition(g_tweak.selected, x, y) ||
        !elementBox(g_tweak.selected, g_tweak.panelWidth, g_tweak.panelHeight, box))
        return;
    double step = g_options.vrHudTweakSpeed * seconds;
    if (g_options.vrHudPlacementMode) {
        auto p = g_poses[g_tweak.selected];
        p.yaw += static_cast<float>(dx * step * 180);
        p.pitch -= static_cast<float>(dy * step * 180);
        pribludaSetWidgetPose(g_tweak.selected, p);
        return;
    }
    if (dx) moveAxis(*x, dx * step, box.width, g_tweak.panelWidth);
    if (dy) {
        int extra = panelExtension(g_tweak.panelWidth, g_tweak.panelHeight);
        moveAxis(*y, dy * step, box.height, g_tweak.panelHeight - extra, extra ? -1 : 0);
    }
}

// -- the layout, for TweakApi -------------------------------------------------------------
//
// Thin by design: every one of these is a couple of lines over the internals above, so the
// semantic tweak API gets at the layout without a second copy of the element table, the
// clamps or the fraction arithmetic. Pribluda.h says what each one means.

int pribludaElementCount() { return kElementCount; }

const char* pribludaElementName(int element) {
    if (element < 0 || element >= kElementCount) return "";
    return kElements[element].name;
}

bool pribludaElementUsable(int element) {
    if (element < 0 || element >= kElementCount) return false;
    return elementSelectable(element);
}

bool pribludaElementShown(int element) {
    if (element < 0 || element >= kElementCount) return false;
    return elementShown(element);
}

bool pribludaResetLayout() {
    if (!g_layoutPath[0]) return false;
    // Prepare the VR defaults beside the original so a failed reset preserves both layouts.
    char temp[MAX_PATH] = {};
    if (_snprintf_s(temp, sizeof(temp), _TRUNCATE, "%s.reset", g_layoutPath) < 0) {
        logf("pribluda: layout reset path too long");
        return false;
    }
    DWORD error = writeDefaultLayout(temp);
    if (!error) {
        for (auto section : {"gplvr_damage", "gplvr_map", "gplvr_radar", "gplvr_pedals"}) {
            for (auto key : {"flatShow", "flatX", "flatY", "flatSize", "flatBackgroundOpacity"}) {
                char value[64] = {};
                if (GetPrivateProfileStringA(section, key, "", value, sizeof(value), g_layoutPath) &&
                    !WritePrivateProfileStringA(section, key, value, temp))
                    error = ERROR_WRITE_FAULT;
            }
        }
        if (!error && !MoveFileExA(temp, g_layoutPath, MOVEFILE_REPLACE_EXISTING))
            error = GetLastError();
        if (error) DeleteFileA(temp);
    }
    if (error) {
        logf("pribluda: layout reset failed (error %lu)", error);
        return false;
    }
    loadLayout();
    applyStartState();
    logf("pribluda: the layout is back to the shipped one; %s has been rewritten",
         g_layoutPath);
    return true;
}

int pribludaElementSelected() { return g_tweak.selected; }

WidgetPose pribludaWidgetPose(int element) {
    return element >= 0 && element < kElementCount ? g_poses[element] : WidgetPose{};
}

bool pribludaSetWidgetPose(int element, WidgetPose pose) {
    if (element < 0 || element >= kElementCount) return false;
    auto& p = g_poses[element];
    pose = checkedPose(pose);
    if (p.yaw == pose.yaw && p.pitch == pose.pitch && p.depth == pose.depth &&
        p.scale == pose.scale && p.space == pose.space) return false;
    p = pose;
    g_tweak.moved = g_poseDirty[element] = true;
    return true;
}

void pribludaElementSelect(int element) {
    if (element < 0 || element >= kElementCount) return;
    g_tweak.selected = element;
}

int pribludaElementCycle(int step) {
    selectNext(step);
    return g_tweak.selected;
}

bool pribludaElementPosition(int element, float& x, float& y) {
    if (element < 0 || element >= kElementCount) return false;
    Fraction* fx = nullptr;
    Fraction* fy = nullptr;
    if (!elementPosition(element, fx, fy)) return false;
    x = static_cast<float>(fx->value);
    y = static_cast<float>(fy->value);
    if (panelExtension(g_tweak.panelWidth, g_tweak.panelHeight)) y = (y + 1) * 0.5f;
    return true;
}

bool pribludaElementMove(int element, float dx, float dy) {
    if (element < 0 || element >= kElementCount) return false;
    Fraction* fx = nullptr;
    Fraction* fy = nullptr;
    Box       box;
    if (!elementPosition(element, fx, fy)) return false;
    if (!elementBox(element, g_tweak.panelWidth, g_tweak.panelHeight, box)) return false;

    // moveAxis raises g_tweak.moved when it changes something, which is what saveLayout
    // keys off. Read either side of the pair rather than trusting a return value moveAxis
    // does not have.
    bool wasMoved = g_tweak.moved;
    g_tweak.moved = false;
    if (dx != 0.0f) moveAxis(*fx, dx, box.width, g_tweak.panelWidth);
    if (dy != 0.0f) {
        int extra = panelExtension(g_tweak.panelWidth, g_tweak.panelHeight);
        moveAxis(*fy, dy * (extra ? 2 : 1), box.height, g_tweak.panelHeight - extra,
                 extra ? -1 : 0);
    }
    bool changed = g_tweak.moved;
    g_tweak.moved = wasMoved || changed;
    return changed;
}

bool pribludaElementSetPosition(int element, float x, float y) {
    if (element < 0 || element >= kElementCount) return false;
    Fraction* fx = nullptr;
    Fraction* fy = nullptr;
    if (!elementPosition(element, fx, fy)) return false;
    double clampedX = x < 0.0f ? 0.0 : (x > 1.0f ? 1.0 : static_cast<double>(x));
    double clampedY = y < 0.0f ? 0.0 : (y > 1.0f ? 1.0 : static_cast<double>(y));
    if (panelExtension(g_tweak.panelWidth, g_tweak.panelHeight)) clampedY = 2 * clampedY - 1;
    if (clampedX == fx->value && clampedY == fy->value) return false;
    fx->value = clampedX;
    fy->value = clampedY;
    g_tweak.moved = true;
    return true;
}

bool pribludaElementFilePosition(int element, float& x, float& y) {
    if (element < 0 || element >= kElementCount || !g_layout.present) return false;
    int      panel = kElements[element].panel;
    Fraction fileX;
    Fraction fileY;
    if (panel == kPanelDamage) {
        fileX = readFraction("gplvr_damage", "X");
        fileY = readFraction("gplvr_damage", "Y");
        if (!fileX.set) fileX = {true, kDamageDefaultX};
        if (!fileY.set) fileY = {true, kDamageDefaultY};
    } else if (panel == kPanelMap) {
        fileX = mapFraction("X", 0.8, 0, 1);
        fileY = mapFraction("Y", 0.05, -1, 1);
    } else if (panel == kPanelPedals) {
        fileX = mapFraction("X", 0.92, 0, 1, "gplvr_pedals");
        fileY = mapFraction("Y", 0.78, -1, 1, "gplvr_pedals");
    } else if (panel == kPanelRadar) {
        fileX = mapFraction("X", 0.44, 0, 1, "gplvr_radar");
        fileY = mapFraction("Y", 0.72, -1, 1, "gplvr_radar");
    } else if (dashPart(panel) >= 0) {
        fileX = readFraction(kDashSections[dashPart(panel)], "X");
        fileY = readFraction(kDashSections[dashPart(panel)], "Y");
    } else {
        fileX = readFraction(kPanels[panel].section, kPanels[panel].xKey);
        fileY = readFraction(kPanels[panel].section, kPanels[panel].yKey);
    }
    if (!fileX.set || !fileY.set) return false;
    x = static_cast<float>(fileX.value);
    y = static_cast<float>(fileY.value);
    if (panelExtension(g_tweak.panelWidth, g_tweak.panelHeight)) y = (y + 1) * 0.5f;
    return true;
}

bool pribludaElementReset(int element) {
    float x = 0.0f;
    float y = 0.0f;
    if (!pribludaElementFilePosition(element, x, y)) return false;
    bool moved = pribludaElementSetPosition(element, x, y);
    if (pribludaElementIsRadar(element))
        return pribludaElementSetTextSize(element, static_cast<float>(
                   mapFraction("size", 1, 0.5, 4, "gplvr_radar").value)) || moved;
    if (kElements[element].panel == kPanelPedals)
        return pribludaElementSetTextSize(element, static_cast<float>(
                   mapFraction("size", 1, 0.5, 4, "gplvr_pedals").value)) || moved;
    int part = dashPart(kElements[element].panel);
    if (part >= 0)
        return pribludaElementSetTextSize(element, static_cast<float>(dashScale(part))) || moved;
    if (kElements[element].panel == kPanelMap)
        return pribludaElementSetTextSize(element, static_cast<float>(
                   mapFraction("size", 1, 0.5, 4).value)) || moved;
    bool sized = pribludaElementTextSize(element) >= 0.0f &&
                 pribludaElementSetTextSize(element, static_cast<float>(readDamageSize()));
    return moved || sized;
}

float pribludaDashScale(int element) {
    if (element >= 0 && element < kElementCount && dashPart(kElements[element].panel) >= 0)
        return static_cast<float>(g_layout.dashSize[dashPart(kElements[element].panel)]);
    return 1;
}

float pribludaElementTextSize(int element) {
    if (pribludaElementIsRadar(element)) return static_cast<float>(g_layout.radarSize);
    if (element >= 0 && element < kElementCount && kElements[element].panel == kPanelPedals)
        return static_cast<float>(g_layout.pedalSize);
    if (element >= 0 && element < kElementCount && dashPart(kElements[element].panel) >= 0)
        return pribludaDashScale(element);
    if (element >= 0 && element < kElementCount && kElements[element].panel == kPanelMap)
        return static_cast<float>(g_layout.mapSize);
    if (element < 0 || element >= kElementCount || kElements[element].panel != kPanelDamage)
        return -1.0f;
    return static_cast<float>(g_layout.damageSize);
}

bool pribludaElementSetTextSize(int element, float size) {
    if (pribludaElementTextSize(element) < 0.0f) return false;
    double value = size < kDamageMinSize ? kDamageMinSize
                   : size > kDamageMaxSize ? kDamageMaxSize
                                           : static_cast<double>(size);
    int panel = kElements[element].panel;
    double& scale = dashPart(panel) >= 0 ? g_layout.dashSize[dashPart(panel)]
                    : panel == kPanelPedals ? g_layout.pedalSize
                    : panel == kPanelRadar ? g_layout.radarSize
                    : panel == kPanelMap ? g_layout.mapSize : g_layout.damageSize;
    if (static_cast<float>(value) == static_cast<float>(scale)) return false;
    scale = value;
    g_tweak.moved = true;
    return true;
}

bool pribludaElementIsRadar(int element) {
    return element >= 0 && element < kElementCount && kElements[element].panel == kPanelRadar;
}

int pribludaElementShowMax(int element) {
    if (pribludaElementIsRadar(element)) return 2;
    return element >= 0 && element < kElementCount && kElements[element].panel == kPanelDamage
               ? 2 : 1;
}

int pribludaElementShow(int element) {
    if (element < 0 || element >= kElementCount) return -1;
    if (kElements[element].panel == kPanelDamage) return g_damageShow;
    if (pribludaElementIsRadar(element)) return g_radarShow;
    unsigned char* flag = liveShow(kElements[element].panel);
    return flag ? (*flag ? 1 : 0) : -1;
}

bool pribludaElementSetShow(int element, int show) {
    if (element < 0 || element >= kElementCount) return false;
    return setLiveShow(kElements[element].panel, show);
}

void pribludaLayoutSave() { saveLayout(); }

bool pribludaTweakActive() { return g_tweak.active; }

bool pribludaPanelLive() {
    LONGLONG now = qpcNow();
    return g_tweak.drawnAt != 0 &&
           now - g_tweak.drawnAt <
               static_cast<LONGLONG>(g_tweak.frequency * kPanelLiveSeconds);
}

bool pribludaPanelSize(int& width, int& height) {
    if (g_tweak.panelWidth <= 0 || g_tweak.panelHeight <= 0) return false;
    width = g_tweak.panelWidth;
    height = g_tweak.panelHeight;
    return true;
}

bool pribludaElementBox(int element, float& x, float& y, float& width, float& height) {
    if (element < 0 || element >= kElementCount) return false;
    if (g_tweak.panelWidth <= 0 || g_tweak.panelHeight <= 0) return false;
    Box box;
    if (!elementBox(element, g_tweak.panelWidth, g_tweak.panelHeight, box)) return false;
    x = static_cast<float>(box.x) / static_cast<float>(g_tweak.panelWidth);
    y = static_cast<float>(box.y) / static_cast<float>(g_tweak.panelHeight);
    width = static_cast<float>(box.width) / static_cast<float>(g_tweak.panelWidth);
    height = static_cast<float>(box.height) / static_cast<float>(g_tweak.panelHeight);
    return true;
}

bool pribludaTweakSwallowsKey(unsigned virtualKey) {
    if (!g_tweak.active) return false;
    for (unsigned key : kTweakKeys) {
        if (key == virtualKey) return true;
    }
    return false;
}

void pribludaTweakExit(const char* why) {
    if (g_tweak.active) exitTweak(why, false);
}

bool hudCanMirrorToMonitor() { return g_monitorRedirected || !g_examined; }

}  // namespace gplvr
