#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <windows.h>
#include <shlobj.h>

#include "Files.h"
#include "ShellIcons.h"
#include "Window.h"

namespace Native {
inline constexpr wchar_t registrationKey[] =
    L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\UltraDesktop";

struct Record {
    wstring path, id;
    std::vector<BYTE> list;
    bool shortcut = false;
    bool operator==(const Record&) const = default;
};

inline Page action(const std::optional<Record>& before, bool legacy, const Manifest* next)
{
    if (before && legacy) fail(L"检测到多个安装记录，请先核对已安装应用。");
    if (!next) {
        if (!before) fail(L"没有可卸载的原生安装记录。");
        return Page::Uninstall;
    }
    if (!before) return legacy ? Page::Legacy : Page::Install;
    const auto current = Manifest::parse(before->list);
    if (version(current.release, 3) > version(next->release, 3) || version(current.full, 4) > version(next->full, 4))
        fail(L"已安装更高版本，无法降级。", ERROR_PRODUCT_VERSION);
    return current.full == next->full && current.release == next->release ? Page::Repair : Page::Upgrade;
}

inline void requireStatus(LSTATUS result)
{
    if (result != ERROR_SUCCESS) fail(L"无法读写应用安装记录。", result);
}

using Key = std::unique_ptr<std::remove_pointer_t<HKEY>, decltype(&RegCloseKey)>;
inline std::optional<Record> readRecord()
{
    HKEY raw{};
    const auto status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, registrationKey, REG_OPTION_OPEN_LINK,
                                      KEY_READ | KEY_WOW64_64KEY, &raw);
    if (status == ERROR_FILE_NOT_FOUND) return {};
    requireStatus(status);
    Key key(raw, RegCloseKey);
    if (RegQueryValueExW(raw, L"SymbolicLinkValue", nullptr, nullptr, nullptr, nullptr) != ERROR_FILE_NOT_FOUND)
        fail(L"无法核实安装记录的注册表路径。");
    checkSecurity(raw, registrationKey, Policy::Registration);
    const auto stringValue = [raw](const wchar_t* field) {
        wchar_t value[512]{};
        DWORD length = sizeof(value);
        requireStatus(RegGetValueW(raw, nullptr, field, RRF_RT_REG_SZ, nullptr, value, &length));
        if (length != (wcslen(value) + 1) * sizeof(wchar_t)) fail(L"安装记录无效。");
        return wstring(value);
    };
    Record result;
    result.path = stringValue(L"InstallLocation");
    result.id = stringValue(L"DirectoryId");
    result.shortcut = stringValue(L"DesktopShortcut") == L"1";
    if (stringValue(L"Engine") != L"Native1" || !isHex(result.id, 48)
        || !InstallPath::validPath(result.path) || InstallPath::checkLocation(result.path))
        fail(L"无法核实原生安装记录。");
    DWORD bytes = 65536;
    result.list.resize(bytes);
    requireStatus(RegGetValueW(raw, nullptr, L"FileManifest", RRF_RT_REG_BINARY, nullptr, result.list.data(), &bytes));
    result.list.resize(bytes);
    const auto files = Manifest::parse(result.list);
    if (files.release != stringValue(L"DisplayVersion") || files.full != stringValue(L"InternalVersion")
        || sha(result.list) != stringValue(L"ManifestSHA256")) fail(L"安装文件清单和版本记录不一致。");
    return result;
}

inline void writeRecord(const std::optional<Record>& record)
{
    if (!record) {
        const auto result = RegDeleteKeyExW(HKEY_LOCAL_MACHINE, registrationKey, KEY_WOW64_64KEY, 0);
        if (result != ERROR_FILE_NOT_FOUND) requireStatus(result);
        return;
    }
    const auto files = Manifest::parse(record->list);
    HKEY raw{};
    PublicRegistrationSecurity security;
    requireStatus(RegCreateKeyExW(HKEY_LOCAL_MACHINE, registrationKey, 0, nullptr, REG_OPTION_NON_VOLATILE,
                                  KEY_READ | KEY_SET_VALUE | KEY_WOW64_64KEY, &security.attributes, &raw, nullptr));
    Key close(raw, RegCloseKey);
    checkSecurity(raw, registrationKey, Policy::Registration);
    const auto set = [raw](const wchar_t* field, const wstring& value) {
        requireStatus(RegSetValueExW(raw, field, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                                     static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))));
    };
    set(L"Engine", L"Native1");
    set(L"DisplayName", L"UltraDesktop");
    set(L"Publisher", L"UltraDesktop");
    set(L"DisplayVersion", files.release);
    set(L"InternalVersion", files.full);
    set(L"DisplayIcon", displayIcon(record->path));
    set(L"InstallLocation", record->path);
    set(L"DirectoryId", record->id);
    set(L"UninstallString", L"\"" + InstallPath::serviceRoot() + L"\\uninstall.exe\"");
    set(L"DesktopShortcut", record->shortcut ? L"1" : L"0");
    set(L"ManifestSHA256", sha(record->list));
    const DWORD yes = 1;
    for (auto property : {L"NoModify", L"NoRepair"})
        requireStatus(RegSetValueExW(raw, property, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&yes), sizeof(yes)));
    requireStatus(RegSetValueExW(raw, L"FileManifest", 0, REG_BINARY, record->list.data(),
                                 static_cast<DWORD>(record->list.size())));
}

template<class T>
struct ReleaseCom { void operator()(T* obj) const { obj->Release(); } };

inline ShortcutChange shortcut(FileTransaction& files, const wstring& work, const wstring& folder,
                               const wstring& app, bool owned, bool create)
{
    if (folder.empty()) fail(L"无法定位公共快捷方式目录。");
    const auto target = folder + shortcutSuffix;
    const auto exe = app + L"\\UltraDesktop.exe";
    auto newLink = [] {
        IShellLinkW* raw{};
        IPersistFile* file{};
        if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&raw))))
            fail(L"无法创建快捷方式。");
        std::unique_ptr<IShellLinkW, ReleaseCom<IShellLinkW>> link(raw);
        if (FAILED(link->QueryInterface(IID_PPV_ARGS(&file)))) fail(L"无法保存快捷方式。");
        return std::pair(std::move(link), std::unique_ptr<IPersistFile, ReleaseCom<IPersistFile>>(file));
    };
    const bool present = exists(target);
    if (present) {
        auto [link, document] = newLink();
        auto held = openFile(target);
        wchar_t path[MAX_PATH]{};
        if (!owned || FAILED(document->Load(target.c_str(), STGM_READ)) ||
            FAILED(link->GetPath(path, MAX_PATH, nullptr, SLGP_RAWPATH)) || !InstallPath::same(exe, path)) {
            if (!create) return ShortcutChange::None;
            fail(L"同名快捷方式属于其他应用\r\n" + target);
        }
    }
    if (!create) {
        if (!present) return ShortcutChange::None;
        files.replace(target, {}, nullptr, true, false);
        return ShortcutChange::Removed;
    }
    const auto local = work + L"\\shortcut.lnk";
    auto [link, document] = newLink();
    if (FAILED(link->SetPath(exe.c_str())) || FAILED(link->SetArguments(L"")) ||
        FAILED(link->SetWorkingDirectory(app.c_str())) || FAILED(link->SetIconLocation(exe.c_str(), shortcutIconIndex)) ||
        FAILED(document->Save(local.c_str(), FALSE))) fail(L"无法生成快捷方式\r\n" + target);
    document.reset();
    link.reset();
    auto input = openFile(local);
    DWORD size = GetFileSize(input.get(), nullptr);
    Entry expected{{}, false, {}, size, hashFile(input.get(), size)};
    input.reset();
    files.replace(target, local, &expected, present, false);
    DeleteFileW(local.c_str());
    return present ? ShortcutChange::Updated : ShortcutChange::Created;
}
} // namespace Native
