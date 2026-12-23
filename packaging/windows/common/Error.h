#pragma once

#include <string>

#include <windows.h>

namespace Native {
struct Error {
    DWORD code;
    std::wstring message;
};
} // namespace Native
