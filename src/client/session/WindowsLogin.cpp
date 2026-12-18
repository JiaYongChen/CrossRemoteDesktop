#include "WindowsLogin.h"

#ifdef Q_OS_WIN
#include <cstring>
#include <cwchar>
#include <iterator>
#include <memory>
#include <string>

#include <QtCore/QEvent>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QFormLayout>
#include <QtWidgets/QFrame>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QPushButton>

#include "client/network/ConnectionManager.h"
#include "common/logging/LoggingCategories.h"
#include "common/platform/DeviceIdentity.h"
#include "LoginEnvelope.h"

#ifndef UD_TEST_LOGIN_STORE
#include <wincred.h>
#endif

using namespace Unattended;

#ifdef UD_TEST_LOGIN_STORE
// 独立测试仅链接内存实现，不能访问当前用户的系统凭据。
namespace TestLoginStore {
bool readSaved(const std::wstring& name, LoginFields& fields);
bool remember(std::wstring& name, LoginFields& fields);
bool forgetSaved(const std::wstring& name);
}
#endif

namespace {

std::wstring credentialName(const QString& host, quint16 port, const QByteArray& pin) {
    if (pin.size() != 32) return {};
    return (QStringLiteral("UltraDesktop/Windows/")
        + QFileInfo(pinFile(host, port)).baseName() + "/" + QString::fromLatin1(pin.toHex())).toStdWString();
}

#ifdef UD_TEST_LOGIN_STORE
using TestLoginStore::readSaved;
using TestLoginStore::remember;
using TestLoginStore::forgetSaved;
#else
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

bool forgetSaved(const std::wstring& name) {
    return name.empty() || CredDeleteW(name.c_str(), CRED_TYPE_GENERIC, 0) || GetLastError() == ERROR_NOT_FOUND;
}
#endif

// 只监听远程窗口的几何变化，底部提示不抢焦点，也不参与工具栏布局。
class LoginNotice final : public QFrame {
public:
    explicit LoginNotice(QWidget* parent) : QFrame(parent) {
        parent->installEventFilter(this);
        setObjectName(QStringLiteral("windowsLoginNotice"));
        setStyleSheet(QStringLiteral(
            "QFrame#windowsLoginNotice, QFrame#windowsManualLogin { background: #242424; border: 1px solid #606060; border-radius: 6px; }"
            "QLabel { background: transparent; color: white; }"
            "QPushButton { color: white; background: #424242; border-radius: 4px; padding: 4px 12px; }"
            "QPushButton:hover { background: #555555; }"));
    }

    void reposition() {
        if (auto* host = parentWidget()) {
            move(qMax(0, (host->width() - width()) / 2), qMax(0, host->height() - height() - 18));
            raise();
        }
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (watched == parentWidget() && (event->type() == QEvent::Resize || event->type() == QEvent::Show))
            reposition();
        return false;
    }
};

}

// 一次主动连接可有多次锁屏，只有首次连接的第一个挑战可读取已记住的凭据。
// 弹窗、自动登录倒计时和回执始终绑定当前挑战，不在嵌套事件循环中等待。
struct WindowsLogin::Attempt {
    enum class SavedUse { None, FirstChallenge, RdpOnly };

    ConnectionManager* connection{};
    QPointer<QWidget> window;
    QString host;
    quint16 port{};
    QString endpoint;
    QByteArray server;
    QByteArray challenge;
    QByteArray previous;
    std::wstring target;
    LoginFields pending;
    LoginReceipt receipt;
    DesktopState state = DesktopState::Waiting;
    bool accepting = false;
    SavedUse savedUse = SavedUse::None;
    bool recovering = false;
    bool retry = false;
    bool fromStore = false;
    bool save = true;
    QString lastUser;
    QPointer<QDialog> prompt;
    QPointer<QLabel> hint;
    QPointer<LoginNotice> notice;
    QTimer deadline;

    void clearNotice() {
        if (!notice) return;
        notice->hide();
        notice->deleteLater();
        notice.clear();
    }

    void discard() {
        accepting = false;
        savedUse = SavedUse::None;
        recovering = false;
        pending = {};
        lastUser.clear();
        target.clear();
        if (!challenge.isEmpty()) previous = challenge;
        challenge.clear();
        receipt.cancel();
        deadline.stop();
        clearNotice();
        if (prompt) {
            const auto closing = prompt;
            prompt.clear();
            hint.clear();
            closing->reject();
        }
    }

    void startRound(bool restoreRdp = false) {
        clearNotice();
        recovering = restoreRdp;
        retry = false;
        save = true;
        lastUser.clear();
        accepting = true;
    }
};

WindowsLogin::WindowsLogin(ConnectionManager* connection, QWidget* window, const QString& host, quint16 port)
    : QObject(connection), m_attempt(std::make_unique<Attempt>()) {
    auto& a = *m_attempt;
    a.connection = connection;
    a.window = window;
    a.host = host;
    a.port = port;
    const auto address = host.section('@', -1);
    a.endpoint = (address.contains(':') && !address.startsWith('[')
        ? QStringLiteral("[%1]").arg(address) : address) + ':' + QString::number(port);
    a.deadline.setSingleShot(true);
    connect(&a.deadline, &QTimer::timeout, this, [this] {
        fail(ErrorCode::Unknown, tr("Windows 登录未完成，请重新连接。"));
    });

    const auto reset = [this] { m_attempt->discard(); };
    connect(connection, &ConnectionManager::connecting, this, [this] {
        auto& attempt = *m_attempt;
        attempt.discard();
        attempt.server.clear();
        attempt.previous.clear();
        attempt.state = DesktopState::Waiting;
        attempt.savedUse = Attempt::SavedUse::FirstChallenge;
        attempt.startRound();
    });
    connect(connection, &ConnectionManager::disconnected, this, reset);
    connect(connection, &ConnectionManager::reconnecting, this, reset);
    connect(window, &QObject::destroyed, this, reset);
    connect(connection, &ConnectionManager::messageReceived, this,
            [this, connection](MessageType type, const QByteArray& data) {
        if (type != MessageType::DESKTOP_STATE || data.size() != 2) return;
        auto& attempt = *m_attempt;
        const auto previous = attempt.state;
        attempt.state = static_cast<DesktopState>(data[0]);
        switch (attempt.state) {
        case DesktopState::Waiting:
            // 新版服务在下一次锁屏或注销时先发 Waiting，再发新挑战。
            if (attempt.recovering) attempt.discard();
            if (connection->nativeSignIn() && !attempt.accepting && previous != DesktopState::Waiting)
                attempt.startRound();
            break;
        case DesktopState::RdpActive:
        case DesktopState::SessionUnavailable: {
            // 断开 RDP 时控制台可能短暂不可用。只保留首次恢复的资格，
            // 已签发挑战、取消、解锁或切换账户之后均不得再次自动提交。
            const bool first = connection->rdpRecovery() && attempt.challenge.isEmpty()
                && attempt.savedUse != Attempt::SavedUse::None;
            attempt.discard();
            if (first) attempt.savedUse = Attempt::SavedUse::RdpOnly;
            break;
        }
        case DesktopState::RdpRecovering:
            if (!connection->rdpRecovery()) {
                attempt.discard();
            } else if (!attempt.recovering && previous != DesktopState::RdpRecovering) {
                // 恢复直接跟随新挑战。切换前的普通登录挑战不能用于恢复。
                if (!attempt.challenge.isEmpty() || attempt.retry) attempt.discard();
                attempt.startRound(true);
            }
            updateHint();
            break;
        case DesktopState::RdpFailed:
        case DesktopState::Manual:
        case DesktopState::Ready:
        case DesktopState::OtherUser:
        case DesktopState::CaptureStarting:
        case DesktopState::CaptureUnavailable:
            attempt.discard();
            break;
        case DesktopState::NativeSignIn:
        case DesktopState::NativeUnavailable:
            if (attempt.recovering) attempt.discard();
            else updateHint();
            break;
        default: break;
        }
    });
    connect(connection, &ConnectionManager::loginMessage, this,
            [this, connection](MessageType type, const QByteArray& data) {
        auto& attempt = *m_attempt;
        if (!attempt.accepting || !attempt.window || !connection->manualConnection()
            || connection->isSelfConnection() || !connection->isUnattended() || !connection->isAuthenticated()) return;
        if (type == MessageType::LOGIN_CHALLENGE && data.size() == 32 && attempt.challenge.isEmpty()
            && data != attempt.previous) {
            if (attempt.server.isEmpty()) attempt.server = connection->peerDigest();
            if (!verifyPeer()) return;
            attempt.challenge = data;
            attempt.receipt.waitForInput(data, attempt.server);
            attempt.deadline.start(155000);
            // 先处理同一批到达的会话切换消息，已解锁时不打开凭据管理器。
            QTimer::singleShot(0, this, [this, data] {
                if (m_attempt->challenge == data && !m_attempt->prompt && !m_attempt->notice
                    && !m_attempt->receipt.inFlight())
                    showPrompt();
            });
        } else if (type == MessageType::LOGIN_RESULT && !attempt.challenge.isEmpty() && verifyPeer()) {
            receiveResult(data);
        }
    });
}

WindowsLogin::~WindowsLogin() {
    m_attempt->discard();
}

bool WindowsLogin::verifyPeer() {
    const auto& a = *m_attempt;
    auto* connection = a.connection;
    if (!a.accepting || !a.window || !connection->isAuthenticated() || !connection->isConnected()
        || !connection->isUnattended() || !connection->manualConnection() || connection->isSelfConnection())
        return false;
    if (a.server.size() == 32 && a.server == connection->peerDigest()
        && serverPin(a.host, a.port) == a.server) return true;
    fail(ErrorCode::NetworkTlsError, tr("服务端身份已变更，已取消 Windows 登录。"));
    return false;
}

void WindowsLogin::fail(ErrorCode code, const QString& message) {
    const QPointer<ConnectionManager> connection(m_attempt->connection);
    m_attempt->discard();
    emit failed(RdError(code, message, QStringLiteral("WindowsLogin")));
    if (connection) connection->disconnectFromHost();
}

void WindowsLogin::updateHint() {
    auto& a = *m_attempt;
    // 会话状态层可能本轮稍后才被置顶，等其更新完成再抬升提示。
    if (a.notice) QTimer::singleShot(0, a.notice.data(), &LoginNotice::reposition);
    if (a.hint) {
        const auto hint = a.state == DesktopState::NativeSignIn
            ? tr("原生画面只读，取消后保持连接。") : tr("取消后保持连接。");
        a.hint->setText(a.recovering
            ? tr("恢复后，被控电脑的实体屏幕可能显示该桌面。") + '\n' + hint : hint);
    }
}

void WindowsLogin::showNotice() {
    auto* notice = new LoginNotice(m_attempt->window);
    m_attempt->notice = notice;
    auto* row = new QHBoxLayout(notice);
    row->setContentsMargins(12, 6, 6, 6);
    row->setSpacing(12);
    const auto countdown = m_attempt->recovering
        ? tr("%1 秒后恢复 RDP 原桌面") + '\n' + tr("恢复后，被控电脑的实体屏幕可能显示该桌面。")
        : tr("%1 秒后自动登录 Windows");
    auto* text = new QLabel(countdown.arg(3), notice);
    auto* stop = new QPushButton(tr("取消"), notice);
    stop->setFocusPolicy(Qt::NoFocus);
    row->addWidget(text);
    row->addWidget(stop);
    connect(stop, &QPushButton::clicked, this, [this, notice] {
        if (m_attempt->notice == notice) cancel();
    });
    auto* timer = new QTimer(notice);
    timer->setTimerType(Qt::PreciseTimer);
    connect(timer, &QTimer::timeout, this, [this, notice, text, countdown, remaining = 3]() mutable {
        if (m_attempt->notice != notice) return;
        if (--remaining > 0) {
            text->setText(countdown.arg(remaining));
            return;
        }
        m_attempt->clearNotice();
        submit();
    });
    notice->adjustSize();
    notice->reposition();
    notice->show();
    timer->start(1000);
}

// 取消后仅保留一个手动入口。重新请求需要用户点击，并再次核验身份和会话。
void WindowsLogin::offerManualLogin(bool interrupted) {
    auto& a = *m_attempt;
    if (!a.window || !a.connection->nativeSignIn() || a.previous.size() != 32 || a.notice) return;
    auto* notice = new LoginNotice(a.window);
    a.notice = notice;
    auto* row = new QHBoxLayout(notice);
    row->setContentsMargins(6, 6, 6, 6);
    if (interrupted) row->addWidget(new QLabel(tr("Windows 登录未完成。"), notice));
    auto* manual = new QPushButton(a.state == DesktopState::RdpRecovering
        ? tr("手动恢复 RDP 原桌面") : tr("手动登录 Windows"), notice);
    manual->setObjectName(QStringLiteral("resumeWindowsLogin"));
    manual->setFocusPolicy(Qt::NoFocus);
    row->addWidget(manual);
    connect(manual, &QPushButton::clicked, this, [this, notice] {
        auto& attempt = *m_attempt;
        if (attempt.notice != notice || !attempt.connection->nativeSignIn()) return;
        attempt.startRound(attempt.state == DesktopState::RdpRecovering);
        if (!verifyPeer()) return;
        BaseMessage request;
        request.data = attempt.previous;
        attempt.deadline.start(10000);
        attempt.connection->sendMessage(MessageType::LOGIN_REQUEST, request);
    });
    notice->setObjectName(QStringLiteral("windowsManualLogin"));
    notice->adjustSize();
    notice->reposition();
    notice->show();
}

void WindowsLogin::showPrompt() {
    if (!verifyPeer()) return;
    auto& a = *m_attempt;
    a.target = credentialName(a.host, a.port, a.server);
    const bool mayUseSaved = a.savedUse == Attempt::SavedUse::FirstChallenge
        || (a.savedUse == Attempt::SavedUse::RdpOnly && a.recovering);
    a.savedUse = Attempt::SavedUse::None;
    a.fromStore = mayUseSaved && !a.retry && readSaved(a.target, a.pending);
    if (a.fromStore) {
        showNotice();
        return;
    }

    auto* dialog = new QDialog(a.window);
    a.prompt = dialog;
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    const auto title = a.recovering ? tr("恢复 RDP 原桌面") : tr("登录远程 Windows");
    dialog->setWindowTitle(title + QStringLiteral(" - ") + a.endpoint);
    auto* form = new QFormLayout(dialog);
    if (a.retry) form->addRow(new QLabel(tr("用户名或密码错误，请重试。")));
    auto* user = new QLineEdit(a.lastUser);
    user->setMaxLength(256);
    user->setPlaceholderText(tr("本地账户"));
    auto* password = new QLineEdit();
    password->setEchoMode(QLineEdit::Password);
    password->setMaxLength(256);
    password->setPlaceholderText(tr("不支持 PIN"));
    form->addRow(tr("Windows 用户名"), user);
    form->addRow(tr("Windows 密码"), password);
    auto* save = new QCheckBox(tr("记住 Windows 登录凭据"));
    save->setChecked(a.save);
    form->addRow(save);
    a.hint = new QLabel();
    a.hint->setWordWrap(true);
    form->addRow(a.hint.data());
    updateHint();

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    auto* ok = buttons->button(QDialogButtonBox::Ok);
    ok->setText(tr("登录"));
    buttons->button(QDialogButtonBox::Cancel)->setText(tr("取消"));
    // 仅处理本应用的凭据框。原生画面不安装键盘事件钩子或读取控件。
    const auto validate = [ok, user, password] {
        const auto name = user->text().trimmed();
        ok->setEnabled(!name.isEmpty() && !name.contains('/') && !name.contains('\\')
                       && !name.contains('@') && !name.contains(QChar())
                       && !password->text().isEmpty() && !password->text().contains(QChar()));
    };
    connect(user, &QLineEdit::textChanged, dialog, validate);
    connect(password, &QLineEdit::textChanged, dialog, validate);
    validate();
    if (a.retry) password->setFocus();
    form->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    connect(dialog, &QDialog::finished, this, [this, dialog, user, password, save](int result) {
        auto& attempt = *m_attempt;
        if (attempt.prompt == dialog && result == QDialog::Accepted) {
            user->text().trimmed().toWCharArray(attempt.pending.user);
            password->text().toWCharArray(attempt.pending.secret.password);
            attempt.save = save->isChecked();
        }
        password->setText({});
        user->setText({});
        if (attempt.prompt != dialog) return;
        attempt.prompt.clear();
        attempt.hint.clear();
        if (result == QDialog::Accepted) submit();
        else cancel();
    });
    dialog->open();
}

void WindowsLogin::cancel() {
    auto& a = *m_attempt;
    BaseMessage cancelRequest;
    cancelRequest.data = a.challenge;
    const bool notify = a.connection->nativeSignIn() && !a.receipt.inFlight()
        && a.challenge.size() == 32 && a.server == a.connection->peerDigest()
        && a.server == serverPin(a.host, a.port);
    a.discard();
    const QPointer<WindowsLogin> guard(this);
    if (notify) a.connection->sendMessage(MessageType::LOGIN_CANCEL, cancelRequest);
    if (guard) {
        if (notify) offerManualLogin(false);
        emit cancelled();
    }
}

void WindowsLogin::submit() {
    auto& a = *m_attempt;
    if (a.challenge.size() != 32 || a.receipt.inFlight() || !verifyPeer()) return;
    if (!a.pending.valid()) {
        fail(ErrorCode::Unknown, tr("请使用有效的 Windows 本地用户名和密码。"));
        return;
    }
    a.lastUser = QString::fromWCharArray(a.pending.user);
    BaseMessage envelope;
    envelope.data = LoginEnvelope::seal(a.challenge, a.pending);
    if (!a.save || a.fromStore) a.pending = {};
    if (envelope.data.isEmpty()) {
        fail(ErrorCode::Unknown, tr("无法加密 Windows 登录凭据。"));
        return;
    }
    a.receipt.begin(a.challenge, a.server, a.fromStore, a.save);
    a.connection->sendMessage(MessageType::LOGIN_ENVELOPE, envelope);
}

void WindowsLogin::receiveResult(const QByteArray& data) {
    auto& a = *m_attempt;
    const bool submitted = a.receipt.inFlight();
    const auto action = a.receipt.complete(data, a.server);
    if (action == CredentialAction::Ignore) return;
    const auto outcome = static_cast<LoginOutcome>(data[32]);
    // 本地用户可能抢先解锁。仅撤销这次登录，后续桌面状态决定展示画面或原因。
    if (!submitted || (outcome == LoginOutcome::Interrupted && a.connection->nativeSignIn())) {
        a.discard();
        offerManualLogin(true);
        return;
    }
    if (outcome == LoginOutcome::Rejected && !a.retry) {
        a.pending = {};
        a.retry = true;
        a.previous = a.challenge;
        a.challenge.clear();
        // 仅接受服务端发出的新挑战。第二次必须由用户重新输入。
        a.deadline.start(5000);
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
    if (action == CredentialAction::Save && !remember(a.target, a.pending))
        qCWarning(lcClientSession) << "Windows credential could not be saved";
    if (action == CredentialAction::Forget && !forgetSaved(a.target))
        qCWarning(lcClientSession) << "Windows credential could not be removed";
    a.discard();
}

bool WindowsLogin::forget(const QString& host, quint16 port, const QByteArray& trustedDigest) {
    // 兼容旧版仅有指纹文件的记录，也能在该文件损坏或丢失时按证书定位原凭据。
    const auto pin = Unattended::serverPin(host, port);
    const auto remove = [&](const QByteArray& digest) {
        const auto name = credentialName(host, port, digest);
        return forgetSaved(name);
    };
    if (!remove(pin) || (pin != trustedDigest && !remove(trustedDigest))) return false;
    const auto path = Unattended::pinFile(host, port);
    return !QFile::exists(path) || QFile::remove(path);
}
#endif
