#pragma once

// What a suspension hit really does to the player's car, readable and editable: the bent toe and
// camber, the broken spring and the weak damper of each corner, and fitting a lost wheel back.
//
// None of this is in the damage record (DamageOverlay.h), which only keeps a level per corner.
// GPL's hit (gpl_damagePlayerSuspensionBend) picks one of the four at random and writes the
// player's own physics variables, and gpl_physCarSetup puts all of them back from the garage setup
// whenever the car is placed. Report 114 has the functions and the addresses.
//
// A BEND IS SHOWN AGAINST THE GARAGE SETUP. Zero is the value gpl_physCarSetup would write, worked
// out from the same setup object with the same arithmetic. That arithmetic is checked against an
// undamaged car before anything is offered: until every corner of a car with no suspension damage
// reads zero, reading and editing are refused and the log says which value disagreed.
//
// EVERY WRITE HAPPENS ON THE SIM THREAD. The render thread leaves the value here, and
// damagePhysicsSimTick applies it between two steps of the sim (damageSimTick, DamageOverlay.h).
// The tyre reset behind a wheel refit runs a piece of the tyre model with globals of its own, so it
// must not run beside a step.

#include <cstdint>

namespace gplvr {

// Wheel order everywhere: LF RF LR RR. GPL reads the toe variable of the front wheels alone once
// the car is set up, so only those have one here.
enum DamageBend {
    kBendToe = 0,                  // +0..1, degrees from the setup
    kBendCamber = kBendToe + 2,    // +0..3, degrees from the setup
    kBendSpring = kBendCamber + 4,  // +0..3, 0 as set up, 1 broken
    kBendDamper = kBendSpring + 4,  // +0..3, 0 as set up, 0.95 the weakest GPL makes one
    kBendCount = kBendDamper + 4,
};

// Once a frame on the render thread while the player's record is readable, with the player's live
// car and whether all four suspension levels are zero. Resolves on first use and checks the setup
// arithmetic until it has held once.
void damagePhysicsSample(uintptr_t car, bool suspensionUndamaged);

// Null when the bends can be read and written, else why not.
const char* damageBendRefusal();
// Live physics only, for the overlay.
bool damageBendActual(int bend, float& value);
// The value now, or the one waiting for the sim thread. False when it cannot be read.
bool damageBendRead(int bend, float& value);
void damageBendWrite(int bend, float value);

// Null when a lost wheel can be fitted now, else why not. The car has to be standing, at the speed
// GPL's pit crew asks for: the tyre comes back where the hub is, which is on the ground.
const char* damageRefitRefusal();
// On the sim thread only: gpl_tyreReset, which the pit crew calls right before it clears the
// wheel's state in the record (gpl_pitCrewWheelStep). False when the wheel cannot be fitted.
bool damageNewTyre(int wheel);

// On the sim thread: apply the bends that are waiting.
void damagePhysicsSimTick();

// How many bends the sim thread has applied and dropped since the last call.
void damagePhysicsCounts(unsigned& applied, unsigned& dropped);

}  // namespace gplvr
