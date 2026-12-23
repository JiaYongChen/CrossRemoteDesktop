#pragma once

#include <cwchar>
#include <memory>
#include <string>
#include <string_view>

#include <windows.h>
#include <shlobj.h>

#include "Diagnostics.h"

// Read-only checks for the installation dialog. The elevated action independently
// validates the selected path and creates the protected directories.
namespace InstallPath {
using std::wstring;
using std::wstring_view;

enum class Scope { Volume, Ancestor, Install };

struct Issue {
    wstring_view reason;
    wstring path;
    DWORD code{};
    explicit operator bool() const { return !reason.empty(); }
};

inline bool same(wstring_view left, wstring_view right)
{
    return left.size() == right.size() &&
        CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
                             right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

inline bool validPath(wstring_view path)
{
    if (path.size() < 4 || path.size() > 200 || !InstallerDiagnostics::validPath(path)) return false;
    path.remove_prefix(3);
    for (;;) {
        const auto slash = path.find(L'\\');
        const auto part = path.substr(0, slash);
        auto stem = part.substr(0, part.find(L'.'));
        while (stem.ends_with(L' ')) stem.remove_suffix(1);
        for (const auto reserved : {L"CON", L"CONIN$", L"CONOUT$", L"PRN", L"AUX", L"NUL"})
            if (same(stem, reserved)) return false;
        if (stem.size() == 4 && (same(stem.substr(0, 3), L"COM") || same(stem.substr(0, 3), L"LPT"))
            && std::wcschr(L"123456789\u00b9\u00b2\u00b3", stem[3])) return false;
        if (slash == wstring_view::npos) return true;
        path.remove_prefix(slash + 1);
    }
}

inline wstring knownFolder(int id)
{
    wchar_t path[MAX_PATH]{};
    return SHGetFolderPathW(nullptr, id | CSIDL_FLAG_DONT_VERIFY, nullptr, SHGFP_TYPE_CURRENT, path)
        == S_OK ? path : L"";
}

inline bool contains(wstring_view parent, wstring_view child)
{
    return !parent.empty() && same(parent, child.substr(0, parent.size()))
        && (child.size() == parent.size() || child[parent.size()] == L'\\');
}

inline bool overlaps(wstring_view first, wstring_view second)
{
    return contains(first, second) || contains(second, first);
}

inline wstring serviceRoot()
{
    const auto programs = knownFolder(CSIDL_PROGRAM_FILES);
    return programs.empty() ? wstring{} : programs + L"\\UltraDesktop-Service";
}

inline Issue checkLocation(const wstring& path)
{
    const auto programs = knownFolder(CSIDL_PROGRAM_FILES);
    const auto service = serviceRoot();
    if (service.empty()) return {L"INSPECT_DIRECTORY", path};
    if (same(path, programs) || same(path, knownFolder(CSIDL_PROGRAM_FILESX86)))
        return {L"DEDICATED_PATH", path};
    for (const auto& reserved : {service, programs + L"\\UltraDesktop Unattended",
                                programs + L"\\UltraDesktop Development"}) {
        if (overlaps(path, reserved)) return {L"PROTECTED_PATH", reserved};
    }
    const auto windows = knownFolder(CSIDL_WINDOWS);
    wchar_t temp[MAX_PATH]{};
    const auto length = GetTempPathW(MAX_PATH, temp);
    for (const auto& folder : {windows, knownFolder(CSIDL_COMMON_APPDATA), knownFolder(CSIDL_PROFILE),
             windows.substr(0, 3) + L"Users", length && length < MAX_PATH ? wstring(temp) : wstring{}}) {
        wstring_view prefix(folder);
        if (prefix.ends_with(L'\\')) prefix.remove_suffix(1);
        if (contains(prefix, path)) return {L"PROTECTED_PATH", wstring(prefix)};
    }
    return {};
}

inline bool volumeRoot(wstring_view name)
{
    constexpr wstring_view prefix = L"\\\\?\\Volume{";
    if (!name.starts_with(prefix) || name.size() != prefix.size() + 38 ||
        !name.ends_with(L"}\\")) return false;
    const auto id = name.substr(prefix.size(), 36);
    for (size_t i = 0; i < id.size(); ++i) {
        const bool hyphen = i == 8 || i == 13 || i == 18 || i == 23;
        if (hyphen ? id[i] != L'-' : !std::wcschr(L"0123456789abcdefABCDEF", id[i])) return false;
    }
    return true;
}

inline Issue inspectionError(const wstring& path, DWORD code)
{
    return {code == ERROR_ACCESS_DENIED ? L"ACCESS_DENIED" : L"INSPECT_DIRECTORY", path, code};
}

inline Issue inspectContents(const wstring& path)
{
    WIN32_FIND_DATAW file{};
    const auto search = FindFirstFileW((path + L"\\*").c_str(), &file);
    if (search == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND ? Issue{} : inspectionError(path, error);
    }
    std::unique_ptr<void, decltype(&FindClose)> close(search, FindClose);
    do {
        const wstring_view name(file.cFileName);
        if (name == L"." || name == L"..") continue;
        if (file.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return {L"REPARSE_POINT", path};
        // Allow retained data after uninstall. Only the elevated action can
        // verify its storage and ownership. Do not enumerate personal files.
        if (!same(name, L"Data") || !(file.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            return {L"FOREIGN_DIRECTORY", path};
    } while (FindNextFileW(search, &file));
    const auto error = GetLastError();
    return error == ERROR_NO_MORE_FILES ? Issue{} : inspectionError(path, error);
}

inline Issue inspect(const wstring& path, Scope scope, bool newOnly)
{
    // The desktop path dialog only needs attributes and the resolved path.
    // Inspecting an existing directory must not require reading its ACL.
    const auto handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        if (scope != Scope::Volume && (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND))
            return {L"MISSING_DIRECTORY", path, error};
        return inspectionError(path, error);
    }
    std::unique_ptr<void, decltype(&CloseHandle)> close(handle, CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info)) return inspectionError(path, GetLastError());
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return {L"REPARSE_POINT", path};
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return {L"NOT_DIRECTORY", path};
    // Reject drive substitutions and 8.3 aliases of protected directories.
    wchar_t resolved[512]{};
    const auto size = GetFinalPathNameByHandleW(handle, resolved, 512, VOLUME_NAME_GUID);
    if (!size) return inspectionError(path, GetLastError());
    if (size >= 512) return {L"PATH_ALIAS", path};
    if (scope == Scope::Volume) {
        if (!volumeRoot(resolved)) return {L"NOT_VOLUME_ROOT", path};
        wchar_t fs[MAX_PATH]{};
        if (!GetVolumeInformationW(path.c_str(), nullptr, 0, nullptr, nullptr, nullptr, fs, MAX_PATH))
            return inspectionError(path, GetLastError());
        if (!same(fs, L"NTFS") && !same(fs, L"ReFS")) return {L"UNSUPPORTED_DRIVE", path};
    } else {
        const wstring_view full(resolved, size);
        const auto separator = full.find(L"}\\");
        if (separator == full.npos || !volumeRoot(full.substr(0, separator + 2))
            || !same(full.substr(separator + 2), wstring_view(path).substr(3)))
            return {L"PATH_ALIAS", path};
    }
    if (scope != Scope::Install) return {};
    if (newOnly) return {L"FOREIGN_DIRECTORY", path};
    return inspectContents(path);
}

template<class Probe>
Issue walk(const wstring& path, Probe probe)
{
    if (auto issue = probe(path.substr(0, 3), Scope::Volume)) return issue;
    size_t offset = 3;
    for (;;) {
        const auto slash = path.find(L'\\', offset);
        const auto scope = slash == wstring::npos ? Scope::Install : Scope::Ancestor;
        auto issue = probe(path.substr(0, slash), scope);
        if (issue.reason == L"MISSING_DIRECTORY") return {};
        if (issue || scope == Scope::Install) return issue;
        offset = slash + 1;
    }
}

inline Issue check(const wstring& path, bool newOnly = false)
{
    if (!validPath(path)) return {L"INVALID_PATH", {}, ERROR_INVALID_NAME};
    if (auto issue = checkLocation(path)) return issue;
    const auto root = path.substr(0, 3);
    if (GetDriveTypeW(root.c_str()) != DRIVE_FIXED) return {L"UNSUPPORTED_DRIVE", root};
    return walk(path, [newOnly](const wstring& part, Scope scope) {
        return inspect(part, scope, newOnly);
    });
}

inline wstring alternative(const wstring& path)
{
    if (validPath(path) || (path.size() == 3 && InstallerDiagnostics::validPath(path))) {
        const auto local = path.substr(0, 3) + L"UltraDesktop";
        if (!same(path, local) && !check(local, true)) return local;
    }
    const auto standard = knownFolder(CSIDL_PROGRAM_FILES) + L"\\UltraDesktop";
    return !same(path, standard) && !check(standard) ? standard : wstring{};
}
} // namespace InstallPath
