#pragma once

// gpl2020demo.exe's mod layer points gpl_carRecordDraw's pose call at a wrapper in its own code
// section (0x989140 there, report 105 section 4.19): it stores one float of the mod's data into
// R+248, the last dial gpl_carModelPoseDials turns, then calls gpl_carModelPoseFromRecord(I, R)
// with its own two arguments, cdecl. Called in place of the stock function it poses a car as
// GPL's draw does. CarWalk.cpp recognises it here.
//
// Other GEM mod sets ship wrappers of their own that compute that dial instead (2026-11-30 audit):
// caterham and scx (78B.xml, 0x988700) set it to the car's speed from its velocity; gt (29.xml,
// 0x98458D) does the same around the call and puts the old value back after it. They are accepted
// BY SHAPE: the prologue that takes R into esi, exactly one call, and that call the stock pose
// function with the wrapper's own two arguments, then `pop esi; pop ebp; ret`. CarWalk calls
// whatever GPL's draw calls, with the same arguments, so the wrapper's body is the mod's business.

#include <cstdint>

namespace gplvr {

// True when `target`, the function gpl_carRecordDraw's pose call reaches, is a wrapper of
// `poseFunction` (see above). `data` is the known wrapper's data global, or 0 for a wrapper
// accepted by shape; `shape` names which. False with `why` set otherwise.
bool carPoseWrapperAccepted(uintptr_t target, uintptr_t poseFunction, uintptr_t& data,
                            const char*& shape, const char*& why);

}  // namespace gplvr
