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

#include "ServiceHealth.h"
#include "UpdateManifest.h"
#include "UpdatePolicy.h"

namespace {
using namespace Unattended;
using State = ServerState;
using UpdatePolicy::Decision;
using UpdatePolicy::Registration;

// 区分服务不存在与拒绝访问。只有 SCM 明确报告未注册才尝试安装。
Registration registration() {
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!manager) return Registration::Invalid;
    SC_HANDLE service = OpenServiceW(manager, ServiceName, SERVICE_QUERY_STATUS);
    const DWORD error = GetLastError();
    CloseServiceHandle(manager);
    if (!service) return error == ERROR_SERVICE_DOES_NOT_EXIST ? Registration::Missing : Registration::Invalid;
    SERVICE_STATUS status{};
    // 登录自启时 SCM 可能正在启动服务，等待状态稳定，避免重复提权。
    for (int i = 0; i < 100; ++i) {
        if (!QueryServiceStatus(service, &status)) { status = {}; break; }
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

Decision inspectInstallation(const QString& source, const QString& version) {
    const auto expected = QByteArray(Package::Digest);
    const auto package = UpdatePolicy::digest(QDir(source), Package::Files);
    const auto frontend = UpdatePolicy::frontendDigest(QCoreApplication::applicationFilePath());
    if (frontend.size() != 32) return Decision::InvalidPackage;
    const auto status = registration();
    if (status == Registration::Missing || status == Registration::Invalid)
        return UpdatePolicy::decide(expected, package, {}, version, {}, status);
    PWSTR folder{};
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &folder)))
        return Decision::InvalidInstallation;
    const QDir destination(QString::fromWCharArray(folder) + QStringLiteral("/UltraDesktop Unattended"));
    CoTaskMemFree(folder);
    constexpr auto serviceKey = L"SYSTEM\\CurrentControlSet\\Services\\UltraDesktopService";
    std::array<wchar_t, MAX_PATH + 3> image{};
    DWORD length = sizeof(image);
    DWORD startup{};
    DWORD size = sizeof(startup);
    const auto executable = QDir::toNativeSeparators(destination.filePath(QStringLiteral("UltraDesktopService.exe")));
    if (RegGetValueW(HKEY_LOCAL_MACHINE, serviceKey, L"ImagePath", RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND,
                     nullptr, image.data(), &length) != ERROR_SUCCESS
        || QString::fromWCharArray(image.data()).compare('"' + executable + '"', Qt::CaseInsensitive) != 0
        || RegGetValueW(HKEY_LOCAL_MACHINE, serviceKey, L"Start", RRF_RT_REG_DWORD,
                        nullptr, &startup, &size) != ERROR_SUCCESS) return Decision::InvalidInstallation;
    const auto decision = UpdatePolicy::decide(expected, package, UpdatePolicy::digest(destination, Package::Files, true),
        version, status == Registration::Running ? runningServiceVersion() : QString{}, status,
        startup == SERVICE_AUTO_START);
    if (decision == Decision::Unchanged && frontend != UpdatePolicy::registeredFrontend())
        return Decision::Update;
    return decision;
}

// 校验应用构建时记录的脚本摘要，并在提权子进程退出前禁止改写、删除该脚本。
bool lockUpdateScript(const QString& path, Handle& guard) {
    guard.reset(CreateFileW(path.toStdWString().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    if (!guard || !GetFileInformationByHandle(guard.value, &info)
        || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        || info.nFileSizeHigh || !info.nFileSizeLow || info.nFileSizeLow > 1024 * 1024) return false;
    QByteArray script(info.nFileSizeLow, Qt::Uninitialized);
    DWORD bytes{};
    return ReadFile(guard.value, script.data(), info.nFileSizeLow, &bytes, nullptr)
        && bytes == info.nFileSizeLow
        && QCryptographicHash::hash(script, QCryptographicHash::Sha256).toHex() == Package::Script;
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
    connect(dialog, &SettingsDialog::serverSettingsSaved, this, [this](bool portChanged, bool codeChanged) {
        if (QCoreApplication::closingDown()) return;
        if (m_busy) {
            m_portChanged |= portChanged;
            m_codeChanged |= codeChanged;
        } else if (m_active) syncSettings(portChanged, codeChanged);
        else if (codeChanged && qApp->property("settingsLoadFailed").toBool() && !m_settings->loadFailed()) {
            qApp->setProperty("settingsLoadFailed", false);
            m_codeChanged = true;
            m_portChanged = portChanged;
            start();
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
    QtConcurrent::run(inspectInstallation, QCoreApplication::applicationDirPath(),
                      QCoreApplication::applicationVersion()).then(this, [this](Decision decision) {
        if (QCoreApplication::closingDown()) return;
        switch (decision) {
        case Decision::Install: runManagement(Operation::Install); return;
        case Decision::Update: runManagement(Operation::Update); return;
        case Decision::Start: runManagement(Operation::Start); return;
        case Decision::Unchanged:
            m_busy = false;
            m_active = true;
            syncSettings(std::exchange(m_portChanged, false), std::exchange(m_codeChanged, false));
            return;
        default:
            m_busy = false;
            emit listenerStatusChanged(State::Failed, 0, {});
            QMessageBox::warning(m_window, tr("远程桌面服务不可用"),
                decision == Decision::NewerInstalled
                    ? tr("已安装的服务版本较新，已阻止降级。请使用对应版本的应用。")
                    : tr("无法验证应用目录或已安装的服务。请检查文件完整性和服务注册信息。仍可连接其他电脑。"));
        }
    });
}

void UnattendedController::runManagement(Operation operation) {
    const auto dir = QDir::toNativeSeparators(QCoreApplication::applicationDirPath());
    const auto script = dir + QStringLiteral("\\Manage-Unattended.ps1");
    const auto guard = std::make_shared<Unattended::Handle>();
    if (!lockUpdateScript(script, *guard)) {
        finishManagement(operation, ERROR_INVALID_DATA);
        return;
    }
    // 已停止的服务也走受校验的更新入口。文件一致时仅恢复自动启动及运行状态。
    const auto action = operation == Operation::Install ? QStringLiteral("Install") : QStringLiteral("Update");
    const auto frontend = UpdatePolicy::frontendDigest(QCoreApplication::applicationFilePath());
    if (frontend.size() != 32) { finishManagement(operation, ERROR_INVALID_DATA); return; }
    const auto extra = QStringLiteral(" -ExpectedVersion %1 -ExpectedDigest %2 -Configuration %3 -ExpectedFrontendDigest %4")
        .arg(QCoreApplication::applicationVersion(), QString::fromLatin1(Unattended::Package::Digest),
             QString::fromLatin1(Unattended::Package::Configuration), QString::fromLatin1(frontend.toHex()));
    wchar_t system[MAX_PATH]{};
    const auto length = GetSystemDirectoryW(system, MAX_PATH);
    if (!length || length >= MAX_PATH) { finishManagement(operation, ERROR_BAD_PATHNAME); return; }
    const auto powershell = std::wstring(system) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    const auto arguments = QStringLiteral("-NoProfile -NonInteractive -File \"%1\" -Action %2 -Source \"%3\"")
        .arg(script, action, dir).append(extra).toStdWString();
    SHELLEXECUTEINFOW exec{sizeof(SHELLEXECUTEINFOW)};
    exec.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    exec.hwnd = reinterpret_cast<HWND>(m_window->winId());
    exec.lpVerb = L"runas";
    exec.lpFile = powershell.c_str();
    exec.lpParameters = arguments.c_str();
    exec.lpDirectory = system;
    exec.nShow = SW_HIDE;
    if (!ShellExecuteExW(&exec) || !exec.hProcess) {
        const DWORD error = GetLastError();
        finishManagement(operation, error ? error : ERROR_INVALID_HANDLE);
        return;
    }
    const auto process = std::make_shared<Unattended::Handle>(exec.hProcess);
    auto* wait = new QTimer(this);
    connect(wait, &QTimer::timeout, this, [this, process, wait, operation, guard] {
        Q_UNUSED(guard);
        DWORD code{};
        if (!GetExitCodeProcess(process->value, &code)) code = ERROR_INVALID_HANDLE;
        if (code == STILL_ACTIVE) return;
        wait->stop();
        wait->deleteLater();
        finishManagement(operation, code);
    });
    wait->start(300);
}

void UnattendedController::finishManagement(Operation operation, unsigned long code) {
    m_busy = false;
    if (QCoreApplication::closingDown()) return;
    if (code == ERROR_SUCCESS) {
        m_active = true;
        qCInfo(lcServer) << "Unattended service verified";
        syncSettings(std::exchange(m_portChanged, false), std::exchange(m_codeChanged, false));
        return;
    }
    qCWarning(lcServer) << "Unattended service operation failed" << code;
    m_codeChanged = false;
    m_portChanged = false;
    emit listenerStatusChanged(State::Failed, 0, {});
    const auto title = operation == Operation::Install ? tr("远程桌面服务安装失败")
        : operation == Operation::Start ? tr("远程桌面服务启动失败") : tr("远程桌面服务更新失败");
    const auto reason = code == ERROR_CANCELLED
        ? tr("已取消管理员授权。仍可连接其他电脑。请重新启动应用并允许授权以启用本机服务。")
        : code == 23 ? tr("回滚未完成。请保留服务安装目录中的 .update- 备份文件夹并检查服务状态。")
        : tr("请检查应用文件、管理员权限、脚本策略和组件占用情况，然后重新启动应用。仍可连接其他电脑。错误码 %1。").arg(code);
    QMessageBox::warning(m_window, title, reason);
}

void UnattendedController::syncSettings(bool portChanged, bool codeChanged) {
    using namespace Unattended;
    ++m_generation;
    Request request;
    Reply reply;
    const bool valid = makeSettings(m_settings, request);
    m_device = QByteArray(reinterpret_cast<const char*>(request.device), sizeof(request.device));
    request.command = Command::Attach;
    bool received = valid && Unattended::exchange(request, reply);
    if (received) {
        const bool initialize = reply.error == ERROR_NOT_FOUND;
        const bool mismatch = reply.error == ERROR_REVISION_MISMATCH;
        if ((initialize || mismatch || !reply.error) && !portChanged && reply.nonce && reply.nonce <= 65535) {
            request.port = static_cast<DWORD>(reply.nonce);
            m_dialog->adoptServicePort(static_cast<quint16>(request.port));
        }
        // 首次初始化仅允许写入空白服务。不同用户、旧副本或同步失败不能覆盖现有识别码。
        if (initialize || (mismatch && codeChanged) || (!reply.error && (portChanged || !reply.nonce))) {
            request.command = Command::SyncAccess;
            request.nonce = initialize ? 1 : 0;
            reply = {};
            received = Unattended::exchange(request, reply);
        }
    }
    const bool restored = received && reply.error == ERROR_ADDRESS_NOT_ASSOCIATED
        && reply.nonce && reply.nonce <= 65535 && reply.nonce != request.port;
    m_sync = restored || (received && !reply.error && reply.nonce == request.port);
    if (m_sync && m_settings->accessCodePending()) m_sync = m_settings->confirmAccessCode();
    m_poll.start();
    if (!m_sync) {
        emit listenerStatusChanged(State::Failed, 0, {});
        QMessageBox warning(QMessageBox::Warning, tr("远程访问设置未生效"),
            received && reply.error == ERROR_REVISION_MISMATCH
                ? tr("本机识别码与服务不一致。请在通信设置中输入已有识别码或明确设置新码。")
                : tr("未能确认无人值守服务已应用新的访问设置。原设置可能仍在生效。请检查服务版本、端口和认证设置后重试。"),
            QMessageBox::Retry | QMessageBox::Close, m_window);
        warning.button(QMessageBox::Retry)->setText(tr("重试"));
        warning.button(QMessageBox::Close)->setText(tr("关闭"));
        warning.setDefaultButton(QMessageBox::Close);
        if (warning.exec() == QMessageBox::Retry) {
            QTimer::singleShot(0, this, [this, codeChanged, portChanged] {
                if (m_active && !m_busy && !QCoreApplication::closingDown()) {
                    syncSettings(portChanged, codeChanged);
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
