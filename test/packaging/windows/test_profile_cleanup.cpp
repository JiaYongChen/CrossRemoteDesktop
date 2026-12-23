#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>

#include "common/ProfileCleanup.h"

namespace {
using std::wstring;
namespace Profile = Native::Profile::Detail;

struct Sandbox {
    PSECURITY_DESCRIPTOR descriptor{};
    std::vector<std::pair<wstring, bool>> entries;

    ~Sandbox()
    {
        // Never recurse. Only remove names created by this fixture.
        for (auto i = entries.rbegin(); i != entries.rend(); ++i) {
            if (i->second) RemoveDirectoryW(i->first.c_str());
            else DeleteFileW(i->first.c_str());
        }
        if (descriptor) LocalFree(descriptor);
    }

    bool add(const wstring& path, bool folder = true)
    {
        SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
        if (folder) {
            if (!CreateDirectoryW(path.c_str(), &sa)) return false;
        } else {
            const auto item = CreateFileW(path.c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (item == INVALID_HANDLE_VALUE) return false;
            CloseHandle(item);
        }
        entries.emplace_back(path, folder);
        return true;
    }
};

bool present(const wstring& path)
{
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}
} // namespace

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "Profile cleanup check failed at line %d (error %lu)\n", __LINE__, GetLastError()); \
    return 1; } } while (false)

int main()
{
    // No access to real app data or registry. Test exact Run-value matching
    // using synthetic strings, and file cleanup in a fresh temporary folder.
    const wstring install = L"E:\\Program Files\\UltraDesktop";
    CHECK(Profile::matchesRunValue(L"\"E:\\Program Files\\UltraDesktop\\UltraDesktop.exe\"", install));
    CHECK(Profile::matchesRunValue(L"e:\\program files\\ultradesktop\\ultradesktop.exe", install));
    CHECK(!Profile::matchesRunValue(install + L"\\UltraDesktop.exe --other", install));
    CHECK(!Profile::matchesRunValue(L"\"" + install + L"\\UltraDesktop.exe", install));
    CHECK(!Profile::matchesRunValue(L"E:\\Other\\UltraDesktop.exe", install));
    CHECK(!Profile::knownFile(L"config.before-import-20270102-091011-012345678x.json", false));
    CHECK(!Profile::knownFile(L"config.before-import.json", false));
    CHECK(!Profile::knownFile(wstring(63, L'b') + L".pin", false));
    CHECK(!Profile::knownFile(L"identity.bin", true));
    CHECK(!Profile::knownFile(L"UltraDesktop.log", false));

    const auto account = Profile::currentUser();
    CHECK(!account.empty());
    Sandbox tree;
    const auto sddl = L"O:" + account + L"D:P(A;OICI;FA;;;" + account + L")";
    CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorW(
        sddl.c_str(), SDDL_REVISION_1, &tree.descriptor, nullptr));
    wchar_t temp[MAX_PATH]{}, name[40]{};
    const auto length = GetTempPathW(MAX_PATH, temp);
    GUID id{};
    CHECK(length && length < MAX_PATH && SUCCEEDED(CoCreateGuid(&id)) && StringFromGUID2(id, name, 40));
    const auto root = wstring(temp) + L"ud-profile-" + name;
    const auto local = root + L"\\Local";
    const auto profile = local + L"\\UltraDesktop";
    const auto app = root + L"\\App";
    const auto data = app + L"\\Data";
    const auto users = data + L"\\users";
    const auto legacy = users + L"\\" + account;
    const auto other = users + L"\\S-1-5-21-0-0-0-19999";
    const auto service = data + L"\\service";
    const auto clean = [&](bool purge) { return Profile::cleanProfiles(local, app, account, purge); };
    for (const auto& dir : {root, local, profile, app, data, users, legacy, other, service}) CHECK(tree.add(dir));
    for (const auto& dir : {legacy, other, service}) CHECK(tree.add(dir + L"\\identity.bin", false));

    CHECK(clean(false));
    CHECK(!present(profile) && present(local) && present(legacy + L"\\identity.bin"));
    CHECK(tree.add(profile));
    const auto config = profile + L"\\config.json";
    const auto logs = profile + L"\\logs";
    const auto unknown = profile + L"\\keep.txt";
    CHECK(tree.add(logs) && tree.add(unknown, false) && tree.add(config, false));
    CHECK(tree.add(logs + L"\\service-update.log.1", false));
    CHECK(tree.add(profile + L"\\config.before-import-20270102-091011-0123456789.json", false));
    CHECK(tree.add(profile + L"\\" + wstring(64, L'a') + L".pin", false));
    CHECK(clean(false) && present(config) && present(logs) && present(legacy + L"\\identity.bin"));
    CHECK(!Profile::cleanProfiles(local, app, L"S-1-5-21-0-0-0-19998", true));
    CHECK(present(config) && present(legacy + L"\\identity.bin"));
    CHECK(clean(true));
    CHECK(!present(config) && !present(logs) && !present(legacy) && present(users));
    CHECK(present(unknown) && present(service + L"\\identity.bin") && present(other + L"\\identity.bin"));
    CHECK(DeleteFileW(unknown.c_str()));
    CHECK(clean(true) && !present(profile) && clean(true));

    const auto outside = root + L"\\other.json";
    CHECK(tree.add(profile) && tree.add(outside, false));
    CHECK(CreateHardLinkW(config.c_str(), outside.c_str(), nullptr));
    tree.entries.emplace_back(config, false);
    CHECK(!clean(true) && present(outside) && present(config));
    CHECK(DeleteFileW(config.c_str()));
    if (CreateSymbolicLinkW(logs.c_str(), service.c_str(),
                            SYMBOLIC_LINK_FLAG_DIRECTORY | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
        tree.entries.emplace_back(logs, true);
        CHECK(!clean(true) && present(logs) && present(service + L"\\identity.bin"));
        CHECK(RemoveDirectoryW(logs.c_str()));
    }
    CHECK(clean(true) && !present(profile) && present(outside));
    return 0;
}
