#include "Products.h"
#include <vector>

int main()
{
    using namespace Products;
    const Registration old{L"{061069D9-12AB-40FF-9A7D-248890570F9A}",
        L"D:\\Apps\\极域桌面\\uninstall.exe", L"1.0.0", L"UltraDesktop", L"UltraDesktop"};
    auto lookup = [](const std::vector<Registration>& rows) {
        return resolve([&](DWORD i, Registration& out) -> UINT {
            if (i == rows.size()) return ERROR_NO_MORE_ITEMS;
            out = rows[i];
            return ERROR_SUCCESS;
        });
    };
    if (!lookup({}).product.empty() || lookup({old}) != old) return 1;
    for (int i = 0; i < 5; ++i) {
        auto bad = old;
        if (!i) bad.publisher.clear();
        if (i == 1) bad.product = L"/x arbitrary";
        if (i == 2) bad.launcher = L"\\\\remote\\app\\uninstall.exe";
        if (i == 3) bad.name = L"Other";
        try { lookup(i == 4 ? std::vector{bad, old} : std::vector{bad}); return 2; }
        catch (const Native::Error&) {}
    }
    for (const DWORD status : {0u, 1602u, 1603u, 3010u, 1641u}) {
        int launches = 0;
        try {
            removePrevious(old, [&] { return launches ? Registration{} : old; },
                [&](const wstring& command) {
                    if (command != L"/x " + old.product + L" /qn /norestart") return DWORD(ERROR_INVALID_DATA);
                    ++launches;
                    return status;
                });
            if (status) return 3;
        } catch (const Native::Error& error) {
            if (!status || status != error.code) return 4;
        }
        if (launches != 1) return 5;
    }
    int calls = 0;
    try {
        removePrevious(old, [] { return Registration{}; }, [&](auto) { ++calls; return 0u; });
        return 6;
    } catch (const Native::Error&) {}
    if (calls) return 7;
    try { removePrevious(old, [&] { return old; }, [](auto) { return 0u; }); return 8; }
    catch (const Native::Error&) {}
    return 0;
}
