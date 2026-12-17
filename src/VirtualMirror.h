#pragma once

// THE VIRTUAL MIRROR (vrVirtualMirror): one rear-view mirror of gplvr's own, up in front of the
// driver as in a road car, in place of the car's glasses. VR only.
//
// It is a flat glass fixed in the car, so it has none of what makes a car's own mirrors hard:
// no housing, no authored UVs, no orientation to find per model. Its reflection is rendered the
// way a pane is (Stereo.cpp), from each eye, so it has depth; the picture goes into a texture of
// its own; and the glass is drawn over the finished eye with no depth test.
//
// THE CAR'S OWN GLASSES SHOW THE SAME PICTURE, FLAT, as they show GPL's one rear view in mirrorMode
// -1. The first picture captured in a frame is copied over the whole of mirror.mip and both eyes
// draw the car with it, so the glasses carry one 2D image with no difference between the eyes: each
// eye's own picture belongs to where the virtual mirror hangs, and on a glass somewhere else it
// gives the reflection a wrong depth. The glasses read their parts of it through the UVs they were
// authored with. GPL renders that view 2:1, twice as tall as this mirror, so the picture is too,
// and the virtual mirror shows its middle. Its aim and zoom are the virtual mirror's.
//
// WHERE IT HANGS. MirrorAim::ahead, up and right, metres along the car's axes from the driver's
// seated eye: GPL's cockpit eye, which differs per car, plus the car's camera position
// (CameraConfig). GPL's eye also sways with the car's dynamics by a few centimetres, and a mirror
// tied to it would sway along, so the eye used is its running mean over the car.
//
// WHERE IT POINTS. Its normal halves the angle between the seated eye and straight behind the car,
// so wherever it is put it shows what is behind, and the driver's yaw and pitch turn it from
// there. It is always a true mirror: the glass that is drawn is turned with the aim.
//
// THE WIDE VIEW KEEPS ITS DEPTH. MirrorAim::fovScale s shows s times more of the world on the
// glass. A pane of the car's glass scales the whole picture, the difference between the two eyes'
// pictures with it, so everything past the glass seems nearer than about d / (1 - 1/s), twice the
// mirror's own distance d at s = 2. Here the directions are scaled and each eye's place before the
// glass is not: the horizon stays at infinity, and a car z metres behind looks s times smaller and
// s times farther, the same size at any s.
//
// Every function runs on the render thread. Positions are in car axes: X forward, Y left, Z up,
// metres.

#include "MirrorConfig.h"
#include "MirrorShared.h"

namespace gplvr {

struct VirtualMirror {
    float       eye[3];       // the seated eye it is placed and aimed from
    MirrorGlass glass;
    // The glass as it is drawn, turned by the aim, and the dark rim around it. The corners run
    // from its picture's bottom left: bottom right, top right, top left.
    float corner[4][3];
    float rim[4][3];
};

// This frame's GPL cockpit eye, for the running mean; the mean starts again at a jump.
void virtualMirrorSeat(const float eye[3]);
// Another car: its eye is somewhere else.
void virtualMirrorForgetSeat();

// The mirror for this frame, from the mean eye moved by `cameraOffset` and the car's values.
// False before the first virtualMirrorSeat, or when the aim turns the glass edge on.
bool virtualMirrorPlace(const float cameraOffset[3], const MirrorAim& aim, VirtualMirror& out);

// The reflection `eye` sees in it: mirrorGlassView's camera and plane, with the exact field above
// for the whole picture, taller than the glass. False when there is none.
bool virtualMirrorView(const VirtualMirror& mirror, const MirrorAim& aim, const float eye[3],
                       MirrorGlassView& out);

// The picture's size in pixels for an eye whose focal length is `focal` pixels: a little more
// than the glass covers in the eye, at most `maxWidth` x `maxHeight`.
void virtualMirrorPictureSize(const MirrorAim& aim, float focal, int maxWidth, int maxHeight,
                              int& width, int& height);

// GPL's mirror copy-out, taken instead of the copy into mirror.mip: the `width` x `height`
// picture at the top left of the framebuffer bound now goes into slot `slot`'s texture. Roglv2's
// queued polygons must have been flushed.
void virtualMirrorCapture(int slot, int width, int height);
// A new stereo frame: the next picture captured goes into mirror.mip.
void virtualMirrorNewFrame();
// After slot `slot` was captured: puts its picture into mirror.mip for the car's own glasses,
// unless a picture captured earlier in this frame is there, which both eyes then share. Roglv2's
// queued polygons must have been flushed: they may still sample the picture it replaces.
void virtualMirrorShowInCar(int slot);
// Whether mirror.mip holds one of the pictures.
bool virtualMirrorInCar();
// For a pass that captures none: puts slot 0's picture into mirror.mip, or slot 1's when 0 has
// none. Roglv2's queued polygons must have been flushed, as for virtualMirrorShowInCar.
void virtualMirrorKeepInCar();
// Every other bitmapDraw's destination: a write to mirror.mip replaces the picture there.
void virtualMirrorNoteWrite(int bitmap);

// Whether slot `slot` holds a picture from the last couple of seconds.
bool virtualMirrorHeld(int slot);

// Draws slot `slot`'s picture into the framebuffer bound now: `viewport` is the eye's rectangle
// in GL window pixels, the corners are VirtualMirror's in that eye's clip space.
void virtualMirrorDraw(int slot, const int viewport[4], const float corner[4][4],
                       const float rim[4][4]);

// Forgets the pictures and mirror.mip's state: the mirror was turned off, or the mode changed.
void virtualMirrorRelease();

}  // namespace gplvr
