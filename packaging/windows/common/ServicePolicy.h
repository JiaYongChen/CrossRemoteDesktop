#pragma once

#include <exception>
#include <optional>
#include <string>
#include <string_view>

#include "Manifest.h"
#include "ServiceManager.h"
#include "unattended/windows/LocalProtocol.h"

namespace Native::ServicePolicy {

struct Approval {
    wstring kind, path, directoryId, frontendHash, providerBuild, fullVersion, releaseVersion;
    DWORD migrate{};
    bool operator==(const Approval&) const = default;
};

struct ComServer {
    wstring path, model;
    bool operator==(const ComServer&) const = default;
};

struct Preview {
    std::optional<ComServer> com;
    bool provider{};
    bool operator==(const Preview&) const = default;
};

struct Registration {
    bool service{};
    Preview preview;
    wstring grantDigest;
    wstring image, account;
    DWORD type{}, start{}, state{};
    Approval approval;
    bool operator==(const Registration&) const = default;
};

inline wstring image(const ServiceInput& input)
{
    return L"\"" + input.root + L"\\UltraDesktopService.exe\"";
}

inline wstring previewDll(const wstring& root)
{
    return root + L"\\UltraDesktopCredentialProvider.dll";
}

inline Preview installedPreview(const ServiceInput& input)
{
    return {ComServer{previewDll(input.root), L"Apartment"}, true};
}

// The caller has checked the machine-wide CLSID, key shapes, ACLs and (when
// present) the provider name. Never infer ownership from a DLL basename.
inline void validatePreview(const ServiceInput& input, const Preview& preview)
{
    using InstallPath::same;
    if (!preview.com) {
        if (!input.managed && preview.provider)
            fail(L"已有登录预览组件缺少 COM 注册，无法确认归属。请先使用原部署工具移除。", ERROR_ALREADY_EXISTS);
        return;
    }
    const auto& [path, model] = *preview.com;
    const auto target = previewDll(input.root);
    const auto programs = input.root.substr(0, input.root.rfind(L'\\'));
    const bool fixedLegacy = same(path, previewDll(programs + L"\\UltraDesktop Unattended"))
        || same(path, previewDll(programs + L"\\UltraDesktop"));
    // A custom path must be the pinned application directory selected for
    // this install, with both the product CLSID and named provider present.
    const bool selected = preview.provider && same(path, previewDll(input.app))
        && same(wstring_view(input.app).substr(input.app.rfind(L'\\') + 1), L"UltraDesktop");
    if (!same(path, target) && (input.managed || (!fixedLegacy && !selected)))
        fail(L"登录预览 COM 注册路径不匹配，请先使用原部署工具移除。\r\n已注册　" + path
             + L"\r\n预期路径　" + target, ERROR_INVALID_DATA);
    if (!same(model, L"Apartment"))
        fail(L"登录预览 COM 线程模型不匹配，预期为 Apartment。\r\n当前模型　" + model
             + L"\r\n组件路径　" + path, ERROR_INVALID_DATA);
    if (!input.managed && !preview.provider && !fixedLegacy)
        fail(L"登录预览 COM 注册缺少产品登记，无法确认归属。\r\n" + path, ERROR_ALREADY_EXISTS);
}

inline void checkRetiredFiles(const ServiceInput& input, const wstring& dir, bool deployed, auto present)
{
    const auto pending = previewDll(dir) + L".pending";
    if (present(pending)) fail(L"旧版登录预览组件仍有待替换文件。\r\n" + pending, ERROR_BUSY);
    // Only the new service directory may contain our freshly staged service files.
    if (deployed && InstallPath::same(dir, input.root)) return;
    for (const auto* name : {L"\\UltraDesktopCredentialProvider.dll", L"\\UltraDesktopService.exe",
                             L"\\UltraDesktopAgent.exe", L"\\.update.lock"}) {
        const auto file = dir + name;
        if (present(file))
            fail(L"旧版登录预览组件或服务文件仍存在，请先使用原部署工具移除。\r\n" + file, ERROR_ALREADY_EXISTS);
    }
}

inline Approval approved(const ServiceInput& input)
{
    auto build = input.contract + L":" + input.providerHash;
    if (!input.previousProviderHash.empty()) build += L":" + input.previousProviderHash;
    return {L"Installed", input.app + L"\\UltraDesktop.exe", input.directoryId, input.frontendHash,
            build, input.fullVersion, input.releaseVersion, 0};
}

inline void validate(const ServiceInput& input, const Registration& prior, const wstring& fixedRoot)
{
    using InstallPath::same;
    if (fixedRoot.empty() || !same(input.root, fixedRoot) || !InstallPath::validPath(input.app)
        || InstallPath::overlaps(input.app, input.root))
        fail(L"服务必须安装到独立的系统目录。");
    if (!input.managed && (prior.service || !prior.grantDigest.empty() || input.uninstall))
        fail(L"已有服务或授权记录不属于此安装。请先使用原部署工具移除。", ERROR_ALREADY_EXISTS);
    validatePreview(input, prior.preview);
    const auto full = version(input.fullVersion, 4);
    const auto release = version(input.releaseVersion, 3);
    const auto hexField = [](wstring_view text, size_t length = 64) {
        return text.size() == length && text.find_first_not_of(L"0123456789abcdefABCDEF") == text.npos;
    };
    if (!hexField(input.directoryId, 48) || input.directoryId.find_first_not_of(L'0') == wstring::npos
        || !hexField(input.frontendHash) || !hexField(input.contract) || !hexField(input.providerHash))
        fail(L"主程序目录标识或安装摘要无效。");
    if (!input.previousProviderHash.empty()) {
        // A deferred update must also match the prior, machine-owned contract.
        const auto old = input.contract + L":" + input.previousProviderHash;
        const auto& build = prior.approval.providerBuild;
        if (input.uninstall || !prior.service || !hexField(input.previousProviderHash)
            || same(input.previousProviderHash, input.providerHash)
            || !same(wstring_view(build).substr(0, old.size()), old)
            || (build.size() != old.size() && (build.size() != old.size() + 65 || build[old.size()] != L':'
                || !hexField(wstring_view(build).substr(old.size() + 1)))))
            fail(L"正在使用的登录预览组件与此版本不兼容，请重启后再更新。", ERROR_SHARING_VIOLATION);
    }
    if (!prior.service) return;
    const auto& old = prior.approval;
    if (old.kind != L"Installed" || !same(prior.image, image(input)) || old.migrate)
        fail(L"已有服务属于开发版或其他部署。请先使用原部署工具移除。", ERROR_SERVICE_EXISTS);
    if (!same(prior.account, L"LocalSystem") || prior.type != SERVICE_WIN32_OWN_PROCESS
        || (prior.start != SERVICE_AUTO_START && prior.start != SERVICE_DEMAND_START && prior.start != SERVICE_DISABLED)
        || (prior.state != SERVICE_RUNNING && prior.state != SERVICE_STOPPED))
        fail(L"无人值守服务的账户、类型或状态异常。", ERROR_INVALID_SERVICE_CONTROL);
    if (!same(old.path, input.app + L"\\UltraDesktop.exe") || !same(old.directoryId, input.directoryId)
        || !hexField(old.frontendHash))
        fail(L"服务绑定的主程序目录或身份不匹配。请确认安装目录未被替换。");
    if (version(old.fullVersion, 4) > full || version(old.releaseVersion, 3) > release)
        fail(L"已安装的服务版本较新，无法降级。", ERROR_REVISION_MISMATCH);
}

// A failed operation discards the entire batch. In particular, deleting
// InprocServer32 alone must never leave a half-registered CLSID behind.
inline void updatePreview(auto& batch, const Preview& from, const Preview& to)
{
    if (batch.current() != from) fail(L"登录预览组件的注册信息已被其他进程修改。", ERROR_INVALID_STATE);
    if (from.provider && !to.provider) batch.removeProvider();
    if (from.com && !to.com) {
        batch.removeServer();
        batch.removeClass();
    } else if (!from.com && to.com) {
        batch.addClass();
        batch.addServer(*to.com);
    } else if (from.com != to.com) {
        batch.replaceServer(*to.com);
    }
    if (to.provider && !from.provider) batch.addProvider();
    if (batch.current() != to) fail(L"无法核对登录预览注册信息。");
    batch.commit();
}

inline void checkGrant(wstring_view expected, wstring_view actual)
{
    if (expected != actual) fail(L"无人值守授权在维护过程中已发生变化，已保留当前记录。", ERROR_INVALID_STATE);
}

inline void checkHealth(const Unattended::Reply& response, const wstring& fullVersion)
{
    // Match ServiceHealth::describe without bringing Qt into the installer.
    const auto technical = fullVersion.substr(0, fullVersion.rfind(L'.'));
    if (technical.size() >= sizeof(response.server)
        || response.nonce != (0x5544483100000000ULL | Unattended::ProtocolVersion))
        fail(L"服务健康检查响应无效。", ERROR_INVALID_DATA);
    for (size_t i = 0; i < sizeof(response.server); ++i) {
        if (response.server[i] != (i < technical.size() ? technical[i] : 0))
            fail(L"运行中的服务技术版本与安装包不符。", ERROR_REVISION_MISMATCH);
    }
    if (response.error == ERROR_NOT_READY)
        fail(L"服务未在配置的端口上监听。请检查该端口是否被其他程序占用。", response.error);
    if (response.error) fail(L"服务健康检查失败。", response.error);
}

// The file transaction restores the old binaries between stopNew and rollback.
// No authorization bytes or service identity are kept in the transaction.
class Transaction {
    Registration before;
    enum class Phase { Initial, Preparing, Ready, Applying, Applied, Finished };
    Phase phase = Phase::Initial;
    bool created{}, changed{}, providerChanged{}, locked{}, starting{}, repair{};
    Preview applied;

public:
    void prepare(auto& machine, const wstring& fixedRoot)
    {
        if (phase != Phase::Initial) fail(L"服务维护事务已启动。");
        before = machine.snapshot();
        validate(machine.input, before, fixedRoot);
        repair = !machine.input.managed && before.preview.com.has_value();
        if (repair) {
            machine.verifyRemnant(before.preview.com->path, false);
            reportDetail(machine.input.log, L"检测到已失效的旧版登录预览注册，安装成功后将自动修复");
        }
        phase = Phase::Preparing;
        if (before.service) {
            machine.setStart(SERVICE_DISABLED);
            machine.stop();
            if (before.state == SERVICE_RUNNING) reportDetail(machine.input.log, L"已停止无人值守服务");
            checkGrant(before.grantDigest, machine.currentGrant());
        }
        phase = Phase::Ready;
    }

    void apply(auto& machine)
    {
        if (phase != Phase::Ready) fail(L"服务维护事务尚未就绪。");
        auto expected = before;
        if (expected.service) {
            expected.start = SERVICE_DISABLED;
            expected.state = SERVICE_STOPPED;
        }
        if (expected != machine.snapshot()) fail(L"服务或登录预览组件的注册信息已发生变化。");
        if (repair) machine.verifyRemnant(before.preview.com->path, true);
        phase = Phase::Applying;
        if (!machine.input.uninstall) {
            machine.lock();
            locked = true;
            if (!before.service) {
                machine.create();
                created = true;
                reportDetail(machine.input.log, L"已注册无人值守服务");
            }
            changed = true;
            machine.approve(approved(machine.input));
            reportDetail(machine.input.log, L"已配置无人值守服务");
        }
        const auto install = !machine.input.uninstall;
        if (install) {
            applied = installedPreview(machine.input);
            if (!repair && before.preview.com) applied.com = before.preview.com;
        }
        if (!repair && before.preview != applied) {
            machine.provide(before.preview, applied);
            providerChanged = true;
            reportDetail(machine.input.log, install ? L"已注册登录预览组件" : L"已注销登录预览组件");
        }
        if (install) {
            machine.setStart(SERVICE_AUTO_START);
            starting = true;
            machine.start(true);
            reportDetail(machine.input.log, L"无人值守服务已启动，健康检查通过");
        }
        phase = Phase::Applied;
    }

    void stopNew(auto& machine)
    {
        if (starting && phase != Phase::Finished) {
            machine.setStart(SERVICE_DISABLED);
            machine.stop();
            starting = false;
            reportDetail(machine.input.log, L"新服务已停止");
        }
    }

    void rollback(auto& machine)
    {
        if (phase == Phase::Initial || phase == Phase::Finished) return;
        stopNew(machine);
        std::exception_ptr failure;
        const auto restore = [&](auto action) {
            try { action(); } catch (...) { if (!failure) failure = std::current_exception(); }
        };
        if (created) restore([&] { machine.remove(nullptr); });
        if (changed && before.service) restore([&] { machine.approve(before.approval); });
        if (providerChanged) restore([&] { machine.provide(applied, before.preview); });
        if (locked) restore([&] { machine.unlock(); });
        if (failure) std::rethrow_exception(failure);
        if (before.service) {
            const bool running = before.state == SERVICE_RUNNING;
            machine.setStart(running && before.start == SERVICE_DISABLED ? SERVICE_DEMAND_START : before.start);
            if (running) restore([&] {
                machine.start(false);
                reportDetail(machine.input.log, L"已恢复原服务的运行状态");
            });
            if (running && before.start == SERVICE_DISABLED) machine.setStart(before.start);
        }
        phase = Phase::Finished;
        if (failure) std::rethrow_exception(failure);
    }

    void commit(auto& machine)
    {
        if (phase != Phase::Applied) fail(L"服务维护尚未完成。");
        if (machine.input.uninstall) {
            machine.remove(&before.grantDigest);
            if (before.service) reportDetail(machine.input.log, L"已注销无人值守服务");
            if (!before.grantDigest.empty()) reportDetail(machine.input.log, L"已撤销无人值守授权");
        } else {
            if (repair) {
                machine.verifyRemnant(before.preview.com->path, true);
                checkGrant(before.grantDigest, machine.currentGrant());
                // Validate and hold the maintenance marker until the registry
                // commit. No later failure should require restoring an old DLL path.
                machine.prepareUnlock();
                machine.provide(before.preview, applied);
            }
            machine.unlock();
            locked = false;
            if (repair) reportDetail(machine.input.log, L"已修复旧版登录预览组件注册");
        }
        phase = Phase::Finished;
    }
};

} // namespace Native::ServicePolicy
