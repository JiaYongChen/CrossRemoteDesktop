#include "UnattendedController.h"

#ifdef Q_OS_WIN
#include <memory>

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtWidgets/QMessageBox>

#include "SettingsDialog.h"
#include "common/config/NetworkConstants.h"
#include "common/config/SettingsManager.h"
#include "common/crypto/PasswordCrypto.h"
#include "common/logging/LoggingCategories.h"
#include "common/platform/DeviceIdentity.h"
#include "server/service/ServerService.h"
#include "server/service/TcpServer.h"
#include "LoginEnvelope.h"

#include <shellapi.h>

namespace {
using namespace Unattended;

bool installed() {
    const auto error = RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\UltraDesktopService",
        L"ImagePath", RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, nullptr, nullptr, nullptr);
    return error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND;
}

bool ensureIdentity() {
    if (QFileInfo::exists(identityPath())) return true;
    TcpServer issuer;
    return issuer.generateSelfSignedCertificate() && saveIdentity(issuer.sslCertificate(), issuer.sslPrivateKey());
}

bool makeSettings(SettingsManager* settings, Request& request) {
    request.command = Command::Configure;
    const auto port = settings->getInt("Server/listenPort", NetworkConstants::DefaultServerPort);
    if (port < 1 || port > 65535) return false;
    request.port = static_cast<DWORD>(port);
    const auto user = settings->getString("Server/username");
    const auto encrypted = settings->getString("Server/password");
    if (user.isEmpty() && encrypted.isEmpty()) {
        request.mode = Mode::Passwordless;
        return true;
    }
    if (user.isEmpty() || user.size() > 128 || encrypted.isEmpty() || user.contains(QChar())) return false;
    auto password = PasswordCrypto::decrypt(user, encrypted);
    if (password.isEmpty() || password.size() > 256 || password.contains(QChar())) return false;
    request.mode = Mode::Password;
    user.toWCharArray(request.appUser);
    password.toWCharArray(request.appSecret.password);
    password.fill(QChar());
    return true;
}
}

UnattendedController::UnattendedController(QWidget* window, SettingsManager* settings,
                                           SettingsDialog* dialog, ServerService* server)
    : QObject(window), m_window(window), m_settings(settings), m_dialog(dialog), m_server(server) {
    connect(dialog, &SettingsDialog::unattendedChanged, this, &UnattendedController::apply);
    connect(dialog, &SettingsDialog::serverSettingsSaved, this, [this] {
        if (!m_busy && m_active && !QCoreApplication::closingDown()) syncSettings();
    });
    m_poll.setInterval(1500);
    connect(&m_poll, &QTimer::timeout, this, &UnattendedController::pollApproval);
}

void UnattendedController::start() {
    if (!ensureIdentity()) qCWarning(lcClient) << "Could not create device certificate";
    if (qApp->property("settingsLoadFailed").toBool()) {
        m_dialog->setUnattendedChecked(installed());
        QMessageBox::warning(m_window, tr("配置读取失败"), tr("请先修复配置文件。未更改无人值守服务。"));
        return;
    }
    const bool desired = m_settings->getBool("Server/unattended", true);
    if (installed()) {
        m_active = true;
        m_dialog->setUnattendedChecked(true);
        if (desired) syncSettings();
        else QMessageBox::warning(m_window, tr("无人值守访问"), tr("系统服务仍已安装，请在设置中确认是否关闭。"));
        return;
    }
    if (!desired) { emit ordinaryServerRequested(); return; }
#ifdef QT_DEBUG
    emit ordinaryServerRequested();
#else
    apply(true);
#endif
}

void UnattendedController::apply(bool enabled) {
    using namespace Unattended;
    if (m_busy) { m_dialog->setUnattendedChecked(m_active); return; }
    m_busy = true;
    m_poll.stop();
    if (enabled == installed()) { complete(true); return; }
    const auto dir = QDir::toNativeSeparators(QCoreApplication::applicationDirPath());
    const auto script = dir + QStringLiteral("\\Manage-Unattended.ps1");
    if (!QFileInfo::exists(script) || (enabled && !QFileInfo::exists(dir + "\\Qt6Core.dll"))) {
        complete(false);
        return;
    }
    const auto message = enabled
        ? tr("无人值守访问默认开启。安装 Windows 服务和登录组件需要管理员批准。仅安装来自可信来源的程序。取消将保留普通桌面模式。")
        : tr("关闭后将卸载无人值守服务和登录组件，并清除设备授权。是否继续？");
    if (QMessageBox::question(m_window, tr("无人值守访问"), message,
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) {
        complete(true);
        return;
    }
    if (m_server->isRunning()) m_server->stop();
    wchar_t system[MAX_PATH]{};
    const auto length = GetSystemDirectoryW(system, MAX_PATH);
    if (!length || length >= MAX_PATH) { complete(false); return; }
    const auto powershell = std::wstring(system) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    const auto arguments = QStringLiteral("-NoProfile -NonInteractive -File \"%1\" -Action %2 -Source \"%3\"")
        .arg(script, enabled ? QStringLiteral("Install") : QStringLiteral("Uninstall"), dir).toStdWString();
    SHELLEXECUTEINFOW exec{sizeof(SHELLEXECUTEINFOW)};
    exec.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    exec.hwnd = reinterpret_cast<HWND>(m_window->winId());
    exec.lpVerb = L"runas";
    exec.lpFile = powershell.c_str();
    exec.lpParameters = arguments.c_str();
    exec.lpDirectory = system;
    exec.nShow = SW_HIDE;
    if (!ShellExecuteExW(&exec) || !exec.hProcess) { complete(GetLastError() == ERROR_CANCELLED); return; }
    const auto process = std::make_shared<Handle>(exec.hProcess);
    auto* wait = new QTimer(this);
    connect(wait, &QTimer::timeout, this, [this, process, wait, enabled] {
        DWORD code{};
        if (!GetExitCodeProcess(process->value, &code)) code = ERROR_INVALID_HANDLE;
        if (code == STILL_ACTIVE) return;
        wait->stop();
        wait->deleteLater();
        complete(code == ERROR_SUCCESS && installed() == enabled);
    });
    wait->start(300);
}

void UnattendedController::complete(bool ok) {
    m_active = installed();
    m_busy = false;
    m_settings->setBool("Server/unattended", m_active);
    m_dialog->setUnattendedChecked(m_active);
    if (!m_settings->save()) qCWarning(lcServer) << "Unable to save unattended preference";
    if (!ok) QMessageBox::warning(m_window, tr("无人值守访问"),
        tr("服务操作未完成。请检查 Release 文件、系统脚本策略和现有服务版本。"));
    if (m_active) syncSettings();
    else if (!m_server->isRunning()) emit ordinaryServerRequested();
}

void UnattendedController::syncSettings() {
    using namespace Unattended;
    Request request;
    Reply reply;
    m_sync = makeSettings(m_settings, request) && Unattended::exchange(request, reply)
        && reply.error == ERROR_SUCCESS;
    if (!m_sync) {
        QMessageBox::warning(m_window, tr("无人值守访问"),
            tr("无法同步通信配置。请在受控电脑的本地桌面确认服务版本、端口和认证设置。"));
        return;
    }
    m_poll.start();
}

void UnattendedController::pollApproval() {
    using namespace Unattended;
    if (!m_sync || m_prompt || m_busy) return;
    Request request;
    request.command = Command::Poll;
    Reply reply;
    if (!Unattended::exchange(request, reply, 200) || reply.error || !reply.nonce) return;
    const auto code = pairingCode(QByteArray(reinterpret_cast<char*>(reply.device), 32),
                                  QByteArray(reinterpret_cast<char*>(reply.server), 32));
    m_prompt = true;
    const auto answer = QMessageBox::question(m_window, tr("授权控制端"),
        tr("仅在控制端显示相同核对码时允许无人值守访问。授权将替换原有控制端。\n\n%1").arg(code),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    m_prompt = false;
    request.command = answer == QMessageBox::Yes ? Command::Approve : Command::Deny;
    request.nonce = reply.nonce;
    memcpy(request.device, reply.device, 32);
    Reply result;
    if ((!Unattended::exchange(request, result) || result.error) && answer == QMessageBox::Yes)
        QMessageBox::warning(m_window, tr("授权控制端"), tr("授权已失效，请重新发起连接。"));
}
#endif
