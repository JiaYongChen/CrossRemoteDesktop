#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

#include <windows.h>
#include <objbase.h>

#include "installer/FileUsage.h"

namespace {
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
constexpr wchar_t ImageName[] = L"Usage Probe.exe";

std::wstring uniqueName()
{
    GUID guid{};
    wchar_t text[40]{};
    if (FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, text, 40)) return {};
    return text;
}

struct Fixture {
    std::wstring directory, image, library;

    bool create()
    {
        wchar_t temp[MAX_PATH]{}, self[MAX_PATH]{};
        const auto tempSize = GetTempPathW(MAX_PATH, temp);
        const auto selfSize = GetModuleFileNameW(nullptr, self, MAX_PATH);
        const auto id = uniqueName();
        if (!tempSize || tempSize >= MAX_PATH || !selfSize || selfSize >= MAX_PATH || id.empty())
            return false;
        const auto path = std::wstring(temp) + L"安装 占用 " + id;
        if (!CreateDirectoryW(path.c_str(), nullptr)) return false;
        directory = path;
        image = directory + L"\\" + ImageName;
        library = directory + L"\\SharedRuntime.dll";
        if (!CopyFileW(self, image.c_str(), TRUE)) return false;
        const auto file = CreateFileW(library.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        CloseHandle(file);
        return true;
    }

    ~Fixture()
    {
        if (directory.empty() || (GetFileAttributesW(directory.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT))
            return;
        DeleteFileW(library.c_str());
        DeleteFileW(image.c_str());
        RemoveDirectoryW(directory.c_str());
    }
};

// A copied test executable supplies a real mapped image, optionally holding
// another file open without sharing. The watchdog also handles parent exit.
int hold(const wchar_t* readyName, const wchar_t* stopName, const wchar_t* file)
{
    Handle ready(OpenEventW(EVENT_MODIFY_STATE, FALSE, readyName), CloseHandle);
    Handle stop(OpenEventW(SYNCHRONIZE, FALSE, stopName), CloseHandle);
    if (!ready || !stop) return 20;
    Handle lock(nullptr, CloseHandle);
    if (file) {
        const auto handle = CreateFileW(file, GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                        FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return 21;
        lock.reset(handle);
    }
    return SetEvent(ready.get()) && WaitForSingleObject(stop.get(), 90000) == WAIT_OBJECT_0 ? 0 : 22;
}

struct Child {
    Handle process{nullptr, CloseHandle}, stop{nullptr, CloseHandle};
    DWORD pid{};

    bool start(const Fixture& files, bool lockLibrary)
    {
        const auto id = uniqueName();
        if (id.empty()) return false;
        const auto readyName = L"Local\\ready" + id, stopName = L"Local\\stop" + id;
        Handle ready(CreateEventW(nullptr, TRUE, FALSE, readyName.c_str()), CloseHandle);
        stop.reset(CreateEventW(nullptr, TRUE, FALSE, stopName.c_str()));
        if (!ready || !stop) return false;
        auto cmd = L"\"" + files.image + L"\" --hold " + readyName + L" " + stopName;
        if (lockLibrary) cmd += L" \"" + files.library + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION info{};
        if (!CreateProcessW(files.image.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                            CREATE_NO_WINDOW, nullptr, files.directory.c_str(), &si, &info))
            return false;
        CloseHandle(info.hThread);
        process.reset(info.hProcess);
        pid = info.dwProcessId;
        const HANDLE wait[] = {ready.get(), process.get()};
        return WaitForMultipleObjects(2, wait, FALSE, 10000) == WAIT_OBJECT_0;
    }

    ~Child()
    {
        if (!process) return;
        SetEvent(stop.get());
        WaitForSingleObject(process.get(), 10000);
    }
};

struct Expected {
    DWORD pid;
    std::wstring path;
};

bool matchesFiles(const std::vector<std::wstring>& files, const std::vector<Expected>& expected)
{
    const auto report = FileUsage::inspect(files);
    if (!report.error && report.holders.size() == expected.size()
        && std::all_of(expected.begin(), expected.end(), [&](const Expected& entry) {
            return std::count_if(report.holders.begin(), report.holders.end(), [&](const auto& holder) {
                return holder.pid == entry.pid && !_wcsicmp(holder.name.c_str(), ImageName)
                    && !_wcsicmp(holder.path.c_str(), entry.path.c_str());
            }) == 1;
        })) return true;
    std::fwprintf(stderr, L"error %lu on %ls, expected %zu holders, found %zu\n",
                  report.error, report.errorPath.c_str(), expected.size(), report.holders.size());
    for (const auto& file : files) std::fwprintf(stderr, L"inspected %ls\n", file.c_str());
    for (const auto& h : report.holders)
        std::fwprintf(stderr, L"%ls PID %lu %ls\n", h.name.c_str(), h.pid, h.path.c_str());
    return false;
}

bool matches(const std::wstring& file, std::initializer_list<DWORD> pids)
{
    std::vector<Expected> expected;
    for (const auto pid : pids) expected.push_back({pid, file});
    return matchesFiles({file}, expected);
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
    if ((argc == 4 || argc == 5) && !std::wcscmp(argv[1], L"--hold"))
        return hold(argv[2], argv[3], argc == 5 ? argv[4] : nullptr);
    // A short-lived reader is gone by the second per-file observation.
    // Reuse of its PID by another process must not revive that attribution.
    RM_PROCESS_INFO current{};
    current.Process = {54, {13, 10}};
    const std::span<const RM_PROCESS_INFO> live(&current, 1);
    if (!FileUsage::Detail::stillPresent(current.Process, live)
        || FileUsage::Detail::stillPresent({55, {13, 10}}, live)
        || FileUsage::Detail::stillPresent({54, {12, 10}}, live)
        || FileUsage::Detail::stillPresent(current.Process, {})) return 19;
    const std::wstring exe = L"C:\\client\\app.exe", dll = L"C:\\client\\lib.dll";
    std::vector<FileUsage::Holder> users{
        {10, L"other.exe", dll, L"C:\\tools\\other.exe"},
        {11, L"app.exe", exe, L"D:\\other\\app.exe"},
        {12, L"reader.exe", exe, L"C:\\tools\\reader.exe"}};
    FileUsage::Detail::preferRunningImages(exe, users, 1);
    if (users.size() != 3) return 23; // An exclusively held file with no running instance.
    users.push_back({13, L"app.exe", exe, L"C:\\Client\\App.exe"});
    users.push_back({14, L"app.exe", exe, exe});
    FileUsage::Detail::preferRunningImages(exe, users, 1);
    if (users.size() != 3 || users[0].pid != 10 || users[1].pid != 13 || users[2].pid != 14) return 24;
    Fixture target, unrelated, idle;
    if (!target.create() || !unrelated.create() || !idle.create()) return 1;
    for (const auto& invalid : {std::wstring(L"relative.dll"), target.library + L":stream",
                                target.directory + L"\\*.dll", target.directory + L"\\..\\test.dll"}) {
        const auto result = FileUsage::inspect({invalid});
        if (result.error != ERROR_INVALID_NAME || result.errorPath != invalid || !result.holders.empty())
            return 14;
    }
    const auto read = CreateFileW(idle.library.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (read == INVALID_HANDLE_VALUE) return 15;
    Handle sharedReader(read, CloseHandle);
    if (!matches(idle.library, {})) return 16;
    Child other;
    if (!other.start(unrelated, true)) return 2;
    if (!matches(target.directory + L"\\missing.dll", {})) return 3;
    if (!matches(target.image, {}) || !matches(target.library, {})) return 4;
    {
        Child first;
        if (!first.start(target, true)) return 5;
        if (!matches(target.image, {first.pid})) return 6;
        if (!matches(target.library, {first.pid})) return 7;
        // Same file names, distinct exclusive owners. A union of process IDs
        // must never be expanded to a cross product of processes and files.
        if (!matchesFiles({target.library, unrelated.library, idle.library, target.library},
                          {{first.pid, target.library}, {other.pid, unrelated.library}})) return 17;
        {
            Child second;
            if (!second.start(target, false)) return 8;
            if (!matches(target.image, {first.pid, second.pid})) return 9;
            if (!matches(target.library, {first.pid})) return 10;
            if (!matchesFiles({target.image, idle.image, target.library, idle.library, target.image},
                              {{first.pid, target.image}, {second.pid, target.image},
                               {first.pid, target.library}})) return 18;
        }
        if (!matches(target.image, {first.pid})) return 11;
    }
    // Retrying after release must ignore the still-running, same-named copy.
    if (!matches(target.image, {}) || !matches(target.library, {})) return 12;
    if (!matches(unrelated.library, {other.pid})) return 13;
    return 0;
}
