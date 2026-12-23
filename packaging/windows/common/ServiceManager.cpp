#include "ServiceManager.h"

#include <array>
#include <cstring>
#include <memory>
#include <string>

#include <windows.h>
#include <aclapi.h>
#include <ktmw32.h>

#pragma comment(lib, "KtmW32.lib")

#include "Files.h"
#include "Pending.h"
#include "ServicePolicy.h"

namespace Native {
namespace {
using ServicePolicy::Approval;
using ServicePolicy::ComServer;
using ServicePolicy::Preview;
using ServicePolicy::Registration;
using ScHandle = std::unique_ptr<SC_HANDLE__, decltype(&CloseServiceHandle)>;
using Key = std::unique_ptr<HKEY__, decltype(&RegCloseKey)>;

constexpr auto serviceKey = LR"(SYSTEM\CurrentControlSet\Services\UltraDesktopService)";
const wstring providerKey = LR"(SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\)"
    + wstring(Unattended::ProviderGuid);
const wstring classKey = LR"(SOFTWARE\Classes\CLSID\)" + wstring(Unattended::ProviderGuid);
const wstring inprocKey = classKey + L"\\InprocServer32";

void require(LSTATUS result, const wstring& item)
{
    if (result != ERROR_SUCCESS) fail(L"无法维护服务注册信息\r\n" + item, result);
}

// SCM can inherit a service SID grant from Services. Only this particular
// inherited grant is allowed. Access2 must remain private even for reads.
void verifyKey(HKEY key, const wstring& path)
{
    if (path != serviceKey && path != Unattended::Registry) {
        checkSecurity(key, path, Policy::Registration);
        return;
    }
    PSID owner{};
    PACL acl{};
    PSECURITY_DESCRIPTOR descriptor{};
    const auto result = GetSecurityInfo(key, SE_REGISTRY_KEY, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
        &owner, nullptr, &acl, nullptr, &descriptor);
    const std::unique_ptr<void, decltype(&LocalFree)> guard(descriptor, LocalFree);
    if (result) fail(L"无法核验服务注册表权限\r\n" + path, result);
    if (!trusted(owner) || !acl || !acl->AceCount) fail(L"服务的注册信息不受保护。", ERROR_ACCESS_DENIED);
    constexpr DWORD unsafe = GENERIC_ALL | GENERIC_WRITE | DELETE | WRITE_DAC | WRITE_OWNER
        | KEY_SET_VALUE | KEY_CREATE_SUB_KEY | KEY_CREATE_LINK;
    constexpr SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    for (DWORD i = 0; i < acl->AceCount; ++i) {
        void* entry{};
        if (!GetAce(acl, i, &entry)) fail(L"无法核对服务注册信息的权限。", GetLastError());
        const auto ace = static_cast<ACCESS_ALLOWED_ACE*>(entry);
        if (ace->Header.AceFlags & INHERIT_ONLY_ACE || ace->Header.AceType == ACCESS_DENIED_ACE_TYPE) continue;
        if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE) fail(L"服务注册表包含未知的授权类型。");
        PSID sid = &ace->SidStart;
        if (trusted(sid)) continue;
        if (path == serviceKey && (!(ace->Mask & unsafe) || ((ace->Header.AceFlags & INHERITED_ACE)
            && IsValidSid(sid) && *GetSidSubAuthorityCount(sid) == 6
            && std::memcmp(GetSidIdentifierAuthority(sid), &nt, sizeof(nt)) == 0
            && *GetSidSubAuthority(sid, 0) == SECURITY_SERVICE_ID_BASE_RID))) continue;
        fail(L"服务注册信息或无人值守授权不受保护\r\n" + path, ERROR_ACCESS_DENIED);
    }
}

Key openKey(const wstring& path, REGSAM extra = 0, HANDLE tx = nullptr)
{
    HKEY raw{};
    const REGSAM access = KEY_READ | KEY_WOW64_64KEY | extra;
    // The transacted API reserves ulOptions. Reject links on the ordinary
    // preflight handles, then recheck contents and security in the batch.
    const auto result = tx
        ? RegOpenKeyTransactedW(HKEY_LOCAL_MACHINE, path.c_str(), 0, access, &raw, tx, nullptr)
        : RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), REG_OPTION_OPEN_LINK, access, &raw);
    if (result == ERROR_FILE_NOT_FOUND || result == ERROR_PATH_NOT_FOUND) return Key(nullptr, RegCloseKey);
    require(result, path);
    Key key(raw, RegCloseKey);
    if (RegQueryValueExW(raw, L"SymbolicLinkValue", nullptr, nullptr, nullptr, nullptr) != ERROR_FILE_NOT_FOUND)
        fail(L"服务注册项含有链接\r\n" + path);
    verifyKey(raw, path);
    return key;
}

void shape(HKEY key, DWORD children, DWORD values, const wstring& path)
{
    DWORD childCount{}, valueCount{};
    require(RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, &childCount, nullptr, nullptr,
        &valueCount, nullptr, nullptr, nullptr, nullptr), path);
    if (children != childCount || values != valueCount) fail(L"注册项包含意外内容\r\n" + path);
}

wstring readText(HKEY key, const wchar_t* name)
{
    wchar_t buffer[1024]{};
    DWORD size = sizeof(buffer), kind{};
    require(RegQueryValueExW(key, name, nullptr, &kind, reinterpret_cast<BYTE*>(buffer), &size), name);
    if (kind != REG_SZ || size < sizeof(wchar_t) || size % sizeof(wchar_t) || buffer[size / sizeof(wchar_t) - 1]
        || (wcslen(buffer) + 1) * sizeof(wchar_t) != size) fail(L"服务注册项的格式无效。");
    return buffer;
}

void writeText(HKEY key, const wchar_t* name, const wstring& text)
{
    require(RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(text.c_str()),
        static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t))), name);
}

Approval readApproval(HKEY key)
{
    Approval record;
    record.kind = readText(key, L"DeploymentKind");
    if (record.kind != L"Installed")
        fail(L"已部署开发版或其他版本的服务。请先使用原部署工具移除。", ERROR_SERVICE_EXISTS);
    record.path = readText(key, L"FrontendPath");
    record.directoryId = readText(key, L"FrontendDirectoryId");
    record.frontendHash = readText(key, L"FrontendSHA256");
    record.providerBuild = readText(key, L"ProviderBuild");
    record.fullVersion = readText(key, L"FullVersion");
    record.releaseVersion = readText(key, L"ReleaseVersion");
    DWORD size = sizeof(record.migrate);
    require(RegGetValueW(key, nullptr, L"MigrateLegacyUserData", RRF_RT_REG_DWORD,
        nullptr, &record.migrate, &size), L"MigrateLegacyUserData");
    return record;
}

// The encrypted value is held only on the stack while inspecting it or
// undoing an unsuccessful SCM deletion. No ciphertext enters a checkpoint.
struct SealedGrant {
    std::array<BYTE, 16384> bytes{};
    DWORD size{};
    ~SealedGrant() { SecureZeroMemory(bytes.data(), bytes.size()); }
    wstring read(HKEY key)
    {
        if (!key) return {};
        if (RegQueryValueExW(key, L"Binding1", nullptr, nullptr, nullptr, nullptr) != ERROR_FILE_NOT_FOUND)
            fail(L"旧版授权记录尚未处理，不能接管。");
        DWORD type{};
        size = static_cast<DWORD>(bytes.size());
        const auto result = RegQueryValueExW(key, L"Access2", nullptr, &type, bytes.data(), &size);
        if (result == ERROR_FILE_NOT_FOUND) return {};
        require(result, L"Access2");
        if (type != REG_BINARY || !size) fail(L"无人值守授权记录无效。");
        return sha({bytes.data(), size});
    }
};

struct RegistryBatch {
    Handle tx{nullptr, CloseHandle};
    RegistryBatch()
    {
        const HANDLE handle = CreateTransaction(nullptr, nullptr, 0, 0, 0, 0, nullptr);
        if (handle == INVALID_HANDLE_VALUE) fail(L"无法启动注册表事务。", GetLastError());
        tx.reset(handle);
    }
    ~RegistryBatch() { if (tx) RollbackTransaction(tx.get()); }
    void commit()
    {
        if (!CommitTransaction(tx.get())) fail(L"无法提交注册表事务。", GetLastError());
        tx.reset();
    }
};

std::optional<ComServer> readCom(HANDLE tx = nullptr)
{
    const auto cls = openKey(classKey, 0, tx);
    if (!cls) return std::nullopt;
    shape(cls.get(), 1, 0, classKey);
    const auto server = openKey(inprocKey, 0, tx);
    if (!server) fail(L"登录预览 COM 注册信息不完整。");
    shape(server.get(), 0, 2, inprocKey);
    return ComServer{readText(server.get(), L""), readText(server.get(), L"ThreadingModel")};
}

bool hasProvider(HANDLE tx = nullptr)
{
    const auto provider = openKey(providerKey, 0, tx);
    if (!provider) return false;
    shape(provider.get(), 0, 1, providerKey);
    if (readText(provider.get(), L"") != L"UltraDesktop") fail(L"同名登录预览组件不属于极域桌面。");
    return true;
}

struct PreviewBatch : RegistryBatch {
    Preview current() const { return {readCom(tx.get()), hasProvider(tx.get())}; }
    Key create(const wstring& path) const
    {
        HKEY raw{};
        DWORD disposition{};
        PublicRegistrationSecurity security;
        require(RegCreateKeyTransactedW(HKEY_LOCAL_MACHINE, path.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE,
            KEY_READ | KEY_SET_VALUE | KEY_WOW64_64KEY, &security.attributes, &raw, &disposition,
            tx.get(), nullptr), path);
        Key key(raw, RegCloseKey);
        if (disposition != REG_CREATED_NEW_KEY)
            fail(L"登录预览注册项已被其他进程创建。", ERROR_ALREADY_EXISTS);
        verifyKey(raw, path);
        return key;
    }
    void erase(const wstring& path) const
    {
        require(RegDeleteKeyTransactedW(HKEY_LOCAL_MACHINE, path.c_str(), KEY_WOW64_64KEY, 0,
            tx.get(), nullptr), path);
    }
    void removeProvider() const { erase(providerKey); }
    void removeServer() const { erase(inprocKey); }
    void removeClass() const { erase(classKey); }
    void addClass() const { create(classKey); }
    static void writeServer(HKEY key, const ComServer& server)
    {
        writeText(key, L"", server.path);
        writeText(key, L"ThreadingModel", server.model);
    }
    void addServer(const ComServer& server) const { writeServer(create(inprocKey).get(), server); }
    void replaceServer(const ComServer& server) const
    {
        const auto key = openKey(inprocKey, KEY_SET_VALUE, tx.get());
        if (!key) fail(L"登录预览 COM 注册已被其他进程移除。", ERROR_INVALID_STATE);
        writeServer(key.get(), server);
    }
    void addProvider() const { writeText(create(providerKey).get(), L"", L"UltraDesktop"); }
};

[[noreturn]] void raiseStartError(const SERVICE_STATUS_PROCESS& status)
{
    if (status.dwWin32ExitCode == ERROR_SERVICE_SPECIFIC_ERROR && status.dwServiceSpecificExitCode)
        fail(InstallerDiagnostics::startupReason(status.dwServiceSpecificExitCode), status.dwServiceSpecificExitCode);
    fail(L"无人值守服务启动后退出。", status.dwWin32ExitCode);
}

} // namespace

struct ServiceManager::Impl {
    ServiceInput input;
    ServicePolicy::Transaction transaction;
    ScHandle scm{nullptr, CloseServiceHandle}, service{nullptr, CloseServiceHandle};
    const wstring marker = input.root + L"\\.update.lock";
    Handle releasing{nullptr, CloseHandle};
    std::string token;

    explicit Impl(const ServiceInput& values) : input(values) {}

    SERVICE_STATUS_PROCESS status() const
    {
        SERVICE_STATUS_PROCESS info{};
        DWORD size{};
        if (!QueryServiceStatusEx(service.get(), SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&info),
                                  sizeof(info), &size)) fail(L"无法查询无人值守服务状态。", GetLastError());
        return info;
    }

    Registration snapshot()
    {
        if (exists(marker)) fail(L"上一次服务维护尚未完成\r\n" + marker, ERROR_BUSY);
        if (!scm) {
            scm.reset(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE));
            if (!scm) fail(L"无法访问 Windows 服务管理器。", GetLastError());
        }
        if (!service) {
            service.reset(OpenServiceW(scm.get(), Unattended::ServiceName, SERVICE_QUERY_CONFIG | SERVICE_CHANGE_CONFIG
                | SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE));
            if (!service) {
                const auto code = GetLastError();
                if (code == ERROR_SERVICE_MARKED_FOR_DELETE) fail(L"原服务正在删除，请重启后再安装。", code);
                if (code != ERROR_SERVICE_DOES_NOT_EXIST) fail(L"无法访问原有无人值守服务。", code);
            }
        }
        Registration record;
        record.service = bool(service);
        const auto key = openKey(serviceKey);
        if (service) {
            if (!input.managed) fail(L"已有服务不属于此安装，请先用原部署工具移除。", ERROR_SERVICE_EXISTS);
            if (!key) fail(L"服务管理器与注册表记录不一致。");
            record.approval = readApproval(key.get());
            alignas(QUERY_SERVICE_CONFIGW) BYTE buffer[8192]{};
            const auto config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buffer);
            DWORD bytes{};
            if (!QueryServiceConfigW(service.get(), config, sizeof(buffer), &bytes))
                fail(L"无法读取已有服务配置。", GetLastError());
            if (!config->lpBinaryPathName || !config->lpServiceStartName) fail(L"已有服务配置不完整。");
            record.image = config->lpBinaryPathName;
            record.account = config->lpServiceStartName;
            record.type = config->dwServiceType;
            record.start = config->dwStartType;
            record.state = status().dwCurrentState;
        } else if (key) {
            shape(key.get(), 0, 0, serviceKey);
        }
        record.preview.provider = hasProvider();
        record.preview.com = readCom();
        record.grantDigest = currentGrant();
        return record;
    }

    void lock()
    {
        token.clear();
        for (const wchar_t c : nonce()) token.push_back(static_cast<char>(c));
        auto file = openFile(marker, GENERIC_WRITE | DELETE, 0, CREATE_NEW);
        try {
            writeAll(file.get(), {reinterpret_cast<const BYTE*>(token.data()), token.size()});
            if (!FlushFileBuffers(file.get())) fail(L"无法写入服务维护标记。", GetLastError());
        } catch (...) {
            FILE_DISPOSITION_INFO discard{TRUE};
            SetFileInformationByHandle(file.get(), FileDispositionInfo, &discard, sizeof(discard));
            throw;
        }
    }

    void prepareUnlock()
    {
        auto file = openFile(marker, GENERIC_READ | DELETE, FILE_SHARE_READ);
        char buffer[33]{};
        DWORD size{};
        if (!ReadFile(file.get(), buffer, sizeof(buffer), &size, nullptr)
            || std::string_view(buffer, size) != token) fail(L"服务维护标记与本次事务不匹配。");
        FILE_DISPOSITION_INFO discard{TRUE};
        if (!SetFileInformationByHandle(file.get(), FileDispositionInfo, &discard, sizeof(discard)))
            fail(L"无法解除服务维护状态。", GetLastError());
        // Keep the delete-pending marker open through the registry commit.
        // The service waits for ERROR_FILE_NOT_FOUND, including on rollback.
        releasing = std::move(file);
    }

    void unlock()
    {
        if (!releasing) prepareUnlock();
        releasing.reset();
    }

    void create()
    {
        service.reset(CreateServiceW(scm.get(), Unattended::ServiceName, L"UltraDesktop unattended access",
            SERVICE_CHANGE_CONFIG | SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE,
            SERVICE_WIN32_OWN_PROCESS, SERVICE_DISABLED, SERVICE_ERROR_NORMAL, ServicePolicy::image(input).c_str(),
            nullptr, nullptr, nullptr, nullptr, nullptr));
        if (!service) fail(L"无法创建无人值守服务。", GetLastError());
    }

    void setStart(DWORD mode) const
    {
        if (!ChangeServiceConfigW(service.get(), SERVICE_NO_CHANGE, mode, SERVICE_NO_CHANGE,
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr))
            fail(L"无法设置服务启动方式。", GetLastError());
    }

    void approve(const Approval& approval) const
    {
        const auto key = openKey(serviceKey, KEY_SET_VALUE);
        if (!key) fail(L"无人值守服务注册项不存在。", ERROR_FILE_NOT_FOUND);
        writeText(key.get(), L"DeploymentKind", approval.kind);
        writeText(key.get(), L"FrontendPath", approval.path);
        writeText(key.get(), L"FrontendDirectoryId", approval.directoryId);
        writeText(key.get(), L"FrontendSHA256", approval.frontendHash);
        writeText(key.get(), L"ProviderBuild", approval.providerBuild);
        writeText(key.get(), L"FullVersion", approval.fullVersion);
        writeText(key.get(), L"ReleaseVersion", approval.releaseVersion);
        require(RegSetValueExW(key.get(), L"MigrateLegacyUserData", 0, REG_DWORD,
            reinterpret_cast<const BYTE*>(&approval.migrate), sizeof(DWORD)), L"MigrateLegacyUserData");
        if (readApproval(key.get()) != approval) fail(L"无法核对服务绑定信息。");
    }

    void verifyRemnant(const wstring& path, bool deployed) const
    {
        const auto development = openKey(LR"(SOFTWARE\UltraDesktop\Development)");
        if (development) {
            for (const auto* name : {L"Access2", L"Binding1"}) {
                if (RegQueryValueExW(development.get(), name, nullptr, nullptr, nullptr, nullptr) != ERROR_FILE_NOT_FOUND)
                    fail(L"仍有开发版授权记录，请先使用原部署工具移除。", ERROR_ALREADY_EXISTS);
            }
        }
        const Pending::Detail::Registry queue;
        Pending::Detail::verify(path, false, queue);
        const auto dir = path.substr(0, path.rfind(L'\\'));
        // Deployment already holds the selected app and service directories.
        // Other allowed locations are direct children of the pinned Program Files.
        Handle held{nullptr, CloseHandle};
        if (!InstallPath::same(dir, input.root) && !InstallPath::same(dir, input.app) && exists(dir))
            held = pinFolder(dir, Policy::Service);
        ServicePolicy::checkRetiredFiles(input, dir, deployed, exists);
    }

    void provide(const Preview& before, const Preview& after) const
    {
        const Preview current{readCom(), hasProvider()};
        if (current != before) fail(L"登录预览组件的注册信息已发生变化。", ERROR_INVALID_STATE);
        PreviewBatch batch;
        ServicePolicy::updatePreview(batch, before, after);
    }

    void stop() const
    {
        auto state = status();
        if (state.dwCurrentState == SERVICE_STOPPED) return;
        const Unattended::Handle process(OpenProcess(SYNCHRONIZE, FALSE, state.dwProcessId));
        const auto deadline = GetTickCount64() + 30000;
        bool requested = false;
        while (state.dwCurrentState != SERVICE_STOPPED) {
            if (GetTickCount64() >= deadline) fail(L"等待无人值守服务停止超时。", ERROR_TIMEOUT);
            if (!requested && state.dwCurrentState == SERVICE_RUNNING) {
                SERVICE_STATUS result{};
                if (!ControlService(service.get(), SERVICE_CONTROL_STOP, &result)
                    && GetLastError() != ERROR_SERVICE_NOT_ACTIVE) fail(L"无法停止无人值守服务。", GetLastError());
                requested = true;
            }
            Sleep(100);
            state = status();
        }
        if (process && WaitForSingleObject(process.value, 5000) != WAIT_OBJECT_0)
            fail(L"服务进程仍在退出。", ERROR_TIMEOUT);
    }

    void start(bool probe) const
    {
        if (!StartServiceW(service.get(), 0, nullptr)) {
            const auto code = GetLastError();
            if (code == ERROR_SERVICE_SPECIFIC_ERROR || code == ERROR_PROCESS_ABORTED) raiseStartError(status());
            if (code != ERROR_SERVICE_ALREADY_RUNNING) fail(L"无法启动无人值守服务。", code);
        }
        const auto deadline = GetTickCount64() + 30000;
        auto state = status();
        while (state.dwCurrentState != SERVICE_RUNNING) {
            if (state.dwCurrentState == SERVICE_STOPPED) raiseStartError(state);
            if (GetTickCount64() >= deadline) fail(L"等待无人值守服务启动超时。", ERROR_TIMEOUT);
            Sleep(100);
            state = status();
        }
        if (!probe) return;
        Unattended::Request request;
        request.command = Unattended::Command::Health;
        Unattended::Reply response;
        if (!state.dwProcessId || !Unattended::exchange(request, response, 3000, state.dwProcessId))
            fail(L"健康检查无法与已启动的服务进程通信。", ERROR_PIPE_NOT_CONNECTED);
        ServicePolicy::checkHealth(response, input.fullVersion);
    }

    wstring currentGrant() const
    {
        return SealedGrant{}.read(openKey(Unattended::Registry).get());
    }

    void remove(const wstring* expected)
    {
        // A null checkpoint denotes removal of a service created by this
        // transaction. It has no authority over an existing Access2 value.
        SealedGrant grant;
        if (expected) {
            ServicePolicy::checkGrant(*expected, currentGrant());
            RegistryBatch batch;
            const auto key = openKey(Unattended::Registry, KEY_SET_VALUE, batch.tx.get());
            ServicePolicy::checkGrant(*expected, grant.read(key.get()));
            if (!expected->empty()) require(RegDeleteValueW(key.get(), L"Access2"), L"Access2");
            batch.commit();
        }
        if (service && !DeleteService(service.get())) {
            const auto code = GetLastError();
            if (expected && !expected->empty()) {
                ServicePolicy::checkGrant({}, currentGrant());
                RegistryBatch batch;
                const auto key = openKey(Unattended::Registry, KEY_SET_VALUE, batch.tx.get());
                if (!key) fail(L"无法还原原有无人值守授权，授权目录已变化。", ERROR_INVALID_STATE);
                ServicePolicy::checkGrant({}, SealedGrant{}.read(key.get()));
                require(RegSetValueExW(key.get(), L"Access2", 0, REG_BINARY, grant.bytes.data(), grant.size), L"Access2");
                batch.commit();
            }
            fail(L"无法删除无人值守服务。", code);
        }
        service.reset();
    }
};

ServiceManager::ServiceManager(const ServiceInput& input) : impl(std::make_unique<Impl>(input)) {}
ServiceManager::~ServiceManager() = default;
void ServiceManager::prepare() { impl->transaction.prepare(*impl, InstallPath::serviceRoot()); }
void ServiceManager::apply() { impl->transaction.apply(*impl); }
void ServiceManager::stopNew() { impl->transaction.stopNew(*impl); }
void ServiceManager::rollback() { impl->transaction.rollback(*impl); }
void ServiceManager::commit() { impl->transaction.commit(*impl); }

} // namespace Native
