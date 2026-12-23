#pragma once

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>

#include "installer/InstallPath.h"

namespace Native::Profile {
namespace Detail {
using std::wstring;
using std::wstring_view;
using File = std::unique_ptr<void, decltype(&CloseHandle)>;

inline wstring currentUser()
{
    HANDLE raw{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) return {};
    File token(raw, CloseHandle);
    alignas(TOKEN_USER) BYTE buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    DWORD count{};
    if (!GetTokenInformation(raw, TokenUser, buffer, sizeof(buffer), &count)) return {};
    const auto sid = reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid;
    if (!IsValidSid(sid) || *GetSidSubAuthorityCount(sid) != 5) return {};
    LPWSTR text{};
    if (!ConvertSidToStringSidW(sid, &text)) return {};
    const std::unique_ptr<void, decltype(&LocalFree)> release(text, LocalFree);
    const wstring account(text);
    if (!account.starts_with(L"S-1-5-21-") && !account.starts_with(L"S-1-12-1-")) return {};
    return account;
}

inline bool matchesRunValue(wstring_view command, const wstring& app)
{
    if (command.size() >= 2 && command.front() == L'"' && command.back() == L'"') {
        command.remove_prefix(1);
        command.remove_suffix(1);
    }
    return InstallPath::same(command, app + L"\\UltraDesktop.exe");
}

inline bool removeStartup(const wstring& app)
{
    HKEY key{};
    const auto status = RegOpenKeyExW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &key);
    if (status == ERROR_FILE_NOT_FOUND) return true;
    if (status != ERROR_SUCCESS) return false;
    const std::unique_ptr<HKEY__, decltype(&RegCloseKey)> close(key, RegCloseKey);
    constexpr auto name = L"CrossRemoteDesktop";
    WCHAR value[MAX_PATH]{};
    DWORD type{}, bytes = sizeof(value);
    const auto read = RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(value), &bytes);
    // A valid desktop root has at most 200 characters. Longer commands,
    // switches, other value types and embedded NULs never belong to us.
    if (read == ERROR_FILE_NOT_FOUND || read == ERROR_MORE_DATA) return true;
    if (read != ERROR_SUCCESS) return false;
    if (type != REG_SZ || !bytes || bytes % sizeof(WCHAR)) return true;
    const auto count = bytes / sizeof(WCHAR) - 1;
    if (value[count] || !matchesRunValue({value, count}, app)) return true;
    const auto removed = RegDeleteValueW(key, name);
    return removed == ERROR_SUCCESS || removed == ERROR_FILE_NOT_FOUND;
}

inline bool knownFile(wstring_view name, bool logs)
{
    using InstallPath::same;
    if (logs) return same(name, L"service-update.log") || same(name, L"service-update.log.1")
                     || same(name, L"UltraDesktop.log");
    for (const auto exact : {L"config.json", L"identity.bin", L"access-code.bin",
                             L"user-migration.done", L"profile-migration-v2.done"}) {
        if (same(name, exact)) return true;
    }
    const auto hex = [](wstring_view text) {
        return text.find_first_not_of(L"0123456789abcdefABCDEF") == text.npos;
    };
    if (name.size() == 68 && same(name.substr(64), L".pin")) return hex(name.substr(0, 64));
    constexpr wstring_view prefix = L"config.before-import-";
    if (name.size() != prefix.size() + 31 || !same(name.substr(0, prefix.size()), prefix)) return false;
    name.remove_prefix(prefix.size());
    return name[8] == L'-' && name[15] == L'-' && same(name.substr(26), L".json")
        && name.substr(0, 8).find_first_not_of(L"0123456789") == name.npos
        && name.substr(9, 6).find_first_not_of(L"0123456789") == name.npos
        && hex(name.substr(16, 10));
}

inline bool ownedBy(HANDLE object, PSID user)
{
    PSID owner{};
    PSECURITY_DESCRIPTOR descriptor{};
    const auto result = GetSecurityInfo(object, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
                                        &owner, nullptr, nullptr, nullptr, &descriptor);
    const std::unique_ptr<void, decltype(&LocalFree)> release(descriptor, LocalFree);
    return result == ERROR_SUCCESS && owner && EqualSid(owner, user);
}

// Pin every ancestor before descending. Delete only objects opened as the
// current account, via the same handle used for ownership and link checks.
inline File pin(const wstring& path, bool folder, PSID user, bool& absent)
{
    const DWORD access = FILE_READ_ATTRIBUTES | (folder ? FILE_LIST_DIRECTORY : 0)
        | (user ? READ_CONTROL | DELETE : 0);
    const auto raw = CreateFileW(path.c_str(), access, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    const auto error = GetLastError();
    absent = raw == INVALID_HANDLE_VALUE && (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND);
    File file(raw == INVALID_HANDLE_VALUE ? nullptr : raw, CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!file || GetFileType(raw) != FILE_TYPE_DISK || !GetFileInformationByHandle(raw, &info)
        || bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != folder
        || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        || (!folder && info.nNumberOfLinks != 1) || (user && !ownedBy(raw, user))) file.reset();
    return file;
}

inline bool removeItem(HANDLE item)
{
    FILE_DISPOSITION_INFO disposition{TRUE};
    return SetFileInformationByHandle(item, FileDispositionInfo, &disposition, sizeof(disposition)) != FALSE;
}

// Unknown entries always stay. Windows will also reject deletion if a new
// entry arrives between enumeration and the empty-directory disposition.
inline bool cleanFolder(const wstring& path, PSID user, bool purge, bool logs = false)
{
    bool absent{};
    const auto folder = pin(path, true, user, absent);
    if (!folder) return absent;
    bool ok = true;
    WIN32_FIND_DATAW data{};
    const auto raw = FindFirstFileW((path + L"\\*").c_str(), &data);
    if (raw != INVALID_HANDLE_VALUE) {
        const std::unique_ptr<void, decltype(&FindClose)> search(raw, FindClose);
        do {
            const wstring_view name(data.cFileName);
            if (name == L"." || name == L"..") continue;
            if (!purge) return true;
            if (!logs && InstallPath::same(name, L"logs")) {
                if (!cleanFolder(path + L"\\" + data.cFileName, user, true, true)) ok = false;
            } else if (knownFile(name, logs)) {
                const auto item = pin(path + L"\\" + data.cFileName, false, user, absent);
                if (item ? !removeItem(item.get()) : !absent) ok = false;
            }
        } while (FindNextFileW(raw, &data));
        if (GetLastError() != ERROR_NO_MORE_FILES) return false;
    } else if (GetLastError() != ERROR_FILE_NOT_FOUND) return false;
    if (!ok) return false;
    return removeItem(folder.get()) || GetLastError() == ERROR_DIR_NOT_EMPTY;
}

inline bool cleanTree(const wstring& path, PSID user, bool purge)
{
    if (!user || !InstallerDiagnostics::validPath(path) || path.size() <= 3
        || GetDriveTypeW(path.substr(0, 3).c_str()) != DRIVE_FIXED) return false;
    std::vector<File> held;
    for (size_t end = 3; end != path.npos; end = path.find(L'\\', end + 1)) {
        bool absent{};
        auto folder = pin(path.substr(0, end), true, nullptr, absent);
        if (!folder) return absent;
        if (end == 3) {
            wchar_t resolved[128]{};
            const auto size = GetFinalPathNameByHandleW(folder.get(), resolved, 128, VOLUME_NAME_GUID);
            if (!size || size >= 128 || !InstallPath::volumeRoot(resolved)) return false;
        }
        held.push_back(std::move(folder));
    }
    return cleanFolder(path, user, purge);
}

inline bool cleanProfiles(const wstring& local, const wstring& app, const wstring& account, bool purge)
{
    PSID user{};
    if (!ConvertStringSidToSidW(account.c_str(), &user)) return false;
    const std::unique_ptr<void, decltype(&LocalFree)> release(user, LocalFree);
    const bool current = !local.empty() && cleanTree(local + L"\\UltraDesktop", user, purge);
    const bool legacy = !purge || cleanTree(app + L"\\Data\\users\\" + account, user, true);
    return current && legacy;
}
} // namespace Detail

// Called in the initiating user's process only after uninstall commits.
inline bool cleanup(const std::wstring& appRoot, bool purge)
{
    if (!InstallPath::validPath(appRoot) || InstallPath::checkLocation(appRoot)) return false;
    const auto account = Detail::currentUser();
    if (account.empty()) return false;
    const auto home = InstallPath::knownFolder(CSIDL_PROFILE);
    auto local = InstallPath::knownFolder(CSIDL_LOCAL_APPDATA);
    if (home.empty() || !InstallPath::same(local, home + L"\\AppData\\Local")) local.clear();
    const bool startup = Detail::removeStartup(appRoot);
    return Detail::cleanProfiles(local, appRoot, account, purge) && startup;
}
} // namespace Native::Profile
