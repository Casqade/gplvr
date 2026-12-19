#pragma once

// The player car's damage, live: a table that heats a row red when a part gets worse and green
// when it gets better, on the Pribluda panel in the headset and on the frame in flat mode; and the
// same damage made editable from the VR menu's "Car damage" page.
//
// WHAT IT READS. GPL keeps all of a car's damage in one 16-byte bit-packed record at car+0x43C
// (gpl_carDamageRecord), written by stock code on the sim thread. GEM+ does not move or
// reinterpret it for the human player. Report 114 (docs/audit-2026-09-18) names every field, from
// GPL's own retirement words, and says what each one does to the car.
//
// HOW IT FINDS IT. Five functions are checked byte for byte (CodeProbe.h), and the addresses they
// name are read out of their own operands: gpl_carLiveGet gives the live car array (and, by its
// shape, the 1544 stride), gpl_carDamageRecord the record's offset, gpl_playerCarIndexGet the
// player's index, gpl_damageModelSelect the damage-model scale and gpl_pitCrewBusy the pit crew's
// state. Fourteen accessors are compared too, because they are where the bit layout comes from. Any
// mismatch logs what it found and the module stays off: no table, no editing.
//
// WHAT AN EDIT DOES. A field or a flag is written to the record. Engine damage, electrics and the
// three leaks are read back by the sim every tick and act at once, and a tyre at 3 is a wheel that
// is off. The suspension level, brakes, fuel system and the clutch, radiator and gearbox flags are
// read by the pit crew and the retirement word alone. The bends behind a suspension level -- toe,
// camber, spring, damper -- are edited on their own, through DamagePhysics.h.
//
// WHERE AN EDIT HAPPENS. On the sim thread, between two steps. The menu runs on the render thread
// and only leaves the value; damageSimTick applies it from the bgSleep hook, within a tick. Until
// then damageItemValue answers with the value that is on its way.

#include "GlInterop.h"

namespace gplvr {

// The record's fields, in the order the table shows them.
enum DamageField {
    kDamageEngine = 0,
    kDamageOilLeak,
    kDamageCoolantLeak,
    kDamageFuelLeak,
    kDamageElectrics,
    kDamageFuelSystem,
    kDamageTyre,                            // +0..3: LF RF LR RR
    kDamageSuspension = kDamageTyre + 4,    // +0..3
    kDamageBrakes = kDamageSuspension + 4,  // +0..3
    kDamageBody = kDamageBrakes + 4,        // +0..3
    kDamageFieldCount = kDamageBody + 4,
};

// The record's flags.
enum DamageFlag {
    kFlagFire = 0,
    kFlagOutOfFuel,
    kFlagClutch,
    kFlagRadiator,
    kFlagGearbox,
    kFlagCount,
};

// Once a frame, from the present hook on the render thread, before pribludaDrawHud: resolves on
// first use, reads the player's record and updates the heat. Cheap when nothing changed.
void damageOverlaySample();

// From the bgSleep hook (TaskRate.cpp), on the sim thread: apply the edits that are waiting.
void damageSimTick();

// Flat mode: draw the table onto the finished frame, before the game presents, with the game's
// GL context current. Placed and sized by flatDamageOverlayX, Y and Size. Inert in VR, with
// flatDamageOverlay off, and outside the driving screen.
void damageOverlayDrawFlat();

// The table on the Pribluda panel, top-left corner at (x, y) texels from the panel's top-left, in
// a font of `fontPixels`. The caller has the panel bound and its GL state saved; this sets its own
// viewport and ortho. Reports the size it drew, which is what the layout mode outlines. False when
// there is nothing to show (no record, not driving).
bool damageOverlayDrawPanel(const GlFunctions& gl, int panelWidth, int panelHeight, int x, int y,
                            int fontPixels, float backdropOpacity, bool full, int& width, int& height);

// -- the editor ---------------------------------------------------------------------------------
//
// One list of everything the VR menu's page can change, whichever module writes it: the record's
// fields (a DamageField is its own index here), the suspension bends and the record's flags.
enum DamageItem {
    kItemToe = kDamageFieldCount,  // +0..1: LF RF, degrees from the garage setup
    kItemCamber = kItemToe + 2,    // +0..3, degrees from the garage setup
    kItemSpring = kItemCamber + 4,  // +0..3, 0 as set up to 1 broken
    kItemDamper = kItemSpring + 4,  // +0..3, 0 as set up to 0.95
    kItemFlag = kItemDamper + 4,    // + DamageFlag
    kItemCount = kItemFlag + kFlagCount,
};

struct DamageItemRange {
    float low = 0.0f;
    float high = 0.0f;
    // What a drag snaps to, and for an item that does not sweep, one push of the stick.
    float step = 1.0f;
    // A held stick moves it smoothly: the bends and the engine's 63 steps.
    bool  sweeps = false;
    bool  toggle = false;
};

// Null while the record can be read and written: resolved, on the driving screen, the record
// belongs to the player's car, and the game is offline. In multiplayer every client simulates its
// own car and the others take what it sends, so an edit there would reach the race. Otherwise the
// sentence the menu says.
const char* damageEditRefusal();
bool damageEditAvailable();

// Zero is the healthy value of every item.
bool damageItemRange(int item, DamageItemRange& range);
bool damageItemValue(int item, float& value);
void damageItemText(int item, char* out, size_t size);
// Why the item cannot be changed now, or null when it can.
const char* damageItemRefusal(int item);
// Ask for `value`, clamped to the item's range. False when it is already that or the edit was
// refused (damageItemRefusal says why).
bool damageItemSet(int item, float value);
// A held stick: move by `amount`, a fraction of a step at a time. A whole-number item accumulates
// it, and its first poll of a push steps one whole level at once, so a flick always moves it.
bool damageItemSweep(int item, float amount);
// Everything back to healthy, wheels included. False when nothing changed. `left` says what could
// not be repaired now, or is null.
bool damageRepairAll(const char*& left);

// The once-a-second line. False when there is nothing to say.
bool damageFormatStatus(char* out, size_t size);

}  // namespace gplvr
