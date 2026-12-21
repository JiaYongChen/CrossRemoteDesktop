#include "Products.h"

#include <vector>

// Exercise the launcher's selection and command line without opening the
// installer database on this machine or starting any child processes.
int main()
{
    using namespace Products;
    const Registration oldProduct{L"{061069D9-12AB-40FF-9A7D-248890570F9A}", L"D:\\Apps\\极域桌面\\uninstall.exe"};
    const Registration upgrade{L"{7EC90DD7-9CF3-4BD3-9D51-A8FBF126362B}", oldProduct.launcher};
    Registration selected;
    std::wstring command;
    const auto lookup = [&](const std::vector<Registration>& products) {
        return resolve(selected, [&](DWORD index, Registration& value) -> UINT {
            if (index >= products.size()) return ERROR_NO_MORE_ITEMS;
            value = products[index];
            return ERROR_SUCCESS;
        });
    };
    if (!lookup({}) || arguments(selected, L"", command)) return 1;
    for (const auto& installed : {oldProduct, upgrade}) {
        if (!lookup({installed}) || !arguments(selected, oldProduct.launcher.c_str(), command)
            || command != L"/x " + installed.product) return 2;
        if (arguments(selected, L"C:\\Temp\\uninstall.exe", command)) return 3;
    }
    if (lookup({oldProduct, upgrade}) || lookup({{upgrade.product, L""}})) return 4;
    if (arguments({L"{bad-guid}", upgrade.launcher}, upgrade.launcher.c_str(), command)) return 5;
    if (resolve(selected, [](DWORD, Registration&) { return ERROR_ACCESS_DENIED; })) return 6;
    return 0;
}
