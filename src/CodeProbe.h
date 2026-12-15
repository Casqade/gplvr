#pragma once

// A piece of gplc67 code checked byte for byte at its IDB address, and an imm32 read out of it.
//
// Code does not move between the known links of GPL 1.2.0.2 (DataRebase.h); the globals it names
// do. So a global's address is taken from the operand of a function that uses it, and must also
// agree with rebase() of the address the IDB has. A probe with no operand checks a layout: the
// shift, mask or displacement that says where a field is.

#include <cstddef>
#include <cstdint>

namespace gplvr {

struct CodeProbe {
    uintptr_t   at;
    const char* name;
    // The bytes as IDA shows them, `??` for a byte that may differ between links.
    const char* bytes;
    // Where the imm32 sits in them, or -1 for a layout check that reads nothing.
    int         operand;
    // The IDB's address for what the operand names: rebase() of it must agree. 0 for an operand
    // that is a plain number, which is then compared with `expected`.
    uintptr_t   reference;
    uintptr_t   expected;
};

// True when the bytes match and the operand, if there is one, is what it has to be; `value` then
// holds it. False with `why` filled with what was found instead.
bool codeProbeRead(const CodeProbe& probe, uintptr_t& value, char* why, size_t whySize);

}  // namespace gplvr
