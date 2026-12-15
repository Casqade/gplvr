#include "CodeProbe.h"

#include "DataRebase.h"

#include <windows.h>

#include <cstdio>
#include <cstring>

namespace gplvr {
namespace {

constexpr uintptr_t kImageBase = 0x00400000;
constexpr size_t    kMaxBytes = 64;

bool imageRange(uintptr_t at, size_t length) {
    auto base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    if (base != kImageBase) return false;
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    uintptr_t end = base + nt->OptionalHeader.SizeOfImage;
    return at >= base && at + length <= end;
}

int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

}  // namespace

bool codeProbeRead(const CodeProbe& probe, uintptr_t& value, char* why, size_t whySize) {
    unsigned char expected[kMaxBytes];
    bool          wild[kMaxBytes];
    size_t        length = 0;
    value = 0;
    for (const char* p = probe.bytes; *p;) {
        while (*p == ' ') ++p;
        if (!p[0] || !p[1]) break;
        bool any = p[0] == '?' && p[1] == '?';
        int  high = any ? 0 : hexDigit(p[0]);
        int  low = any ? 0 : hexDigit(p[1]);
        if (length >= kMaxBytes || high < 0 || low < 0) {
            _snprintf_s(why, whySize, _TRUNCATE, "%s: gplvr's own pattern does not parse",
                        probe.name);
            return false;
        }
        wild[length] = any;
        expected[length++] = static_cast<unsigned char>(high * 16 + low);
        p += 2;
    }
    if (!imageRange(probe.at, length)) {
        _snprintf_s(why, whySize, _TRUNCATE, "%s at 0x%08X is outside the image (base not 0x%08X)",
                    probe.name, static_cast<unsigned>(probe.at), static_cast<unsigned>(kImageBase));
        return false;
    }

    const auto* code = reinterpret_cast<const unsigned char*>(probe.at);
    for (size_t i = 0; i < length; ++i) {
        if (wild[i] || code[i] == expected[i]) continue;
        char   found[kMaxBytes * 3 + 1] = {};
        size_t used = 0;
        for (size_t j = 0; j < length; ++j) {
            _snprintf_s(found + used, sizeof(found) - used, _TRUNCATE, "%02X ", code[j]);
            used += 3;
        }
        _snprintf_s(why, whySize, _TRUNCATE, "%s at 0x%08X reads %s(expected %s)", probe.name,
                    static_cast<unsigned>(probe.at), found, probe.bytes);
        return false;
    }
    if (probe.operand < 0) return true;

    uint32_t operand = 0;
    std::memcpy(&operand, code + probe.operand, sizeof(operand));
    if (probe.reference) {
        uintptr_t rebased = rebase(probe.reference);
        if (operand != rebased) {
            _snprintf_s(why, whySize, _TRUNCATE,
                        "%s names 0x%08X, and rebase(0x%08X) is 0x%08X (deltas %s); the two must "
                        "agree",
                        probe.name, operand, static_cast<unsigned>(probe.reference),
                        static_cast<unsigned>(rebased), rebaseSummary());
            return false;
        }
    } else if (operand != probe.expected) {
        _snprintf_s(why, whySize, _TRUNCATE, "%s holds 0x%X where the IDB has 0x%X", probe.name,
                    operand, static_cast<unsigned>(probe.expected));
        return false;
    }
    value = operand;
    return true;
}

}  // namespace gplvr
