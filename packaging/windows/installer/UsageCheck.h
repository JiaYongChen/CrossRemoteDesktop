#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>

#include "Diagnostics.h"
#include "FileUsage.h"
#include "InstallPath.h"

namespace UsageCheck {
using std::wstring;
using std::wstring_view;

inline wstring line(const FileUsage::Holder& holder)
{
    // Never format an application-supplied window title, command line or
    // arbitrary control characters as a process identity.
    auto name = holder.name;
    if (name.empty() || name.find_first_of(L"\\/:") != wstring::npos
        || std::any_of(name.begin(), name.end(), [](wchar_t ch) {
            return ch < 32 || (ch >= 0x2028 && ch <= 0x202e) || (ch >= 0x2066 && ch <= 0x2069);
        })) name = L"进程名不可用";
    return name + L"  (PID " + std::to_wstring(holder.pid) + L")\r\n" + holder.path;
}

// A SYSTEM-only login component is checked by the installer before
// Prepare can stop the service. Never suggest closing the sign-in process.
inline bool managedPreview(const FileUsage::Holder& holder, const wstring& provider,
                           const wstring& systemImage)
{
    return !systemImage.empty() && InstallPath::same(holder.path, provider)
        && InstallPath::same(holder.image, systemImage);
}

// Query again only in response to an explicit Retry. Quiet installations
// record the same details, then fail so the transaction can roll back safely.
template<class Scan, class Log, class Prompt>
UINT check(bool interactive, Scan scan, Log log, Prompt prompt)
{
    for (;;) {
        const auto report = scan();
        if (report.error) {
            wstring message = (report.error == ERROR_SHARING_VIOLATION || report.error == ERROR_LOCK_VIOLATION)
                ? L"文件正在使用中，暂时无法确认占用进程。错误码 " : L"无法核实文件占用情况。错误码 ";
            message += std::to_wstring(report.error);
            if (InstallerDiagnostics::validPath(report.errorPath)) message += L"\r\n" + report.errorPath;
            log(message);
            if (!interactive) return ERROR_INSTALL_FAILURE;
            if (prompt(message) != IDRETRY) return ERROR_INSTALL_USEREXIT;
            continue;
        }
        if (report.holders.empty()) return ERROR_SUCCESS;
        wstring message = L"以下文件正在使用中。请保存工作并释放占用，然后点击“重试”。";
        // A single Qt process can load dozens of DLLs. Prefer one example
        // per PID in the dialog so the Retry and Cancel buttons stay visible.
        std::vector<DWORD> shown;
        for (const auto& row : report.holders) {
            const auto text = line(row);
            log(text);
            if (shown.size() < 5 && message.size() + text.size() < 900
                && std::find(shown.begin(), shown.end(), row.pid) == shown.end()) {
                message += L"\r\n\r\n" + text;
                shown.push_back(row.pid);
            }
        }
        if (shown.size() < report.holders.size())
            message += L"\r\n\r\n其他占用项请查看 安装日志。";
        if (!interactive) return ERROR_INSTALL_FAILURE;
        if (prompt(message) != IDRETRY) return ERROR_INSTALL_USEREXIT;
    }
}

} // namespace UsageCheck
