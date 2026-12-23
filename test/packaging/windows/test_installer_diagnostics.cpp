#include "installer/Diagnostics.h"
#include "installer/UsageCheck.h"

#include <string>

// Native failures carry system, probe or service codes without script output.
int main()
{
    using namespace InstallerDiagnostics;
    if (reasonText(L"ACCESS_DENIED").empty() || !validPath(L"E:\\Program Files\\UltraDesktop")
        || validPath(L"E:\\..\\other") || validPath(L"E:\\file\nsecret")) return 1;
    if (startupReason(4104).find(L"目录标识") == std::wstring::npos
        || startupReason(4114).find(L"解密") == std::wstring::npos
        || probeReason(7).find(L"端口") == std::wstring::npos) return 2;
    const std::wstring app = LR"(E:\Program Files\UltraDesktop)";
    const std::wstring svc = LR"(C:\Program Files\UltraDesktop-Service)";
    const auto provider = svc + L"\\UltraDesktopCredentialProvider.dll";
    const std::wstring system = LR"(C:\Windows\System32\LogonUI.exe)";
    const FileUsage::Holder preview{72, L"LogonUI.exe", provider, system};
    if (!UsageCheck::managedPreview(preview, provider, system)
        || UsageCheck::managedPreview(preview, app + L"\\other.dll", system)
        || UsageCheck::managedPreview({72, preview.name, provider, app + L"\\LogonUI.exe"}, provider, system)
        || UsageCheck::managedPreview({72, preview.name, provider, {}}, provider, system)) return 17;

    const auto file = app + L"\\UltraDesktop.exe";
    FileUsage::Report busy;
    busy.holders = {{56, L"UltraDesktop.exe", file}, {56, L"UltraDesktop.exe", app + L"\\shared.dll"}};
    int prompts = 0, scans = 0;
    std::wstring logged, displayed;
    const auto scan = [&] { ++scans; return busy; };
    const auto log = [&](const std::wstring& msg) { logged += msg; };
    const auto retry = [&](const std::wstring& msg) { ++prompts; displayed = msg; return IDRETRY; };
    if (UsageCheck::check(false, scan, log, retry) != ERROR_INSTALL_FAILURE || prompts || scans != 1
        || logged.find(file) == logged.npos || logged.find(L"PID 56") == logged.npos
        || logged.find(app + L"\\shared.dll") == logged.npos) return 18;
    if (UsageCheck::check(true, scan, log, [](const auto&) { return IDCANCEL; }) != ERROR_INSTALL_USEREXIT
        || scans != 2) return 19;
    if (UsageCheck::check(true, [&] { return ++scans == 3 ? busy : FileUsage::Report{}; }, log, retry)
            != ERROR_SUCCESS || prompts != 1 || scans != 4
        || displayed.find(L"UltraDesktop.exe  (PID 56)") == displayed.npos
        || displayed.find(file) == displayed.npos || displayed.find(L"shared.dll") != displayed.npos) return 20;
    logged.clear();
    if (UsageCheck::check(false, [&] { return FileUsage::Report{{}, ERROR_ACCESS_DENIED, file}; },
                          log, retry) != ERROR_INSTALL_FAILURE || prompts != 1
        || logged.find(file) == logged.npos || logged.find(L"PID") != logged.npos) return 21;
    return 0;
}
