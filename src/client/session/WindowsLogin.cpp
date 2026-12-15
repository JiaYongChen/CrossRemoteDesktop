#include "WindowsLogin.h"

#ifdef Q_OS_WIN
#include <memory>
#include <string>

#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <QtWidgets/QMessageBox>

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
    bool approved = false;
    bool sent = false;
    bool fromStore = false;
    bool save = false;
    bool ended = false;
    QPointer<QMessageBox> question;
    void discard() {
        ended = true;
        pending = {};
        receipt.cancel();
        if (question) question->close();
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
    const auto endpoint = host + ":" + QString::number(port);
    const auto submit = [this, connection, parent, attempt, endpoint, host, port] {
        if (!parent || attempt->ended || attempt->sent || !attempt->approved || attempt->question
            || !connection->manualConnection() || !connection->isPaired() || !connection->isAuthenticated()
            || attempt->challenge.size() != 32 || attempt->server != connection->peerDigest()) return;
        attempt->sent = true;
        const auto token = attempt->challenge;
        attempt->target = credentialName(host, port, attempt->server);
        LoginFields fields;
        attempt->fromStore = readSaved(attempt->target, fields);
        if (!attempt->fromStore) {
            const QPointer<WindowsLogin> alive(this);
            CREDUI_INFOW info{};
            info.cbSize = sizeof(info);
            info.hwndParent = reinterpret_cast<HWND>(parent->winId());
            const auto caption = tr("登录远程 Windows").toStdWString();
            const auto message = tr("请输入 %1 的本地 Windows 用户名和密码（不支持 PIN）。勾选保存后，仅在登录成功时记住凭据。").arg(endpoint).toStdWString();
            info.pszCaptionText = caption.c_str();
            info.pszMessageText = message.c_str();
            BOOL save = FALSE;
            const auto result = CredUIPromptForCredentialsW(&info, attempt->target.c_str(), nullptr, 0,
                fields.user, 257, fields.secret.password, 257, &save,
                CREDUI_FLAGS_GENERIC_CREDENTIALS | CREDUI_FLAGS_ALWAYS_SHOW_UI
                | CREDUI_FLAGS_DO_NOT_PERSIST | CREDUI_FLAGS_SHOW_SAVE_CHECK_BOX);
            if (!alive || !parent || attempt->ended || attempt->challenge != token) return;
            if (result != NO_ERROR || !fields.valid()) {
                attempt->discard();
                connection->disconnectFromHost();
                return;
            }
            attempt->save = save != FALSE;
        }
        if (!connection->isAuthenticated() || !connection->isPaired() || !connection->manualConnection()
            || attempt->server != connection->peerDigest() || serverPin(host, port) != attempt->server) {
            attempt->discard();
            return;
        }
        BaseMessage envelope;
        envelope.data = LoginEnvelope::seal(token, fields);
        if (envelope.data.isEmpty()) { attempt->discard(); connection->disconnectFromHost(); return; }
        if (attempt->save) attempt->pending = fields;
        attempt->receipt.begin(token, attempt->server, attempt->fromStore, attempt->save);
        connection->sendMessage(MessageType::LOGIN_ENVELOPE, envelope);
    };
    connect(connection, &ConnectionManager::loginMessage, this,
            [this, connection, parent, host, port, endpoint, attempt, submit](MessageType type, const QByteArray& data) {
        if (!parent || attempt->ended || !connection->manualConnection()) return;
        const auto pin = connection->peerDigest();
        if (type == MessageType::DEVICE_APPROVAL) {
            const auto code = pairingCode(connection->deviceDigest(), pin);
            if (code.isEmpty() || attempt->approved) return;
            attempt->server = pin;
            attempt->approved = data[0] == 1;
            if (!connection->isPaired() && !attempt->question) {
                auto* box = new QMessageBox(QMessageBox::Question, tr("确认无人值守设备"),
                    tr("请与 %1 上显示的核对码比较。两端一致时才允许连接。\n\n%2").arg(endpoint, code),
                    QMessageBox::Yes | QMessageBox::No, parent);
                box->setTextFormat(Qt::PlainText);
                box->setDefaultButton(QMessageBox::No);
                box->setAttribute(Qt::WA_DeleteOnClose);
                attempt->question = box;
                connect(box, &QMessageBox::finished, this, [this, box, connection, attempt, pin, submit](int answer) {
                    if (attempt->ended || attempt->question != box) return;
                    attempt->question.clear();
                    if (answer != QMessageBox::Yes || !connection->trustPeer(pin)) {
                        attempt->discard();
                        connection->disconnectFromHost();
                        return;
                    }
                    QTimer::singleShot(0, this, submit);
                });
                box->open();
            }
        } else if (type == MessageType::LOGIN_CHALLENGE && data.size() == 32
                   && attempt->approved && attempt->server == pin && attempt->challenge.isEmpty()) {
            attempt->challenge = data;
            QTimer::singleShot(155000, this, [attempt, data] {
                if (attempt->challenge == data) attempt->discard();
            });
            QTimer::singleShot(0, this, submit);
        } else if (type == MessageType::LOGIN_RESULT && connection->isPaired()
                   && connection->isAuthenticated() && serverPin(host, port) == pin) {
            const auto action = attempt->receipt.complete(data, pin);
            if (action == CredentialAction::Ignore) return;
            if (action == CredentialAction::Save && !remember(attempt->target, attempt->pending))
                qCWarning(lcClientSession) << "Windows credential could not be saved";
            if (action == CredentialAction::Forget)
                CredDeleteW(attempt->target.c_str(), CRED_TYPE_GENERIC, 0);
            attempt->discard();
        }
    });
}

void WindowsLogin::forget(const QString& host, quint16 port) {
    const auto name = credentialName(host, port, Unattended::serverPin(host, port));
    if (!name.empty()) CredDeleteW(name.c_str(), CRED_TYPE_GENERIC, 0);
    QFile::remove(Unattended::pinFile(host, port));
}
#endif
