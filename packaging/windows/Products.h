#pragma once

#include <array>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>
#include <msi.h>
#include <winver.h>

#include "common/Manifest.h"

// Read-only discovery of the one previous per-machine MSI family. Never use
// an UninstallString from the registry or accept a caller-supplied product.
namespace Products {
using Native::wstring;
inline constexpr wchar_t Upgrade[] = L"{02CF0703-A714-46AB-A5BE-68BECCDC9B79}";
inline constexpr wchar_t Launcher[] = L"{BF21881A-2EB4-41F2-A981-432AA7156EB6}";
struct Registration {
    wstring product, launcher, release, publisher, name;
    bool operator==(const Registration&) const = default;
    wstring directory() const { return launcher.substr(0, launcher.find_last_of(L'\\')); }
};

// The previous package's ProductVersion only describes the public release.
// Read its executable as data to catch a newer build of the same release
// before crossing the irreversible MSI removal boundary.
inline void checkBuild(const wstring& file, const wstring& full)
{
    auto pin = Native::openFile(file);
    DWORD ignored{};
    const DWORD size = GetFileVersionInfoSizeExW(FILE_VER_GET_NEUTRAL, file.c_str(), &ignored);
    if (!size || size > 1024 * 1024) Native::fail(L"无法核验旧版文件版本。\r\n" + file);
    std::vector<BYTE> data(size);
    void* raw{};
    UINT length{};
    if (!GetFileVersionInfoExW(FILE_VER_GET_NEUTRAL, file.c_str(), 0, size, data.data())
        || !VerQueryValueW(data.data(), L"\\", &raw, &length) || !raw || length < sizeof(VS_FIXEDFILEINFO))
        Native::fail(L"无法核验旧版文件版本。\r\n" + file);
    const auto& info = *static_cast<const VS_FIXEDFILEINFO*>(raw);
    if (info.dwSignature != VS_FFI_SIGNATURE || info.dwFileType != VFT_APP)
        Native::fail(L"旧版程序的版本信息无效。\r\n" + file);
    const std::array<unsigned, 4> installedVersion{
        HIWORD(info.dwFileVersionMS), LOWORD(info.dwFileVersionMS),
        HIWORD(info.dwFileVersionLS), LOWORD(info.dwFileVersionLS)};
    if (installedVersion > Native::version(full, 4))
        Native::fail(L"已安装更高内部版本，未卸载旧版。", ERROR_PRODUCT_VERSION);
}

template<class Query>
Registration resolve(Query query)
{
    Registration result;
    for (DWORD index = 0;; ++index) {
        Registration record;
        const auto status = query(index, record);
        if (status == ERROR_NO_MORE_ITEMS) return result;
        if (status != ERROR_SUCCESS) Native::fail(L"无法核验旧版安装信息。", status);
        GUID id{};
        if (!result.product.empty() || record.name != L"UltraDesktop" || record.publisher != L"UltraDesktop"
            || !InstallPath::validPath(record.directory())
            || !InstallPath::same(record.launcher, record.directory() + L"\\uninstall.exe")
            || record.product.size() != 38 || record.product.front() != L'{' || record.product.back() != L'}'
            || CLSIDFromString(record.product.c_str(), &id) != S_OK)
            Native::fail(L"旧版安装来源不明或存在多个旧版，已停止操作。");
        Native::version(record.release, 3);
        result = record;
    }
}

template<class F>
inline F procedure(HMODULE module, const char* name)
{
    F proc{};
    const auto address = GetProcAddress(module, name);
    static_assert(sizeof(proc) == sizeof(address));
    if (!address) Native::fail(L"无法读取旧版安装信息。", GetLastError());
    std::memcpy(&proc, &address, sizeof(proc));
    return proc;
}

inline Registration installed()
{
    std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> module(
        LoadLibraryExW(L"msi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), FreeLibrary);
    if (!module) Native::fail(L"无法检查旧版安装。", GetLastError());
    const auto enumerate = procedure<decltype(&MsiEnumRelatedProductsW)>(module.get(), "MsiEnumRelatedProductsW");
    const auto component = procedure<decltype(&MsiGetComponentPathExW)>(module.get(), "MsiGetComponentPathExW");
    const auto info = procedure<decltype(&MsiGetProductInfoExW)>(module.get(), "MsiGetProductInfoExW");
    return resolve([&](DWORD i, Registration& value) -> UINT {
        wchar_t id[39]{}, path[MAX_PATH]{};
        const UINT status = enumerate(Upgrade, 0, i, id);
        if (status != ERROR_SUCCESS) return status;
        DWORD length = MAX_PATH;
        if (component(id, Launcher, nullptr, MSIINSTALLCONTEXT_MACHINE, path, &length) != INSTALLSTATE_LOCAL)
            return ERROR_UNKNOWN_COMPONENT;
        auto read = [&](const wchar_t* property) {
            wchar_t text[256]{};
            DWORD size = 256;
            const auto code = info(id, nullptr, MSIINSTALLCONTEXT_MACHINE, property, text, &size);
            if (code) Native::fail(L"无法读取旧版安装信息。", code);
            return wstring(text);
        };
        value = {id, path, read(INSTALLPROPERTY_VERSIONSTRING), read(INSTALLPROPERTY_PUBLISHER),
                 read(INSTALLPROPERTY_INSTALLEDPRODUCTNAME)};
        return ERROR_SUCCESS;
    });
}

template<class Lookup, class Execute>
void removePrevious(const Registration& approved, Lookup lookup, Execute execute)
{
    if (approved.product.empty() || lookup() != approved)
        Native::fail(L"旧版安装信息已改变，未执行卸载。");
    // No UDERASE and no upgrade shortcut. The old installer must perform
    // a normal, complete uninstall with its default personal-data retention.
    const auto status = execute(L"/x " + approved.product + L" /qn /norestart");
    if (status == ERROR_SUCCESS_REBOOT_REQUIRED || status == ERROR_SUCCESS_REBOOT_INITIATED)
        Native::fail(L"旧版卸载需要重启电脑。重启后请重新运行安装程序。", status);
    if (status != ERROR_SUCCESS) Native::fail(L"旧版卸载失败，未安装新版。", status);
    if (!lookup().product.empty()) Native::fail(L"旧版卸载后仍有安装记录，已停止安装。");
}
} // namespace Products
