#pragma once

// WHICH TEAM A DRIVER'S CAR IS, AND WHERE ITS MODEL RECORD LIVES: the index that names its model,
// its mirror glasses and its sections in gplvr_mirrors.ini and gplvr_camera.ini, and the 360-byte
// team model record (record+0 the Obj3d, +152 the bound cockpit node) the mirror walk reads.
//
// Executables come in two LAYERS, told apart by how gpl_carRecordDraw (0x486E50) asks for a car's
// model -- its first instructions are `mov eax, [edi+<field>]; push eax; call <lookup>`:
//
//   GEM's team-model layer (gplc67 and every GEM mod set but rx; field 0x20, the driver index):
//     the lookup is the mod layer's own function, which moves between mod generations (gplc67
//     0x985B61, 69x 0x984C2D, gt 0x985612), and so do the 360-byte records (gplc67 0x01784AA0,
//     69x 0x01488A20, gt 0x0177DCE8). Their base is read out of the lookup's `imul eax, eax, 168h;
//     add eax, <base>`, in the lookup itself (69x) or in the record function its second call
//     reaches (gplc67, gt); the count is the layer's own `cmp eax, [<count>]` there when it has
//     one (gplc67, gt), else 50. A driver's team is
//       1. gpl_driverGetTeamIndex (gplc67 0x985AA6) when it holds the 18 bytes studied, or else
//       2. the lookup asked as GPL's draw asks it, and the record it returns turned back into its
//          index -- the model GPL draws, so a layer folding high indices onto team 0 (gplc67 clamps
//          at 7) answers 0 there.
//   Stock GPL's layer (the rx mod's gplcrx.exe; field 0x2C, the car's team as gpl_carLatchRenderRecord
//     latched it from gpl_driverDataOf): the lookup is stock 0x4064A0, `return base + 360 * team`,
//     and `base` is read out of its own `lea` (0x5A0F30 on the US link). A driver's team is
//     gpl_driverDataOf (0x4A5A30), the value GPL latches into the record. Seven records.
//
// Decided once, on the first ask, and logged with what was found.

#include <cstdint>

namespace gplvr {

// The team of `driver` (a driver slot, 0..31, whose record is present), or -1 with `why`, a
// string literal, when it cannot be told.
int carTeamOfDriver(int driver, const char*& why);

// The team model lookup gpl_carRecordDraw calls and the offset of the render-record field it
// passes it (0x20 or 0x2C); false with `why` when the draw is neither layer's.
bool carTeamModelLookup(uintptr_t& lookup, int& recordField, const char*& why);

// The team model record of `team`, or 0 when the team is out of this image's records or the
// records are not known.
uintptr_t carTeamRecord(int team);

// The team whose record `record` is -- an exact 360-byte step into this image's records -- or -1.
int carTeamOfRecord(uintptr_t record);

}  // namespace gplvr
