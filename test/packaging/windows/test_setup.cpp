#include "common/Files.h"
#include "common/Registration.h"
#include "Products.h"
#include "installer/Setup.h"

#include <shellapi.h>
#include <fcntl.h>
#include <io.h>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <set>

using namespace Native;
namespace {
// Exercise the same rename, copy and rollback code on the actual packaged
// files. The two simulated roots inherit the test user's temporary-folder
// permissions. No installed paths, service operations or registry access.
void exercisePayload(const Manifest& manifest, const std::wstring& work)
{
    namespace fs = std::filesystem;
    const fs::path client = fs::path(work) / L"桌面程序";
    const fs::path service = fs::path(work) / L"service";
    if (!fs::create_directory(client) || !fs::create_directory(service)) fail(L"测试目录不存在。");
    const auto path = [&](const Entry& file) { return (file.service ? service : client) / file.name; };
    std::set<fs::path> subfolders;
    const auto keep = (client / L"personal.dat").wstring();
    const BYTE original[]{5, 1, 7};
    writeAll(openFile(keep, GENERIC_WRITE, 0, CREATE_NEW).get(), original);
    FileTransaction install;
    for (const auto& item : manifest.entries) {
        const auto output = path(item);
        if (fs::create_directory(output.parent_path())) subfolders.insert(output.parent_path());
        install.replace(output.wstring(), work + L"\\" + item.id, &item, false, false);
    }
    if (install.commit()) fail(L"测试安装意外要求重启。");
    // Query the actual handler for the isolated files without requesting a
    // system image-list slot, sending notifications or launching an EXE.
    bool validIcons = true;
    for (const auto& item : manifest.entries) {
        if (!item.name.ends_with(L".exe")) continue;
        const auto exe = path(item).wstring();
        HICON largeIcon{}, smallIcon{};
        const auto extracted = ExtractIconExW(exe.c_str(), shortcutIconIndex, &largeIcon, &smallIcon, 1);
        const bool valid = extracted != 0 && extracted != UINT_MAX && largeIcon && smallIcon;
        if (largeIcon) DestroyIcon(largeIcon);
        if (smallIcon) DestroyIcon(smallIcon);
        const auto location = WindowsShell::location(exe, exe);
        if (!valid || !location || !InstallPath::same(location->source, exe)) {
            std::wcerr << L"Invalid icon or Shell source: " << item.name << L'\n';
            validIcons = false;
        }
    }
    const auto app = (client / L"UltraDesktop.exe").wstring();
    const auto installedId = fileId(openFile(app).get());
    FileTransaction repair;
    for (const auto& item : manifest.entries)
        repair.replace(path(item).wstring(), work + L"\\" + item.id, &item, true, false);
    // Make a shared icon reader deterministic even on fast test machines.
    auto reader = openFile(app, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
    const auto replacementId = fileId(reader.get());
    if (!repair.rollback()) fail(L"整包模拟修复回滚失败。");
    if (replacementId == installedId || fileId(openFile(app).get()) != installedId ||
        fileId(reader.get()) != replacementId) fail(L"原程序未在共享读取期间恢复。");
    reader.reset();
    std::puts("Verified original EXE identity restored while a reader held the replacement.");
    FileTransaction removal;
    for (const auto& item : manifest.entries) {
        const auto output = path(item).wstring();
        item.verify(output);
        removal.replace(output, {}, nullptr, true, false);
    }
    if (removal.commit() || hashFile(openFile(keep).get(), sizeof(original)) != sha(original))
        fail(L"整包模拟卸载未保留个人文件。");
    for (const auto& folder : subfolders)
        if (!fs::remove(folder)) fail(L"临时子目录未清空。");
    if (!fs::remove(keep) || !fs::remove(client) || !fs::remove(service)) fail(L"临时目录未清空。");
    if (!validIcons) fail(L"无法核实程序图标来源。");
    std::puts("Verified large and small icons and Shell source for each packaged EXE.");
    std::puts("Verified payload copy, repair rollback, removal and preservation of unrelated data.");
}

std::string fixture()
{
    std::string hash(64, 'a');
    auto lines = "UD1|1.0.0|5.0.0.123|" + hash + "|" + hash + "\n";
    int i = 0;
    for (auto member : {"A|UltraDesktop.exe", "A|uninstall.exe", "S|UltraDesktopService.exe",
                        "S|UltraDesktopAgent.exe", "S|UltraDesktopCredentialProvider.dll"})
        lines += "F000" + std::to_string(++i) + "|" + member + "|1|" + hash + "\n";
    return lines;
}

int check(int argc, wchar_t** argv)
{
    const auto parse = [](const std::string& text) {
        return Manifest::parse({reinterpret_cast<const BYTE*>(text.data()), text.size()});
    };
    if (parse(fixture()).entries.size() != 5) return 1;
    for (const auto* bad : {"A|..\\user.dll", "S|C:\\evil.dll", "A|Data\\test.dll", "A|ULTRADESKTOP.exe",
                            "A|uninstall.exe", "A|app.ps1", "S|user.msi", "S|NUL.dll", "A|other.dll:stream"}) {
        try { parse(fixture() + "F0006|" + bad + "|1|" + std::string(64, 'a') + "\n"); return 2; }
        catch (const Error&) {}
    }
    try { Payload::load({}, {}, {}, {}); return 3; } catch (const Error&) {}
    if (argc == 1) return 0;
    if (argc != 2) return 4;
    std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> image(
        LoadLibraryExW(argv[1], nullptr, LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE), FreeLibrary);
    if (!image) return 5;
    const auto package = Payload::load(image.get());
    for (int corrupt = 0; corrupt < 4; ++corrupt) {
        auto bytes = resource(image.get(), static_cast<WORD>(201 + corrupt));
        std::vector<BYTE> broken(bytes.begin(), bytes.end());
        broken[broken.size() / 2] ^= 1;
        auto get = [&](int i) { return corrupt == i ? Bytes(broken) : resource(image.get(), static_cast<WORD>(201 + i)); };
        try { Payload::load(get(0), get(1), get(2), get(3)); return 6; }
        catch (const Error&) {}
    }
    std::wstring temp;
    {
        auto base = std::filesystem::temp_directory_path();
        if (!base.has_filename()) base = base.parent_path();
        Workspace work(base.wstring(), true);
        temp = work.root();
        Cabinet(package.manifest, temp).extract(package.cabinet);
        const auto app = temp + L"\\" + package.manifest.find(false, L"UltraDesktop.exe").id;
        Products::checkBuild(app, package.manifest.full);
        try { Products::checkBuild(app, L"0.0.0.0"); return 9; }
        catch (const Error& e) { if (e.code != ERROR_PRODUCT_VERSION) throw; }
        exercisePayload(package.manifest, temp);
        std::printf("Verified native CAB, four resources, %zu extracted files and per-file hashes.\n",
                    package.manifest.entries.size());
    }
    if (exists(temp)) return 7;
    return 0;
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
    // Keep failure reasons readable when CTest or PowerShell captures stderr.
    _setmode(_fileno(stderr), _O_U8TEXT);
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 10;
    int result{};
    try { result = check(argc, argv); }
    catch (const Error& e) { std::wcerr << e.code << L" " << e.message << L'\n'; result = 8; }
    CoUninitialize();
    return result;
}
