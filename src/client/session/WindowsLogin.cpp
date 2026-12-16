#include "WindowsLogin.h"

#ifdef Q_OS_WIN
#include <memory>
#include <string>

#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QFormLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QPushButton>

#include "client/network/ConnectionManager.h"
#include "common/logging/LoggingCategories.h"
#include "common/platform/DeviceIdentity.h"
#include "LoginEnvelope.h"

#include <wincred.h>

namespace {
using namespace Unattended;

std::wstring credentialName(const QString& host, quint16 port, const QByteArray& pin) {
    if (pin.size() != 32) return {};
    return (QStringLiteral("UltraDesktop/Windows/")
        + QFileInfo(pinFile(host, port)).baseName() + "/" + QString::fromLatin1(pin.toHex())).toStdWString();
}

bool readSaved(const std::wstring& name, LoginFields& fields) {
    PCREDENTIALW record{};
    if (name.empty() || !CredReadW(name.c_str(), CRED_TYPE_GENERIC, 0, &record)) return false;
    LoginFields saved;
    if (record->UserName && wcslen(record->UserName) < std::size(saved.user)
        && record->CredentialBlob && record->CredentialBlobSize < sizeof(saved.secret.password)
        && record->CredentialBlobSize % sizeof(wchar_t) == 0) {
        wcscpy_s(saved.user, record->UserName);
        memcpy(saved.secret.password, record->CredentialBlob, record->CredentialBlobSize);
    }
    if (record->CredentialBlob) SecureZeroMemory(record->CredentialBlob, record->CredentialBlobSize);
    CredFree(record);
    if (!saved.valid()) return false;
    fields = saved;
    return true;
}

bool remember(std::wstring& name, LoginFields& fields) {
    if (name.empty() || !fields.valid()) return false;
    CREDENTIALW credential{};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = name.data();
    credential.UserName = fields.user;
    credential.CredentialBlob = reinterpret_cast<BYTE*>(fields.secret.password);
    credential.CredentialBlobSize = static_cast<DWORD>(wcslen(fields.secret.password) * sizeof(wchar_t));
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    return CredWriteW(&credential, 0) != FALSE;
}

// 只在本次手动连接内持有待确认凭据。凭据对话框运行嵌套消息循环，
// 返回时还需重新核对连接、对端指纹、请求和对象生命周期。
struct Attempt {
    QByteArray server;
    QByteArray challenge;
    std::wstring target;
    LoginFields pending;
    LoginReceipt receipt;
    bool retry = false;
    QString lastUser;
    bool sent = false;
    bool fromStore = false;
    bool save = true;
    bool ended = false;
    QPointer<QDialog> prompt;
    void discard() {
        ended = true;
        pending = {};
        challenge.clear();
        receipt.cancel();
        if (prompt) prompt->reject();
    }
};
}

WindowsLogin::WindowsLogin(ConnectionManager* connection, QWidget* window, const QString& host, quint16 port)
    : QObject(connection) {
    using namespace Unattended;
    const QPointer<QWidget> parent(window);
    const auto attempt = std::make_shared<Attempt>();
    const auto reset = [attempt] { attempt->discard(); };
    connect(connection, &ConnectionManager::connecting, this, [attempt] {
        attempt->discard();
        *attempt = {};
    });
    connect(connection, &ConnectionManager::disconnected, this, reset);
    connect(connection, &ConnectionManager::reconnecting, this, reset);
    connect(window, &QObject::destroyed, this, reset);
    // 在用户输入期间进入桌面或切换会话，立即撤销尚未提交的凭据。
    connect(connection, &ConnectionManager::messageReceived, this,
            [attempt](MessageType type, const QByteArray& data) {
        if (type != MessageType::DESKTOP_STATE || data.size() != 2 || attempt->receipt.inFlight()) return;
        switch (static_cast<DesktopState>(data[0])) {
        case DesktopState::Ready:
        case DesktopState::OtherUser:
        case DesktopState::SessionUnavailable:
        case DesktopState::CaptureStarting:
        case DesktopState::CaptureUnavailable:
            attempt->discard();
            break;
        default: break;
        }
    });
    const auto endpoint = host + ":" + QString::number(port);
    // 主动取消直接关闭会话。失败时先通知窗口，再断开以保留具体错误。
    const auto fail = [this, connection, attempt](ErrorCode code, const QString& message) {
        attempt->discard();
        emit failed(RdError(code, message, QStringLiteral("WindowsLogin")));
        connection->disconnectFromHost();
    };
    const auto submit = [this, connection, parent, attempt, endpoint, host, port, fail] {
        if (!parent || attempt->ended || attempt->sent || connection->isSelfConnection() || attempt->prompt
            || !connection->manualConnection() || !connection->isUnattended() || !connection->isAuthenticated()
            || attempt->challenge.size() != 32 || attempt->server != connection->peerDigest()) return;
        attempt->sent = true;
        const auto token = attempt->challenge;
        attempt->target = credentialName(host, port, attempt->server);
        LoginFields fields;
        if (serverPin(host, port) != attempt->server) {
            fail(ErrorCode::NetworkTlsError, tr("服务端身份已变更，已取消 Windows 登录。"));
            return;
        }
        attempt->fromStore = !attempt->retry && readSaved(attempt->target, fields);
        if (!attempt->fromStore) {
            const QPointer<WindowsLogin> alive(this);
            QPointer<QDialog> dialog = new QDialog(parent);
            attempt->prompt = dialog;
            dialog->setWindowTitle(tr("登录远程 Windows"));
            auto* form = new QFormLayout(dialog);
            auto* label = new QLabel(attempt->retry
                ? tr("Windows 用户名或密码错误，请重新输入 %1 的登录凭据。").arg(endpoint)
                : tr("请输入 %1 的本地 Windows 用户名和密码（不支持 PIN）。").arg(endpoint));
            label->setTextFormat(Qt::PlainText);
            label->setWordWrap(true);
            form->addRow(label);
            auto* user = new QLineEdit(attempt->lastUser);
            user->setMaxLength(256);
            auto* password = new QLineEdit();
            password->setEchoMode(QLineEdit::Password);
            password->setMaxLength(256);
            form->addRow(tr("Windows 用户名"), user);
            form->addRow(tr("Windows 密码"), password);
            auto* save = new QCheckBox(tr("记住 Windows 登录凭据"));
            save->setChecked(attempt->save);
            form->addRow(save);
            auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
            buttons->button(QDialogButtonBox::Ok)->setText(tr("登录"));
            buttons->button(QDialogButtonBox::Cancel)->setText(tr("取消"));
            form->addRow(buttons);
            connect(buttons, &QDialogButtonBox::accepted, dialog, &QDialog::accept);
            connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
            if (attempt->retry) password->setFocus();
            const auto result = dialog->exec();
            if (!dialog) return;
            dialog->deleteLater();
            if (!alive || !parent || attempt->ended || attempt->challenge != token) return;
            attempt->prompt.clear();
            if (result != QDialog::Accepted) {
                attempt->discard();
                parent->close();
                return;
            }
            user->text().trimmed().toWCharArray(fields.user);
            password->text().toWCharArray(fields.secret.password);
            password->clear();
            attempt->save = save->isChecked();
            if (!fields.valid()) {
                fail(ErrorCode::Unknown, tr("请使用有效的 Windows 本地用户名和密码。"));
                return;
            }
        }
        attempt->lastUser = QString::fromWCharArray(fields.user);
        if (!connection->isAuthenticated() || !connection->isUnattended() || !connection->manualConnection()
            || attempt->server != connection->peerDigest() || serverPin(host, port) != attempt->server) {
            attempt->discard();
            return;
        }
        BaseMessage envelope;
        envelope.data = LoginEnvelope::seal(token, fields);
        if (envelope.data.isEmpty()) {
            fail(ErrorCode::Unknown, tr("无法加密 Windows 登录凭据。"));
            return;
        }
        if (attempt->save) attempt->pending = fields;
        attempt->receipt.begin(token, attempt->server, attempt->fromStore, attempt->save);
        connection->sendMessage(MessageType::LOGIN_ENVELOPE, envelope);
    };
    connect(connection, &ConnectionManager::loginMessage, this,
            [this, connection, parent, host, port, attempt, submit, fail](MessageType type, const QByteArray& data) {
        if (!parent || attempt->ended || !connection->manualConnection()) return;
        const auto pin = connection->peerDigest();
        if (connection->isSelfConnection() || !connection->isUnattended() || !connection->isAuthenticated()
            || pin.size() != 32 || serverPin(host, port) != pin) return;
        if (type == MessageType::LOGIN_CHALLENGE && data.size() == 32 && attempt->challenge.isEmpty()) {
            attempt->server = pin;
            attempt->challenge = data;
            attempt->receipt.waitForInput(data, pin);
            QTimer::singleShot(155000, this, [this, attempt, data, fail] {
                if (!attempt->ended && attempt->challenge == data)
                    fail(ErrorCode::Unknown, tr("Windows 登录未完成，请重新连接。"));
            });
            QTimer::singleShot(0, this, submit);
        } else if (type == MessageType::LOGIN_RESULT) {
            const bool submitted = attempt->receipt.inFlight();
            const auto action = attempt->receipt.complete(data, pin);
            if (action == CredentialAction::Ignore) return;
            if (!submitted) {
                attempt->discard();
                return;
            }
            const auto outcome = static_cast<LoginOutcome>(data[32]);
            if (outcome == LoginOutcome::Rejected && !attempt->retry) {
                attempt->pending = {};
                attempt->retry = true;
                attempt->sent = false;
                attempt->challenge.clear();
                // 仅接受服务端发出的新挑战。第二次必须由用户重新输入。
                QTimer::singleShot(5000, this, [this, attempt, fail] {
                    if (attempt->retry && !attempt->ended && attempt->challenge.isEmpty())
                        fail(ErrorCode::Unknown, tr("Windows 登录失败，请重新连接。"));
                });
                return;
            }
            if (outcome != LoginOutcome::Success) {
                const auto reason = outcome == LoginOutcome::Locked ? tr("Windows 账户已锁定，已停止登录。")
                    : outcome == LoginOutcome::Disabled ? tr("Windows 账户已禁用，已停止登录。")
                    : outcome == LoginOutcome::Rejected ? tr("Windows 用户名或密码错误，已停止登录。")
                    : tr("Windows 登录未完成，请重新连接。");
                fail(ErrorCode::Unknown, reason);
                return;
            }
            if (action == CredentialAction::Save && !remember(attempt->target, attempt->pending))
                qCWarning(lcClientSession) << "Windows credential could not be saved";
            if (action == CredentialAction::Forget && !CredDeleteW(attempt->target.c_str(), CRED_TYPE_GENERIC, 0)
                && GetLastError() != ERROR_NOT_FOUND)
                qCWarning(lcClientSession) << "Windows credential could not be removed";
            attempt->discard();
        }
    });
}

bool WindowsLogin::forget(const QString& host, quint16 port, const QByteArray& trustedDigest) {
    // 兼容旧版仅有指纹文件的记录，也能在该文件损坏或丢失时按证书定位原凭据。
    const auto pin = Unattended::serverPin(host, port);
    const auto remove = [&](const QByteArray& digest) {
        const auto name = credentialName(host, port, digest);
        return name.empty() || CredDeleteW(name.c_str(), CRED_TYPE_GENERIC, 0) || GetLastError() == ERROR_NOT_FOUND;
    };
    if (!remove(pin) || (pin != trustedDigest && !remove(trustedDigest))) return false;
    const auto path = Unattended::pinFile(host, port);
    return !QFile::exists(path) || QFile::remove(path);
}
#endif
