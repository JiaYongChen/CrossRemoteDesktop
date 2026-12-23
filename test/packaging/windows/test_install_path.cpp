#include <cstdio>
#include <cwchar>
#include <map>
#include <string>

#include "installer/InstallPath.h"

namespace {
using namespace InstallPath;

// An optional, explicitly supplied path is inspected only. CTest calls the
// synthetic tests below without relying on a drive letter, machine ACLs or MSI.
int preview(int argc, wchar_t* argv[])
{
    int result = 0;
    for (int i = 1; i < argc; ++i) {
        const wstring path(argv[i]);
        const auto issue = check(path);
        if (issue) {
            std::wprintf(L"REJECT %ls %ls (%lu)\n", wstring(issue.reason).c_str(),
                         issue.path.c_str(), issue.code);
            const auto next = alternative(path);
            if (!next.empty()) std::wprintf(L"SUGGEST %ls\n", next.c_str());
            result = 1;
        } else {
            std::wprintf(L"ACCEPT %ls\n", path.c_str());
        }
    }
    return result;
}
} // namespace

int wmain(int argc, wchar_t* argv[])
{
    using namespace InstallPath;
    if (argc > 1) return preview(argc, argv);
    for (const auto path : {L"E:\\", L"\\\\host\\share\\app", L"E:\\..\\app", L"E:\\NUL.txt",
                            L"E:\\bad.\\app", L"E:\\COM1", L"E:\\app:stream", L"E:\\App\\\n",
                            L"E:\\app\\\\sub", L"E:\\test\u202eapp"}) {
        if (validPath(path)) return 1;
    }
    if (!validPath(L"C:\\Program Files\\UltraDesktop") || !validPath(L"E:\\工具\\测试..版") ||
        validPath(L"D:\\" + wstring(198, L'A'))) return 2;
    const wstring guid = L"\\\\?\\Volume{4893FB29-3742-4CDD-AABC-657D5314D429}\\";
    if (!volumeRoot(guid) || volumeRoot(guid + L"mapped\\") || volumeRoot(L"E:\\") ||
        volumeRoot(L"\\\\?\\Volume{invalid}\\")) return 3;

    const wstring service = L"C:\\Program Files\\UltraDesktop-Service";
    const wstring app = L"E:\\Program Files\\UltraDesktop";
    if (!overlaps(service, service) || !overlaps(service, L"c:\\program files") ||
        !overlaps(service + L"\\tls", service) || overlaps(service, service + L"-Tools")) return 4;
    // Directory choice is independent of the installing user's identity.
    // Still surface actual Win32 failures on the first inaccessible segment.
    const auto blocked = walk(app, [](const wstring& part, Scope scope) {
        return scope == Scope::Ancestor ? inspectionError(part, ERROR_ACCESS_DENIED) : Issue{};
    });
    if (blocked.reason != L"ACCESS_DENIED" || blocked.path != L"E:\\Program Files" ||
        blocked.code != ERROR_ACCESS_DENIED) return 7;
    int visited = 0;
    const auto accepted = walk(app, [&](const wstring& part, Scope scope) {
        ++visited;
        if ((scope == Scope::Volume && part == L"E:\\") ||
            (scope == Scope::Ancestor && part == L"E:\\Program Files") ||
            (scope == Scope::Install && part == app)) return Issue{};
        return Issue{L"INVALID_PATH", part};
    });
    if (accepted || visited != 3) return 8;
    const auto occupied = walk(app, [](const wstring& part, Scope scope) {
        return scope == Scope::Install ? Issue{L"FOREIGN_DIRECTORY", part} : Issue{};
    });
    if (occupied.reason != L"FOREIGN_DIRECTORY" || occupied.path != app) return 9;
    visited = 0;
    const auto absent = walk(L"E:\\new\\app", [&](const wstring& part, Scope scope) {
        ++visited;
        return scope == Scope::Ancestor ? Issue{L"MISSING_DIRECTORY", part} : Issue{};
    });
    if (absent || visited != 2) return 10;
    const auto linked = walk(L"E:\\links\\app", [](const wstring& part, Scope scope) {
        return scope == Scope::Ancestor ? Issue{L"REPARSE_POINT", part} : Issue{};
    });
    if (linked.reason != L"REPARSE_POINT" || linked.path != L"E:\\links") return 11;
    return 0;
}
