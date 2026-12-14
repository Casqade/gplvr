#pragma once

// GPL's startup memory walk, guarded and ordered.
//
// memBegin, at the top of gpl_winMain and before gpl_main, calls memTouchMemory(true) once. It
// lists every committed region between 0x400000 and 0x80000000 whose protection is exactly
// PAGE_READONLY or PAGE_READWRITE (gpl_memSumCommittedRw, up to 512 of them), then reads one byte
// of every page in them. A region another thread unmaps, frees or re-protects between the list
// and the read faults at 0x4D8EE6, and the game dies before its first window.
//
// gplvr-load loads gplvr.dll on the game's thread right before gpl_winMain, so the install
// thread's first work -- the presenter launch, a CreateProcessW -- runs during that walk. Two
// things follow:
//
//  - The walk's only call site is redirected to a wrapper that runs it with access violations
//    caught. A fault is logged with the address, the region it was in when the walk started
//    (type and mapped file) and what it is now, and the walk runs again on a fresh list.
//  - The install thread starts nothing until the walk has finished (memoryWalkWait).
//
// Installed in flat mode as well as VR: anything else in the process can race the walk too.

#include <windows.h>

namespace gplvr {

// From DllMain, before the install thread exists and before the game's entry point.
// Logs what it found and what it did either way; when it does not install, nothing waits.
void memoryWalkGuardInstall();

// True once the walk has finished, or when the guard is not installed so there is nothing to
// wait for. Waits up to `milliseconds` (INFINITE allowed) for it otherwise.
bool memoryWalkWait(DWORD milliseconds);

// The game's thread has reached `where`, which is long after memBegin. If the walk has not been
// seen by then, gplvr was loaded after it ran: logs that and releases every waiter.
void memoryWalkRelease(const char* where);

}  // namespace gplvr
