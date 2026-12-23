#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <windows.h>
#include <restartmanager.h>
#include <tlhelp32.h>

namespace FileUsage {

struct Holder {
    DWORD pid{};
    std::wstring name;
    std::wstring path;
    std::wstring image{}; // Internal classification only. Never use in diagnostics.
};

struct Report {
    std::vector<Holder> holders;
    DWORD error{};
    std::wstring errorPath;
};

namespace Detail {

using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;

struct Target {
    const std::wstring& path;
    FILE_ID_INFO id;
};

// Metadata-only opens work even with an exclusive reader. Reopen by the same
// absolute name after the RM query so a replacement cannot inherit the result.
inline DWORD identify(const std::wstring& path, FILE_ID_INFO& id)
{
    if (path.size() < 4 || path[1] != L':' || path[2] != L'\\'
        || path.find_first_of(L":/*?\"", 2) != path.npos || path.find(L'\0') != path.npos)
        return ERROR_INVALID_NAME;
    for (size_t start = 3;;) {
        const auto end = path.find(L'\\', start);
        const auto part = path.substr(start, end - start);
        if (part.empty() || part.back() == L'.' || part.back() == L' ') return ERROR_INVALID_NAME;
        if (end == path.npos) break;
        const auto parent = path.substr(0, end);
        const auto attributes = GetFileAttributesW(parent.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) return GetLastError();
        if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) return ERROR_REPARSE_TAG_INVALID;
        if (!(attributes & FILE_ATTRIBUTE_DIRECTORY)) return ERROR_DIRECTORY;
        start = end + 1;
    }
    const auto raw = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (raw == INVALID_HANDLE_VALUE) return GetLastError();
    Handle file(raw, CloseHandle);
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    if (!GetFileInformationByHandleEx(raw, FileAttributeTagInfo, &attributes, sizeof(attributes)))
        return GetLastError();
    if (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return ERROR_REPARSE_TAG_INVALID;
    if (attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) return ERROR_DIRECTORY;
    if (!GetFileInformationByHandleEx(raw, FileIdInfo, &id, sizeof(id))) return GetLastError();
    return ERROR_SUCCESS;
}

// OPEN_EXISTING only checks sharing, never writes, truncates or deletes.
// A shared reader that permits both replacement and removal is not a blocker.
// Before elevation, lack of access (e.g. Program Files) proves nothing.
// Defer those files to the mandatory check after validated service shutdown.
inline DWORD probe(const std::wstring& path)
{
    const auto file = CreateFileW(path.c_str(), FILE_WRITE_DATA | DELETE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError();
    CloseHandle(file);
    return ERROR_SUCCESS;
}

class Session {
    DWORD session{};
    bool active{};
public:
    Session() = default;
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    ~Session() { if (active) RmEndSession(session); }

    DWORD begin(std::span<const Target> files)
    {
        wchar_t key[CCH_RM_SESSION_KEY + 1]{};
        const auto error = RmStartSession(&session, 0, key);
        if (error) return error;
        active = true;
        std::vector<LPCWSTR> names;
        for (const auto& file : files) names.push_back(file.path.c_str());
        return RmRegisterResources(session, static_cast<UINT>(names.size()), names.data(), 0, nullptr, 0, nullptr);
    }

    DWORD list(std::vector<RM_PROCESS_INFO>& apps) const
    {
        apps.resize(8);
        for (;;) {
            UINT count = static_cast<UINT>(apps.size()), needed{};
            DWORD reasons{};
            const auto result = RmGetList(session, &needed, &count, apps.data(), &reasons);
            if (result == ERROR_SUCCESS) apps.resize(count);
            if (result != ERROR_MORE_DATA || needed <= apps.size() || needed > 65536) return result;
            apps.resize(needed);
        }
    }
};

inline std::wstring snapshotName(DWORD pid)
{
    const auto raw = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (raw == INVALID_HANDLE_VALUE) return {};
    Handle snapshot(raw, CloseHandle);
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(raw, &entry)) {
        do {
            if (entry.th32ProcessID == pid) return entry.szExeFile;
        } while (Process32NextW(raw, &entry));
    }
    return {};
}

inline bool stillPresent(const RM_UNIQUE_PROCESS& initial, std::span<const RM_PROCESS_INFO> current)
{
    return std::any_of(current.begin(), current.end(), [&](const RM_PROCESS_INFO& item) {
        return item.Process.dwProcessId == initial.dwProcessId
            && !CompareFileTime(&item.Process.ProcessStartTime, &initial.ProcessStartTime);
    });
}

// RM display names can be window titles. Prefer a verified executable name.
inline DWORD append(const Target& file, const Session& session,
                    const RM_UNIQUE_PROCESS& process, Report& report)
{
    const auto pid = process.dwProcessId;
    if (!pid || std::any_of(report.holders.begin(), report.holders.end(), [&](const Holder& row) {
            return row.pid == pid && row.path == file.path;
        })) return ERROR_SUCCESS;
    Handle handle(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid), CloseHandle);
    std::wstring name, image;
    FILETIME created{}, exited{}, kernel{}, user{};
    if (handle && GetProcessTimes(handle.get(), &created, &exited, &kernel, &user)) {
        DWORD status{};
        if (CompareFileTime(&created, &process.ProcessStartTime)
            || (GetExitCodeProcess(handle.get(), &status) && status != STILL_ACTIVE))
            return ERROR_SUCCESS;
        image.resize(32768);
        auto length = static_cast<DWORD>(image.size());
        if (QueryFullProcessImageNameW(handle.get(), 0, image.data(), &length)) {
            image.resize(length);
            name = image.substr(image.find_last_of(L'\\') + 1);
        }
    }
    if (name.empty()) {
        image.clear();
        name = snapshotName(pid);
        if (name.empty()) return ERROR_SUCCESS;
    }
    // A background scanner can open an executable momentarily while a
    // different process keeps it locked. Recheck each process identity
    // after resolving the name, even when we could open the process.
    std::vector<RM_PROCESS_INFO> current;
    if (const auto error = session.list(current)) return error;
    if (!stillPresent(process, current) || probe(file.path) == ERROR_SUCCESS) return ERROR_SUCCESS;
    report.holders.push_back({pid, name, file.path, image});
    return ERROR_SUCCESS;
}

// A running image alone prevents replacing the executable. RM can include
// ordinary readers of that same path (for example, an indexer) together
// with its instances. Report the proven image owners first. If a different
// process still blocks the file after they exit, a manual recheck will
// report it even when none of the executable's own instances remain.
inline void preferRunningImages(const std::wstring& path, std::vector<Holder>& holders, size_t begin)
{
    if (path.size() < 4 || _wcsicmp(path.c_str() + path.size() - 4, L".exe")) return;
    const auto first = holders.begin() + static_cast<std::ptrdiff_t>(begin);
    const auto running = [&](const Holder& holder) {
        return CompareStringOrdinal(path.c_str(), -1, holder.image.c_str(), -1, TRUE) == CSTR_EQUAL;
    };
    if (std::any_of(first, holders.end(), running))
        holders.erase(std::remove_if(first, holders.end(), [&](const Holder& row) { return !running(row); }),
                      holders.end());
}

// RM returns a union of users, not process-to-file pairs. Eliminate idle
// groups cheaply and only ever attribute a process from a single-file query.
inline void inspectGroup(std::span<const Target> files, Report& report)
{
    if (files.empty() || report.error) return;
    const auto& first = files.front();
    {
        Session session;
        std::vector<RM_PROCESS_INFO> apps;
        report.error = session.begin(files);
        if (!report.error) report.error = session.list(apps);
        const auto previous = report.holders.size();
        if (!report.error && files.size() == 1 && !apps.empty()) {
            FILE_ID_INFO current{};
            report.error = identify(first.path, current);
            if (report.error == ERROR_FILE_NOT_FOUND || report.error == ERROR_PATH_NOT_FOUND) {
                report.error = ERROR_SUCCESS;
                return;
            }
            if (!report.error && std::memcmp(&first.id, &current, sizeof(current))) report.error = ERROR_FILE_INVALID;
            if (!report.error && probe(first.path) != ERROR_SUCCESS) {
                for (const auto& app : apps) {
                    report.error = append(first, session, app.Process, report);
                    if (report.error) break;
                }
                if (!report.error) preferRunningImages(first.path, report.holders, previous);
            }
        }
        if (!report.error && report.holders.size() == previous && (apps.empty() || files.size() == 1)) {
            // The owner may have exited, or RM may not have permission to
            // name it. Never invent a PID or silently ignore a confirmed lock.
            for (const auto& target : files) {
                const auto status = probe(target.path);
                if (status == ERROR_SHARING_VIOLATION || status == ERROR_LOCK_VIOLATION) {
                    report.error = status;
                    report.errorPath = target.path;
                    break;
                }
            }
        }
        if (report.error && files.size() == 1) report.errorPath = first.path;
        if (report.error || files.size() == 1 || apps.empty()) return;
    }
    const auto n = files.size() / 2;
    inspectGroup(files.first(n), report);
    inspectGroup(files.subspan(n), report);
}

} // namespace Detail

[[nodiscard]] inline Report inspect(const std::vector<std::wstring>& paths, bool preliminary = false)
{
    std::vector<Detail::Target> files;
    for (const auto& path : paths) {
        // A combined layout may list the same runtime as both a client
        // and a service file. Query it once, before splitting RM batches.
        if (std::any_of(files.begin(), files.end(), [&](const auto& file) {
                return file.path == path;
            })) continue;
        FILE_ID_INFO id{};
        const auto error = Detail::identify(path, id);
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) continue;
        if (preliminary && error == ERROR_ACCESS_DENIED) continue;
        if (error) return {{}, error, path};
        const auto status = Detail::probe(path);
        if (status && !(preliminary && status == ERROR_ACCESS_DENIED)) files.push_back({path, id});
    }
    Report report;
    Detail::inspectGroup(files, report);
    return report;
}

} // namespace FileUsage
