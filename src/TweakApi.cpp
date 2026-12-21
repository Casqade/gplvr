#include "TweakApi.h"

#include "CameraConfig.h"
#include "Hooks.h"
#include "Log.h"
#include "MirrorConfig.h"
#include "Pribluda.h"
#include "presenter/SharedPresentation.h"

#include <cmath>

namespace gplvr {
namespace {

// Refusals. Logged once per distinct reason rather than once per poll: a held stick
// against a clamp would otherwise be the whole log, and a refusal nobody sees is how a
// feature comes to be reported as "does nothing".
//
// Compared by POINTER, which is exact here because every message is a string literal in
// this file and a repeat of the same refusal passes the same pointer.
const char* g_lastRefusal = nullptr;

bool refuse(const char* message) {
    if (message != g_lastRefusal) {
        g_lastRefusal = message;
        logf("tweak: %s", message);
    }
    return false;
}

void clearRefusal() { g_lastRefusal = nullptr; }

float clampTo(const TweakRange& range, float value) {
    if (value < range.minimum) return range.minimum;
    if (value > range.maximum) return range.maximum;
    return value;
}

// The whole of the axis arithmetic, in one place. Whatever produced the command -- a key,
// a stick, a pointer dragged along a slider -- ends here, so the clamps and the step sizes
// exist once.
//
// A multiplicative axis works in octaves: a Delta of +1 doubles, a Rate is octaves per
// second. That is the mirror's fovScale, and it is why the keyboard path used pow(2, ...)
// -- a fixed additive step feels linear at one end of the range and useless at the other.
bool resolveScalar(const TweakCommand& command, const TweakRange& range, float& out) {
    float value = range.current;
    switch (command.mode) {
        case TweakMode::Absolute:
            value = command.value;
            break;
        case TweakMode::Delta:
            value = range.multiplicative
                        ? range.current * std::pow(2.0f, command.value)
                        : range.current + command.value;
            break;
        case TweakMode::Rate: {
            if (command.seconds <= 0.0f) return false;
            const float amount = command.value * range.rate * command.seconds;
            if (amount == 0.0f) return false;
            value = range.multiplicative ? range.current * std::pow(2.0f, amount)
                                         : range.current + amount;
            break;
        }
    }
    value = clampTo(range, value);
    if (value == range.current) return false;
    out = value;
    return true;
}

// -- the mirror ---------------------------------------------------------------------------
//
// ONE GLASS OR ALL OF THEM. An index names a glass (a pane, in MirrorConfig's order); -1 is
// whatever tweak mode has selected, and the selection may itself be -1, every glass together.
// Together, yaw moves each glass by its side -- the left one way, the right the other, a centre
// glass not at all -- because a stored yaw is the same way round on every glass and "all" means
// the symmetric adjustment the single car-wide aim always made.

int mirrorGlass(int32_t index) {
    return index >= 0 ? static_cast<int>(index) : mirrorConfigSelected();
}

float* mirrorField(MirrorAim& aim, TweakAxis axis) {
    switch (axis) {
        case TweakAxis::Yaw: return &aim.yaw;
        case TweakAxis::Pitch: return &aim.pitch;
        case TweakAxis::Fov: return &aim.fovScale;
        case TweakAxis::CarOffset: return &aim.carOffset;
        default: break;
    }
    // Only the virtual mirror has a place of its own.
    if (!mirrorConfigVirtual()) return nullptr;
    switch (axis) {
        case TweakAxis::X: return &aim.right;
        case TweakAxis::Y: return &aim.up;
        case TweakAxis::Depth: return &aim.ahead;
        case TweakAxis::Size: return &aim.width;
        default: return nullptr;
    }
}

// MirrorAim::carReflection is a flag, so it is read and written apart from the float fields.
bool mirrorAxisValue(const MirrorAim& aim, TweakAxis axis, float& value) {
    if (axis == TweakAxis::CarShown) {
        value = aim.carReflection ? 1.0f : 0.0f;
        return true;
    }
    MirrorAim copy = aim;
    const float* field = mirrorField(copy, axis);
    if (!field) return false;
    value = *field;
    return true;
}

bool mirrorAxisSet(MirrorAim& aim, TweakAxis axis, float value) {
    if (axis == TweakAxis::CarShown) {
        aim.carReflection = value >= 0.5f;
        return true;
    }
    float* field = mirrorField(aim, axis);
    if (!field) return false;
    *field = value;
    return true;
}

// Mirror setup's page as last picked; mirrorPage() is the one in force, since the mirrors being
// set up can change under it.
int32_t g_mirrorPage = kMirrorPageAim;

int32_t mirrorPage() {
    if (!mirrorConfigVirtual())
        return g_mirrorPage == kMirrorPagePlace ? kMirrorPageAim : g_mirrorPage;
    return mirrorVanilla() ? kMirrorPagePlace : g_mirrorPage;
}

int32_t mirrorNextPage() {
    if (!mirrorConfigVirtual())
        return mirrorPage() == kMirrorPageAim ? kMirrorPageCar : kMirrorPageAim;
    if (mirrorVanilla()) return kMirrorPagePlace;
    switch (g_mirrorPage) {
        case kMirrorPageAim: return kMirrorPagePlace;
        case kMirrorPagePlace: return kMirrorPageCar;
        default: return kMirrorPageAim;
    }
}

// The axis of one glass. For "all" there is no single value to report, so it answers for the
// first glass, which is what a slider would have to show anyway.
TweakRange mirrorRange(TweakAxis axis, int32_t index) {
    TweakRange range;
    int glass = mirrorGlass(index);
    if (glass < 0) glass = 0;
    if (glass >= mirrorConfigGlassCount()) return range;
    MirrorAim aim = mirrorAimFor(glass);
    float     current = 0.0f;
    if (!mirrorAxisValue(aim, axis, current)) return range;
    MirrorAim fallback = mirrorAimDefault(mirrorConfigGlassName(glass));
    range.exists = true;
    range.current = current;
    mirrorAxisValue(fallback, axis, range.defaultValue);
    switch (axis) {
        case TweakAxis::Yaw:
        case TweakAxis::Pitch:
            // The same limits the arrow keys have had since mirror tweak mode was written.
            range.minimum = -45.0f;
            range.maximum = 45.0f;
            range.rate = g_options.vrMirrorTweakAngleSpeed;
            range.step = 1.0f;
            range.unit = "deg";
            break;
        case TweakAxis::Fov:
            range.minimum = 0.25f;
            range.maximum = 6.0f;
            range.rate = g_options.vrMirrorTweakFovSpeed;  // octaves per second
            range.step = 0.125f;                           // of an octave
            range.multiplicative = true;
            range.unit = "x";
            break;
        case TweakAxis::CarOffset:
            range.minimum = -kMaxMirrorCarOffset;
            range.maximum = kMaxMirrorCarOffset;
            range.rate = 0.10f;  // metres per second at full deflection
            range.step = 0.01f;
            range.unit = "m";
            break;
        case TweakAxis::CarShown:
            range.minimum = 0.0f;
            range.maximum = 1.0f;
            range.step = 1.0f;
            break;
        case TweakAxis::X:
        case TweakAxis::Y:
            range.minimum = -kVirtualMirrorMaxSide;
            range.maximum = kVirtualMirrorMaxSide;
            range.rate = 0.20f;
            range.step = 0.01f;
            range.unit = "m";
            break;
        case TweakAxis::Depth:
            range.minimum = kVirtualMirrorMinAhead;
            range.maximum = kVirtualMirrorMaxAhead;
            range.rate = 0.30f;
            range.step = 0.02f;
            range.unit = "m";
            break;
        case TweakAxis::Size:
            range.minimum = kVirtualMirrorMinWidth;
            range.maximum = kVirtualMirrorMaxWidth;
            range.rate = 0.15f;
            range.step = 0.01f;
            range.unit = "m";
            break;
        default:
            break;
    }
    return range;
}

bool applyMirror(const TweakCommand& command) {
    if (command.action == TweakAction::Commit) {
        mirrorConfigSave();
        clearRefusal();
        return true;
    }
    // The virtual mirror is the only one, so A, which steps between the car's glasses, steps
    // between its pages instead, and B is left without a job.
    bool pageToggle = command.action == TweakAction::Toggle && command.axis == TweakAxis::Page;
    if (mirrorConfigVirtual()) {
        if (pageToggle) return false;
        pageToggle = command.action == TweakAction::SelectNext;
    }
    if (pageToggle) {
        int32_t next = mirrorNextPage();
        if (next == mirrorPage()) return false;
        g_mirrorPage = next;
        logf("mirror: setup now %s", tweakPageName(TweakTarget::Mirror));
        clearRefusal();
        return true;
    }
    if (command.action == TweakAction::Toggle && command.axis != TweakAxis::CarShown)
        return refuse("the mirror has no such on/off axis to toggle");

    int glasses = mirrorConfigGlassCount();
    if (glasses < 1)
        return refuse(mirrorVanilla() && !mirrorVirtual()
                          ? "Vanilla mirrors are GPL's own and cannot be aimed -- pick another "
                            "Mirrors mode"
                          : "no glasses have been laid out for this car -- its mirrors were not "
                            "found in the model, or the mirror panes have not run yet");

    if (command.action == TweakAction::Select ||
        command.action == TweakAction::SelectNext ||
        command.action == TweakAction::SelectPrevious) {
        // The virtual mirror is the only one, so there is nothing to step to.
        if (mirrorConfigVirtual()) return false;
        bool changed = false;
        if (command.action == TweakAction::Select) {
            if (command.index < -1 || command.index >= glasses)
                return refuse("there is no glass with that index");
            changed = mirrorConfigSelect(static_cast<int>(command.index));
        } else {
            int before = mirrorConfigSelected();
            changed = mirrorConfigSelectStep(command.action == TweakAction::SelectNext ? 1 : -1) !=
                      before;
        }
        if (changed) {
            logf("mirror: now aiming %s", mirrorConfigSelectedName());
            clearRefusal();
        }
        return changed;
    }

    int glass = mirrorGlass(command.index);
    if (glass >= glasses) return refuse("there is no glass with that index");
    int first = glass < 0 ? 0 : glass;
    int last = glass < 0 ? glasses - 1 : glass;

    if (command.action == TweakAction::Toggle) {
        // Every glass of the selection to the same answer: off when any of them shows the car.
        bool anyShown = false;
        for (int i = first; i <= last; ++i) anyShown = anyShown || mirrorAimFor(i).carReflection;
        bool changed = false;
        for (int i = first; i <= last; ++i) {
            MirrorAim* aim = mirrorAimSlot(i);
            if (!aim || aim->carReflection == !anyShown) continue;
            aim->carReflection = !anyShown;
            changed = true;
        }
        if (changed) {
            mirrorConfigMarkEdited();
            logf("mirror: your car %s in %s", anyShown ? "left out of" : "shown",
                 mirrorConfigSelectedName());
            clearRefusal();
        }
        return changed;
    }

    if (command.action == TweakAction::Reset) {
        bool            changed = false;
        // The page's own values: the aim on the aim page, the car on the car page, the place and
        // size on the virtual mirror's.
        const TweakAxis  aimAxes[] = {TweakAxis::Yaw, TweakAxis::Pitch, TweakAxis::Fov};
        const TweakAxis  carAxes[] = {TweakAxis::CarOffset, TweakAxis::CarShown};
        const TweakAxis  placeAxes[] = {TweakAxis::X, TweakAxis::Y, TweakAxis::Depth,
                                        TweakAxis::Size};
        int32_t          page = mirrorPage();
        const TweakAxis* axes = page == kMirrorPageCar     ? carAxes
                                : page == kMirrorPagePlace ? placeAxes
                                                           : aimAxes;
        int              axisCount = page == kMirrorPageCar     ? 2
                                     : page == kMirrorPagePlace ? 4
                                                                : 3;
        for (int i = first; i <= last; ++i)
            for (int a = 0; a < axisCount; ++a) {
                TweakAxis axis = axes[a];
                if (command.axis != TweakAxis::None && command.axis != axis) continue;
                TweakRange range = mirrorRange(axis, i);
                if (!range.exists || range.current == range.defaultValue) continue;
                MirrorAim* aim = mirrorAimSlot(i);
                if (!aim || !mirrorAxisSet(*aim, axis, range.defaultValue)) continue;
                changed = true;
            }
        if (changed) {
            mirrorConfigMarkEdited();
            char aims[512];
            mirrorConfigFormatAims(aims, sizeof(aims));
            logf("mirror: %s reset -- %s", mirrorConfigSelectedName(), aims);
            clearRefusal();
        }
        return changed;
    }

    if (!mirrorRange(command.axis, first).exists)
        return refuse("the mirror has no such axis -- check the binding table");

    // A car with no side glass at all -- one centre mirror -- has nothing to keep symmetric, so
    // "all mirrors" yaws its centre glasses as they are.
    bool anySide = false;
    for (int i = 0; i < glasses; ++i) anySide = anySide || mirrorConfigGlassSide(i) != 0;

    bool changed = false;
    for (int i = first; i <= last; ++i) {
        TweakCommand one = command;
        // Every glass together turns each by its side, so the pair moves symmetrically and a
        // glass on the centreline keeps its yaw.
        if (glass < 0 && command.axis == TweakAxis::Yaw && anySide) {
            int side = mirrorConfigGlassSide(i);
            if (!side) continue;
            one.value *= static_cast<float>(side);
        }
        TweakRange range = mirrorRange(command.axis, i);
        float      value = range.current;
        if (!resolveScalar(one, range, value)) continue;
        MirrorAim* aim = mirrorAimSlot(i);
        if (!aim || !mirrorAxisSet(*aim, command.axis, value)) continue;
        changed = true;
    }
    if (!changed) return false;
    mirrorConfigMarkEdited();
    clearRefusal();
    return true;
}

// -- one element of the HUD panel -----------------------------------------------------------

int hudIndex(int32_t index) {
    return index >= 0 ? static_cast<int>(index) : pribludaElementSelected();
}

TweakRange hudElementRange(TweakAxis axis, int32_t index) {
    TweakRange range;
    const int  element = hudIndex(index);
    if (!pribludaElementUsable(element)) return range;
    float      x = 0.0f;
    float      y = 0.0f;

    if (g_options.vrHudPlacementMode && axis != TweakAxis::Show) {
        auto p = pribludaWidgetPose(element);
        range.exists = true;
        range.step = 0.01f;
        if (axis == TweakAxis::X || axis == TweakAxis::Y) {
            range.maximum = axis == TweakAxis::X ? 170.0f : 100.0f;
            range.minimum = -range.maximum;
            range.current = axis == TweakAxis::X ? p.yaw : p.pitch;
            range.rate = 300 * g_options.vrHudTweakSpeed;
            range.unit = "deg";
        } else if (axis == TweakAxis::Size) {
            range.minimum = 0.25f;
            range.maximum = 4;
            range.defaultValue = 1;
            range.current = p.scale;
            range.rate = 0.7f;
            range.unit = "x";
        } else if (axis == TweakAxis::Depth) {
            range.minimum = -2;
            range.maximum = 4;
            range.current = p.depth;
            range.rate = 0.5f;
            range.unit = "m";
        } else if (axis == TweakAxis::Page) {
            range.minimum = 0;
            range.maximum = 2;
            range.current = static_cast<float>(p.space);
            range.step = 1;
        } else range.exists = false;
        return range;
    }
    if (axis == TweakAxis::Size) {
        float text = pribludaElementTextSize(element);
        if (text >= 0.0f) {
            range.exists = true;
            range.minimum = 0.5f;
            range.maximum = 4.0f;
            range.rate = 1.0f;
            range.step = 0.05f;
            range.current = text;
            range.defaultValue = text;
            range.unit = "x default scale";
            return range;
        }
        return range;
    }

    if (axis == TweakAxis::Show) {
        const int show = pribludaElementShow(element);
        range.exists = show >= 0;
        range.minimum = 0.0f;
        range.maximum = static_cast<float>(pribludaElementShowMax(element));
        range.rate = 0.0f;
        range.step = 1.0f;
        range.current = show > 0 ? static_cast<float>(show) : 0.0f;
        range.defaultValue = 1.0f;
        range.unit = "";
        return range;
    }

    if (axis != TweakAxis::X && axis != TweakAxis::Y) return range;
    if (!pribludaElementPosition(element, x, y)) return range;

    range.exists = true;
    range.minimum = 0.0f;
    range.maximum = 1.0f;
    range.rate = g_options.vrHudTweakSpeed;  // fractions of the panel per second
    range.step = 0.005f;
    int width, height;
    if (axis == TweakAxis::Y && pribludaPanelSize(width, height) && extendedHud(width, height)) {
        range.rate *= 0.5f;
        range.step *= 0.5f;
    }
    range.current = axis == TweakAxis::X ? x : y;
    range.unit = "of the panel";

    // The file IS the default. gplvr_pribluda.ini is where the layout comes from and where
    // it goes back to; there is no separate factory position.
    float fileX = range.current;
    float fileY = range.current;
    if (pribludaElementFilePosition(element, fileX, fileY))
        range.defaultValue = axis == TweakAxis::X ? fileX : fileY;
    else
        range.defaultValue = range.current;
    return range;
}

bool applyHudElement(const TweakCommand& command) {
    // The keyboard mode and this one both move the same fractions. Letting both run would
    // be two owners of one number, and the arrow keys are shared with mirror tweak mode as
    // well -- so one of them has to hold the panel, and the one that got there first does.
    if (pribludaTweakActive())
        return refuse("the keyboard HUD tweak mode has the panel -- leave it (vrHudTweakKey) "
                      "before adjusting from the headset");
    if (!pribludaPanelLive())
        return refuse("the HUD panel is not being drawn, so there is nothing to place");

    const int element = hudIndex(command.index);

    switch (command.action) {
        case TweakAction::Select:
            if (!pribludaElementUsable(element))
                return refuse("that HUD element is hidden or has no position in "
                              "gplvr_pribluda.ini");
            if (pribludaElementSelected() == element) return false;
            pribludaElementSelect(element);
            logf("tweak: HUD element '%s' selected", pribludaElementName(element));
            clearRefusal();
            return true;
        case TweakAction::SelectNext:
        case TweakAction::SelectPrevious: {
            const int before = pribludaElementSelected();
            const int after =
                pribludaElementCycle(command.action == TweakAction::SelectNext ? 1 : -1);
            if (after == before) return false;
            logf("tweak: HUD element '%s' selected", pribludaElementName(after));
            clearRefusal();
            return true;
        }
        case TweakAction::Reset: {
            if (g_options.vrHudPlacementMode) return pribludaSetWidgetPose(element, {});
            const bool changed = pribludaElementReset(element);
            if (changed) {
                logf("tweak: HUD element '%s' back to where gplvr_pribluda.ini puts it",
                     pribludaElementName(element));
                clearRefusal();
            }
            return changed;
        }
        case TweakAction::Toggle: {
            if (g_options.vrHudPlacementMode && command.axis == TweakAxis::Page) {
                auto p = pribludaWidgetPose(element);
                p.space = (p.space + 1) % 3;
                return pribludaSetWidgetPose(element, p);
            }
            const int show = pribludaElementShow(element);
            if (show < 0)
                return refuse("this HUD widget is unavailable");
            int next = show < pribludaElementShowMax(element) ? show + 1 : 0;
            bool changed = pribludaElementSetShow(element, next);
            if (changed) {
                const char* label = next == 2 ? "full" : (next ? "shown" : "hidden");
                if (pribludaElementIsRadar(element) && next)
                    label = next == 2 ? "always" : "automatic";
                logf("tweak: HUD element '%s' is now %s", pribludaElementName(element), label);
                clearRefusal();
            }
            return changed;
        }
        case TweakAction::Commit:
            pribludaLayoutSave();
            clearRefusal();
            return true;
        default:
            break;
    }

    TweakRange range = hudElementRange(command.axis, command.index);
    if (!range.exists)
        return refuse("that HUD element has no such axis -- it is hidden, unplaced, or the "
                      "binding table names an axis it does not have");

    float value = range.current;
    if (!resolveScalar(command, range, value)) return false;

    if (g_options.vrHudPlacementMode && command.axis != TweakAxis::Show) {
        auto p = pribludaWidgetPose(element);
        if (command.axis == TweakAxis::Size) p.scale = value;
        if (command.axis == TweakAxis::Depth) p.depth = value;
        if (command.axis == TweakAxis::X) p.yaw = value;
        if (command.axis == TweakAxis::Y) p.pitch = value;
        if (command.axis == TweakAxis::Page) p.space = static_cast<int>(value + 0.5f);
        return pribludaSetWidgetPose(element, p);
    }
    if (command.axis == TweakAxis::Size)
        return pribludaElementSetTextSize(element, value);
    if (command.axis == TweakAxis::Show)
        return pribludaElementSetShow(element, static_cast<int>(value + 0.5f));

    // Position. A Delta or a Rate goes through the move, which keeps the element on the
    // panel in the direction it is travelling -- the arrow keys' rule, and it is the same
    // code. Absolute is a drag or a typed value and goes straight in.
    if (command.mode == TweakMode::Absolute) {
        float x = 0.0f;
        float y = 0.0f;
        if (!pribludaElementPosition(element, x, y)) return false;
        if (command.axis == TweakAxis::X) x = value;
        else y = value;
        const bool changed = pribludaElementSetPosition(element, x, y);
        if (changed) clearRefusal();
        return changed;
    }

    const float delta = value - range.current;
    const bool  changed = command.axis == TweakAxis::X
                              ? pribludaElementMove(element, delta, 0.0f)
                              : pribludaElementMove(element, 0.0f, delta);
    if (changed) clearRefusal();
    return changed;
}

// -- the panel itself -------------------------------------------------------------------

// Which placement the panel is using. vrHudMode 1 hangs it off the seat, 2 off the head,
// and each has its own set of metres -- adjusting the one that is not in force would look
// like the tweak doing nothing at all.
HudPlacement* panelPlacement() {
    if (hudLayer() == 1) return &g_options.vrHudHead;
    if (hudLayer() == 2) return &g_options.vrHudSeat;
    return nullptr;
}

float* panelSlot(TweakAxis axis) {
    HudPlacement* placement = panelPlacement();
    if (!placement) return nullptr;
    switch (axis) {
        case TweakAxis::X: return &placement->right;
        case TweakAxis::Y: return &placement->down;
        case TweakAxis::Depth: return &placement->ahead;
        case TweakAxis::Size: return &placement->width;
        default: return nullptr;
    }
}

// The compiled-in defaults, restated here rather than read back from the ini: this is what
// Reset goes to, and the ini is the user's starting point rather than a default to keep
// returning to.
const HudPlacement& fallbackOf() {
    static const HudPlacement kHeadDefault = {0.70f, 0.10f, 0.0f, 0.45f};
    static const HudPlacement kSeatDefault = {0.70f, 0.25f, 0.0f, 0.60f};
    return hudLayer() == 1 ? kHeadDefault : kSeatDefault;
}

TweakRange panelRange(TweakAxis axis) {
    TweakRange range;
    const float* slot = panelSlot(axis);
    if (!slot) return range;

    const HudPlacement& fallback = fallbackOf();

    range.exists = true;
    range.current = *slot;
    range.rate = 0.4f;   // metres per second at full deflection
    range.step = 0.02f;  // metres per press
    range.unit = "m";
    switch (axis) {
        // X IS A BEARING IN DEGREES, not a distance: applyHudPanel swings the panel around
        // the driver rather than sliding it sideways, so the range, the rate and the unit
        // are all angular and `current` is the bearing the placement works out to.
        case TweakAxis::X: {
            const HudPlacement* placement = panelPlacement();
            range.minimum = -110.0f;  // just past the shoulder either way
            range.maximum = 110.0f;
            range.rate = 45.0f;  // degrees per second at full deflection
            range.step = 2.0f;
            range.unit = "deg";
            range.current = placement ? std::atan2(placement->right, placement->ahead) *
                                            57.29578f
                                      : 0.0f;
            range.defaultValue =
                std::atan2(fallback.right, fallback.ahead) * 57.29578f;
            break;
        }
        case TweakAxis::Y:
            range.minimum = -2.0f;
            range.maximum = 2.0f;
            range.defaultValue = fallback.down;
            break;
        case TweakAxis::Depth:
            range.minimum = 0.15f;
            range.maximum = 3.0f;
            range.defaultValue = fallback.ahead;
            break;
        case TweakAxis::Size:
            range.minimum = 0.10f;
            range.maximum = 3.0f;
            range.defaultValue = fallback.width;
            break;
        default:
            break;
    }
    return range;
}

bool applyHudPanel(const TweakCommand& command) {
    if (!panelPlacement())
        return refuse("the HUD panel is off (vrHudMode 0), so there is nowhere to put it");

    if (command.action == TweakAction::Commit) {
        if (!hudPlacementSave())
            return refuse("the panel's placement could not be written -- the pribluda: line "
                          "above says which keys and why");
        clearRefusal();
        return true;
    }
    if (command.action == TweakAction::Select ||
        command.action == TweakAction::SelectNext ||
        command.action == TweakAction::SelectPrevious)
        return refuse("there is one HUD panel and nothing to select between");
    if (command.action == TweakAction::Toggle)
        return refuse("the panel has no on/off axis -- vrHudMode picks off, head or seat, and "
                      "the menu owns that");

    if (command.action == TweakAction::Reset) {
        bool            changed = false;
        const TweakAxis axes[4] = {TweakAxis::X, TweakAxis::Y, TweakAxis::Depth,
                                   TweakAxis::Size};
        for (TweakAxis axis : axes) {
            if (command.axis != TweakAxis::None && command.axis != axis) continue;
            // X's default is a BEARING in degrees and its slot holds metres, so writing one
            // into the other would put a number like -40 into `right`. Both components of
            // the bearing go back together instead.
            if (axis == TweakAxis::X) {
                HudPlacement* placement = panelPlacement();
                if (placement->right == fallbackOf().right &&
                    placement->ahead == fallbackOf().ahead)
                    continue;
                placement->right = fallbackOf().right;
                placement->ahead = fallbackOf().ahead;
                changed = true;
                continue;
            }
            // Depth is the other half of the same pair, and X has just restored it.
            if (axis == TweakAxis::Depth && command.axis == TweakAxis::None) continue;
            float* slot = panelSlot(axis);
            TweakRange range = panelRange(axis);
            if (!slot || *slot == range.defaultValue) continue;
            *slot = range.defaultValue;
            changed = true;
        }
        if (changed) {
            HudPlacement* placement = panelPlacement();
            logf("tweak: the %s HUD panel is back to ahead %.2f down %.2f right %.2f "
                 "width %.2f m",
                 hudLayer() == 1 ? "head" : "seat", placement->ahead,
                 placement->down, placement->right, placement->width);
            clearRefusal();
        }
        return changed;
    }

    // SIDEWAYS IS A ROTATION AROUND THE DRIVER, not a slide along a rail.
    //
    // Translating `right` changes two things the driver did not ask to change: the panel gets
    // further away as it goes out (its distance is the hypotenuse), and it stops facing them,
    // because the quad's facing is derived from where it sits. Swinging it around the head's
    // vertical axis at constant distance keeps both -- readable at every bearing, and the way
    // a display on an arm actually moves. It is what every other VR panel does.
    //
    // The bearing is stored back into `right` and `ahead`, which stay the placement's own
    // units; nothing downstream has to know this happened.
    if (command.axis == TweakAxis::X) {
        HudPlacement* placement = panelPlacement();
        TweakRange    range = panelRange(TweakAxis::X);
        float         level = std::sqrt(placement->right * placement->right +
                                        placement->ahead * placement->ahead);
        // A panel pulled into the driver's face has no bearing to speak of, and dividing a
        // rotation into it would fling it about.
        if (level < 0.05f) return refuse("the panel is too close to swing around you -- push "
                                         "it away first");

        float bearing = std::atan2(placement->right, placement->ahead) * 57.29578f;
        float turned = bearing;
        if (!resolveScalar(command, range, turned)) return false;
        float radians = turned * 0.0174532925f;
        placement->right = level * std::sin(radians);
        placement->ahead = level * std::cos(radians);
        clearRefusal();
        return true;
    }

    float*     slot = panelSlot(command.axis);
    TweakRange range = panelRange(command.axis);
    if (!slot || !range.exists)
        return refuse("the HUD panel has no such axis -- check the binding table");

    float value = range.current;
    if (!resolveScalar(command, range, value)) return false;
    *slot = value;
    clearRefusal();
    return true;
}

// -- the cockpit camera ---------------------------------------------------------------------
//
// One direction at a time. Index -1 is the selected direction; an axis that direction does not
// have does nothing, silently, because it is the other half of the stick and not a mistake.

int cameraDirection(int32_t index) {
    return index >= 0 ? static_cast<int>(index) : cameraConfigSelected();
}

TweakAxis cameraAxisOf(int direction) {
    return direction == kCameraRight ? TweakAxis::X : TweakAxis::Y;
}

TweakRange cameraRange(TweakAxis axis, int32_t index) {
    TweakRange range;
    int        direction = cameraDirection(index);
    if (direction < 0 || direction >= kCameraDirections || axis != cameraAxisOf(direction))
        return range;
    range.exists = true;
    range.current = cameraConfigValue(direction);
    range.defaultValue = cameraConfigDefault(direction);
    range.step = 0.01f;
    if (direction == kCameraScale) {
        range.minimum = kCameraMinScale;
        range.maximum = kCameraMaxScale;
        range.rate = 0.25f;  // per second at full deflection
        range.unit = "x";
        return range;
    }
    range.minimum = -kCameraMaxOffset;
    range.maximum = kCameraMaxOffset;
    range.rate = 0.15f;  // metres per second at full deflection
    range.unit = "m";
    return range;
}

bool applyCamera(const TweakCommand& command) {
    switch (command.action) {
        case TweakAction::Commit:
            cameraConfigSave();
            clearRefusal();
            return true;
        case TweakAction::Toggle:
            return refuse("the camera has no on/off axis to toggle");
        case TweakAction::Select:
        case TweakAction::SelectNext:
        case TweakAction::SelectPrevious: {
            bool changed = false;
            if (command.action == TweakAction::Select) {
                if (command.index < 0 || command.index >= kCameraDirections)
                    return refuse("there is no camera direction with that index");
                changed = cameraConfigSelect(static_cast<int>(command.index));
            } else {
                int before = cameraConfigSelected();
                changed = cameraConfigSelectStep(
                              command.action == TweakAction::SelectNext ? 1 : -1) != before;
            }
            if (changed) {
                logf("camera: now moving %s", cameraConfigDirectionName(cameraConfigSelected()));
                clearRefusal();
            }
            return changed;
        }
        case TweakAction::Reset: {
            int  first = command.index >= 0 ? static_cast<int>(command.index) : 0;
            int  last = command.index >= 0 ? first : kCameraDirections - 1;
            bool changed = false;
            for (int direction = first; direction <= last; ++direction)
                changed = cameraConfigSetValue(direction, cameraConfigDefault(direction)) ||
                          changed;
            if (changed) {
                logf("camera: %s back to where GPL puts it",
                     command.index >= 0 ? cameraConfigDirectionName(first) : "the whole camera");
                clearRefusal();
            }
            return changed;
        }
        default:
            break;
    }

    TweakRange range = cameraRange(command.axis, command.index);
    if (!range.exists) return false;
    float value = range.current;
    if (!resolveScalar(command, range, value)) return false;
    if (!cameraConfigSetValue(cameraDirection(command.index), value)) return false;
    clearRefusal();
    return true;
}

// -- the default controller mapping ---------------------------------------------------------
//
// EVERY row here is provisional. The user asked for the API first and the feel later, and
// this is the "later" file: nothing outside these three tables decides what a button does.

const TweakBinding kMirrorBindings[] = {
    // The modified rows come first, because a walker takes the first match: with the
    // trigger held the stick widens and narrows the glasses instead of aiming them.
    // Scale is NEGATIVE so that stick-up zooms IN. Fov is a multiplier on the angle the
    // glass subtends, so a bigger number shows more of the world, smaller; pushing the
    // stick away to magnify is the direction every other zoom control in the world uses.
    {TweakTarget::Mirror, TweakInputAxis::StickY, TweakInputButton::None,
     TweakInputButton::Trigger, TweakAxis::Fov, TweakAction::None, TweakMode::Rate, -1.0f,
     "trigger held: stick forward zooms the mirror in, back zooms it out", kMirrorPageAim},
    // While zooming, a stick pushed slightly off its axis leaves the mirror's aim alone.
    {TweakTarget::Mirror, TweakInputAxis::StickX, TweakInputButton::None,
     TweakInputButton::Trigger, TweakAxis::None, TweakAction::None, TweakMode::Rate, 0.0f,
     "trigger held: stick left and right does nothing, so zooming does not turn the mirror",
     kMirrorPageAim},
    {TweakTarget::Mirror, TweakInputAxis::StickX, TweakInputButton::None,
     TweakInputButton::None, TweakAxis::Yaw, TweakAction::None, TweakMode::Rate, 1.0f,
     "stick left and right turns the mirror", kMirrorPageAim},
    {TweakTarget::Mirror, TweakInputAxis::StickY, TweakInputButton::None,
     TweakInputButton::None, TweakAxis::Pitch, TweakAction::None, TweakMode::Rate, 1.0f,
     "stick forward and back tilts the mirror", kMirrorPageAim},
    {TweakTarget::Mirror, TweakInputAxis::StickY, TweakInputButton::None,
     TweakInputButton::None, TweakAxis::CarOffset, TweakAction::None, TweakMode::Rate, 1.0f,
     "car page: stick forward moves your car forward in the mirror, back moves it back",
     kMirrorPageCar},
    {TweakTarget::Mirror, TweakInputAxis::None, TweakInputButton::Trigger,
     TweakInputButton::None, TweakAxis::CarShown, TweakAction::Toggle, TweakMode::Absolute, 1.0f,
     "car page: trigger shows or leaves out your car in the selected mirror", kMirrorPageCar},
    // The virtual mirror's place, worked as the HUD panel's is (kHudPanelBindings). A stick pushed
    // off its axis while a button is held moves nothing sideways.
    {TweakTarget::Mirror, TweakInputAxis::StickY, TweakInputButton::None,
     TweakInputButton::Trigger, TweakAxis::Depth, TweakAction::None, TweakMode::Rate, 1.0f,
     "place page, trigger held: stick forward pushes the virtual mirror away, back pulls it in",
     kMirrorPagePlace},
    {TweakTarget::Mirror, TweakInputAxis::StickX, TweakInputButton::None,
     TweakInputButton::Trigger, TweakAxis::None, TweakAction::None, TweakMode::Rate, 0.0f,
     "place page, trigger held: stick left and right does nothing", kMirrorPagePlace},
    {TweakTarget::Mirror, TweakInputAxis::StickY, TweakInputButton::None,
     TweakInputButton::Squeeze, TweakAxis::Size, TweakAction::None, TweakMode::Rate, 1.0f,
     "place page, grip held: stick forward makes the virtual mirror bigger, back smaller",
     kMirrorPagePlace},
    {TweakTarget::Mirror, TweakInputAxis::StickX, TweakInputButton::None,
     TweakInputButton::Squeeze, TweakAxis::None, TweakAction::None, TweakMode::Rate, 0.0f,
     "place page, grip held: stick left and right does nothing", kMirrorPagePlace},
    {TweakTarget::Mirror, TweakInputAxis::StickX, TweakInputButton::None,
     TweakInputButton::None, TweakAxis::X, TweakAction::None, TweakMode::Rate, 1.0f,
     "place page: stick left and right moves the virtual mirror", kMirrorPagePlace},
    {TweakTarget::Mirror, TweakInputAxis::StickY, TweakInputButton::None,
     TweakInputButton::None, TweakAxis::Y, TweakAction::None, TweakMode::Rate, 1.0f,
     "place page: stick forward raises the virtual mirror, back lowers it", kMirrorPagePlace},
    {TweakTarget::Mirror, TweakInputAxis::None, TweakInputButton::StickClick,
     TweakInputButton::None, TweakAxis::None, TweakAction::Reset, TweakMode::Absolute, 1.0f,
     "stick click: the selected mirror (or all of them) back to straight and unzoomed, or on "
     "the car page your car back in it, unmoved, or on the place page the virtual mirror back "
     "to its built-in place and size"},
    {TweakTarget::Mirror, TweakInputAxis::None, TweakInputButton::Primary,
     TweakInputButton::None, TweakAxis::None, TweakAction::SelectNext, TweakMode::Absolute,
     1.0f,
     "A or X: next mirror -- all of them together, then each one in turn; with the virtual mirror, "
     "switch between aiming it, placing it, and placing your car in it"},
    {TweakTarget::Mirror, TweakInputAxis::None, TweakInputButton::Secondary,
     TweakInputButton::None, TweakAxis::Page, TweakAction::Toggle, TweakMode::Absolute, 1.0f,
     "B or Y: switch between aiming the mirrors and placing your car in them (the car's own "
     "mirrors only)"},
};

const TweakBinding kWidgetBindings[] = {
    {TweakTarget::HudElement, TweakInputAxis::None, TweakInputButton::Trigger,
     TweakInputButton::None, TweakAxis::None, TweakAction::Select, TweakMode::Absolute, 1,
     "trigger: select the pointed widget"},
    {TweakTarget::HudElement, TweakInputAxis::StickX, TweakInputButton::None,
     TweakInputButton::Squeeze, TweakAxis::None, TweakAction::None, TweakMode::Rate, 0,
     "grip held: ignore sideways stick movement"},
    {TweakTarget::HudElement, TweakInputAxis::None, TweakInputButton::Primary,
     TweakInputButton::Trigger, TweakAxis::Page, TweakAction::Toggle, TweakMode::Absolute, 1,
     "trigger + A/X: inherit HUD placement, fixed or head-locked"},
    {TweakTarget::HudElement, TweakInputAxis::StickY, TweakInputButton::None,
     TweakInputButton::Squeeze, TweakAxis::Depth, TweakAction::None, TweakMode::Rate, 1,
     "grip + stick: distance"},
    {TweakTarget::HudElement, TweakInputAxis::StickY, TweakInputButton::None,
     TweakInputButton::Trigger, TweakAxis::Size, TweakAction::None, TweakMode::Rate, 1,
     "trigger + stick: scale"},
    {TweakTarget::HudElement, TweakInputAxis::StickX, TweakInputButton::None,
     TweakInputButton::Trigger, TweakAxis::None, TweakAction::None, TweakMode::Rate, 0,
     "trigger held: ignore sideways stick movement while resizing"},
    {TweakTarget::HudElement, TweakInputAxis::StickX, TweakInputButton::None,
     TweakInputButton::None, TweakAxis::X, TweakAction::None, TweakMode::Rate, 1, "stick: yaw"},
    {TweakTarget::HudElement, TweakInputAxis::StickY, TweakInputButton::None,
     TweakInputButton::None, TweakAxis::Y, TweakAction::None, TweakMode::Rate, 1, "stick: pitch"},
    {TweakTarget::HudElement, TweakInputAxis::None, TweakInputButton::StickClick,
     TweakInputButton::None, TweakAxis::None, TweakAction::Reset, TweakMode::Absolute, 1,
     "stick click: restore panel placement"},
    {TweakTarget::HudElement, TweakInputAxis::None, TweakInputButton::Primary,
     TweakInputButton::None, TweakAxis::None, TweakAction::SelectNext, TweakMode::Absolute, 1,
     "A/X: next widget"},
    {TweakTarget::HudElement, TweakInputAxis::None, TweakInputButton::Secondary,
     TweakInputButton::None, TweakAxis::Show, TweakAction::Toggle, TweakMode::Absolute, 1,
     "B/Y: cycle visibility"},
};

const TweakBinding kHudElementBindings[] = {
    // Drag first: with the grip held the pointer places the element outright, and the
    // unmodified pointer rows below never fire while it is down.
    {TweakTarget::HudElement, TweakInputAxis::PointerU, TweakInputButton::None,
     TweakInputButton::Squeeze, TweakAxis::X, TweakAction::None, TweakMode::Absolute, 1.0f,
     "HOLD the grip: the pointer drags the selected readout"},
    {TweakTarget::HudElement, TweakInputAxis::PointerV, TweakInputButton::None,
     TweakInputButton::Squeeze, TweakAxis::Y, TweakAction::None, TweakMode::Absolute, 1.0f,
     "HOLD the grip: the pointer drags the selected readout"},
    // The trigger also selects the widget under the pointer.
    {TweakTarget::HudElement, TweakInputAxis::StickY, TweakInputButton::None,
     TweakInputButton::Trigger, TweakAxis::Size, TweakAction::None, TweakMode::Rate, 1.0f,
     "trigger held: stick forward/back resizes a dash instrument, damage table or track map"},
    {TweakTarget::HudElement, TweakInputAxis::StickX, TweakInputButton::None,
     TweakInputButton::Trigger, TweakAxis::None, TweakAction::None, TweakMode::Rate, 0,
     "trigger held: ignore sideways stick movement while resizing"},
    {TweakTarget::HudElement, TweakInputAxis::StickX, TweakInputButton::None,
     TweakInputButton::None, TweakAxis::X, TweakAction::None, TweakMode::Rate, 1.0f,
     "stick left and right moves the selected readout"},
    // Scale is negative because the panel's y counts down from its top edge.
    {TweakTarget::HudElement, TweakInputAxis::StickY, TweakInputButton::None,
     TweakInputButton::None, TweakAxis::Y, TweakAction::None, TweakMode::Rate, -1.0f,
     "stick forward moves the selected readout up, back moves it down"},
    {TweakTarget::HudElement, TweakInputAxis::None, TweakInputButton::Trigger,
     TweakInputButton::None, TweakAxis::None, TweakAction::Select, TweakMode::Absolute,
     1.0f, "trigger: select the readout under the pointer"},
    {TweakTarget::HudElement, TweakInputAxis::None, TweakInputButton::StickClick,
     TweakInputButton::None, TweakAxis::None, TweakAction::Reset, TweakMode::Absolute, 1.0f,
     "stick click: the readout back to where gplvr_pribluda.ini has it"},
    {TweakTarget::HudElement, TweakInputAxis::None, TweakInputButton::Primary,
     TweakInputButton::None, TweakAxis::None, TweakAction::SelectNext, TweakMode::Absolute,
     1.0f, "A or X: select the next readout"},
    {TweakTarget::HudElement, TweakInputAxis::None, TweakInputButton::Secondary,
     TweakInputButton::None, TweakAxis::Show, TweakAction::Toggle, TweakMode::Absolute,
     1.0f, "B or Y: cycle the selected widget's display modes"},
};

const TweakBinding kHudPanelBindings[] = {
    {TweakTarget::HudPanel, TweakInputAxis::StickY, TweakInputButton::None,
     TweakInputButton::Trigger, TweakAxis::Depth, TweakAction::None, TweakMode::Rate, 1.0f,
     "trigger held: stick forward pushes the panel away, back pulls it in"},
    // Both modified rows are the VERTICAL stick, so the two hold-and-push gestures differ
    // only in which button is held and both read "more" as away from you: forward pushes
    // the panel out, forward makes it bigger.
    {TweakTarget::HudPanel, TweakInputAxis::StickY, TweakInputButton::None,
     TweakInputButton::Squeeze, TweakAxis::Size, TweakAction::None, TweakMode::Rate, 1.0f,
     "HOLD the grip: stick forward makes the panel bigger, back smaller (a tap goes back "
     "instead)"},
    {TweakTarget::HudPanel, TweakInputAxis::StickX, TweakInputButton::None,
     TweakInputButton::None, TweakAxis::X, TweakAction::None, TweakMode::Rate, 1.0f,
     "stick left and right swings the panel around you, keeping its distance"},
    // Scale is negative because the placement's Down counts downward.
    {TweakTarget::HudPanel, TweakInputAxis::StickY, TweakInputButton::None,
     TweakInputButton::None, TweakAxis::Y, TweakAction::None, TweakMode::Rate, -1.0f,
     "stick forward raises the panel, back lowers it"},
    {TweakTarget::HudPanel, TweakInputAxis::None, TweakInputButton::StickClick,
     TweakInputButton::None, TweakAxis::None, TweakAction::Reset, TweakMode::Absolute, 1.0f,
     "stick click: the panel back to its built-in default place and size"},
};

// Only the selected direction moves, so each stick row does something for its own directions
// alone: sideways for X, forward and back for Y and Z.
const TweakBinding kCameraBindings[] = {
    {TweakTarget::Camera, TweakInputAxis::StickX, TweakInputButton::None,
     TweakInputButton::None, TweakAxis::X, TweakAction::None, TweakMode::Rate, 1.0f,
     "X selected: stick left and right moves the camera left and right"},
    {TweakTarget::Camera, TweakInputAxis::StickY, TweakInputButton::None,
     TweakInputButton::None, TweakAxis::Y, TweakAction::None, TweakMode::Rate, 1.0f,
     "Y or Z selected: stick forward moves the camera up or forward, back moves it down or back; "
     "scale selected: forward makes the cockpit bigger, back smaller"},
    {TweakTarget::Camera, TweakInputAxis::None, TweakInputButton::Trigger,
     TweakInputButton::None, TweakAxis::None, TweakAction::SelectNext, TweakMode::Absolute, 1.0f,
     "trigger: the next value to adjust -- Z, Y, X, scale and round again"},
    {TweakTarget::Camera, TweakInputAxis::None, TweakInputButton::StickClick,
     TweakInputButton::None, TweakAxis::None, TweakAction::Reset, TweakMode::Absolute, 1.0f,
     "stick click: the camera back to where GPL puts it"},
};

}  // namespace

bool tweakApply(const TweakCommand& command) {
    switch (command.target) {
        case TweakTarget::Mirror: return applyMirror(command);
        case TweakTarget::HudElement: return applyHudElement(command);
        case TweakTarget::HudPanel: return applyHudPanel(command);
        case TweakTarget::Camera: return applyCamera(command);
        default:
            return refuse("a command arrived with no target -- the binding table has a "
                          "row that was never filled in");
    }
}

TweakRange tweakRange(TweakTarget target, TweakAxis axis, int32_t index) {
    switch (target) {
        case TweakTarget::Mirror: return mirrorRange(axis, index);
        case TweakTarget::HudElement: return hudElementRange(axis, index);
        case TweakTarget::HudPanel: return panelRange(axis);
        case TweakTarget::Camera: return cameraRange(axis, index);
        default: return TweakRange{};
    }
}

const char* tweakTargetName(TweakTarget target) {
    switch (target) {
        case TweakTarget::Mirror: return "mirror";
        case TweakTarget::HudElement: return "HUD element";
        case TweakTarget::HudPanel: return "HUD panel";
        case TweakTarget::Camera: return "camera";
        default: return "nothing";
    }
}

const char* tweakAxisName(TweakAxis axis) {
    switch (axis) {
        case TweakAxis::Yaw: return "yaw";
        case TweakAxis::Pitch: return "pitch";
        case TweakAxis::Fov: return "field";
        case TweakAxis::X: return "x";
        case TweakAxis::Y: return "y";
        case TweakAxis::Depth: return "depth";
        case TweakAxis::Size: return "size";
        case TweakAxis::Show: return "shown";
        case TweakAxis::CarOffset: return "car offset";
        case TweakAxis::CarShown: return "car shown";
        case TweakAxis::Page: return "page";
        default: return "none";
    }
}

int32_t tweakPage(TweakTarget target) {
    return target == TweakTarget::Mirror ? mirrorPage() : 0;
}

const char* tweakPageName(TweakTarget target) {
    if (target != TweakTarget::Mirror) return "";
    switch (mirrorPage()) {
        case kMirrorPageCar: return "your car in the mirror";
        case kMirrorPagePlace: return "the virtual mirror's place and size";
        default: return "the mirror's aim";
    }
}

void tweakModeEntered(TweakTarget target) {
    if (target == TweakTarget::Mirror) g_mirrorPage = kMirrorPageAim;
    if (target == TweakTarget::Camera) cameraConfigSelect(kCameraForward);
}

int32_t tweakIndexCount(TweakTarget target) {
    switch (target) {
        case TweakTarget::HudElement: return pribludaElementCount();
        case TweakTarget::Mirror: return mirrorConfigGlassCount();
        case TweakTarget::HudPanel: return 1;
        case TweakTarget::Camera: return kCameraDirections;
        default: return 0;
    }
}

const char* tweakIndexName(TweakTarget target, int32_t index) {
    if (target == TweakTarget::HudElement)
        return pribludaElementName(static_cast<int>(index));
    if (target == TweakTarget::Mirror) return mirrorConfigGlassName(static_cast<int>(index));
    if (target == TweakTarget::Camera) return cameraConfigDirectionName(static_cast<int>(index));
    return tweakTargetName(target);
}

int32_t tweakSelected(TweakTarget target) {
    if (target == TweakTarget::HudElement) return pribludaElementSelected();
    if (target == TweakTarget::Mirror) return mirrorConfigSelected();
    if (target == TweakTarget::HudPanel) return 0;
    if (target == TweakTarget::Camera) return cameraConfigSelected();
    return -1;
}

bool tweakIndexUsable(TweakTarget target, int32_t index) {
    if (target == TweakTarget::HudElement)
        return pribludaElementUsable(static_cast<int>(index));
    if (target == TweakTarget::Mirror) return index >= 0 && index < mirrorConfigGlassCount();
    if (target == TweakTarget::Camera) return index >= 0 && index < kCameraDirections;
    return index == 0 && tweakIndexCount(target) == 1;
}

const TweakBinding* tweakDefaultBindings(TweakTarget target, int32_t& count) {
    switch (target) {
        case TweakTarget::Mirror:
            count = static_cast<int32_t>(sizeof(kMirrorBindings) / sizeof(kMirrorBindings[0]));
            return kMirrorBindings;
        case TweakTarget::HudElement:
            if (g_options.vrHudPlacementMode) {
                count = static_cast<int32_t>(sizeof(kWidgetBindings) / sizeof(kWidgetBindings[0]));
                return kWidgetBindings;
            }
            count = static_cast<int32_t>(sizeof(kHudElementBindings) /
                                         sizeof(kHudElementBindings[0]));
            return kHudElementBindings;
        case TweakTarget::HudPanel:
            count = static_cast<int32_t>(sizeof(kHudPanelBindings) /
                                         sizeof(kHudPanelBindings[0]));
            return kHudPanelBindings;
        case TweakTarget::Camera:
            count = static_cast<int32_t>(sizeof(kCameraBindings) / sizeof(kCameraBindings[0]));
            return kCameraBindings;
        default:
            count = 0;
            return nullptr;
    }
}

}  // namespace gplvr
