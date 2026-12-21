#pragma once

#include <cwchar>
#include <string>

#include <windows.h>
#include <objbase.h>
#include <msi.h>

namespace Products {
// Stable for the product family and the component containing uninstall.exe.
// These are not ProductCodes; each new release/build has a distinct product.
inline constexpr wchar_t Upgrade[] = L"{02CF0703-A714-46AB-A5BE-68BECCDC9B79}";
inline constexpr wchar_t Launcher[] = L"{BF21881A-2EB4-41F2-A981-432AA7156EB6}";

struct Registration {
    std::wstring product;
    std::wstring launcher;
};

template<class Query>
bool resolve(Registration& result, Query query)
{
    result = {};
    for (DWORD i = 0;; ++i) {
        Registration found;
        const auto status = query(i, found);
        if (status == ERROR_NO_MORE_ITEMS) return true;
        if (status != ERROR_SUCCESS || !result.product.empty() || found.launcher.empty()) return false;
        result = found;
    }
}

inline bool installed(Registration& result)
{
    return resolve(result, [](DWORD i, Registration& found) -> UINT {
        wchar_t code[39]{};
        auto status = MsiEnumRelatedProductsW(Upgrade, 0, i, code);
        if (status != ERROR_SUCCESS) return status;
        wchar_t path[MAX_PATH]{};
        DWORD length = MAX_PATH;
        const auto state = MsiGetComponentPathExW(code, Launcher, nullptr,
            MSIINSTALLCONTEXT_MACHINE, path, &length);
        if (state != INSTALLSTATE_LOCAL || !length) return ERROR_UNKNOWN_COMPONENT;
        found = {code, path};
        return ERROR_SUCCESS;
    });
}

inline bool arguments(const Registration& record, const wchar_t* current, std::wstring& command)
{
    if (record.product.size() != 38 || record.product.front() != L'{' || record.product.back() != L'}'
        || _wcsicmp(record.launcher.c_str(), current) != 0) return false;
    GUID id{};
    if (CLSIDFromString(record.product.c_str(), &id) != S_OK) return false;
    command = L"/x " + record.product;
    return true;
}
} // namespace Products
