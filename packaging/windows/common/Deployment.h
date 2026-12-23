#pragma once

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "Files.h"
#include "Pending.h"
#include "Registration.h"
#include "ServiceManager.h"
#include "Transaction.h"
#include "installer/UsageCheck.h"

namespace Native {
inline constexpr wchar_t providerName[] = L"UltraDesktopCredentialProvider.dll";

inline void validateLocation(const wstring& app, bool managed)
{
    if (!InstallPath::validPath(app) || GetDriveTypeW(app.substr(0, 3).c_str()) != DRIVE_FIXED)
        fail(L"请选择本地磁盘上的独立安装目录。", ERROR_INVALID_NAME);
    if (auto issue = InstallPath::checkLocation(app))
        fail(InstallerDiagnostics::reasonText(issue.reason) + L"\r\n" + issue.path);
    auto issue = InstallPath::walk(app, [managed](const wstring& part, InstallPath::Scope scope) {
        if (managed && scope == InstallPath::Scope::Install) scope = InstallPath::Scope::Ancestor;
        return InstallPath::inspect(part, scope, false);
    });
    if (issue) fail(InstallerDiagnostics::reasonText(issue.reason) + L"\r\n" + issue.path, issue.code);
}

struct Progress {
    Window* window{};
    bool interactive{};
    DetailLog log;
    void show(const wstring& message, int percent) const
    {
        reportDetail(log, message);
        if (window) window->progress(message, percent);
    }
    void check(const std::vector<wstring>& paths) const
    {
        const auto result = UsageCheck::check(interactive,
            [&] { return FileUsage::inspect(paths); },
            [&](const wstring& text) { reportDetail(log, text); }, [&](const wstring& detail) {
                return MessageBoxW(window ? window->handle() : nullptr, detail.c_str(),
                                   L"文件正在使用中", MB_RETRYCANCEL | MB_ICONWARNING);
            });
        if (result) fail(L"程序文件仍被占用，已取消维护。", result);
    }
    void replace(FileTransaction& files, const wstring& path, const wstring& source,
                 const Entry* entry, bool owned, bool service, bool deferred = false) const
    {
        // Removal is idempotent. A missing component does not count as removed.
        const bool present = entry || GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
        files.replace(path, source, entry, owned, service);
        if (deferred && entry) reportDetail(log, L"已暂存", entry->name, service);
        else if (present) reportDetail(log, entry ? L"已写入" : L"已移除", path, service);
    }
};

enum class ProviderAction { Replace, Keep, Defer, Retire };
inline ProviderAction providerAction(bool busy, bool logonOnly, bool matching, bool compatible, bool remove)
{
    if (!busy) return ProviderAction::Replace;
    if (!logonOnly) fail(L"登录预览组件仍被占用，请关闭相关程序后重试。", ERROR_SHARING_VIOLATION);
    if (remove) return ProviderAction::Retire;
    if (matching) return ProviderAction::Keep;
    if (!compatible) fail(L"登录预览组件正在使用中，版本不兼容。请重启后再安装。", ERROR_SHARING_VIOLATION);
    return ProviderAction::Defer;
}

class Deployment {
    const std::optional<Record>& before;
    const std::optional<Record>& after;
    const wstring& work;
    const Progress& progress;
    const bool remove;
    const wstring app, service, provider;
    Manifest prior, target;
    std::map<wstring, const Entry*> oldFiles, nextFiles;
    std::vector<wstring> paths;
    Directories directories;
    FileTransaction transaction;
    std::unique_ptr<ServiceManager> manager;
    ProviderAction preview = ProviderAction::Replace;
    bool registered{}, reboot{}, queued{};
    std::vector<std::pair<wstring, wstring>> retired;
    ShellIconChanges<> shellChanges;

    wstring path(const Entry& item) const { return (item.service ? service : app) + L"\\" + item.name; }

    void folders()
    {
        validateLocation(app, before.has_value());
        directories.hold(InstallPath::knownFolder(CSIDL_PROGRAM_FILES), Policy::Service, false, false);
        directories.parents(app, !remove);
        auto handle = directories.hold(app, Policy::Desktop, !before);
        if (!handle || fileId(handle) != (before ? before->id : after->id))
            fail(L"主程序目录与安装记录不一致。请检查目录是否被替换。\r\n" + app);
        if (!before && InstallPath::inspectContents(app)) fail(L"安装目录中已有其他文件。\r\n" + app);
        if (!before && exists(service) && InstallPath::inspectContents(service))
            fail(L"已有服务文件不属于本次安装。\r\n" + service);
        if (!directories.hold(service, Policy::Service, !remove)) fail(L"找不到已安装的服务目录。");
        Pending::ensureClear(provider);
        if (exists(service + L"\\.update.lock"))
            fail(L"上次服务维护仍在执行或已中断。请先核对维护日志。\r\n" + service + L"\\.update.lock", ERROR_BUSY);
        if (exists(provider + L".pending"))
            fail(L"登录预览组件留有未登记的替换文件，请先核对维护日志。\r\n" + provider + L".pending", ERROR_BUSY);
        const auto common = InstallPath::knownFolder(CSIDL_COMMON_APPDATA);
        if (common.empty() || !directories.hold(common, Policy::Desktop, false, false)) fail(L"无法获取系统数据目录。");
        const auto store = common + L"\\UltraDesktop-Service";
        if (directories.hold(store, Policy::Data, !remove) && exists(store + L"\\identity.bin")) {
            auto file = openFile(store + L"\\identity.bin", FILE_READ_ATTRIBUTES | READ_CONTROL,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
            checkSecurity(file.get(), store, Policy::Data);
        }
        for (const auto* list : {&prior, &target}) {
            for (const auto& item : list->entries) {
                const auto file = path(item);
                if (file.size() >= MAX_PATH) fail(L"安装路径过长\r\n" + file);
                if (item.name.find(L'\\') != wstring::npos)
                    directories.hold(file.substr(0, file.rfind(L'\\')),
                                     item.service ? Policy::Service : Policy::Desktop, !remove);
                if (exists(file)) {
                    auto existing = openFile(file, FILE_READ_ATTRIBUTES | (item.service ? READ_CONTROL : 0),
                                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
                    if (item.service) checkSecurity(existing.get(), file, Policy::Service);
                }
                if (list == &prior) oldFiles.emplace(file, &item);
                else nextFiles.emplace(file, &item);
                if (file != provider) paths.push_back(file);
            }
        }
    }

    void checkPreview()
    {
        if (!exists(provider)) return;
        if (!oldFiles.contains(provider)) fail(L"未能核验现有登录预览组件。");
        const auto usage = FileUsage::inspect({provider});
        if (usage.error || usage.holders.empty()) {
            if (usage.error) progress.check({provider});
            return;
        }
        const auto logon = InstallPath::knownFolder(CSIDL_SYSTEM) + L"\\LogonUI.exe";
        const bool managed = std::all_of(usage.holders.begin(), usage.holders.end(), [&](const auto& holder) {
            return UsageCheck::managedPreview(holder, provider, logon);
        });
        if (!managed) { progress.check({provider}); return; }
        const auto& old = prior.find(true, providerName);
        old.verify(provider);
        preview = providerAction(true, true, !remove && old.hash == target.find(true, providerName).hash,
                                 !remove && prior.contract == target.contract, remove);
    }

    void retire(const wstring& file, const wstring& name)
    {
        if (!exists(file)) return;
        const auto dest = work + L"\\" + name;
        retired.emplace_back(file, dest);
        if (!MoveFileExW(file.c_str(), dest.c_str(), MOVEFILE_WRITE_THROUGH)) {
            const auto error = GetLastError();
            retired.pop_back();
            fail(L"无法移走正在使用的组件，请重启后重试。\r\n" + file, error);
        }
        reportDetail(progress.log, L"已移出", file, true);
    }

public:
    Deployment(const std::optional<Record>& current, const std::optional<Record>& next, const wstring& stage,
               const Progress& reporter)
        : before(current), after(next), work(stage), progress(reporter), remove(!next),
          app((next ? next : current)->path), service(InstallPath::serviceRoot()),
          provider(service + L"\\" + providerName)
    {
        if (before) prior = Manifest::parse(before->list);
        if (after) target = Manifest::parse(after->list);
    }

    void prepare()
    {
        folders();
        checkPreview();
        std::vector<wstring> desktop;
        for (const auto& file : paths)
            if (InstallPath::contains(app, file)) desktop.push_back(file);
        progress.check(desktop);
        const auto& files = remove ? prior : target;
        const auto& record = remove ? *before : *after;
        manager = std::make_unique<ServiceManager>(ServiceInput{app, service, record.id,
            files.find(false, L"UltraDesktop.exe").hash, files.find(true, providerName).hash, files.contract,
            files.full, files.release, preview == ProviderAction::Defer ? prior.find(true, providerName).hash : L"",
            remove, bool(before), progress.log});
        progress.show(L"正在核验系统服务和登录组件…", 42);
        manager->prepare();
        progress.check(paths);
    }

    void files()
    {
        progress.show(remove ? L"正在移除程序文件…" : L"正在部署程序文件…", 55);
        shellChanges.prepare(app, service, before.has_value(), remove);
        for (const auto& [file, old] : oldFiles) {
            if (nextFiles.contains(file)) continue;
            if (file == provider && preview == ProviderAction::Retire) {
                retire(file, L"retired.dll");
                continue;
            }
            progress.replace(transaction, file, {}, nullptr, true, old->service);
        }
        for (const auto& [file, item] : nextFiles) {
            if (file == provider && preview == ProviderAction::Keep) {
                reportDetail(progress.log, L"已保留", file, true);
                continue;
            }
            const bool defer = file == provider && preview == ProviderAction::Defer;
            progress.replace(transaction, defer ? file + L".pending" : file, work + L"\\" + item->id,
                             item, !defer && oldFiles.contains(file), item->service, defer);
        }
        // Only the protected copy may be launched with administrator rights.
        const auto engine = service + L"\\uninstall.exe";
        if (remove) {
            prior.find(false, L"uninstall.exe").verify(engine);
            retire(engine, L"retired.exe");
        } else {
            const auto& item = target.find(false, L"uninstall.exe");
            progress.replace(transaction, engine, work + L"\\" + item.id, &item, bool(before), true);
        }
    }
    void apply()
    {
        progress.show(remove ? L"正在注销登录组件…" : L"正在启动并验证系统服务…", remove ? 48 : 76);
        manager->apply();
    }
    void registerApp()
    {
        progress.show(L"正在更新快捷方式和安装记录…", 92);
        for (const auto id : {CSIDL_COMMON_PROGRAMS, CSIDL_COMMON_DESKTOPDIRECTORY}) {
            const auto folder = InstallPath::knownFolder(id);
            const bool start = id == CSIDL_COMMON_PROGRAMS;
            const bool owned = before && (start || before->shortcut);
            const bool wanted = after && (start || after->shortcut);
            if (!owned && !wanted) continue;
            if (folder.empty()) fail(L"无法定位公共快捷方式目录。");
            directories.parents(folder, false);
            if (!directories.hold(folder, Policy::Desktop, false, false)) {
                if (!wanted) continue;
                fail(L"公共快捷方式目录不存在。");
            }
            const auto change = shortcut(transaction, work, folder, app, owned, wanted);
            shellChanges.link(folder, app, change);
            if (wanted) reportDetail(progress.log, start ? L"已写入开始菜单快捷方式" : L"已写入桌面快捷方式");
        }
        if (readRecord() != before) fail(L"安装记录已被修改。");
        registered = true;
        writeRecord(after);
        reportDetail(progress.log, remove ? L"已移除应用安装记录" : L"已写入应用安装记录");
    }
    void commit()
    {
        if (preview == ProviderAction::Defer) {
            Pending::schedule(provider);
            queued = true;
            reportDetail(progress.log, L"已安排重启后替换登录预览组件");
        }
        manager->commit();
    }
    void stopNew() { if (manager) manager->stopNew(); }
    void restoreRegistration() { if (registered) writeRecord(before); }
    FileRollback restoreFiles()
    {
        auto result = transaction.rollback();
        for (const auto& [original, moved] : retired)
            if (!MoveFileExW(moved.c_str(), original.c_str(), MOVEFILE_WRITE_THROUGH)) result.restored = false;
        return result;
    }
    void rollback() { if (manager) manager->rollback(); }
    DWORD execute()
    {
        transact(*this, remove, progress.log);
        reboot = transaction.commit() || queued;
        for (const auto& item : retired) {
            if (!DeleteFileW(item.second.c_str())) {
                if (!MoveFileExW(item.second.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT))
                    reportDetail(progress.log, L"需要手动清理已停用的", item.first, true);
                else reportDetail(progress.log, L"已安排重启后清理", item.first, true);
                if (item.first == provider) reboot = true;
            }
        }
        if (!retired.empty()) MoveFileExW(work.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        directories.close(true, remove);
        // A rolled-back transaction must never advertise its temporary icons.
        shellChanges.publish();
        if (reboot) reportDetail(progress.log, L"需要重启 Windows 才能完成更改");
        return reboot ? ERROR_SUCCESS_REBOOT_REQUIRED : ERROR_SUCCESS;
    }
};
} // namespace Native
