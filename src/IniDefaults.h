#pragma once

#include "Log.h"
#include <windows.h>
#include <cstring>

namespace gplvr {
inline DWORD createIni(const char* path, const char* contents) {
    HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD length = static_cast<DWORD>(std::strlen(contents));
    DWORD written = 0;
    DWORD error = WriteFile(file, contents, length, &written, nullptr) ? 0 : GetLastError();
    CloseHandle(file);
    if (!error && written != length) error = ERROR_WRITE_FAULT;
    if (error) DeleteFileA(path);
    return error;
}

inline void ensureIni(const char* path, const char* contents) {
    if (!path[0] || GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) return;
    DWORD error = createIni(path, contents);
    if (error && error != ERROR_FILE_EXISTS)
        logf("options: could not create %s from shipped defaults (error %lu)", path, error);
}
}  // namespace gplvr
