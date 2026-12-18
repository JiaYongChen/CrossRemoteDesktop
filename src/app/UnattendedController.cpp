#include "UnattendedController.h"

#ifdef Q_OS_WIN
#include <array>
#include <memory>
#include <utility>

#include <QtConcurrent/QtConcurrentRun>
#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonObject>
#include <QtCore/QLoggingCategory>
#include <QtCore/QStringList>
#include <QtCore/QThread>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QMessageBox>

#include "SettingsDialog.h"
#include "common/config/NetworkConstants.h"
#include "common/config/RemoteAccessSettings.h"
#include "common/config/SettingsManager.h"
#include "common/crypto/SelfSignedCertificate.h"
#include "common/logging/LoggingCategories.h"
#include "common/network/ServerState.h"
#include "common/platform/DeviceIdentity.h"
#include "LoginEnvelope.h"

#include <shellapi.h>
#include <shlobj.h>

#include "ProviderUpdate.h"
#include "ServiceHealth.h"
#include "UpdateManifest.h"
#include "UpdatePolicy.h"

namespace {
using namespace Unattended;
using State = ServerState;
using UpdatePolicy::Decision;
using UpdatePolicy::Registration;

// 区分服务不存在与拒绝访问。只有 SCM 明确报告未注册才尝试安装。
Registration registration(DWORD* failure = nullptr) {
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!manager) {
        if (failure) *failure = GetLastError();
        return Registration::Invalid;
    }
    SC_HANDLE service = OpenServiceW(manager, ServiceName, SERVICE_QUERY_STATUS);
    const DWORD error = GetLastError();
    CloseServiceHandle(manager);
    if (!service) {
        if (failure) *failure = error;
        return error == ERROR_SERVICE_DOES_NOT_EXIST ? Registration::Missing : Registration::Invalid;
    }
    SERVICE_STATUS status{};
    // 登录自启时 SCM 可能正在启动服务，等待状态稳定，避免重复提权。
    for (int i = 0; i < 100; ++i) {
        if (!QueryServiceStatus(service, &status)) {
            if (failure) *failure = GetLastError();
            status = {};
            break;
        }
        if (status.dwCurrentState != SERVICE_START_PENDING && status.dwCurrentState != SERVICE_STOP_PENDING) break;
        QThread::msleep(100);
    }
    CloseServiceHandle(service);
    switch (status.dwCurrentState) {
    case SERVICE_STOPPED: return Registration::Stopped;
    case SERVICE_RUNNING: return Registration::Running;
    default: return Registration::Invalid;
    }
}

// 管道暂时繁忙不能当作已停止，也不能凭 Windows 服务运行状态推断端口已监听。
State serviceState() {
    const auto status = registration();
    return status == Registration::Stopped || status == Registration::Missing ? State::Stopped : State::Unknown;
}

struct Inspection {
    Decision decision;
    QString reason{};
    QString file{};
    DWORD error = ERROR_INVALID_DATA;
};

Inspection inspectInstallation(const QString& source, const QString& version) {
    const auto expected = QByteArray(Package::Digest);
    QString failedItem;
    const auto package = UpdatePolicy::digest(QDir(source), Package::Files, false, &failedItem);
    if (package.size() != 64 || package != expected)
        return {Decision::InvalidPackage, failedItem.isEmpty()
                ? UnattendedController::tr("服务组件与当前构建的摘要不一致。请使用同一构建的完整程序包。")
                : UnattendedController::tr("应用目录中的组件缺失、无法读取或路径不受信任。"), failedItem};
    const auto frontend = UpdatePolicy::frontendDigest(QCoreApplication::applicationFilePath());
    if (frontend.size() != 32)
        return {Decision::InvalidPackage, UnattendedController::tr("无法校验当前主程序。"), QCoreApplication::applicationFilePath()};
    DWORD failure{};
    const auto status = registration(&failure);
    if (status == Registration::Missing) return {Decision::Install};
    if (status == Registration::Invalid)
        return {Decision::InvalidInstallation, failure ? qt_error_string(failure)
                : UnattendedController::tr("服务仍在切换状态或已暂停，请稍后重试。"), {}, failure ? failure : ERROR_SERVICE_CANNOT_ACCEPT_CTRL};
    PWSTR folder{};
    const auto hr = SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &folder);
    if (FAILED(hr)) return {Decision::InvalidInstallation, qt_error_string(hr), {}, static_cast<DWORD>(hr)};
    const QDir destination(QString::fromWCharArray(folder) + QStringLiteral("/UltraDesktop Unattended"));
    CoTaskMemFree(folder);
    constexpr auto serviceKey = L"SYSTEM\\CurrentControlSet\\Services\\UltraDesktopService";
    std::array<wchar_t, MAX_PATH + 3> image{};
    DWORD length = sizeof(image);
    DWORD startup{};
    DWORD size = sizeof(startup);
    const auto executable = QDir::toNativeSeparators(destination.filePath(QStringLiteral("UltraDesktopService.exe")));
    auto err = RegGetValueW(HKEY_LOCAL_MACHINE, serviceKey, L"ImagePath",
                            RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, nullptr, image.data(), &length);
    if (err == ERROR_SUCCESS)
        err = RegGetValueW(HKEY_LOCAL_MACHINE, serviceKey, L"Start", RRF_RT_REG_DWORD, nullptr, &startup, &size);
    if (err != ERROR_SUCCESS)
        return {Decision::InvalidInstallation, UnattendedController::tr("无法读取服务注册信息。%1").arg(qt_error_string(err)),
                {}, static_cast<DWORD>(err)};
    if (QString::fromWCharArray(image.data()).compare('"' + executable + '"', Qt::CaseInsensitive) != 0)
        return {Decision::InvalidInstallation, UnattendedController::tr("已注册的服务路径与预期安装路径不一致。"), executable};
    const auto provider = QString::fromLatin1(ProviderUpdate::Provider);
    std::array<wchar_t, 64 * 3 + 3> record{};
    DWORD recordBytes = sizeof(record);
    err = RegGetValueW(HKEY_LOCAL_MACHINE, serviceKey, L"ProviderBuild", RRF_RT_REG_SZ,
                       nullptr, record.data(), &recordBytes);
    if (err != ERROR_FILE_NOT_FOUND && (err != ERROR_SUCCESS || recordBytes <= sizeof(wchar_t)
                                        || recordBytes % sizeof(wchar_t)))
        return {Decision::InvalidPending, UnattendedController::tr("无法读取登录组件的更新记录。"), provider};
    const auto build = err == ERROR_FILE_NOT_FOUND ? QString{} :
        QString::fromWCharArray(record.data(), recordBytes / sizeof(wchar_t) - 1);
    const auto pending = ProviderUpdate::inspect(destination, Package::Files, expected, Package::ProviderContract,
                                                build, ProviderUpdate::registeredReplacement);
    switch (pending) {
    case ProviderUpdate::State::Normal: break;
    case ProviderUpdate::State::InvalidRecord:
        return {Decision::InvalidPending, UnattendedController::tr("登录组件的更新记录或文件校验失败。请检查安装目录和更新日志。"), provider};
    case ProviderUpdate::State::MissingStagedFile:
        return {Decision::InvalidPending, UnattendedController::tr("登录组件未替换成功，且暂存文件已丢失。请检查更新日志。"), provider};
    case ProviderUpdate::State::DifferentPackage:
        return {Decision::InvalidPending, UnattendedController::tr("待重启的更新与当前程序包不符。请先重启电脑完成原更新。"), provider};
    case ProviderUpdate::State::InvalidQueue:
        return {Decision::InvalidPending, UnattendedController::tr("无法确认 Windows 已安排替换登录组件。请检查更新日志和系统事件日志。"), provider};
    case ProviderUpdate::State::Scheduled:
        if (status != Registration::Running || startup != SERVICE_AUTO_START
            || frontend != UpdatePolicy::registeredFrontend()
            || ServiceHealth::checkResponse(ServiceHealth::query(), version) != ServiceHealth::ProbeExit::Success)
            return {Decision::InvalidPending, UnattendedController::tr("登录组件待重启，但服务状态或主程序授权校验失败。请重启电脑后重试。"), provider};
        return {Decision::PendingReboot};
    }
    const auto installed = UpdatePolicy::digest(destination, Package::Files, true, &failedItem);
    const auto decision = UpdatePolicy::decide(expected, package, installed,
        version, status == Registration::Running ? runningServiceVersion() : QString{}, status,
        startup == SERVICE_AUTO_START);
    if (decision == Decision::InvalidInstallation)
        return {decision, UnattendedController::tr("已安装的组件缺失、无法读取或路径不受信任。"), failedItem};
    if (decision == Decision::NewerInstalled)
        return {decision, UnattendedController::tr("已安装的服务版本较新，已阻止降级。请使用对应版本的应用。"), {}, ERROR_REVISION_MISMATCH};
    if (decision == Decision::Unchanged && frontend != UpdatePolicy::registeredFrontend())
        return {Decision::Update};
    return {decision};
}

// 校验应用构建时记录的脚本摘要，并在提权子进程退出前禁止改写、删除该脚本。
DWORD lockUpdateScript(const QString& path, Handle& guard) {
    guard.reset(CreateFileW(path.toStdWString().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    if (!guard || !GetFileInformationByHandle(guard.value, &info)) return GetLastError();
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        || info.nFileSizeHigh || !info.nFileSizeLow || info.nFileSizeLow > 1024 * 1024) return ERROR_INVALID_DATA;
    QByteArray script(info.nFileSizeLow, Qt::Uninitialized);
    DWORD bytes{};
    if (!ReadFile(guard.value, script.data(), info.nFileSizeLow, &bytes, nullptr)) return GetLastError();
    return bytes == info.nFileSizeLow && QCryptographicHash::hash(script, QCryptographicHash::Sha256).toHex() == Package::Script
        ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}
bool ensureIdentity() {
    if (QFileInfo::exists(identityPath())) return true;
    QSslCertificate certificate;
    QSslKey privateKey;
    return generateSelfSignedCertificate(certificate, privateKey) && saveIdentity(certificate, privateKey);
}

bool makeSettings(SettingsManager* settings, Request& request) {
    request.command = Command::SyncAccess;
    QSslCertificate device;
    QSslKey key;
    if (!loadIdentity(device, key)) return false;
    const auto digest = device.digest(QCryptographicHash::Sha256);
    if (digest.size() != 32) return false;
    memcpy(request.device, digest.constData(), sizeof(request.device));
    const auto port = settings->getInt("Server/listenPort", NetworkConstants::DefaultServerPort);
    if (port < 1 || port > 65535) return false;
    request.port = static_cast<DWORD>(port);
    auto code = RemoteAccessSettings::load(*settings);
    if (!code || !RemoteAccessSettings::validCode(*code)) return false;
    request.mode = Mode::AccessCode;
    code->toWCharArray(request.appSecret.password);
    code->fill(QChar());
    return true;
}
}

UnattendedController::UnattendedController(QWidget* window, SettingsManager* settings, SettingsDialog* dialog)
    : QObject(window), m_window(window), m_settings(settings), m_dialog(dialog) {
    connect(dialog, &SettingsDialog::listenPortChanged, this, [this] {
        if (QCoreApplication::closingDown()) return;
        if (m_busy) {
            m_portChanged = true;
        } else if (m_active) {
            syncSettings(true);
        } else QMessageBox::warning(m_window, tr("远程访问设置未生效"),
            tr("服务不可用。已保存本地设置，请重新启动应用并完成服务初始化。"));
    });
    m_poll.setInterval(1500);
    connect(&m_poll, &QTimer::timeout, this, &UnattendedController::pollStatus);
}

void UnattendedController::start() {
    if (m_busy || m_active) return;
    if (!ensureIdentity()) qCWarning(lcClient) << "Could not create device certificate";
    if (m_settings->loadFailed() || !RemoteAccessSettings::load(*m_settings)) {
        emit listenerStatusChanged(State::Failed, 0, {});
        QMessageBox::warning(m_window, tr("配置读取失败"), tr("请先修复配置文件。未更改无人值守服务。"));
        return;
    }
    m_busy = true;
    emit listenerStatusChanged(State::Starting, 0, {});
    inspect(false);
}

void UnattendedController::inspect(bool verifySchedule) {
    QtConcurrent::run(inspectInstallation, QCoreApplication::applicationDirPath(),
                      QCoreApplication::applicationVersion()).then(this, [this, verifySchedule](const Inspection& inspection) {
        if (QCoreApplication::closingDown()) return;
        // 3010 只表示脚本登记了重启操作。复核失败时不再次提权或执行更新。
        if (inspection.decision == Decision::InvalidPending
            || (verifySchedule && inspection.decision != Decision::PendingReboot)) {
            m_diagnostics = std::make_unique<ServiceUpdateDiagnostics>(Operation::Inspect);
            failManagement("pending", inspection.reason.isEmpty() ? tr("无法确认登录组件的待重启更新。请检查更新日志。")
                                                                 : inspection.reason, inspection.error, inspection.file);
            return;
        }
        switch (inspection.decision) {
        case Decision::Install: runManagement(Operation::Install); return;
        case Decision::Update: runManagement(Operation::Update); return;
        case Decision::Start: runManagement(Operation::Start); return;
        case Decision::PendingReboot:
            if (verifySchedule) emit providerUpdateScheduled();
            [[fallthrough]];
        case Decision::Unchanged:
            m_busy = false;
            m_active = true;
            syncSettings(std::exchange(m_portChanged, false));
            return;
        default:
            m_diagnostics = std::make_unique<ServiceUpdateDiagnostics>(Operation::Inspect);
            failManagement(inspection.decision == Decision::InvalidPackage ? "package" :
                           inspection.decision == Decision::NewerInstalled ? "version" : "inspect",
                           inspection.reason, inspection.error, inspection.file);
        }
    });
}

void UnattendedController::runManagement(Operation operation) {
    m_diagnostics = std::make_unique<ServiceUpdateDiagnostics>(operation);
    const auto dir = QDir::toNativeSeparators(QCoreApplication::applicationDirPath());
    const auto script = dir + QStringLiteral("\\Manage-Unattended.ps1");
    const auto guard = std::make_shared<Unattended::Handle>();
    m_diagnostics->record({{"kind", "stage"}, {"stage", "script"}, {"file", script}});
    if (const auto error = lockUpdateScript(script, *guard); error != ERROR_SUCCESS) {
        failManagement("script", error == ERROR_INVALID_DATA
            ? tr("更新脚本的路径、大小或摘要与当前构建不符，请使用配套脚本。") : qt_error_string(error), error, script);
        return;
    }
    // 已停止的服务也走受校验的更新入口。文件一致时仅恢复自动启动及运行状态。
    const auto frontend = UpdatePolicy::frontendDigest(QCoreApplication::applicationFilePath());
    if (frontend.size() != 32) {
        failManagement("package", tr("无法校验当前主程序。"), ERROR_INVALID_DATA, QCoreApplication::applicationFilePath());
        return;
    }
    wchar_t system[MAX_PATH]{};
    const auto length = GetSystemDirectoryW(system, MAX_PATH);
    if (!length || length >= MAX_PATH) {
        failManagement("launch", tr("无法定位 Windows 系统目录。"), ERROR_BAD_PATHNAME);
        return;
    }
    const auto powershell = std::wstring(system) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    auto args = m_diagnostics->powershellArguments(script, dir, QCoreApplication::applicationVersion(),
        QString::fromLatin1(Unattended::Package::Configuration), QString::fromLatin1(Unattended::Package::Digest),
        QString::fromLatin1(frontend.toHex()), QString::fromLatin1(Unattended::Package::ProviderContract));
    // ShellExecuteEx 需要一条参数字符串。命令模板只含单引号，动态路径均为单独编码的数据。
    args.last() = '"' + args.last() + '"';
    const auto arguments = args.join(' ').toStdWString();
    SHELLEXECUTEINFOW exec{sizeof(SHELLEXECUTEINFOW)};
    exec.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    exec.hwnd = reinterpret_cast<HWND>(m_window->winId());
    exec.lpVerb = L"runas";
    exec.lpFile = powershell.c_str();
    exec.lpParameters = arguments.c_str();
    exec.lpDirectory = system;
    exec.nShow = SW_HIDE;
    m_diagnostics->record({{"kind", "stage"}, {"stage", "elevation"}});
    const bool launched = ShellExecuteExW(&exec) != FALSE;
    if (!launched || !exec.hProcess) {
        const DWORD error = launched ? ERROR_INVALID_HANDLE : GetLastError();
        const bool cancelled = error == ERROR_CANCELLED;
        failManagement(cancelled ? "elevation" : "launch",
                       cancelled ? tr("已取消管理员授权。仍可连接其他电脑。") : qt_error_string(error),
                       error ? error : ERROR_INVALID_HANDLE, QString::fromStdWString(powershell));
        return;
    }
    m_diagnostics->record({{"kind", "stage"}, {"stage", "launch"}});
    const auto process = std::make_shared<Unattended::Handle>(exec.hProcess);
    auto* wait = new QTimer(this);
    connect(wait, &QTimer::timeout, this, [this, process, wait, guard] {
        Q_UNUSED(guard);
        DWORD code{};
        const bool queried = GetExitCodeProcess(process->value, &code) != FALSE;
        const DWORD error = queried ? ERROR_SUCCESS : GetLastError();
        m_diagnostics->drain(GetProcessId(process->value));
        if (queried && code == STILL_ACTIVE) return;
        wait->stop();
        wait->deleteLater();
        if (!queried) failManagement("launch", qt_error_string(error), error);
        else finishManagement(code);
    });
    wait->start(100);
}

void UnattendedController::failManagement(const QString& stage, const QString& reason, unsigned long code,
                                          const QString& file) {
    m_diagnostics->record({{"kind", "error"}, {"stage", stage}, {"message", reason}, {"file", file}});
    finishManagement(code ? code : ERROR_INVALID_DATA, false);
}

void UnattendedController::finishManagement(unsigned long code, bool scriptResult) {
    auto diagnostics = std::move(m_diagnostics);
    diagnostics->finish(code, scriptResult);
    if (QCoreApplication::closingDown()) return;
    if (diagnostics->rebootRequired()) {
        inspect(true);
        return;
    }
    m_busy = false;
    if (code == ERROR_SUCCESS) {
        m_active = true;
        qCInfo(lcServer) << "Unattended service verified";
        syncSettings(std::exchange(m_portChanged, false));
        return;
    }
    qCWarning(lcServer) << "Unattended service operation failed" << code;
    m_portChanged = false;
    emit listenerStatusChanged(State::Failed, 0, {});
    if (diagnostics->showFailure(m_window) && !QCoreApplication::closingDown())
        QTimer::singleShot(0, this, &UnattendedController::start);
}

void UnattendedController::syncSettings(bool portChanged) {
    using namespace Unattended;
    ++m_generation;
    Request request;
    Reply reply;
    const bool valid = makeSettings(m_settings, request);
    m_device = QByteArray(reinterpret_cast<const char*>(request.device), sizeof(request.device));
    request.command = Command::Attach;
    // 新版前端允许服务独立核验受保护的迁移或恢复记录。旧版 Attach 为 0。
    request.nonce = 1;
    bool received = valid && Unattended::exchange(request, reply);
    if (received) {
        const bool initialize = reply.error == ERROR_NOT_FOUND;
        const bool mismatch = reply.error == ERROR_REVISION_MISMATCH;
        if ((initialize || mismatch || !reply.error) && !portChanged && reply.nonce && reply.nonce <= 65535) {
            request.port = static_cast<DWORD>(reply.nonce);
            m_dialog->adoptServicePort(static_cast<quint16>(request.port));
        }
        // 首次初始化仅允许写入空白服务。不同用户、旧副本或同步失败不能覆盖现有识别码。
        if (initialize || (!reply.error && (portChanged || !reply.nonce))) {
            request.command = Command::SyncAccess;
            request.nonce = initialize ? 1 : 0;
            reply = {};
            received = Unattended::exchange(request, reply);
        }
    }
    const bool restored = received && reply.error == ERROR_ADDRESS_NOT_ASSOCIATED
        && reply.nonce && reply.nonce <= 65535 && reply.nonce != request.port;
    m_sync = restored || (received && !reply.error && reply.nonce == request.port);
    if (m_sync && m_settings->accessCodePending())
        m_sync = m_settings->confirmAccessCode(QString::fromWCharArray(request.appSecret.password));
    m_poll.start();
    if (!m_sync) {
        emit listenerStatusChanged(State::Failed, 0, {});
        QMessageBox warning(QMessageBox::Warning, tr("远程访问设置未生效"),
            received && reply.error == ERROR_REVISION_MISMATCH
                ? tr("本机识别码与服务不一致，未覆盖服务中的识别码。请使用首次配置服务的 Windows 账户并检查本机识别码记录。")
                : tr("未能确认无人值守服务已应用新的访问设置。原设置可能仍在生效。请检查服务版本、端口和认证设置后重试。"),
            QMessageBox::Retry | QMessageBox::Close, m_window);
        warning.button(QMessageBox::Retry)->setText(tr("重试"));
        warning.button(QMessageBox::Close)->setText(tr("关闭"));
        warning.setDefaultButton(QMessageBox::Close);
        if (warning.exec() == QMessageBox::Retry) {
            QTimer::singleShot(0, this, [this, portChanged] {
                if (m_active && !m_busy && !QCoreApplication::closingDown()) {
                    syncSettings(portChanged);
                }
            });
        }
        return;
    }
    if (restored) {
        m_dialog->adoptServicePort(static_cast<quint16>(reply.nonce));
        QMessageBox::warning(m_window, tr("远程访问设置未生效"),
            tr("无法监听端口 %1，已恢复端口 %2。当前识别码仍然有效。").arg(request.port).arg(reply.nonce));
    }
    reportListener(reply);
}

void UnattendedController::reportListener(const Unattended::Reply& reply) {
    const QByteArray digest(reinterpret_cast<const char*>(reply.server), sizeof(reply.server));
    const bool missing = digest == QByteArray(digest.size(), '\0');
    if (m_sync && reply.nonce > 0 && reply.nonce <= 65535 && !missing) {
        emit listenerStatusChanged(State::Listening, static_cast<quint16>(reply.nonce), digest);
    } else {
        emit listenerStatusChanged(State::Failed, 0, {});
    }
}

void UnattendedController::pollStatus() {
    using namespace Unattended;
    if (m_pollPending || m_busy || !m_active) return;
    m_pollPending = true;
    // 异步查询，不让慢服务阻塞 UI，也不跨配置应用旧回复。
    struct Result {
        Reply reply;
        State failure = State::Unknown;
        bool received = false;
    };
    QtConcurrent::run([device = m_device] {
        Request request;
        request.command = Command::Poll;
        if (device.size() == 32) memcpy(request.device, device.constData(), sizeof(request.device));
        Result result;
        result.received = Unattended::exchange(request, result.reply, 200);
        if (!result.received) result.failure = serviceState();
        return result;
    }).then(this, [this, generation = m_generation](const Result& result) {
        m_pollPending = false;
        if (generation != m_generation || !m_active || m_busy) return;
        if (!result.received) {
            emit listenerStatusChanged(result.failure, 0, {});
            return;
        }
        handlePoll(result.reply);
    });
}

void UnattendedController::handlePoll(const Unattended::Reply& reply) {
    using namespace Unattended;
    if (reply.error == ERROR_NO_MORE_ITEMS) reportListener(reply);
    else emit listenerStatusChanged(reply.error == ERROR_NOT_READY ? State::Failed : State::Unknown, 0, {});
}
#endif
