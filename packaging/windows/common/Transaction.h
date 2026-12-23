#pragma once

#include <exception>
#include <functional>
#include <string>
#include <string_view>

#include "Error.h"

namespace Native {
using DetailLog = std::function<void(const std::wstring&)>;

// A detached copy can remain busy even after every original path was restored.
// Only the latter determines whether it is safe to restart the former service.
struct FileRollback {
    bool restored{true};
    DWORD cleanupError{};
    std::wstring cleanupDetails;

    explicit operator bool() const noexcept { return restored && !cleanupError; }

    void leftover(const std::wstring& path, DWORD code) noexcept
    {
        if (!cleanupError) cleanupError = code;
        try {
            if (!cleanupDetails.empty()) cleanupDetails += L"\r\n";
            cleanupDetails += L"回滚临时文件清理失败（Windows 错误码 " + std::to_wstring(code) + L"）\r\n" + path;
        } catch (...) {} // Diagnostics must not interrupt recovery.
    }
};

// A display/log failure must never trigger rollback or mask the original error.
inline void reportDetail(const DetailLog& log, std::wstring_view text, std::wstring_view file = {},
                         bool service = false) noexcept
{
    if (!log) return;
    const auto saved = GetLastError();
    try {
        std::wstring message(text);
        if (!file.empty()) {
            const auto pos = file.find_last_of(L"\\/");
            if (pos != file.npos) file.remove_prefix(pos + 1);
            message += service ? L"服务文件 " : L" ";
            message += file;
        }
        log(message);
    } catch (...) {}
    SetLastError(saved);
}

// Service startup must be undone before restoring any running binaries.
// Only restart the former service after the old files are all back in place.
template<class Job>
void transact(Job& job, bool removing, const DetailLog& log = {})
{
    const wchar_t* stage = L"核验和停止服务";
    try {
        job.prepare();
        if (removing) {
            stage = L"注销登录预览组件";
            job.apply();
        }
        stage = removing ? L"移除程序文件" : L"部署程序文件";
        job.files();
        if (!removing) {
            stage = L"启动并验证服务";
            job.apply();
        }
        stage = L"更新安装登记和快捷方式";
        job.registerApp();
        stage = L"提交安装事务";
        job.commit();
    } catch (...) {
        const auto failure = std::current_exception();
        reportDetail(log, removing ? L"卸载未完成，正在回滚…" : L"安装未完成，正在回滚…");
        bool ok = true;
        try { job.stopNew(); } catch (...) { ok = false; }
        try { job.restoreRegistration(); } catch (...) { ok = false; }
        FileRollback files;
        try { files = job.restoreFiles(); } catch (...) { files.restored = false; }
        if (files.restored) {
            try { job.rollback(); } catch (...) { ok = false; }
        } else ok = false;
        if (files.cleanupError) reportDetail(log, files.cleanupDetails);
        if (!ok) reportDetail(log, L"回滚未完成，请保留原目录和备份文件。");
        else if (files.cleanupError) reportDetail(log, L"已恢复原状态，部分回滚临时文件未清理。");
        else reportDetail(log, L"回滚完成");
        Error reason{ERROR_INSTALL_FAILURE, L"安装维护时出现异常。"};
        try { std::rethrow_exception(failure); }
        catch (const Error& original) { reason = original; }
        catch (...) {}
        reason.message = std::wstring(L"失败阶段　") + stage + L"\r\n" + reason.message
            + (ok ? L"\r\n已回滚本次原生安装变更。" : L"\r\n回滚未完成，请保留原目录和备份文件。");
        if (files.cleanupError) reason.message += L"\r\n" + files.cleanupDetails;
        throw reason;
    }
}
} // namespace Native
