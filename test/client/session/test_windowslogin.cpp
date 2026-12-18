#include <cwchar>
#include <string>

#include <QtCore/QCoreApplication>
#include <QtCore/QFile>
#include <QtCore/QTemporaryDir>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QWidget>

#include "client/network/ConnectionManager.h"
#include "client/network/ServerTrustStore.h"
#include "client/session/WindowsLogin.h"
#include "common/platform/DeviceIdentity.h"
#include "LoginEnvelope.h"

#if !defined(UD_TEST_LOGIN_STORE) || !defined(UD_TEST_IDENTITY)
#error WindowsLoginTest requires isolated credentials and identity
#endif

using namespace Unattended;

namespace {
const QString Host = QStringLiteral("desktop.invalid");
constexpr quint16 Port = 5921;

struct Simulation {
    QString identity;
    bool rdpRecovery = false;
    QByteArray peer = QByteArray(32, 'p');
    LoginFields saved;
    std::wstring target;
    std::wstring lookup;
    int reads = 0;
    int writes = 0;
    int removals = 0;
    int envelopes = 0;
    int disconnects = 0;
    QByteArray envelope;
    QByteArray cancelled;
    QByteArray requested;
} sim;

void seed() {
    wcscpy_s(sim.saved.user, L"mock-user");
    wcscpy_s(sim.saved.secret.password, L"mock-password");
}
}

QString Unattended::identityPath() { return sim.identity; }

namespace TestLoginStore {
bool readSaved(const std::wstring& name, LoginFields& fields) {
    ++sim.reads;
    sim.lookup = name;
    if (name.empty() || !sim.saved.valid() || (!sim.target.empty() && name != sim.target)) return false;
    fields = sim.saved;
    return true;
}
bool remember(std::wstring& name, LoginFields& fields) {
    ++sim.writes;
    sim.target = name;
    sim.saved = fields;
    return true;
}
bool forgetSaved(const std::wstring&) {
    ++sim.removals;
    sim.saved = {};
    return true;
}
}

// 独立目标只编译 ConnectionManager 的元对象。所有消息经内存信号传递，不创建套接字。
ConnectionManager::ConnectionManager(QObject* parent, SettingsManager*) : QObject(parent) {}
ConnectionManager::~ConnectionManager() = default;
bool ConnectionManager::isAuthenticated() const { return m_authenticated; }
bool ConnectionManager::isConnected() const { return m_authenticated; }
QByteArray ConnectionManager::peerDigest() const { return sim.peer; }
void ConnectionManager::connectToHost(const QString&, int) {
    m_manualConnection = true;
    m_unattended = true;
    m_authenticated = true;
    m_negotiated = Rdcp::DesktopState | Rdcp::WindowsLogin | Rdcp::NativeSignIn;
    if (sim.rdpRecovery) m_negotiated |= Rdcp::RdpRecovery;
    emit connecting();
}
void ConnectionManager::disconnectFromHost() {
    ++sim.disconnects;
    m_authenticated = false;
    emit disconnected();
}
void ConnectionManager::sendMessage(MessageType type, const IMessageCodec& message) {
    const auto& payload = static_cast<const BaseMessage&>(message).data;
    if (type == MessageType::LOGIN_CANCEL) sim.cancelled = payload;
    if (type == MessageType::LOGIN_REQUEST) sim.requested = payload;
    if (type == MessageType::LOGIN_ENVELOPE) {
        ++sim.envelopes;
        sim.envelope = payload;
    }
}
void ConnectionManager::onReconnectTimer() {
    emit reconnecting();
    m_manualConnection = false;
    emit connecting();
}
void ConnectionManager::onTcpConnected() {}
void ConnectionManager::onTcpDisconnected() {}
void ConnectionManager::onTcpError(const RdError&) {}
void ConnectionManager::onConnectionTimeout() {}
void ConnectionManager::onTcpMessageReceived(MessageType, const QByteArray&) {}

namespace {
struct Session {
    QWidget window;
    ConnectionManager connection;
    WindowsLogin login{&connection, &window, Host, Port};
    LoginEnvelope server;
    QByteArray token;

    explicit Session(bool rdpRecovery = false) {
        sim.rdpRecovery = rdpRecovery;
        window.resize(1024, 768);
        window.show();
        connection.connectToHost(Host, Port);
    }
    void state(DesktopState value) {
        emit connection.messageReceived(MessageType::DESKTOP_STATE, QByteArray(1, static_cast<char>(value)) + '\0');
    }
    void issueChallenge() {
        token = server.issue();
        QCOMPARE(token.size(), 32);
        emit connection.loginMessage(MessageType::LOGIN_CHALLENGE, token);
    }
    void challenge() {
        state(DesktopState::Waiting);
        issueChallenge();
        state(DesktopState::NativeSignIn);
        QCoreApplication::processEvents();
    }
    void recover() {
        state(DesktopState::RdpRecovering);
        issueChallenge();
        QCoreApplication::processEvents();
    }
    void result(LoginOutcome value) {
        emit connection.loginMessage(MessageType::LOGIN_RESULT, token + static_cast<char>(value));
    }
    QDialog* dialog() const {
        for (auto* form : window.findChildren<QDialog*>())
            if (form->isVisible()) return form;
        return nullptr;
    }
    QWidget* notice() const {
        for (auto* item : window.findChildren<QWidget*>(QStringLiteral("windowsLoginNotice")))
            if (item->isVisible()) return item;
        return nullptr;
    }
    void enter(const QString& expectedUser, bool remember) {
        auto* form = dialog();
        QVERIFY(form);
        const auto edits = form->findChildren<QLineEdit*>();
        QCOMPARE(edits.size(), 2);
        auto* user = edits.first();
        auto* password = edits.last();
        QCOMPARE(user->text(), expectedUser);
        QVERIFY(!user->isReadOnly());
        QCOMPARE(password->echoMode(), QLineEdit::Password);
        QVERIFY(password->text().isEmpty());
        auto* save = form->findChild<QCheckBox*>();
        QVERIFY(save && save->isChecked());
        save->setChecked(remember);
        user->setText(QStringLiteral("new-user"));
        password->setText(QStringLiteral("mock-replacement"));
        form->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
        QVERIFY(password->text().isEmpty());
        QVERIFY(user->text().isEmpty());
        LoginFields received;
        QVERIFY(server.openOnce(sim.envelope, received));
        QVERIFY(wcscmp(received.user, L"new-user") == 0);
        QVERIFY(wcscmp(received.secret.password, L"mock-replacement") == 0);
    }
};
}

class WindowsLoginTest final : public QObject {
    Q_OBJECT
    QTemporaryDir directory;

private slots:
    void init() {
        QVERIFY(directory.isValid());
        sim = {};
        sim.identity = directory.filePath(QStringLiteral("mock.bin"));
        QFile pin(pinFile(Host, Port));
        QVERIFY(pin.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(pin.write(sim.peer), 32);
    }
    void cancelAutoLogin() {
        seed();
        Session s;
        QSignalSpy cancelled(&s.login, &WindowsLogin::cancelled);
        s.challenge();
        QVERIFY(!s.dialog());
        auto* notice = s.notice();
        QVERIFY(notice && !notice->isWindow());
        s.window.resize(800, 600);
        QVERIFY(s.window.rect().contains(notice->geometry()));
        auto* cancel = notice->findChild<QPushButton*>();
        QVERIFY(cancel);
        cancel->click();
        QCOMPARE(cancelled.count(), 1);
        QCOMPARE(sim.cancelled, s.token);
        QVERIFY(!s.notice());
        emit s.connection.loginMessage(MessageType::LOGIN_CHALLENGE, s.token);
        s.result(LoginOutcome::Success);
        QTest::qWait(3200);
        QCOMPARE(sim.envelopes, 0);
        QCOMPARE(sim.disconnects, 0);
        QCOMPARE(sim.reads, 1);
        QCOMPARE(sim.writes + sim.removals, 0);
        s.challenge();
        QVERIFY(s.dialog() && !s.notice());
        s.state(DesktopState::Ready);
        QVERIFY(!s.dialog());
        QCOMPARE(cancelled.count(), 1);
        QCOMPARE(sim.reads, 1);
    }
    void manualAfterCancelUsesFreshChallenge() {
        seed();
        Session s;
        s.challenge();
        QVERIFY(s.notice());
        s.notice()->findChild<QPushButton*>()->click();
        s.state(DesktopState::NativeUnavailable);
        QCoreApplication::processEvents();
        auto* manual = s.window.findChild<QPushButton*>(QStringLiteral("resumeWindowsLogin"));
        QVERIFY(manual && manual->isVisible());
        QVERIFY(sim.requested.isEmpty());
        manual->click();
        QCOMPARE(sim.requested, s.token);
        emit s.connection.loginMessage(MessageType::LOGIN_CHALLENGE, s.token);
        QCoreApplication::processEvents();
        QVERIFY(!s.dialog());
        s.challenge();
        QVERIFY(s.dialog() && !s.notice());
        QCOMPARE(sim.reads, 1);
        QCOMPARE(sim.disconnects + sim.envelopes + sim.writes, 0);
        s.enter({}, true);
        s.result(LoginOutcome::Success);
        QCOMPARE(sim.writes, 1);
    }
    void rememberOnlyAfterVerifiedReceipt() {
        Session s;
        s.challenge();
        s.enter({}, true);
        QCOMPARE(sim.envelopes, 1);
        QCOMPARE(sim.writes, 0);
        emit s.connection.loginMessage(MessageType::LOGIN_RESULT,
            QByteArray(32, 'x') + static_cast<char>(LoginOutcome::Success));
        QCOMPARE(sim.writes, 0);
        s.result(LoginOutcome::Success);
        s.result(LoginOutcome::Success);
        QCOMPARE(sim.writes, 1);
        QVERIFY(!sim.target.empty());
        QVERIFY(wcscmp(sim.saved.user, L"new-user") == 0);
        QVERIFY(wcscmp(sim.saved.secret.password, L"mock-replacement") == 0);
    }
    void savedOnceThenManualRetry() {
        seed();
        Session s;
        s.challenge();
        QVERIFY(s.notice() && !s.dialog());
        QCOMPARE(sim.envelopes, 0);
        emit s.connection.loginMessage(MessageType::LOGIN_CHALLENGE, s.token);
        QTRY_COMPARE_WITH_TIMEOUT(sim.envelopes, 1, 5000);
        QVERIFY(!s.notice());
        LoginFields received;
        QVERIFY(s.server.openOnce(sim.envelope, received));
        QVERIFY(wcscmp(received.user, sim.saved.user) == 0);
        QVERIFY(wcscmp(received.secret.password, sim.saved.secret.password) == 0);
        s.result(LoginOutcome::Rejected);
        QCOMPARE(sim.writes + sim.removals, 0);
        s.challenge();
        QVERIFY(!s.notice());
        s.enter(QStringLiteral("mock-user"), false);
        QCOMPARE(sim.envelopes, 2);
        QCOMPARE(sim.removals, 0);
        s.result(LoginOutcome::Success);
        QCOMPARE(sim.removals, 1);
        QCOMPARE(sim.writes, 0);
        s.state(DesktopState::Ready);
        s.challenge();
        QVERIFY(s.dialog());
        s.dialog()->reject();
        QCOMPARE(sim.cancelled, s.token);
        QCOMPARE(sim.disconnects, 0);
        QCOMPARE(sim.reads, 1);
    }
    void unlockAndAutomaticReconnectCancelStaleInput() {
        seed();
        Session s;
        s.challenge();
        QVERIFY(s.notice());
        s.state(DesktopState::Ready);
        QVERIFY(!s.notice());
        s.challenge();
        QVERIFY(s.dialog());
        s.state(DesktopState::OtherUser);
        QVERIFY(!s.dialog());
        QVERIFY(QMetaObject::invokeMethod(&s.connection, "onReconnectTimer"));
        s.challenge();
        QVERIFY(!s.dialog() && !s.notice());
        QCOMPARE(sim.reads, 1);
        QCOMPARE(sim.envelopes, 0);
        QCOMPARE(sim.writes + sim.removals, 0);
    }
    void initiallyUnlockedNeverUsesSavedLogin() {
        seed();
        Session s;
        s.state(DesktopState::Ready);
        emit s.connection.loginMessage(MessageType::LOGIN_CHALLENGE, s.server.issue());
        QCoreApplication::processEvents();
        QVERIFY(!s.dialog() && !s.notice());
        s.challenge();
        QVERIFY(s.dialog() && !s.notice());
        s.state(DesktopState::NativeUnavailable);
        s.dialog()->reject();
        QCOMPARE(sim.cancelled, s.token);
        QCOMPARE(sim.disconnects + sim.reads + sim.envelopes, 0);
    }
    void disconnectedRdpUsesSavedLoginOnce() {
        seed();
        Session s(true);
        s.recover();
        auto* notice = s.notice();
        QVERIFY(notice && !s.dialog());
        auto* text = notice->findChild<QLabel*>();
        QVERIFY(text && text->text().contains(QStringLiteral("3 秒后恢复 RDP 原桌面")));
        QVERIFY(text->text().contains(QStringLiteral("实体屏幕")));
        QCOMPARE(sim.envelopes, 0);
        emit s.connection.loginMessage(MessageType::LOGIN_CHALLENGE, s.token);
        QTRY_COMPARE_WITH_TIMEOUT(sim.envelopes, 1, 5000);
        LoginFields received;
        QVERIFY(s.server.openOnce(sim.envelope, received));
        QVERIFY(wcscmp(received.user, sim.saved.user) == 0);
        QVERIFY(wcscmp(received.secret.password, sim.saved.secret.password) == 0);
        s.state(DesktopState::SigningIn);
        s.result(LoginOutcome::Success);
        s.state(DesktopState::Ready);
        s.state(DesktopState::RdpActive);
        s.recover();
        QVERIFY(s.dialog() && !s.notice());
        QCOMPARE(sim.reads, 1);
        QCOMPARE(sim.envelopes, 1);
        QCOMPARE(sim.disconnects + sim.writes + sim.removals, 0);
    }
    void rdpDisconnectAfterConnectingAndCancel() {
        seed();
        Session s(true);
        s.state(DesktopState::SessionUnavailable);
        s.state(DesktopState::RdpActive);
        s.state(DesktopState::SessionUnavailable);
        QCOMPARE(sim.reads + sim.envelopes, 0);
        s.recover();
        QVERIFY(s.notice() && !s.dialog());
        s.notice()->findChild<QPushButton*>()->click();
        QCOMPARE(sim.cancelled, s.token);
        s.state(DesktopState::RdpRecovering);
        auto* manual = s.window.findChild<QPushButton*>(QStringLiteral("resumeWindowsLogin"));
        QVERIFY(manual && manual->isVisible() && manual->text().contains(QStringLiteral("RDP")));
        QVERIFY(sim.requested.isEmpty());
        manual->click();
        QCOMPARE(sim.requested, s.token);
        emit s.connection.loginMessage(MessageType::LOGIN_CHALLENGE, s.token);
        QCoreApplication::processEvents();
        QVERIFY(!s.dialog() && !s.notice());
        // 取消后服务仍处于 RdpRecovering，不会再次发送 Waiting 或预览。
        s.issueChallenge();
        QCoreApplication::processEvents();
        auto* dialog = s.dialog();
        QVERIFY(dialog && dialog->windowTitle().contains(QStringLiteral("恢复 RDP 原桌面")));
        bool warning = false;
        for (auto* label : dialog->findChildren<QLabel*>())
            if (label->text().contains(QStringLiteral("实体屏幕"))) warning = true;
        QVERIFY(warning);
        QCOMPARE(sim.reads, 1);
        QCOMPARE(sim.envelopes, 0);
        s.enter({}, true);
        s.state(DesktopState::SigningIn);
        s.result(LoginOutcome::Rejected);
        s.recover();
        QVERIFY(s.dialog() && !s.notice());
        QVERIFY(s.dialog()->windowTitle().contains(QStringLiteral("RDP")));
        s.enter(QStringLiteral("new-user"), true);
        s.state(DesktopState::SigningIn);
        s.result(LoginOutcome::Success);
        QCOMPARE(sim.envelopes, 2);
        QCOMPARE(sim.reads, 1);
        QCOMPARE(sim.writes, 1);
        QCOMPARE(sim.disconnects + sim.removals, 0);
    }
    void rdpWaitNeverEnablesAutomaticOrdinaryLogin() {
        seed();
        for (const auto state : {DesktopState::RdpActive, DesktopState::SessionUnavailable}) {
            Session s(true);
            s.state(state);
            s.challenge();
            QVERIFY(s.dialog() && !s.notice());
            s.state(DesktopState::Ready);
            QVERIFY(!s.dialog());
        }
        QCOMPARE(sim.reads + sim.envelopes, 0);
    }
    void rdpRecoveryDiscardsStaleChallenges() {
        seed();
        Session s(true);
        s.state(DesktopState::RdpRecovering);
        s.issueChallenge();
        s.state(DesktopState::SessionUnavailable);
        QCoreApplication::processEvents();
        QVERIFY(!s.notice() && !s.dialog());
        s.recover();
        QVERIFY(!s.notice() && s.dialog());
        s.state(DesktopState::RdpActive);
        QVERIFY(!s.dialog());
        s.recover();
        QVERIFY(s.dialog());
        s.enter({}, true);
        s.state(DesktopState::RdpFailed);
        s.result(LoginOutcome::Success);
        QVERIFY(!s.dialog() && !s.notice());
        QCOMPARE(sim.reads + sim.writes + sim.removals, 0);
        QCOMPARE(sim.envelopes, 1);
    }
    void rdpRecoveryRequiresManualNegotiatedConnection() {
        seed();
        Session old;
        old.recover();
        QVERIFY(!old.dialog() && !old.notice());
        Session s(true);
        QVERIFY(QMetaObject::invokeMethod(&s.connection, "onReconnectTimer"));
        s.recover();
        QVERIFY(!s.dialog() && !s.notice());
        QCOMPARE(sim.reads + sim.envelopes, 0);
    }
    void failedOrInterruptedLoginNeverWrites() {
        for (auto outcome : {LoginOutcome::Locked, LoginOutcome::Disabled, LoginOutcome::Interrupted}) {
            Session s;
            s.challenge();
            s.enter({}, true);
            s.result(outcome);
            s.result(LoginOutcome::Success);
            QVERIFY(!s.dialog() && !s.notice());
            QCOMPARE(sim.writes + sim.removals, 0);
        }
        QCOMPARE(sim.envelopes, 3);
        QCOMPARE(sim.disconnects, 2);
        Session s;
        s.challenge();
        s.enter({}, true);
        s.connection.disconnectFromHost();
        s.result(LoginOutcome::Success);
        QCOMPARE(sim.writes + sim.removals, 0);
    }
    void rotatedCertificateKeepsWindowsCredentialsSeparate_data() {
        QTest::addColumn<bool>("recovery");
        QTest::newRow("console") << false;
        QTest::newRow("rdp") << true;
    }
    void rotatedCertificateKeepsWindowsCredentialsSeparate() {
        QFETCH(bool, recovery);
        Session s(recovery);
        s.challenge();
        s.enter({}, true);
        s.result(LoginOutcome::Success);
        QCOMPARE(sim.writes, 1);
        const auto oldTarget = sim.target;
        QVERIFY(!oldTarget.empty());
        s.connection.disconnectFromHost();

        // 模拟同一地址用识别码重新认证成功，磁盘指纹与新证书已同步。
        sim.peer.fill('z');
        QFile pin(pinFile(Host, Port));
        QVERIFY(pin.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(pin.write(sim.peer), 32);
        pin.close();
        const int reads = sim.reads;
        s.connection.connectToHost(Host, Port);
        if (recovery) s.recover();
        else s.challenge();

        QCOMPARE(sim.reads, reads + 1);
        QVERIFY(sim.lookup != oldTarget);
        QVERIFY(sim.lookup.ends_with(QString::fromLatin1(sim.peer.toHex()).toStdWString()));
        QVERIFY(s.dialog() && !s.notice());
        const auto fields = s.dialog()->findChildren<QLineEdit*>();
        QCOMPARE(fields.size(), 2);
        for (auto* field : fields) QVERIFY(field->text().isEmpty());
        QCOMPARE(sim.envelopes, 1); // 仅旧证书下的首次手工登录
        QCOMPARE(sim.writes, 1);
        QCOMPARE(sim.removals, 0);
        QVERIFY(sim.target == oldTarget);
    }
    void changedIdentityPreventsSubmission() {
        Session s;
        QSignalSpy failures(&s.login, &WindowsLogin::failed);
        s.challenge();
        auto* form = s.dialog();
        QVERIFY(form);
        for (auto* field : form->findChildren<QLineEdit*>())
            field->setText(QStringLiteral("mock-input"));
        sim.peer.fill('z');
        form->accept();
        QCOMPARE(failures.count(), 1);
        QCOMPARE(sim.disconnects, 1);
        QCOMPARE(sim.envelopes, 0);
        QCOMPARE(sim.writes + sim.removals, 0);
    }
};

QTEST_MAIN(WindowsLoginTest)
#include "test_windowslogin.moc"
