#include "Products.h"
#include <shellapi.h>

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    Products::Registration installed;
    std::wstring arguments;
    wchar_t file[MAX_PATH]{};
    wchar_t system[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, file, MAX_PATH);
    const UINT s = GetSystemDirectoryW(system, MAX_PATH);
    if (n && n < MAX_PATH && s && s < MAX_PATH && Products::installed(installed)
        && Products::arguments(installed, file, arguments)) {
        const auto exe = std::wstring(system) + L"\\msiexec.exe";
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", exe.c_str(),
                                                   arguments.c_str(), system, SW_SHOWNORMAL)) > 32) return 0;
    }
    MessageBoxW(nullptr, L"无法确认当前安装或启动卸载程序。请从 Windows 设置中卸载极域桌面。",
                L"卸载极域桌面", MB_OK | MB_ICONERROR);
    return ERROR_INSTALL_FAILURE;
}