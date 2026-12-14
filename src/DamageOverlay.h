#pragma once

// The player car's damage, live: a table that heats a row red when a part gets worse and green
// when it gets better, on the Pribluda panel in the headset and on the frame in flat mode; and the
// same record made editable from the VR menu's "Car damage" mode.
//
// WHAT IT READS. GPL keeps all of a car's damage in one 16-byte bit-packed record at car+0x43C
// (gpl_carDamageRecord), written by stock code on the sim thread. GEM+ does not move or
// reinterpret it for the human player. Report 114 (docs/audit-2026-09-18) names every field, from
// GPL's own retirement words, and says what each one does to the car.
//
// HOW IT FINDS IT. Five functions are checked byte for byte, and the addresses they name are read
// out of their own operands: gpl_carLiveGet gives the live car array (and, by its shape, the 1544
// stride), gpl_carDamageRecord the record's offset, gpl_playerCarIndexGet the player's index,
// gpl_damageModelSelect the damage-model scale and gpl_pitCrewBusy the pit crew's state. Each
// operand must also agree with rebase() of the address the IDB has. Fourteen accessors are compared
// too, because they are where the bit layout comes from. Any mismatch logs what it found and the
// module stays off: no table, no editing.
//
// WHAT AN EDIT DOES. It writes the record and nothing else. Engine damage and the three leaks are
// read back by the sim every tick and act at once; suspension, brakes, electrics and the fuel
// system are levels in the record only. A suspension level written here does not bend the toe or
// camber that a real hit would (gpl_damagePlayerSuspensionBend), and lowering it does not straighten
// them -- Reset car is still what does.

#include "GlInterop.h"

namespace gplvr {

// The editable fields, in the order the editor cycles through them and the table shows them.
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

// Once a frame, from the present hook on the render thread, before pribludaDrawHud: resolves on
// first use, reads the player's record and updates the heat. Cheap when nothing changed.
void damageOverlaySample();

// Flat mode: draw the table onto the finished frame, before the game presents, with the game's
// GL context current. Inert in VR, with flatDamageOverlay off, and outside the driving screen.
void damageOverlayDrawFlat();

// The table on the Pribluda panel, top-left corner at (x, y) texels from the panel's top-left,
// with the panel's own text size. The caller has the panel bound and its GL state saved; this
// sets its own viewport and ortho. Reports the size it drew, which is what the layout mode
// outlines. False when there is nothing to show (no record, not driving).
bool damageOverlayDrawPanel(const GlFunctions& gl, int panelWidth, int panelHeight, int x, int y,
                            int fontPixels, float backdropOpacity, int& width, int& height);

// The table on any canvas already set up top-down in pixels, in the font `slot` already points
// at. `highlight` is a DamageField to mark, or -1. For the VR menu's editor.
void damageOverlayDrawTable(const GlFunctions& gl, int slot, float left, float top,
                            int highlight, float backdropOpacity, float& width, float& height);

// -- the editor ---------------------------------------------------------------------------------

// True while the record can be read and written: resolved, on the driving screen, and the
// record belongs to the player's car.
bool damageEditAvailable();

const char* damageFieldName(int field);
int         damageFieldMax(int field);
// The value now, 0..damageFieldMax, or -1 when the record cannot be read.
int  damageFieldValue(int field);
// Why the field cannot be written now, or null when it can.
const char* damageFieldRefusal(int field);
// Write `value`, clamped to what an edit may set. False when nothing changed or the edit was
// refused (damageFieldRefusal says why).
bool damageFieldSet(int field, int value);
// A stick: `amount` levels, fractional, accumulated per field. The first poll of a push steps one
// whole level at once, so a flick always moves it.
bool damageFieldNudge(int field, float amount);
// Every field back to 0, and the flags an edit may clear. False when nothing changed.
bool damageRepairAll();

int  damageSelected();
void damageSelect(int field);
int  damageSelectStep(int step);

// Changes whenever the table would draw differently: the record, the pit crew, and while any heat
// or marker is still fading, a tick of `ticksPerSecond`. For a canvas that is rebuilt only when
// its picture changes.
unsigned damageOverlayPictureVersion(int ticksPerSecond);

// The once-a-second line. False when there is nothing to say.
bool damageFormatStatus(char* out, size_t size);

}  // namespace gplvr
