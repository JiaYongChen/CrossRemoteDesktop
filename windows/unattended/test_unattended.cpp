#include <algorithm>
#include <bit>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>

#include <QtCore/QDir>
#include <QtCore/QLibrary>
#include <QtCore/QScopeGuard>
#include <QtCore/QStandardPaths>
#include <QtCore/QTemporaryDir>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QNetworkProxy>
#include <QtNetwork/QPasswordDigestor>
#include <QtNetwork/QSslConfiguration>
#include <QtNetwork/QSslSocket>
#include <QtTest/QTest>

#include "BuildVersion.h"
#include "app/WindowsServiceInfo.h"
#include "client/network/ConnectionManager.h"
#include "common/crypto/PasswordCrypto.h"
#include "common/config/ProtocolConstants.h"
#include "common/config/SecurityConstants.h"
#include "common/error/RdError.h"
#include "common/network/AccessProof.h"
#include "common/platform/DeviceIdentity.h"
#include "common/platform/LoopbackIdentity.h"
#include "server/service/TcpServer.h"
#include "Peer.h"
#include "LoginEnvelope.h"
#include "Console.h"
#include "ConsoleRecord.h"
#include "FrameContent.h"
#include "ProviderUpdate.h"
#include "RdpRecovery.h"
#include "SignInFrame.h"
#include "ServiceHealth.h"
#include "UpdatePolicy.h"

#include <credentialprovider.h>

QString Unattended::identityPath() {
    static QTemporaryDir location;
    if (!location.isValid()) return {};
    const auto profile = QCoreApplication::instance()->property("testProfile").toString();
    const auto path = profile.isEmpty() ? location.path() : location.filePath(profile);
    return QDir().mkpath(path) ? QDir(path).filePath("identity.bin") : QString{};
}

using namespace Unattended;
using Clock = AutoLoginCoordinator::Clock;
using Phase = AutoLoginCoordinator::Phase;

// 仅使用合成的 WTS 会话，不查询或切换运行测试的机器。
struct SimulatedSessions {
    Rdp::Detail::Session local{2, WTSConnected, {}, 0, 0, 0, WTS_PROTOCOL_TYPE_CONSOLE};
    Rdp::Detail::Session remote{7, WTSActive, L"alice", 100, 200, 0, WTS_PROTOCOL_TYPE_RDP};
    DWORD physical = 2;
    DWORD failedRead = 0;
    bool listed = true;
    bool multiple = false;
    bool staleState = false;
    bool switched = false;
    mutable int reads = 0;

    DWORD console() const { return switched && reads ? 3 : physical; }
    bool enumerate(auto visit) const {
        return listed && visit(0, WTSDisconnected) && visit(65536, WTSListen)
            && visit(local.id, local.state) && visit(remote.id, staleState ? WTSActive : remote.state)
            && (!multiple || visit(9, WTSDisconnected));
    }
    std::optional<Rdp::Detail::Session> read(DWORD id) const {
        ++reads;
        if (id == failedRead) return {};
        if (id == local.id) return local;
        if (id == remote.id) return remote;
        return {};
    }
    void disconnectRdp(USHORT protocol = WTS_PROTOCOL_TYPE_CONSOLE) {
        remote.state = WTSDisconnected;
        remote.disconnectTime = 300;
        remote.protocol = protocol;
    }
};

// 模拟前端的零填充消息。MSVC Debug 的 wcscpy_s 会将 NUL 后的缓冲区填充为 0xfe。
template<size_t N>
void copyField(wchar_t (&field)[N], const wchar_t* text) {
    const auto size = wcslen(text);
    QVERIFY(size < N);
    std::fill_n(field, N, wchar_t{});
    std::copy_n(text, size, field);
}

class UnattendedTest : public QObject {
    Q_OBJECT
    TcpServer serverIdentity;
    TcpServer clientIdentity;
private slots:
    void signInFrameRequiresValidContent() {
        auto frame = std::make_unique<SignInFrame>();
        QVERIFY(!frame->usable());
        frame->width = 640;
        frame->height = 480;
        QVERIFY(!frame->usable());
        std::fill_n(frame->pixels, 640, 0xff000000u);
        QVERIFY(!frame->usable());
        QVERIFY(!hasVisiblePixels(frame->pixels, 640, 480, 640));
        std::fill_n(frame->pixels + 640, 640, 0x004060c0u);
        QVERIFY(frame->usable());
        QVERIFY(hasVisiblePixels(frame->pixels, 640, 480, 640));
        frame->width = SignInFrame::MaxWidth + 1;
        QVERIFY(!frame->usable());
        frame->width = 640;
        frame->height = SignInFrame::MaxHeight + 1;
        QVERIFY(!frame->usable());
        std::uint32_t padded[] = {0u, 0u, 0xffu, 0xff000000u, 0u, 0xffu};
        QVERIFY(!hasVisiblePixels(padded, 2, 2, 3));
        QVERIFY(!hasVisiblePixels(padded, 3, 2, 2));
    }
    void initTestCase() {
        QCoreApplication::setApplicationVersion(QStringLiteral("5.0.0"));
        QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
        QVERIFY(serverIdentity.generateSelfSignedCertificate());
        QVERIFY(clientIdentity.generateSelfSignedCertificate());
    }
    void onlyConfirmedLoginCanUpdateCredentials() {
        const QByteArray token(32, 'a'), peer(32, 'b');
        const auto ok = token + static_cast<char>(LoginOutcome::Success);
        const auto denied = token + static_cast<char>(LoginOutcome::Rejected);
        const auto stopped = token + static_cast<char>(LoginOutcome::Interrupted);
        LoginReceipt receipt;
        QCOMPARE(receipt.complete(ok, peer), CredentialAction::Ignore);
        receipt.waitForInput(token, peer);
        QVERIFY(!receipt.inFlight());
        QCOMPARE(receipt.complete(ok, peer), CredentialAction::Ignore);
        QCOMPARE(receipt.complete(stopped, token), CredentialAction::Ignore);
        QCOMPARE(receipt.complete(stopped, peer), CredentialAction::Keep);
        QCOMPARE(receipt.complete(stopped, peer), CredentialAction::Ignore);
        receipt.begin(token, peer, false, true);
        QCOMPARE(receipt.complete(ok, token), CredentialAction::Ignore);
        QCOMPARE(receipt.complete(peer + char(1), peer), CredentialAction::Ignore);
        QCOMPARE(receipt.complete(token + char(99), peer), CredentialAction::Ignore);
        QCOMPARE(receipt.complete(ok, peer), CredentialAction::Save);
        QCOMPARE(receipt.complete(ok, peer), CredentialAction::Ignore);
        receipt.begin(token, peer, true, false);
        QCOMPARE(receipt.complete(stopped, peer), CredentialAction::Keep);
        receipt.begin(token, peer, false, true);
        receipt.cancel();
        QCOMPARE(receipt.complete(ok, peer), CredentialAction::Ignore);
        receipt.begin(token, peer, false, false);
        QCOMPARE(receipt.complete(ok, peer), CredentialAction::Forget);
        for (const auto result : {LoginOutcome::Rejected, LoginOutcome::Disabled,
                                  LoginOutcome::Locked, LoginOutcome::Interrupted}) {
            receipt.begin(token, peer, true, false);
            QCOMPARE(receipt.complete(token + static_cast<char>(result), peer), CredentialAction::Keep);
        }
        receipt.begin(token, peer, false, true);
        QCOMPARE(receipt.complete(denied, peer), CredentialAction::Keep);
    }

    void windowsLoginStatus() {
        QCOMPARE(loginFailure(0xc000006d, 0), Command::InvalidCredentials);
        QCOMPARE(loginFailure(0xc000006d, 0xc0000064), Command::InvalidCredentials);
        QCOMPARE(loginFailure(0xc000006d, 0xc000006a), Command::InvalidCredentials);
        QCOMPARE(loginFailure(0xc0000234, 0), Command::AccountLocked);
        QCOMPARE(loginFailure(0xc000006d, 0xc0000234), Command::AccountLocked);
        QCOMPARE(loginFailure(0xc0000072, 0), Command::AccountDisabled);
        QCOMPARE(loginFailure(0xc000006e, 0xc0000072), Command::AccountDisabled);
        QCOMPARE(loginFailure(0xc000006d, 0xc0000071), Command::Failed);
        QCOMPARE(loginFailure(0xc0000001, 0), Command::Failed);
    }

    void disposableLoginEnvelope() {
        LoginFields input, output;
        copyField(input.user, L"test-only");
        copyField(input.secret.password, L"synthetic");
        LoginEnvelope recipient, wrong;
        const auto key = recipient.issue();
        QCOMPARE(key.size(), 32);
        const auto encrypted = LoginEnvelope::seal(key, input);
        QVERIFY(!encrypted.isEmpty());
        QVERIFY(!wrong.issue().isEmpty());
        QVERIFY(!wrong.openOnce(encrypted, output));
        QVERIFY(recipient.openOnce(encrypted, output));
        QCOMPARE(wcscmp(output.user, input.user), 0);
        QCOMPARE(wcscmp(output.secret.password, input.secret.password), 0);
        QVERIFY(!recipient.openOnce(encrypted, output));
        auto tampered = LoginEnvelope::seal(recipient.issue(), input);
        tampered.back() ^= 1;
        QVERIFY(!recipient.openOnce(tampered, output));
        QVERIFY(!recipient.openOnce(encrypted, output));
        QVERIFY(LoginEnvelope::seal(key, LoginFields{}).isEmpty());
    }
    void signedOutHasNoPreselectedAccount() {
        const auto now = Clock::now();
        const Access access{Authentication::CodeVerified, true, false, true, true};
        AutoLoginCoordinator login;
        Target current{7, {}, Console::SignedOut, 0};
        QVERIFY(login.begin(access, 1, current, 31, now));
        QVERIFY(login.selectAccount(L"alice"));
        QVERIFY(login.consume(31, current, now));
        current.state = Console::Unlocked;
        current.sid = L"bob";
        login.reconcile(current, now, current.session);
        QCOMPARE(login.phase(), Phase::Submitted);
        current.sid = L"alice";
        login.reconcile(current, now, current.session);
        QCOMPARE(login.phase(), Phase::Idle);
        current.state = Console::Locked;
        QVERIFY(login.begin(access, 2, current, 32, now));
        QVERIFY(!login.selectAccount(L"bob"));
    }
    void rdpRecoveryRequiresOriginalDesktop() {
        SimulatedSessions source;
        Rdp::Tracker tracker;
        const auto active = tracker.query(source);
        QVERIFY(active && active->active);
        const Target restored{7, L"alice", Console::Unlocked, 100};
        QVERIFY(!active->restored(restored));
        source.disconnectRdp(WTS_PROTOCOL_TYPE_RDP);
        const auto ready = tracker.query(source);
        QVERIFY(ready && !ready->active);
        const Target empty{2, {}, Console::SignedOut, 0};
        QVERIFY(ready->console == empty);
        QVERIFY(ready->restored(restored));
        QVERIFY(!ready->restored({7, L"alice", Console::Locked, 100}));
        QVERIFY(!ready->restored({7, L"bob", Console::Unlocked, 100}));
        QVERIFY(!ready->restored({2, L"alice", Console::Unlocked, 100}));
        QVERIFY(!ready->restored({7, L"alice", Console::Unlocked, 101}));
        ++source.remote.disconnectTime;
        QVERIFY(ready != tracker.query(source));
    }
    void rdpRecoveryRequiresUnambiguousSessions() {
        Rdp::Tracker tracker;
        SimulatedSessions valid;
        valid.disconnectRdp(WTS_PROTOCOL_TYPE_RDP);
        const auto blocked = [&](auto change) {
            auto source = valid;
            change(source);
            return !tracker.query(source);
        };
        QVERIFY(blocked([](auto& s) { s.physical = MAXDWORD; }));
        QVERIFY(blocked([](auto& s) { s.physical = 0; }));
        QVERIFY(blocked([](auto& s) { s.physical = 11; }));
        QVERIFY(blocked([](auto& s) { s.switched = true; }));
        QVERIFY(blocked([](auto& s) { s.listed = false; }));
        QVERIFY(blocked([](auto& s) { s.failedRead = 2; }));
        QVERIFY(blocked([](auto& s) { s.failedRead = 7; }));
        QVERIFY(blocked([](auto& s) { s.staleState = true; }));
        QVERIFY(blocked([](auto& s) { s.local.sid = L"alice"; }));
        QVERIFY(blocked([](auto& s) { s.local.sid = L"bob"; }));
        QVERIFY(blocked([](auto& s) { s.local.state = WTSDisconnected; }));
        QVERIFY(blocked([](auto& s) { s.remote.state = WTSConnectQuery; }));
        QVERIFY(blocked([](auto& s) { s.remote.state = WTSShadow; }));
        QVERIFY(blocked([](auto& s) { s.remote.sid.clear(); }));
        QVERIFY(blocked([](auto& s) { s.remote.logonTime = 0; }));
        QVERIFY(blocked([](auto& s) { s.remote.disconnectTime = 0; }));
        QVERIFY(blocked([](auto& s) { s.remote.disconnectTime = 150; }));
        QVERIFY(blocked([](auto& s) { s.remote.protocol = WTS_PROTOCOL_TYPE_ICA; }));
        QVERIFY(blocked([](auto& s) { s.remote.protocol = WTS_PROTOCOL_TYPE_CONSOLE; }));
        valid.multiple = true;
        QVERIFY(!tracker.query(valid));
        QCOMPARE(valid.reads, 0);
    }
    void rdpRecoveryRequiresAuthorizationThroughConfirmation() {
        SimulatedSessions sessions;
        Rdp::Tracker tracker;
        // 新会话的令牌晚于 REMOTE_CONNECT，随后由实时查询补齐。
        sessions.failedRead = 7;
        tracker.observe(WTS_REMOTE_CONNECT, 7, sessions);
        sessions.failedRead = 0;
        const auto active = tracker.query(sessions);
        QVERIFY(active && active->active);
        QVERIFY(!active->accepts(L"alice"));
        sessions.disconnectRdp();
        tracker.observe(WTS_REMOTE_DISCONNECT, 7, sessions);
        const auto source = tracker.query(sessions);
        QVERIFY(source && !source->active);

        AccessSettings config;
        config.mode = Mode::AccessCode;
        const auto grant = desktopGrantFor(L"alice");
        QVERIFY(!source->authorized(config, false));
        std::memcpy(config.desktopGrant, grant.constData(), sizeof(config.desktopGrant));
        QVERIFY(source->authorized(config, false));
        QVERIFY(!source->authorized(config, true));
        config.viewOnly = 1;
        QVERIFY(!source->authorized(config, false));
        config.viewOnly = 0;
        auto other = *source;
        other.sid = L"bob";
        QVERIFY(!other.authorized(config, false));
        QVERIFY(!source->accepts(L"bob"));
        QVERIFY(!source->accepts({}));
        QVERIFY(source->accepts(L"alice"));

        const Access access{Authentication::CodeVerified, true, true, false, true};
        const auto now = Clock::now();
        AutoLoginCoordinator signIn;
        QVERIFY(signIn.begin(access, 1, source->console, 22, now));
        signIn.disconnect(1);
        QVERIFY(!signIn.consume(22, source->console, now));
        QVERIFY(signIn.begin(access, 1, source->console, 23, now));
        QVERIFY(signIn.selectAccount(source->sid));
        QVERIFY(!signIn.consume(22, source->console, now));
        QVERIFY(signIn.consume(23, source->console, now));
        QVERIFY(!signIn.consume(23, source->console, now));
        const Target desktop{7, L"alice", Console::Unlocked, 100};
        QVERIFY(!source->confirmed(desktop, false, 7, 7));
        QVERIFY(!source->confirmed(desktop, true, 2, 2));
        QVERIFY(source->confirmed(desktop, true, 7, MAXDWORD));
        QVERIFY(source->confirmed(desktop, true, MAXDWORD, 7));
        QVERIFY(!source->confirmed({7, L"alice", Console::Unlocked, 101}, true, 7, 7));
        QVERIFY(!source->confirmed({7, L"bob", Console::Unlocked, 100}, true, 7, 7));
        for (DWORD event : {WTS_REMOTE_CONNECT, WTS_SESSION_LOGOFF, WTS_SESSION_TERMINATE}) {
            QVERIFY(source->invalidatedBy(event, 7));
            QVERIFY(!source->invalidatedBy(event, 2));
        }
        QVERIFY(!source->invalidatedBy(WTS_CONSOLE_CONNECT, 7));
    }
    void rdpRecoveryBindsLostProtocolToObservedDisconnect() {
        Rdp::Tracker tracker;
        SimulatedSessions source;
        tracker.observe(0, 0, source);
        source.disconnectRdp();
        QVERIFY(!tracker.query(source));
        tracker.observe(WTS_REMOTE_DISCONNECT, 8, source);
        QVERIFY(!tracker.query(source));
        tracker.observe(WTS_REMOTE_DISCONNECT, 7, source);
        tracker.observe(WTS_SESSION_LOCK, 7, source);
        const auto ready = tracker.query(source);
        QVERIFY(ready && !ready->active);
        Rdp::Tracker restarted;
        restarted.observe(0, 0, source);
        restarted.observe(WTS_REMOTE_DISCONNECT, 7, source);
        QVERIFY(!restarted.query(source));

        const auto blocked = [&](auto change) {
            auto changed = source;
            change(changed.remote);
            return !tracker.query(changed);
        };
        QVERIFY(blocked([](auto& s) { s.sid = L"bob"; }));
        QVERIFY(blocked([](auto& s) { ++s.id; }));
        QVERIFY(blocked([](auto& s) { ++s.logonTime; }));
        QVERIFY(blocked([](auto& s) { ++s.connectTime; }));
        QVERIFY(blocked([](auto& s) { ++s.disconnectTime; }));
        QVERIFY(blocked([](auto& s) { s.protocol = WTS_PROTOCOL_TYPE_ICA; }));
        QVERIFY(blocked([](auto& s) { s.state = WTSActive; }));
        for (DWORD event : {WTS_REMOTE_CONNECT, WTS_SESSION_LOGOFF, WTS_SESSION_LOGON,
                            WTS_CONSOLE_CONNECT, WTS_CONSOLE_DISCONNECT, WTS_SESSION_UNLOCK}) {
            auto invalidated = tracker;
            invalidated.observe(event, 7, source);
            QVERIFY(!invalidated.query(source));
        }
    }
    void rdpRecoveryRejectsUnprovenTransitions() {
        SimulatedSessions active;
        Rdp::Tracker tracker;
        tracker.observe(WTS_REMOTE_CONNECT, 7, active);
        auto offline = active;
        offline.disconnectRdp();
        const auto observed = [&](SimulatedSessions notification) {
            auto updated = tracker;
            updated.observe(WTS_REMOTE_DISCONNECT, 7, notification);
            return updated.query(offline);
        };
        QVERIFY(observed(offline));
        QVERIFY(!observed(active));
        auto changed = offline;
        changed.failedRead = 7;
        QVERIFY(!observed(changed));
        changed = offline;
        changed.remote.sid = L"bob";
        QVERIFY(!observed(changed));
        changed = offline;
        ++changed.remote.logonTime;
        QVERIFY(!observed(changed));
        changed = offline;
        changed.remote.protocol = WTS_PROTOCOL_TYPE_ICA;
        QVERIFY(!observed(changed));
        active.remote.protocol = WTS_PROTOCOL_TYPE_CONSOLE;
        tracker.observe(WTS_REMOTE_CONNECT, 7, active);
        QVERIFY(!observed(offline));
    }
    void dpapiIdentity() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto file = dir.filePath("test.bin");
        QVERIFY(saveIdentity(clientIdentity.sslCertificate(), clientIdentity.sslPrivateKey(), file));
        QSslCertificate cert;
        QSslKey key;
        QVERIFY(loadIdentity(cert, key, file));
        QCOMPARE(cert, clientIdentity.sslCertificate());
        QVERIFY(key.toDer() == clientIdentity.sslPrivateKey().toDer());
        QFile record(file);
        QVERIFY(record.open(QIODevice::ReadWrite));
        auto bytes = record.readAll();
        QVERIFY(!bytes.contains("PRIVATE KEY"));
        QVERIFY(bytes.size() > 16);
        bytes.back() ^= 1;
        QVERIFY(record.seek(0));
        QCOMPARE(record.write(bytes), bytes.size());
        record.close();
        QVERIFY(!loadIdentity(cert, key, file));
        QVERIFY(key.isNull() && cert.isNull());
    }

    void upgradeDefersPolicyMigration() {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QDir package(temp.path());
        QVERIFY(!UpdatePolicy::awaitingUpdate(package));
        QFile lock(package.filePath(".update.lock"));
        QVERIFY(lock.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        QVERIFY(UpdatePolicy::awaitingUpdate(package));
        lock.close();
        QVERIFY(lock.remove());
        QVERIFY(!UpdatePolicy::awaitingUpdate(package));
    }

    void scheduledProviderQueue() {
        using namespace Unattended::ProviderUpdate;
        const QDir root(QStringLiteral("C:/Program Files/UltraDesktop Unattended"));
        const auto prefix = QStringLiteral("\\??\\");
        const auto source = prefix + QDir::toNativeSeparators(root.filePath(Pending));
        const auto target = prefix + QDir::toNativeSeparators(root.filePath(Provider));
        const auto unrelated = prefix + QStringLiteral("C:\\other.tmp");
        const auto pair = [](const QString& from, const QString& to) {
            return from + QChar{} + to + QChar{};
        };
        const auto scheduled = pair(source, '!' + target);
        // 前面可能混有删除项。不得把空目标理解成整个列表的结尾。
        QVERIFY(hasReplacement(root, pair(unrelated, {}) + scheduled.toLower() + QChar{}));
        QVERIFY(hasReplacement(root, scheduled + pair(unrelated, {}) + QChar{}));
        QVERIFY(hasReplacement(root, {}, scheduled + QChar{}));
        QVERIFY(hasReplacement(root, scheduled, pair(unrelated, {})));
        QVERIFY(!hasReplacement(root, scheduled, scheduled));
        QVERIFY(!hasReplacement(root, scheduled, pair(target, {})));
        QVERIFY(!hasReplacement(root, scheduled, unrelated));
        QVERIFY(!hasReplacement(root, {}));
        QVERIFY(!hasReplacement(root, pair(source, target)));
        QVERIFY(!hasReplacement(root, pair(unrelated, '!' + target)));
        QVERIFY(!hasReplacement(root, pair(source, '!' + unrelated)));
        QVERIFY(!hasReplacement(root, scheduled + scheduled));
        QVERIFY(!hasReplacement(root, scheduled + pair(target, {})));
        QVERIFY(!hasReplacement(root, scheduled + pair(unrelated, '!' + source)));
        QVERIFY(!hasReplacement(root, scheduled + unrelated + QChar{}));
        QVERIFY(!hasReplacement(root, scheduled.chopped(1)));
    }

    void scheduledProviderPackage() {
        using namespace Unattended::ProviderUpdate;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QDir root(temp.path());
        const char* const files[] = {"UltraDesktopService.exe", Provider, "tls/backend.dll"};
        QVERIFY(root.mkdir("tls"));
        const auto write = [&](const QString& name, const QByteArray& bytes) {
            QFile file(root.filePath(name));
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.flush();
        };
        QVERIFY(write(files[0], "service"));
        QVERIFY(write(files[2], "backend"));
        QVERIFY(write(Provider, "new"));
        const auto expected = UpdatePolicy::digest(root, files);
        QCOMPARE(expected.size(), 64);
        const auto contract = QByteArray(64, 'a');
        const auto current = QString::fromLatin1(contract + ':' + UpdatePolicy::frontendDigest(root.filePath(Provider)).toHex());
        bool registered = true;
        int queries = 0;
        const auto check = [&](const QString& record) {
            return ProviderUpdate::inspect(root, files, expected, contract, record,
                                           [&](const QDir&) { ++queries; return registered; });
        };
        QCOMPARE(check({}), State::Normal);
        QCOMPARE(check(current), State::Normal);
        QVERIFY(write(Provider, "old"));
        const auto record = current + ':' + QString::fromLatin1(UpdatePolicy::frontendDigest(root.filePath(Provider)).toHex());
        QCOMPARE(check(record), State::MissingStagedFile);
        QVERIFY(write(Pending, "new"));
        QCOMPARE(check({}), State::InvalidRecord);
        QCOMPARE(check(current), State::InvalidRecord);
        QCOMPARE(check(record + ":invalid"), State::InvalidRecord);
        QCOMPARE(check(QString(64, 'b') + record.sliced(64)), State::DifferentPackage);
        QVERIFY(write(Pending, "bad"));
        QCOMPARE(check(record), State::InvalidRecord);
        QVERIFY(write(Pending, "new"));
        QVERIFY(write(Provider, "bad"));
        QCOMPARE(check(record), State::InvalidRecord);
        QVERIFY(write(Provider, "old"));
        QVERIFY(write(files[2], "different"));
        QCOMPARE(check(record), State::DifferentPackage);
        QVERIFY(write(files[2], "backend"));
        QCOMPARE(queries, 0);
        QCOMPARE(check(record.toUpper()), State::Scheduled);
        registered = false;
        QCOMPARE(check(record), State::InvalidQueue);
        // 仅在测试目录模拟系统重启后已完成替换。历史旧摘要不应再触发队列检查。
        QVERIFY(QFile::remove(root.filePath(Provider)));
        QVERIFY(QFile::rename(root.filePath(Pending), root.filePath(Provider)));
        QCOMPARE(check(record), State::Normal);
        QCOMPARE(UpdatePolicy::digest(root, files), expected);
        QCOMPARE(queries, 2);
    }

    void automaticUpdatePolicy() {
        using namespace Unattended::UpdatePolicy;
        const char* const files[] = {"service.exe", "tls/backend.dll"};
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QDir root(dir.path());
        QVERIFY(root.mkdir("tls"));
        QVERIFY(digest(root, files).isEmpty());
        for (const auto* name : files) {
            QFile file(root.filePath(QString::fromLatin1(name)));
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write("old"), 3);
        }
        const auto previous = digest(root, files);
        QCOMPARE(previous.size(), 64);
        QFile plugin(root.filePath("tls/backend.dll"));
        QVERIFY(plugin.open(QIODevice::WriteOnly));
        QCOMPARE(plugin.write("new"), 3);
        plugin.close();
        const auto next = digest(root, files);
        QVERIFY(next != previous);
        const auto version = QStringLiteral("4.0.0");
        QCOMPARE(decide(next, next, next, version, version), Decision::Unchanged);
        QCOMPARE(decide(next, next, previous, version, version), Decision::Update);
        QCOMPARE(decide(next, next, previous, version, {}), Decision::Update);
        QCOMPARE(decide(next, previous, next, version, {}), Decision::InvalidPackage);
        QCOMPARE(decide(next, next, {}, version, {}), Decision::InvalidInstallation);
        QCOMPARE(decide(next, next, previous, version, "4.1.0"), Decision::NewerInstalled);
        QCOMPARE(decide(next, next, {}, version, {}, Registration::Missing), Decision::Install);
        QCOMPARE(decide(next, previous, {}, version, {}, Registration::Missing), Decision::InvalidPackage);
        QCOMPARE(decide(next, next, next, version, {}, Registration::Stopped), Decision::Start);
        QCOMPARE(decide(next, next, next, version, version, Registration::Running, false), Decision::Start);
        QCOMPARE(decide(next, next, previous, version, {}, Registration::Stopped), Decision::Update);
        QCOMPARE(decide(next, next, next, version, "3.9.0"), Decision::Update);
        QCOMPARE(decide(next, next, next, version, {}, Registration::Invalid), Decision::InvalidInstallation);
        const char* const withPlatform[] = {"service.exe", "tls/backend.dll", "platforms/qwindows.dll"};
        QVERIFY(digest(root, withPlatform).isEmpty());
        QCOMPARE(decide(next, next, digest(root, withPlatform, true), version, {}), Decision::Update);
        const char* const missingService[] = {"UltraDesktopService.exe"};
        QVERIFY(digest(root, missingService, true).isEmpty());
    }

    void statusUsesSameUserDirectoryAsGui() {
        // 仅核对目录映射，不打开用户目录下的任何实际文件。
        PWSTR folder{};
        const auto result = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, nullptr, &folder);
        const auto release = qScopeGuard([&] { CoTaskMemFree(folder); });
        QVERIFY(SUCCEEDED(result) && folder);
        const auto base = QDir::fromNativeSeparators(QString::fromWCharArray(folder));
        QVERIFY(base == QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation));
        QVERIFY(LocalAccessCode::userFile() == base + "/UltraDesktop/access-code.bin");
    }

    void statusFileVersions() {
        using WindowsServiceInfo::FileState;
        QString version;
        QCOMPARE(WindowsServiceInfo::readVersion(QString::fromUtf8(UD_SERVICE_PATH), version), FileState::Available);
        QCOMPARE(version, QStringLiteral(UD_FULL_VERSION_STR));
        QCOMPARE(version.section('.', 0, 2), QStringLiteral(UD_SERVICE_VERSION));
        QVERIFY(!AppVersion::parse(version));
        QCOMPARE(WindowsServiceInfo::readVersion(QString::fromUtf8(UD_PROVIDER_PATH), version), FileState::NoVersion);
        QVERIFY(version.isEmpty());
        QCOMPARE(WindowsServiceInfo::readVersion(QStringLiteral("//invalid.example/service.exe"), version),
                 FileState::Unavailable);
    }

    void statusComparesOnlyValidRecords() {
        using LocalAccessCode::State;
        using ServiceStatus::Sync;
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QDir dir(tmp.path());
        const auto file = dir.filePath("UltraDesktop/access-code.bin");
        AccessSettings current;
        current.mode = Mode::AccessCode;
        current.port = 5921;
        copyField(current.appSecret.password, L"abcdefgh2345");
        const auto saved = current;
        const auto readSync = [&] { return compareRecord(current, readLocalRecord(dir.path())); };
        QCOMPARE(readSync(), Sync::MissingRecord);
        QVERIFY(!dir.exists("UltraDesktop"));
        QCOMPARE(readLocalRecord("//invalid.example/profile").state, State::PermissionDenied);
        QCOMPARE(readConsoleRecord({1, L"fixture", Console::Locked, 2}).state, State::PermissionDenied);
        QVERIFY(dir.mkdir("UltraDesktop"));
        for (const auto& record : {"Aabcdefgh2345", "Pabcdefgh2345", "Aabcdefgh2346", "Pabcdefgh2346",
                                   "unknown", "A", "A   ", "AExampleCode2", "Pshort"}) {
            const auto encrypted = PasswordCrypto::seal(LocalAccessCode::Purpose, QString::fromLatin1(record)).toLatin1();
            QVERIFY(!encrypted.isEmpty());
            QFile disk(file);
            QVERIFY(disk.open(QIODevice::WriteOnly));
            QCOMPARE(disk.write(encrypted), encrypted.size());
            disk.close();
            const auto text = QByteArray(record);
            const auto expected = text.endsWith("abcdefgh2345") ? Sync::Match
                                : text.endsWith("abcdefgh2346") ? Sync::Different : Sync::InvalidRecord;
            QCOMPARE(readSync(), expected);
            QVERIFY(disk.open(QIODevice::ReadOnly));
            QVERIFY(disk.readAll() == encrypted);
        }
        QFile broken(file);
        QVERIFY(broken.open(QIODevice::WriteOnly));
        QVERIFY(broken.write("invalid") > 0);
        broken.close();
        QCOMPARE(readSync(), Sync::InvalidRecord);
        QVERIFY(!std::memcmp(saved.appSecret.password, current.appSecret.password, sizeof(current.appSecret.password)));
        QCOMPARE(current.port, saved.port);
        QCOMPARE(compareRecord({}, {State::Available, "Aabcdefgh2345"}), Sync::NotConfigured);
        QCOMPARE(compareRecord(current, {State::PermissionDenied, {}}), Sync::Denied);
        QCOMPARE(compareRecord(current, {State::ReadError, {}}), Sync::InvalidRecord);
        QCOMPARE(compareRecord(current, {State::Available, QString(258, 'A')}), Sync::InvalidRecord);
        QCOMPARE(compareRecord(current, {State::Available, QStringLiteral("Aabc\0xyz")}), Sync::InvalidRecord);
    }

    void statusRejectsUnverifiedReplies() {
        using namespace ServiceStatus;
        const auto version = QStringLiteral("5.1.3");
        const auto good = describe(version, Sync::Different, 6143);
        QCOMPARE(parse(good).version, version);
        QCOMPARE(parse(good).port, quint16(6143));
        QCOMPARE(parse(good).sync, Sync::Different);
        QVERIFY(ServiceHealth::version(good).isEmpty());
        QCOMPARE(parse(ServiceHealth::describe(version, 1, 1)).sync, Sync::Unknown);
        for (int i = 0; i < 10; ++i) {
            auto reply = good;
            switch (i) {
            case 0: reply.error = ERROR_ACCESS_DENIED; break;
            case 1: reply.nonce ^= 1ULL << 24; break;
            case 2: reply.nonce |= 0xff0000; break;
            case 3: reply.server[2] = 'x'; break;
            case 4: reply.server[31] = 'x'; break;
            case 5: reply.device[31] = 1; break;
            case 6: reply.secret.password[65] = 'x'; break;
            case 7: reply.account[0] = 'x'; break;
            case 8: reply.sid[0] = 'x'; break;
            case 9: reply = describe(version, Sync::Denied, 5921); break;
            }
            const auto invalid = parse(reply);
            QVERIFY(invalid.version.isEmpty());
            QCOMPARE(invalid.port, quint16{});
            QCOMPARE(invalid.sync, Sync::Unknown);
        }
    }

    void serviceHealthChecksUpdateAndListener() {
        const auto embedded = QStringLiteral("4.0.1");
        const auto fresh = ServiceHealth::describe(embedded, 0, 0);
        QVERIFY(ServiceHealth::matchesUpdate(fresh, embedded, embedded));
        QVERIFY(!fresh.device[0] && !fresh.account[0] && !fresh.sid[0] && !fresh.secret.password[0]);

        const auto listening = ServiceHealth::describe(embedded, 5921, 5921);
        QVERIFY(ServiceHealth::matchesUpdate(listening, embedded, embedded));
        QVERIFY(!ServiceHealth::matchesUpdate(listening, embedded, QStringLiteral("4.0.0")));
        QVERIFY(!ServiceHealth::matchesUpdate(listening, embedded, {}));
        const auto newer = ServiceHealth::describe(QStringLiteral("4.10.0"), 5921, 5921);
        QCOMPARE(ServiceHealth::version(newer), QStringLiteral("4.10.0"));
        QVERIFY(!ServiceHealth::matchesUpdate(newer, embedded, embedded));

        for (const auto port : {quint16{0}, quint16{5922}}) {
            const auto unavailable = ServiceHealth::describe(embedded, 5921, port);
            QCOMPARE(unavailable.error, DWORD(ERROR_NOT_READY));
            QCOMPARE(ServiceHealth::version(unavailable), embedded);
            QVERIFY(!ServiceHealth::matchesUpdate(unavailable, embedded, embedded));
        }
    }

    void serviceHealthRejectsLegacyOrMalformedReplies() {
        const auto expected = QStringLiteral("4.0.1");
        const auto good = ServiceHealth::describe(expected, 5921, 5921);
        Reply reply;
        QVERIFY(ServiceHealth::version(reply).isEmpty());
        reply = good;
        reply.nonce = 5921; // 旧版的监听器状态没有能力标识。
        QVERIFY(ServiceHealth::version(reply).isEmpty());
        reply = good;
        reply.nonce ^= 1; // 协议版本不同。
        QVERIFY(ServiceHealth::version(reply).isEmpty());
        reply = good;
        reply.error = ERROR_ACCESS_DENIED;
        QVERIFY(ServiceHealth::version(reply).isEmpty());
        reply = good;
        reply.server[2] = 'x';
        QVERIFY(ServiceHealth::version(reply).isEmpty());
        reply = good;
        reply.server[6] = 'x'; // 合法版本和 NUL 后不能携带其他数据。
        QVERIFY(ServiceHealth::version(reply).isEmpty());
        std::memset(reply.server, '1', sizeof(reply.server));
        QVERIFY(ServiceHealth::version(reply).isEmpty());
        QVERIFY(ServiceHealth::version(ServiceHealth::describe(QStringLiteral("4.01.0"), 0, 0)).isEmpty());
    }

    void isolatedPipeRoundTrip() {
        // 仅使用本进程的随机管道和合成消息，不访问实际登录服务。
        Handle token;
        QVERIFY(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value));
        const auto sid = tokenSid(token.value);
        QVERIFY(!sid.empty());
        auto name = LR"(\\.\pipe\UltraDesktop.Test.)"
            + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdWString();
        Pipe server;
        QVERIFY(server.open(name.c_str(), L"D:P(A;;GA;;;" + sid + L")", 16384));
        for (int i = 0; i < 4; ++i) {
            Handle client(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
            QVERIFY(client);
            QTRY_VERIFY_WITH_TIMEOUT(server.ready(), 1000);
            Request a, b;
            a.command = i == 3 ? Command::Inspect : Command::Query;
            a.nonce = i == 3 ? 0 : 100 + i;
            QVERIFY(transfer(client.value, true, &a, sizeof(a), 500));
            QVERIFY(transfer(server.handle.value, false, &b, sizeof(b), 500));
            QCOMPARE(a.command, b.command);
            Reply x, y;
            if (b.command == Command::Inspect) {
                QVERIFY(!b.appSecret.password[0] && !b.nonce && !b.port && !b.reserved[0]);
                x = ServiceStatus::describe(QStringLiteral("5.1.2"), ServiceStatus::Sync::Match, 6123);
            } else x.nonce = b.nonce;
            QVERIFY(transfer(server.handle.value, true, &x, sizeof(x), 500));
            QVERIFY(transfer(client.value, false, &y, sizeof(y), 500));
            if (i == 3) {
                const auto result = ServiceStatus::parse(y);
                QCOMPARE(result.sync, ServiceStatus::Sync::Match);
                QCOMPARE(result.port, quint16(6123));
            } else QCOMPARE(y.nonce, a.nonce);
            client.reset();
            QVERIFY(DisconnectNamedPipe(server.handle.value));
            QVERIFY(server.accept());
        }
    }

    void providerWithoutRegistration() {
        QLibrary library(QString::fromUtf8(UD_PROVIDER_PATH));
        QVERIFY2(library.load(), qPrintable(library.errorString()));
        using Factory = HRESULT (STDAPICALLTYPE *)(REFCLSID, REFIID, void**);
        using CanUnload = HRESULT (STDAPICALLTYPE *)();
        auto factory = std::bit_cast<Factory>(library.resolve("DllGetClassObject"));
        auto unload = std::bit_cast<CanUnload>(library.resolve("DllCanUnloadNow"));
        QVERIFY(factory && unload);
        CLSID id{};
        QCOMPARE(CLSIDFromString(L"{E2B0B0F2-B052-47F9-B038-F46FB063A1B9}", &id), S_OK);
        IClassFactory* object{};
        QCOMPARE(factory(id, IID_PPV_ARGS(&object)), S_OK);
        ICredentialProvider* provider{};
        QCOMPARE(object->CreateInstance(nullptr, IID_PPV_ARGS(&provider)), S_OK);
        object->Release();
        QCOMPARE(unload(), S_FALSE);
        QCOMPARE(provider->SetUsageScenario(CPUS_CREDUI, 0), E_NOTIMPL);
        // 只验证 COM 接口，GetCredentialCount 会主动查询实际系统服务。
        for (auto usage : {CPUS_LOGON, CPUS_UNLOCK_WORKSTATION})
            QCOMPARE(provider->SetUsageScenario(usage, 0), S_OK);
        provider->Release();
        QCOMPARE(unload(), S_OK);
        QVERIFY(library.unload());
    }

    void signInTargetRequiresAuthorizedConsole() {
        const Target locked{3, L"test", Console::Locked, 99};
        const Target signedOut{3, {}, Console::SignedOut, 0};
        QVERIFY(signInTarget(locked, true));
        QVERIFY(!signInTarget(locked, false));
        QVERIFY(signInTarget(signedOut, false));
        QVERIFY(!signInTarget({3, L"stale", Console::SignedOut, 0}, true));
        QVERIFY(!signInTarget({3, {}, Console::Locked, 99}, true));
        QVERIFY(!signInTarget({3, L"test", Console::Locked, 0}, true));
        for (const auto session : {0u, UINT32_MAX}) {
            QVERIFY(!signInTarget({session, L"test", Console::Locked, 99}, true));
            QVERIFY(!signInTarget({session, {}, Console::SignedOut, 0}, false));
        }
        for (const auto state : {Console::Unavailable, Console::OtherUser, Console::Unlocked})
            QVERIFY(!signInTarget({3, L"test", state, 99}, true));
    }

    void policy() {
        const Target locked{3, L"test", Console::Locked, 99};
        const auto now = Clock::now();
        for (bool readOnly : {false, true}) {
            const Access access{Authentication::CodeVerified, true, true, readOnly, true};
            QCOMPARE(access.mayControl(), !readOnly);
            for (auto state : {Console::Locked, Console::SignedOut}) {
                Target current = locked;
                current.state = state;
                AutoLoginCoordinator login;
                QVERIFY(login.begin(access, 42, current, 7, now));
                QVERIFY(!login.begin(access, 43, current, 8, now));
                QVERIFY(!login.consume(12, current, now));
                auto other = current;
                ++other.session;
                QVERIFY(!login.consume(7, other, now));
                other = current;
                other.sid = L"other";
                QVERIFY(!login.consume(7, other, now));
                QVERIFY(login.consume(7, current, now));
                QVERIFY(!login.consume(7, current, now));
                current.state = Console::Unlocked;
                login.reconcile(current, now, current.session + 1);
                QCOMPARE(login.phase(), Phase::Submitted);
                login.reconcile(current, now);
                QCOMPARE(login.phase(), Phase::Submitted);
                login.reconcile(current, now, current.session);
                QCOMPARE(login.phase(), Phase::Idle);
                QVERIFY(!login.begin(access, 42, current, 7, now));
            }
        }
    }
    void authenticationThrottle() {
        LoginThrottle throttle;
        auto now = Clock::now();
        for (int i = 1; i < SecurityConstants::MaxAuthFailures; ++i)
            QVERIFY(throttle.allow(false, now));
        QVERIFY(!throttle.allow(false, now));
        QVERIFY(!throttle.allow(true, now));
        QVERIFY(throttle.allow(true, now + std::chrono::milliseconds(SecurityConstants::AuthMaxDelayMs)));
    }

    void accessCodeRequired() {
        AccessSettings current, next;
        Request request;
        request.command = Command::SyncAccess;
        request.mode = Mode::AccessCode;
        request.port = 5921;
        QCOMPARE(compareAccess(current, request), DWORD(ERROR_NOT_FOUND));
        for (const auto* invalid : {L"", L" \t", L"\u3000\u3000", L"abcdefgh234", L"abcdefgh23456",
                                    L"Abcdefgh2345", L"abcdefgh234l", L"abcdefgh2340", L"abcdefgh2341",
                                    L"abcdefgh234!", L"abcdefghijkm", L"234567892345", L" abcdefg2345"}) {
            request.appSecret = {};
            copyField(request.appSecret.password, invalid);
            QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_INVALID_PARAMETER));
        }
        request.appSecret = {};
        copyField(request.appSecret.password, L"abcdefgh2345");
        QCOMPARE(prepareAccess(current, request, current), DWORD(ERROR_SUCCESS));
        QCOMPARE(compareAccess(current, request), DWORD(ERROR_SUCCESS));
        current.viewOnly = true;
        current.desktopGrant[0] = 41;
        request.device[0] = 9;
        request.port = 5922;

        // 已配置后，旧版同步和首次初始化都不能换码，拒绝时保留原输出。
        request.appSecret.password[1] = L'c';
        QCOMPARE(compareAccess(current, request), DWORD(ERROR_REVISION_MISMATCH));
        next.mode = Mode::AccessCode;
        next.port = 6000;
        copyField(next.appSecret.password, L"Untouched");
        next.desktopGrant[0] = 7;
        const auto saved = next;
        for (const auto nonce : {0u, 1u}) {
            request.nonce = nonce;
            QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_REVISION_MISMATCH));
            QCOMPARE(next.version, saved.version);
            QCOMPARE(next.mode, saved.mode);
            QCOMPARE(next.port, saved.port);
            QCOMPARE(next.viewOnly, saved.viewOnly);
            QVERIFY(!std::memcmp(next.desktopGrant, saved.desktopGrant, sizeof(next.desktopGrant)));
            QVERIFY(!std::memcmp(next.appSecret.password, saved.appSecret.password, sizeof(next.appSecret.password)));
        }
        request.appSecret.password[1] = L'b';
        request.nonce = 1;
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_REVISION_MISMATCH));
        request.nonce = 0;
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_SUCCESS));
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_SUCCESS));
        QCOMPARE(next.port, request.port);
        QCOMPARE(next.viewOnly, current.viewOnly);
        QVERIFY(!std::memcmp(next.desktopGrant, current.desktopGrant, sizeof(next.desktopGrant)));
        request.mode = Mode::Pending;
        request.appSecret = {};
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_INVALID_PARAMETER));
        request.mode = Mode::AccessCode;
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_INVALID_PARAMETER));
        QCOMPARE(next.appSecret.password[1], L'b');
        request.appSecret.password[1] = L'x'; // 内嵌 NUL
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_INVALID_PARAMETER));
        request.appSecret.password[0] = wchar_t(0xd800);
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_INVALID_PARAMETER));
        std::fill_n(request.appSecret.password, 257, L'x');
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_INVALID_PARAMETER));
        request.appSecret.password[256] = 0;
        request.nonce = 1;
        QCOMPARE(prepareAccess({}, request, next), DWORD(ERROR_INVALID_PARAMETER));
        copyField(request.appSecret.password, L"abcdefgh2345");
        QCOMPARE(prepareAccess({}, request, next), DWORD(ERROR_SUCCESS));
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_SUCCESS));
        next.version += 1;
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_INVALID_DATA));
    }

    void upgradeAccessSettings() {
        AccessSettings next;
        LegacyAccessSettings legacy;
        legacy.port = 5921;
        legacy.mode = 1;
        legacy.device[0] = 45;
        legacy.desktopGrant[0] = 61;
        legacy.viewOnly = true;
        QVERIFY(migrateAccess(legacy, next));
        QCOMPARE(next.mode, Mode::Pending);
        QVERIFY(next.viewOnly && !next.desktopGrant[0]);
        Request request;
        request.command = Command::SyncAccess;
        request.mode = Mode::AccessCode;
        request.port = 5921;
        copyField(request.appSecret.password, L"abcdefgh2345");
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_NOT_FOUND));
        request.nonce = 1;
        QCOMPARE(prepareAccess(next, request, next), DWORD(ERROR_SUCCESS));
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_SUCCESS));
        copyField(legacy.appUser, L"old-user");
        QVERIFY(!migrateAccess(legacy, next));
        legacy.mode = 2;
        QVERIFY(!migrateAccess(legacy, next));
        copyField(legacy.appSecret.password, L"   ");
        QVERIFY(!migrateAccess(legacy, next));
        copyField(legacy.appSecret.password, L"old-code");
        QVERIFY(migrateAccess(legacy, next));
        QCOMPARE(next.mode, Mode::AccessCode);
        QVERIFY(needsAccessMigration(next));
        QVERIFY(!validSettings(next));
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_REVISION_MISMATCH));
        request.nonce = 0;
        QCOMPARE(prepareAccess(next, request, next), DWORD(ERROR_REVISION_MISMATCH));
        QCOMPARE(next.port, legacy.port);
        QCOMPARE(wcscmp(next.appSecret.password, L"old-code"), 0);
        QVERIFY(next.viewOnly && !next.desktopGrant[0]);
        const QByteArray device(reinterpret_cast<const char*>(legacy.device), sizeof(legacy.device));
        const auto previous = QCryptographicHash::hash(device + "test-user", QCryptographicHash::Sha256);
        memcpy(legacy.desktopGrant, previous.constData(), sizeof(legacy.desktopGrant));
        LegacyDesktopGrant grant;
        QVERIFY(migrateAccess(legacy, next, &grant));
        QVERIFY(grant.pending);
        QVERIFY(!grant.permits({})); // 服务先于用户启动
        QVERIFY(!grant.permits({}, true));
        QVERIFY(!grant.permits(L"other-user"));
        QVERIFY(!grant.permits(L"other-user", true));
        QVERIFY(grant.permits(L"test-user")); // 用户本地登录后，不必先启动 GUI
        QVERIFY(grant.permits(L"test-user", true));
        QCOMPARE(QByteArray(reinterpret_cast<const char*>(next.desktopGrant), 32), QByteArray(32, 0));
        std::fill_n(legacy.device, 32, BYTE{});
        std::fill_n(legacy.desktopGrant, 32, BYTE{});
        QVERIFY(migrateAccess(legacy, next, &grant));
        QVERIFY(!grant.permits(L"test-user"));
        QVERIFY(grant.permits(L"test-user", true));
        // 只有旧版 DPAPI 记录允许完整的 Debug CRT 填充，新协议消息仍要求全零。
        std::fill_n(legacy.appUser + 9, 129 - 9, wchar_t(0xfefe));
        std::fill_n(legacy.appSecret.password + 9, 257 - 9, wchar_t(0xfefe));
        QVERIFY(migrateAccess(legacy, next));
        QVERIFY(!next.appSecret.password[9]);
        request.appSecret = legacy.appSecret;
        QCOMPARE(prepareAccess(next, request, next), DWORD(ERROR_INVALID_PARAMETER));
        legacy.appSecret.password[10] = L'x';
        QVERIFY(!migrateAccess(legacy, next));
        legacy.version += 1;
        QVERIFY(!migrateAccess(legacy, next));
    }

    void migrateAccessOnVerifiedAttach() {
        using LocalAccessCode::State;
        const Target caller{1, L"test-user", Console::Unlocked, 2};
        AccessSettings current;
        current.mode = Mode::AccessCode;
        current.port = 6500;
        current.viewOnly = 1;
        copyField(current.appSecret.password, L"Abcdefgh2345");
        const auto desktop = desktopGrantFor(caller.sid);
        std::memcpy(current.desktopGrant, desktop.constData(), sizeof(current.desktopGrant));
        QVERIFY(needsAccessMigration(current));
        QVERIFY(!validSettings(current));
        Request request;
        request.command = Command::Attach;
        request.mode = Mode::AccessCode;
        request.nonce = 1;
        request.port = 5921;
        request.appSecret = current.appSecret;
        QCOMPARE(compareAccess(current, request), DWORD(ERROR_REVISION_MISMATCH));
        copyField(request.appSecret.password, L"abcdefgh2345");
        const auto proof = LocalAccessCode::migrationProof("Abcdefgh2345", "abcdefgh2345");
        QCOMPARE(proof.size(), 32);
        QTemporaryDir root;
        QVERIFY(root.isValid() && QDir(root.path()).mkdir("UltraDesktop"));
        QFile file(root.filePath("UltraDesktop/access-code.bin"));
        const auto encrypted = PasswordCrypto::seal(LocalAccessCode::Purpose,
            QStringLiteral("Mabcdefgh2345") + QString::fromLatin1(proof.toHex())).toLatin1();
        QVERIFY(!encrypted.isEmpty() && file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(encrypted), encrypted.size());
        file.close();
        const auto local = readLocalRecord(root.path());
        QCOMPARE(local.state, State::Available);
        QVERIFY(!local.recovery && local.migrationProof == proof);
        AccessSettings next;
        auto invalid = local;
        invalid.migrationProof[0] ^= 1;
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, invalid, next), DWORD(ERROR_REVISION_MISMATCH));
        invalid.migrationProof = LocalAccessCode::migrationProof("Abcdefgh2345", "abcdefgh2346");
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, invalid, next), DWORD(ERROR_REVISION_MISMATCH));
        invalid = local;
        invalid.record = "Pabcdefgh2346";
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, invalid, next), DWORD(ERROR_REVISION_MISMATCH));
        invalid = local;
        invalid.migrationProof.clear();
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, invalid, next), DWORD(ERROR_REVISION_MISMATCH));
        invalid = local;
        invalid.recovery = true;
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, invalid, next), DWORD(ERROR_REVISION_MISMATCH));
        auto other = caller;
        other.sid = L"other";
        QCOMPARE(prepareAccessReplacement(current, {}, other, request, local, next), DWORD(ERROR_ACCESS_DENIED));
        request.nonce = 0;
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, local, next), DWORD(ERROR_INVALID_PARAMETER));
        request.command = Command::SyncAccess;
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_REVISION_MISMATCH));
        request.nonce = 1;
        QCOMPARE(prepareAccess(current, request, next), DWORD(ERROR_REVISION_MISMATCH));
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, local, next), DWORD(ERROR_INVALID_PARAMETER));
        QCOMPARE(next.mode, Mode::None);
        request.command = Command::Attach;
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, local, next), DWORD(ERROR_SUCCESS));
        QVERIFY(validSettings(next) && !needsAccessMigration(next));
        QCOMPARE(next.port, current.port);
        QCOMPARE(next.viewOnly, current.viewOnly);
        QVERIFY(!std::memcmp(next.desktopGrant, current.desktopGrant, sizeof(current.desktopGrant)));
        // 上一次确认丢失，重启后只需同码比对，不能用同一证明再次迁移。
        QCOMPARE(compareRecord(next, readLocalRecord(root.path())), ServiceStatus::Sync::Match);
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_SUCCESS));
        QCOMPARE(prepareAccessReplacement(next, {}, caller, request, local, next), DWORD(ERROR_REVISION_MISMATCH));
        copyField(request.appSecret.password, L"abcdefgh2346");
        const LocalAccessCode::Result change{State::Available, "Pabcdefgh2346",
            LocalAccessCode::migrationProof("abcdefgh2345", "abcdefgh2346")};
        QCOMPARE(prepareAccessReplacement(next, {}, caller, request, change, next), DWORD(ERROR_REVISION_MISMATCH));
        QCOMPARE(wcscmp(next.appSecret.password, L"abcdefgh2345"), 0);
    }

    void recoverOnlyForOriginalDesktop() {
        using LocalAccessCode::State;
        const Target caller{1, L"test-user", Console::Unlocked, 2};
        AccessSettings current, next;
        current.mode = Mode::AccessCode;
        current.port = 6500;
        current.viewOnly = 1;
        copyField(current.appSecret.password, L"abcdefgh2345");
        Request request;
        request.command = Command::Attach;
        request.mode = Mode::AccessCode;
        request.port = 5921;
        request.nonce = 1;
        copyField(request.appSecret.password, L"abcdefgh2346");
        const LocalAccessCode::Result local{State::Available, "Pabcdefgh2346", {}, true};
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, local, next), DWORD(ERROR_ACCESS_DENIED));
        const auto desktop = desktopGrantFor(caller.sid);
        std::memcpy(current.desktopGrant, desktop.constData(), sizeof(current.desktopGrant));
        auto other = caller;
        other.sid = L"other";
        QCOMPARE(prepareAccessReplacement(current, {}, other, request, local, next), DWORD(ERROR_ACCESS_DENIED));
        auto locked = caller;
        locked.state = Console::Locked;
        QCOMPARE(prepareAccessReplacement(current, {}, locked, request, local, next), DWORD(ERROR_ACCESS_DENIED));
        for (const auto& invalid : {
                LocalAccessCode::Result{State::Available, "Pabcdefgh2346"},
                LocalAccessCode::Result{State::Available, "Aabcdefgh2346", {}, true},
                LocalAccessCode::Result{State::Available, "Pabcdefgh2347", {}, true},
                LocalAccessCode::Result{State::Available, "Pabcdefgh2346", QByteArray(32, 'x'), true},
                LocalAccessCode::Result{State::PermissionDenied, {}, {}, true},
                LocalAccessCode::Result{State::DecryptionFailed, {}, {}, true}}) {
            QCOMPARE(prepareAccessReplacement(current, {}, caller, request, invalid, next), DWORD(ERROR_REVISION_MISMATCH));
        }
        request.nonce = 0;
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, local, next), DWORD(ERROR_INVALID_PARAMETER));
        request.nonce = 1;
        request.appSecret.password[16] = L'x';
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, local, next), DWORD(ERROR_INVALID_PARAMETER));
        request.appSecret.password[16] = 0;
        QCOMPARE(next.mode, Mode::None);
        QCOMPARE(prepareAccessReplacement(current, {}, caller, request, local, next), DWORD(ERROR_SUCCESS));
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_SUCCESS));
        QCOMPARE(next.port, current.port);
        QCOMPARE(next.viewOnly, current.viewOnly);
        QVERIFY(!std::memcmp(next.desktopGrant, current.desktopGrant, sizeof(current.desktopGrant)));
        // v2 两个空摘要只能用于原码匹配，不能作为恢复授权。
        LegacyDesktopGrant legacy;
        legacy.pending = true;
        std::fill_n(current.desktopGrant, 32, BYTE{});
        copyField(current.appSecret.password, L"old-code");
        QCOMPARE(prepareAccessReplacement(current, legacy, caller, request, local, next), DWORD(ERROR_ACCESS_DENIED));
        legacy.device[0] = 9;
        const QByteArray device(reinterpret_cast<const char*>(legacy.device), 32);
        const auto previous = QCryptographicHash::hash(device + "test-user", QCryptographicHash::Sha256);
        std::memcpy(legacy.desktopGrant, previous.constData(), sizeof(legacy.desktopGrant));
        QCOMPARE(prepareAccessReplacement(current, legacy, other, request, local, next), DWORD(ERROR_ACCESS_DENIED));
        QCOMPARE(prepareAccessReplacement(current, legacy, caller, request, local, next), DWORD(ERROR_SUCCESS));
        QVERIFY(!std::memcmp(next.desktopGrant, desktop.constData(), sizeof(next.desktopGrant)));
        const LocalAccessCode::Result migration{State::Available, "Pabcdefgh2346",
            LocalAccessCode::migrationProof("old-code", "abcdefgh2346")};
        QCOMPARE(prepareAccessReplacement(current, legacy, caller, request, migration, next), DWORD(ERROR_SUCCESS));
        QCOMPARE(compareAccess(next, request), DWORD(ERROR_SUCCESS));
    }

    void updateProbeExitCodes() {
        // 只注入内存中的健康应答，逐一核对管理脚本使用的进程退出码。
        const auto embedded = QStringLiteral("5.0.0");
        const auto good = ServiceHealth::describe(embedded, 5921, 5921);
        Reply response = good;
        bool received = true;
        int attempts = 0;
        const auto probe = [&](const QString& expected) {
            return static_cast<int>(ServiceHealth::probeUpdate(embedded, expected, [&](Reply& reply) {
                ++attempts;
                reply = response;
                return received;
            }));
        };

        QCOMPARE(probe({}), 2);
        QCOMPARE(probe("5.0"), 2);
        QCOMPARE(probe("5.0.1"), 3);
        QCOMPARE(attempts, 0);
        received = false;
        QCOMPARE(probe(embedded), 4);
        received = true;
        response.nonce ^= 1;
        QCOMPARE(probe(embedded), 5);
        response = good;
        response.error = ERROR_ACCESS_DENIED;
        QCOMPARE(probe(embedded), 5);
        response = ServiceHealth::describe(QStringLiteral("5.0.1"), 5921, 5921);
        QCOMPARE(probe(embedded), 6);
        for (const auto port : {quint16{0}, quint16{5922}}) {
            response = ServiceHealth::describe(embedded, 5921, port);
            QCOMPARE(probe(embedded), 7);
        }
        response = good;
        QCOMPARE(probe(embedded), 0);
        response = ServiceHealth::describe(embedded, 0, 0);
        QCOMPARE(probe(embedded), 0);
    }

    void localAddressScope() {
        QVERIFY(LocalDesktop::isSelfHost(QStringLiteral("127.0.0.1")));
        QVERIFY(LocalDesktop::isSelfHost(QStringLiteral("LOCALHOST")));
        QVERIFY(LocalDesktop::isSelfHost(QStringLiteral("::1")));
        for (const auto* host : {"127.0.0.2", "::ffff:127.0.0.1", "localhost.", "192.168.1.20", "100.80.216.125"})
            QVERIFY(!LocalDesktop::isSelfHost(QString::fromLatin1(host)));
    }

    void localSession_data() {
        QTest::addColumn<bool>("configuredViewOnly");
        QTest::addColumn<bool>("viewOnly");
        QTest::addColumn<bool>("selfHello");
        QTest::addColumn<bool>("compatible");
        QTest::newRow("local-control") << false << false << true << true;
        QTest::newRow("local-view") << false << true << true << true;
        QTest::newRow("local-forced-view") << true << false << true << true;
        QTest::newRow("normal-hello-on-local-route") << false << false << false << true;
        QTest::newRow("local-incompatible-protocol") << false << false << true << false;
    }
    void localSession() {
        QFETCH(bool, configuredViewOnly);
        QFETCH(bool, viewOnly);
        QFETCH(bool, selfHello);
        QFETCH(bool, compatible);
        const auto device = clientIdentity.sslCertificate().digest(QCryptographicHash::Sha256);
        const auto caller = GetCurrentProcessId();
        Handle token;
        QVERIFY(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value));
        DWORD session{};
        QVERIFY(ProcessIdToSessionId(caller, &session));
        Target desktop{session, tokenSid(token.value), Console::Unlocked, 123};
        QVERIFY(desktop.isUnlockedConsole());
        LocalFrontend production;
        QVERIFY(!production.bind(caller, device, desktop)); // 测试程序不是正式前端
        const auto approved = UpdatePolicy::frontendDigest(QCoreApplication::applicationFilePath());
        QCOMPARE(approved.size(), 32);
        LocalFrontend untrusted(L"test_unattended.exe", QByteArray(32, 'x'));
        QVERIFY(!untrusted.bind(caller, device, desktop));
        LocalFrontend frontend(L"test_unattended.exe", approved);
        auto wrong = desktop;
        wrong.sid = L"different-user";
        QVERIFY(!frontend.bind(caller, device, wrong));
        wrong = desktop;
        ++wrong.session;
        QVERIFY(!frontend.bind(caller, device, wrong));
        wrong = desktop;
        wrong.state = Console::Locked;
        QVERIFY(!frontend.bind(caller, device, wrong));
        QVERIFY(!frontend.bind(caller, QByteArray(32, 0), desktop));
        QVERIFY(frontend.bind(caller, device, desktop));
        QVERIFY(frontend.bind(caller, device, desktop));
        QVERIFY(frontend.matches(caller, device, desktop));
        // 只读查询使用临时校验对象，独立于 GUI 的长期绑定。
        {
            LocalFrontend query(L"test_unattended.exe", approved);
            QVERIFY(query.bind(caller, QByteArray(32, 'q'), desktop));
            QVERIFY(frontend.matches(caller, device, desktop));
        }
        QVERIFY(frontend.matches(caller, device, desktop));

        TcpServer server;
        Peer peer(nullptr);
        QSslSocket client;
        server.setIdentity(serverIdentity.sslCertificate(), serverIdentity.sslPrivateKey());
        QVERIFY(server.startServer(0, QHostAddress::LocalHost));
        auto tls = client.sslConfiguration();
        tls.addCaCertificate(server.sslCertificate());
        client.setSslConfiguration(tls);
        client.setLocalCertificate(clientIdentity.sslCertificate());
        client.setPrivateKey(clientIdentity.sslPrivateKey());
        bool loadedRemoteSettings = false, authorized = false, submitted = false;
        peer.onLocalConnection = [&] { return desktop; };
        peer.onAuthorized = [&] { authorized = true; };
        peer.onEnvelope = [&](const QByteArray&) { submitted = true; };
        Request request;
        request.command = Command::LocalSession;
        request.port = server.serverPort();
        QCOMPARE(LocalDesktop::listenerProcessId(server.serverPort()), GetCurrentProcessId());
        memcpy(request.device, device.constData(), sizeof(request.device));
        connect(&server, &TcpServer::newClientConnection, &peer, [&](qintptr fd) {
            QVERIFY(peer.start(fd, server.sslCertificate(), server.sslPrivateKey(),
                               [&](AccessSettings&) { loadedRemoteSettings = true; return false; }));
            QVERIFY(peer.isLocal());
            request.nonce = peer.peerPort();
            QCOMPARE(peer.authorizeLocal(frontend, caller, request, desktop, configuredViewOnly),
                     DWORD(ERROR_RETRY));
        });
        client.connectToHostEncrypted(QStringLiteral("127.0.0.1"), server.serverPort());
        QTRY_VERIFY_WITH_TIMEOUT(peer.isEncrypted() && client.isEncrypted(), 5000);
        QCOMPARE(request.nonce, client.localPort());
        QCOMPARE(LocalDesktop::peerProcessId(peer), caller);
        QVERIFY(!peer.access.mayView());
        QVERIFY(!loadedRemoteSettings);

        const auto verify = [&] { return peer.authorizeLocal(frontend, caller, request, desktop, configuredViewOnly); };
        QCOMPARE(peer.authorizeLocal(frontend, caller + 1, request, desktop, configuredViewOnly),
                 DWORD(ERROR_ACCESS_DENIED));
        ++request.port;
        QCOMPARE(verify(), DWORD(ERROR_ACCESS_DENIED));
        --request.port;
        ++request.nonce;
        QCOMPARE(verify(), DWORD(ERROR_ACCESS_DENIED));
        --request.nonce;
        request.device[0] ^= 1;
        QCOMPARE(verify(), DWORD(ERROR_ACCESS_DENIED));
        // 来自正确前端的声明仍须匹配当前套接字实际证书。
        const QByteArray mismatch(reinterpret_cast<const char*>(request.device), 32);
        QVERIFY(!frontend.bind(caller, mismatch, desktop));
        LocalFrontend restarted(L"test_unattended.exe", approved);
        QVERIFY(restarted.bind(caller, mismatch, desktop));
        QCOMPARE(peer.authorizeLocal(restarted, caller, request, desktop, configuredViewOnly),
                 DWORD(ERROR_ACCESS_DENIED));
        request.device[0] ^= 1;
        QVERIFY(frontend.matches(caller, device, desktop));
        desktop.state = Console::Locked;
        QCOMPARE(verify(), DWORD(ERROR_ACCESS_DENIED));
        desktop.state = Console::Unlocked;
        ++desktop.logonTime;
        QCOMPARE(verify(), DWORD(ERROR_ACCESS_DENIED));
        --desktop.logonTime;
        QVERIFY(!authorized && !peer.access.mayView() && !client.bytesAvailable());
        QCOMPARE(verify(), DWORD(ERROR_SUCCESS));
        QCOMPARE(verify(), DWORD(ERROR_ACCESS_DENIED));
        QVERIFY(!authorized && !peer.access.mayView());
        VersionExchange hello;
        if (selfHello) hello.clientName = QString::fromLatin1(ProtocolConstants::SelfClientName);
        if (!compatible) ++hello.rdcp.version;
        hello.appVersion = QCoreApplication::applicationVersion();
        hello.viewOnly = viewOnly;
        hello.userInitiated = true;
        client.write(Protocol::createMessage(MessageType::VERSION_EXCHANGE, hello));
        if (!selfHello || !compatible) {
            QTRY_COMPARE_WITH_TIMEOUT(peer.state(), QAbstractSocket::UnconnectedState, 3000);
            QVERIFY(!authorized && !peer.access.mayView());
            return;
        }
        QTRY_VERIFY_WITH_TIMEOUT(authorized, 3000);
        QVERIFY(!peer.access.maySignIn());
        QVERIFY(!peer.nativeSignIn());
        QCOMPARE(peer.access.authentication, Authentication::LocalConsole);
        QCOMPARE(peer.access.mayControl(), !configuredViewOnly && !viewOnly);
        QVERIFY(peer.desktopAllowed(frontend, desktop, false));
        desktop.state = Console::Locked;
        QVERIFY(!peer.desktopAllowed(frontend, desktop, true));
        AutoLoginCoordinator login;
        QVERIFY(!login.begin(peer.access, 1, desktop, 2, Clock::now()));
        desktop.state = Console::Unlocked;
        ++desktop.session;
        QVERIFY(!peer.desktopAllowed(frontend, desktop, true));
        --desktop.session;
        desktop.sid = L"different-user";
        QVERIFY(!peer.desktopAllowed(frontend, desktop, true));
        client.write(Protocol::createMessage(MessageType::LOGIN_ENVELOPE, BaseMessage{}));
        QTest::qWait(80);
        QVERIFY(!submitted && !loadedRemoteSettings);
        client.abort();
        peer.abort();
    }

    void abortAndTimeout() {
        const Target locked{3, L"test", Console::Locked, 99};
        const auto now = Clock::now();
        AutoLoginCoordinator login;
        Access access{Authentication::CodeVerified, true, false, true, true};
        for (const auto& bad : {Access{}, Access{Authentication::Refused, true, true, false, true},
                 Access{Authentication::LocalConsole, true, true, false, true},
                 Access{Authentication::CodeVerified, false, true, false, true},
                 Access{Authentication::CodeVerified, true, true, false, false}})
            QVERIFY(!login.begin(bad, 1, locked, 2, now));
        QVERIFY(login.begin(access, 1, locked, 2, now));
        login.disconnect(1);
        QVERIFY(!login.consume(2, locked, now));
        QVERIFY(login.begin(access, 1, locked, 3, now));
        QVERIFY(!login.consume(3, locked, now + std::chrono::seconds(60)));
        login.reconcile(locked, now + std::chrono::seconds(60));
        QVERIFY(login.begin(access, 2, locked, 4, now));
        QVERIFY(login.consume(4, locked, now));
        auto timedOut = login;
        Target unlocked = locked;
        unlocked.state = Console::Unlocked;
        timedOut.reconcile(unlocked, now + std::chrono::seconds(60), unlocked.session);
        QCOMPARE(timedOut.phase(), Phase::Suspended);
        login.disconnect(2);
        login.fail(4);
        QCOMPARE(login.phase(), Phase::Suspended);
        QVERIFY(!login.begin(access, 3, locked, 5, now));
    }

    void desktopClient_data() {
        QTest::addColumn<bool>("readOnly");
        QTest::addColumn<bool>("badPin");
        QTest::addColumn<bool>("stalePin");
        QTest::newRow("full") << false << false << false;
        QTest::newRow("view") << true << false << false;
        QTest::newRow("bad-server-pin") << false << true << false;
        QTest::newRow("rotate-server-pin") << false << false << true;
    }
    void desktopClient() {
        QFETCH(bool, readOnly);
        QFETCH(bool, badPin);
        QFETCH(bool, stalePin);
        QVERIFY(!identityPath().isEmpty());
        QVERIFY(saveIdentity(clientIdentity.sslCertificate(), clientIdentity.sslPrivateKey()));
        const auto device = clientIdentity.sslCertificate().digest(QCryptographicHash::Sha256);
        TcpServer server;
        Peer peer(nullptr);
        ConnectionManager client;
        server.setIdentity(serverIdentity.sslCertificate(), serverIdentity.sslPrivateKey());
        QVERIFY(server.startServer(0, QHostAddress::LocalHost));
        const auto host = QStringLiteral("127.0.0.1");
        QFile pin(pinFile(host, server.serverPort()));
        QVERIFY(pin.open(QIODevice::WriteOnly));
        const auto expectedPin = server.sslCertificate().digest(QCryptographicHash::Sha256);
        const auto savedPin = badPin ? device.first(31) : (stalePin ? device : expectedPin);
        QCOMPARE(pin.write(savedPin), savedPin.size());
        pin.close();
        bool received = false, granted = false, failed = false;
        int clipboardEvents = 0;
        int readyReports = 0;
        int nativeReports = 0;
        int clipboardPackets = 0;
        int unexpectedRequests = 0;
        peer.onClipboard = [&](quint64 id, const QByteArray& packet) {
            QVERIFY(id != 0);
            MessageHeader header{};
            QByteArray payload;
            QCOMPARE(Protocol::parseMessage(packet, header, payload), packet.size());
            if (header.type == MessageType::CLIPBOARD_SUBSCRIBE) {
                QCOMPARE(payload, QByteArray(1, static_cast<char>(peer.subscription() != 0)));
                ++clipboardEvents;
            } else {
                QCOMPARE(header.type, MessageType::CLIPBOARD_DATA);
                QCOMPARE(id, peer.subscription());
                peer.notify(header.type, payload);
            }
        };
        peer.onAuthorized = [&] {
            granted = peer.access.maySignIn();
            peer.report(DesktopState::SigningIn);
        };
        connect(&server, &TcpServer::newClientConnection, &peer, [&](qintptr fd) {
            QVERIFY(peer.start(fd, server.sslCertificate(), server.sslPrivateKey(),
                [](AccessSettings& out) {
                    out.port = 5921;
                    out.mode = Mode::AccessCode;
                    copyField(out.appSecret.password, L"abcdefgh2345");
                    return true;
                }));
        });
        connect(&client, &ConnectionManager::messageReceived, &peer,
                [&](MessageType type, const QByteArray& payload) {
            if (type == MessageType::CLIPBOARD_DATA) ++clipboardPackets;
            if (type == MessageType::FILE_TRANSFER_INIT) ++unexpectedRequests;
            if (type != MessageType::DESKTOP_STATE) return;
            QCOMPARE(payload.size(), 2);
            if (payload.at(0) == static_cast<char>(DesktopState::Ready)) {
                ++readyReports;
                return;
            }
            if (payload.at(0) == static_cast<char>(DesktopState::NativeSignIn)) {
                ++nativeReports;
                return;
            }
            QCOMPARE(payload.at(0), static_cast<char>(DesktopState::SigningIn));
            QCOMPARE(payload.at(1), static_cast<char>(readOnly));
            received = true;
        });
        connect(&client, &ConnectionManager::errorOccurred, &peer, [&] { failed = true; });
        client.setAutoReconnect(false);
        client.setAccessCode(QStringLiteral("abcdefgh2345"));
        client.setViewOnly(readOnly);
        client.connectToHost(host, server.serverPort());
        QTRY_VERIFY_WITH_TIMEOUT(received || failed, 5000);
        QCOMPARE(received, !badPin);
        QCOMPARE(granted, !badPin);
        QCOMPARE(client.isAuthenticated(), !badPin);
        QVERIFY(pin.open(QIODevice::ReadOnly));
        QCOMPARE(pin.readAll(), badPin ? savedPin : expectedPin);
        pin.close();
        if (!badPin) QVERIFY(client.isUnattended());
        QCOMPARE(peer.access.mayControl(), !badPin && !readOnly);
        if (!badPin) {
            const ClipboardMessage text(QStringLiteral("test clipboard"));
            client.setClipboardEnabled(true);
            client.sendMessage(MessageType::CLIPBOARD_DATA, text);
            client.setClipboardEnabled(false);
            peer.report(DesktopState::Ready);
            QTRY_COMPARE_WITH_TIMEOUT(readyReports, 1, 2000);
            QCOMPARE(clipboardEvents, 0);
            QCOMPARE(clipboardPackets, 0);
            peer.notify(MessageType::CLIPBOARD_DATA, text.encode());
            peer.report(DesktopState::SigningIn);
            peer.report(DesktopState::Ready);
            QTRY_COMPARE_WITH_TIMEOUT(readyReports, 2, 2000);
            QCOMPARE(clipboardPackets, 0);
            client.setClipboardEnabled(true);
            if (readOnly) {
                client.sendMessage(MessageType::CLIPBOARD_DATA, text);
                peer.notify(MessageType::CLIPBOARD_DATA, text.encode());
                peer.report(DesktopState::SigningIn);
                peer.report(DesktopState::Ready);
                QTRY_COMPARE_WITH_TIMEOUT(readyReports, 3, 2000);
                QCOMPARE(clipboardEvents, 0);
                QCOMPARE(clipboardPackets, 0);
            } else {
                QTRY_COMPARE_WITH_TIMEOUT(clipboardEvents, 1, 2000);
                const auto original = peer.subscription();
                QVERIFY(original != 0);
                peer.notify(MessageType::FILE_TRANSFER_INIT, FileTransferInit{}.encode());
                client.sendMessage(MessageType::CLIPBOARD_DATA, text);
                QTRY_COMPARE_WITH_TIMEOUT(clipboardPackets, 1, 2000);
                QCOMPARE(unexpectedRequests, 0);
                client.setClipboardEnabled(false);
                QTRY_COMPARE_WITH_TIMEOUT(clipboardEvents, 2, 2000);
                QCOMPARE(peer.subscription(), 0);
                client.setClipboardEnabled(true);
                QTRY_COMPARE_WITH_TIMEOUT(clipboardEvents, 3, 2000);
                QVERIFY(peer.subscription() != original);
                peer.report(DesktopState::SigningIn);
                peer.notify(MessageType::CLIPBOARD_DATA, text.encode());
                peer.report(DesktopState::Ready);
                QTRY_COMPARE_WITH_TIMEOUT(clipboardEvents, 5, 2000);
                QCOMPARE(clipboardPackets, 1);
            }

            // 单独验证客户端主动拦截，避免仅因 Peer 丢包而误判为通过。
            QVERIFY(client.nativeSignIn());
            const auto previous = peer.subscription();
            const int readyBefore = readyReports;
            const int packetsBefore = clipboardPackets;
            peer.report(DesktopState::NativeSignIn);
            QCOMPARE(peer.subscription(), 0);
            QTRY_COMPARE_WITH_TIMEOUT(nativeReports, 1, 2000);
            struct EncodeProbe : BaseMessage {
                mutable int calls = 0;
                QByteArray encode() const override { ++calls; return {}; }
            } probe;
            for (auto type : {MessageType::KEYBOARD_EVENT, MessageType::MOUSE_EVENT,
                              MessageType::CLIPBOARD_DATA, MessageType::FILE_TRANSFER_INIT})
                client.sendMessage(type, probe);
            QCOMPARE(probe.calls, 0);
            peer.notify(MessageType::CLIPBOARD_DATA, text.encode());
            peer.report(DesktopState::Ready);
            QTRY_COMPARE_WITH_TIMEOUT(readyReports, readyBefore + 1, 2000);
            QCOMPARE(clipboardPackets, packetsBefore);
            if (readOnly) {
                QCOMPARE(clipboardEvents, 0);
                QCOMPARE(peer.subscription(), 0);
            } else {
                QTRY_COMPARE_WITH_TIMEOUT(clipboardEvents, 7, 2000);
                QVERIFY(peer.subscription() && peer.subscription() != previous);
            }
        }
        client.disconnectFromHost();
        peer.abort();
        server.stopServer(true);
    }

    void separateControllers() {
        // 不安装服务。以两个隔离的本地身份目录模拟不同控制端，使用真实 TLS + RDCP。
        const auto profile = [](const QString& value) { qApp->setProperty("testProfile", value); };
        const auto reset = qScopeGuard([profile] { profile({}); });
        LoginThrottle throttle;
        TcpServer server;
        server.setIdentity(serverIdentity.sslCertificate(), serverIdentity.sslPrivateKey());
        QVERIFY(server.startServer(0, QHostAddress::LocalHost));
        const auto host = QStringLiteral("127.0.0.1");
        const auto port = server.serverPort();
        const auto expected = server.sslCertificate().digest(QCryptographicHash::Sha256);
        const auto code = QStringLiteral("abcdefgh2345");
        int accepted = 0;
        connect(&server, &TcpServer::newClientConnection, &server, [&](qintptr fd) {
            auto* peer = new Peer(&server, &throttle);
            peer->onAuthorized = [&, peer] {
                QVERIFY(peer->peerCertificate().isNull());
                QVERIFY(peer->access.maySignIn());
                ++accepted;
            };
            connect(peer, &QSslSocket::disconnected, peer, &QObject::deleteLater);
            QVERIFY(peer->start(fd, server.sslCertificate(), server.sslPrivateKey(),
                [](AccessSettings& out) {
                    out.port = 5921;
                    out.mode = Mode::AccessCode;
                    copyField(out.appSecret.password, L"abcdefgh2345");
                    return true;
                }));
        });
        ConnectionManager first, second;
        first.setAutoReconnect(false);
        second.setAutoReconnect(false);
        profile("first");
        QVERIFY(!identityPath().isEmpty());
        QVERIFY(serverPin(host, port).isEmpty());
        first.setAccessCode(code);
        first.connectToHost(host, port);
        QTRY_VERIFY_WITH_TIMEOUT(first.isAuthenticated(), 5000);
        QVERIFY(first.isUnattended());
        QCOMPARE(serverPin(host, port), expected);
        const auto firstPin = pinFile(host, port);
        profile("second");
        QVERIFY(!identityPath().isEmpty());
        QVERIFY(firstPin != pinFile(host, port));
        QVERIFY(serverPin(host, port).isEmpty());
        bool rejected = false;
        connect(&second, &ConnectionManager::authenticationFailed, &second, [&](AuthResult reason) {
            rejected = reason == AuthResult::INVALID_CREDENTIALS;
        });
        second.setAccessCode(QStringLiteral("abcdefgh2346"));
        second.connectToHost(host, port);
        QTRY_VERIFY_WITH_TIMEOUT(rejected && !second.isConnected(), 5000);
        QVERIFY(!second.isAuthenticated());
        QVERIFY(serverPin(host, port).isEmpty());
        QVERIFY(first.isAuthenticated());
        second.setAccessCode(code);
        second.connectToHost(host, port);
        QTRY_VERIFY_WITH_TIMEOUT(second.isAuthenticated(), 5000);
        QVERIFY(second.isUnattended());
        QCOMPARE(serverPin(host, port), expected);
        QVERIFY(first.isAuthenticated());
        QCOMPARE(accepted, 2);
        profile("first");
        QCOMPARE(serverPin(host, port), expected);
        first.disconnectFromHost();
        QTRY_VERIFY_WITH_TIMEOUT(!first.isConnected(), 5000);
        first.connectToHost(host, port);
        QTRY_VERIFY_WITH_TIMEOUT(first.isAuthenticated(), 5000);
        QCOMPARE(accepted, 3);
        QVERIFY(second.isAuthenticated());
        first.disconnectFromHost();
        second.disconnectFromHost();
        server.stopServer(true);
    }

    void accessTls_data() {
        QTest::addColumn<bool>("viewOnly");
        QTest::addColumn<bool>("restricted");
        QTest::addColumn<QString>("scenario");
        QTest::newRow("control") << false << false << QStringLiteral("ok");
        QTest::newRow("view") << true << false << QStringLiteral("ok");
        QTest::newRow("forced-view") << false << true << QStringLiteral("ok");
        for (const auto* scenario : {"wrong-code", "wrong-digest", "reflection", "pending",
                                     "claim-self", "old-version", "auto-reconnect", "legacy-hello",
                                     "truncated-hello", "wrong-protocol", "missing-desktop",
                                     "other-release", "no-login", "no-native", "no-recovery",
                                     "cancel-before-auth", "no-sharing"})
            QTest::newRow(scenario) << false << false << QString::fromLatin1(scenario);
    }

    void accessTls() {
        QFETCH(bool, viewOnly);
        QFETCH(bool, restricted);
        QFETCH(QString, scenario);
        const bool pending = scenario == "pending";
        const bool claimSelf = scenario == "claim-self";
        const bool noLogin = scenario == "no-login";
        const bool noNative = scenario == "no-native";
        const bool cancelBeforeAuth = scenario == "cancel-before-auth";
        const bool noSharing = scenario == "no-sharing";
        Rdcp::Status expectedStatus = Rdcp::Status::Ok;
        if (scenario == "old-version") expectedStatus = Rdcp::Status::UnsafeVersion;
        if (scenario == "legacy-hello" || scenario == "truncated-hello") expectedStatus = Rdcp::Status::Malformed;
        if (scenario == "wrong-protocol") expectedStatus = Rdcp::Status::Incompatible;
        if (scenario == "missing-desktop") expectedStatus = Rdcp::Status::MissingCapability;
        const bool incompatible = expectedStatus != Rdcp::Status::Ok;
        const bool initiated = scenario != "auto-reconnect";
        const bool expectNative = initiated && !noLogin && !noNative;
        const bool preview = scenario == "ok";
        const bool wrong = scenario == "wrong-code" || scenario == "wrong-digest" || scenario == "reflection";
        AccessSettings record;
        record.port = 5921;
        record.viewOnly = restricted;
        record.mode = pending ? Mode::Pending : Mode::AccessCode;
        if (!pending) copyField(record.appSecret.password, L"abcdefgh2345");
        TcpServer server;
        Peer peer(nullptr);
        bool accepted = false, response = false, completed = false, version = false;
        QByteArray expectedProof;
        int inputs = 0;
        int cancellations = 0;
        int manualRequests = 0;
        const QByteArray challenge(32, 'x');
        const QByteArray frame("test-only sign-in frame");
        bool gotFrame = false, gotChallenge = false;
        peer.onAuthorized = [&] {
            QCOMPARE(peer.access.maySignIn(), initiated && !noLogin);
            QCOMPARE(peer.nativeSignIn(), expectNative);
            QCOMPARE(peer.mayRecover(), expectNative && !viewOnly && !restricted && scenario != "no-recovery");
            accepted = true;
            // 验证未协商的可选消息不会发往控制端，后续桌面状态仍应正常送达。
            if (preview || noLogin || noNative) peer.notify(MessageType::LOGIN_CHALLENGE, challenge);
            if (noSharing) peer.notify(MessageType::CLIPBOARD_DATA, ClipboardMessage(QStringLiteral("test")).encode());
            if (preview || !expectNative) {
                BaseMessage image;
                image.data = frame;
                peer.presentSignIn(Protocol::createMessage(MessageType::SCREEN_DATA, image));
            }
            if (!preview) peer.report(DesktopState::Ready);
        };
        peer.onCancel = [&](const QByteArray& token) {
            QVERIFY(accepted && preview && gotChallenge && gotFrame);
            QCOMPARE(token, challenge);
            QCOMPARE(inputs, 0);
            QCOMPARE(peer.subscription(), 0);
            ++cancellations;
        };
        peer.onRequest = [&](const QByteArray& token) {
            QVERIFY(accepted && preview && gotChallenge && gotFrame);
            QCOMPARE(token, challenge);
            QCOMPARE(cancellations, 1);
            ++manualRequests;
        };
        peer.onEnvelope = [](const QByteArray&) { QFAIL("Unexpected Windows login"); };
        peer.onClipboard = [](quint64, const QByteArray&) { QFAIL("Unexpected clipboard subscription"); };
        peer.onInput = [&](const QByteArray&) { ++inputs; };
        connect(&server, &TcpServer::newClientConnection, &peer, [&](qintptr fd) {
            QVERIFY(peer.start(fd, serverIdentity.sslCertificate(), serverIdentity.sslPrivateKey(),
                [&](AccessSettings& out) { out = record; return true; }));
        });
        server.setIdentity(serverIdentity.sslCertificate(), serverIdentity.sslPrivateKey());
        QVERIFY(server.startServer(0, QHostAddress::LocalHost));
        QSslSocket client;
        auto tls = client.sslConfiguration();
        tls.addCaCertificate(server.sslCertificate());
        tls.setPeerVerifyMode(QSslSocket::VerifyPeer);
        client.setSslConfiguration(tls);
        connect(&client, &QSslSocket::encrypted, &client, [&] {
            if (scenario == "legacy-hello") {
                // 4.x 实际格式：应用版本、两个空字符串和两个意图字节，不含 RDCP 协商字段。
                BaseMessage legacy;
                legacy.data = QByteArray::fromHex("05000000 342e302e30 00000000 00000000 00 01");
                client.write(Protocol::createMessage(MessageType::VERSION_EXCHANGE, legacy));
                return;
            }
            VersionExchange hello;
            if (claimSelf) hello.clientName = QString::fromLatin1(ProtocolConstants::SelfClientName);
            hello.appVersion = QCoreApplication::applicationVersion();
            if (scenario == "old-version") hello.appVersion = QStringLiteral("4.0.0");
            if (scenario == "other-release") hello.appVersion = QStringLiteral("5.2.3");
            if (scenario == "wrong-protocol") ++hello.rdcp.version;
            if (scenario == "missing-desktop") hello.rdcp.supported &= ~Rdcp::DesktopState;
            if (noLogin) hello.rdcp.supported &= ~Rdcp::WindowsLogin;
            if (noNative) hello.rdcp.supported &= ~Rdcp::NativeSignIn;
            if (scenario == "no-recovery") hello.rdcp.supported &= ~Rdcp::RdpRecovery;
            if (noSharing) hello.rdcp.supported &= ~Rdcp::Clipboard;
            hello.userInitiated = initiated;
            hello.viewOnly = viewOnly;
            BaseMessage request;
            request.data = hello.encode();
            if (scenario == "truncated-hello") request.data.chop(1);
            client.write(Protocol::createMessage(MessageType::VERSION_EXCHANGE, request));
        });
        QByteArray wire;
        connect(&client, &QSslSocket::readyRead, &client, [&] {
            wire.append(client.readAll());
            while (!wire.isEmpty()) {
                MessageHeader header;
                QByteArray payload;
                auto length = Protocol::parseMessage(wire, header, payload);
                if (length < 0) return;
                QVERIFY(length > 0);
                wire.remove(0, length);
                if (header.type == MessageType::VERSION_EXCHANGE_RESPONSE) {
                    VersionExchangeResponse hello;
                    QVERIFY(hello.decode(payload));
                    QCOMPARE(hello.appVersion, QCoreApplication::applicationVersion());
                    QVERIFY(hello.unattended);
                    QCOMPARE(hello.rdcp.version, Rdcp::Version);
                    QVERIFY(hello.rdcp.required & Rdcp::DesktopState);
                    QCOMPARE(hello.status, expectedStatus);
                    version = true;
                    if (incompatible || pending) {
                        QVERIFY(hello.saltHex.isEmpty());
                        QCOMPARE(hello.iterations, 0u);
                        QCOMPARE(hello.keyLength, 0u);
                        continue;
                    }
                    QCOMPARE(hello.iterations, quint32(AccessProof::Iterations));
                    QCOMPARE(hello.keyLength, quint32(AccessProof::Bytes));
                    if (cancelBeforeAuth) {
                        BaseMessage cancel;
                        cancel.data = challenge;
                        client.write(Protocol::createMessage(MessageType::LOGIN_CANCEL, cancel));
                        continue;
                    }
                    const auto salt = QByteArray::fromHex(hello.saltHex.toLatin1());
                    QCOMPARE(salt.size(), AccessProof::Bytes);
                    const auto key = QPasswordDigestor::deriveKeyPbkdf2(QCryptographicHash::Sha256,
                        scenario == "wrong-code" ? "abcdefgh2346" : "abcdefgh2345", salt,
                        AccessProof::Iterations, AccessProof::Bytes);
                    auto digest = client.peerCertificate().digest(QCryptographicHash::Sha256);
                    if (scenario == "wrong-digest") digest[0] ^= 1;
                    expectedProof = AccessProof::server(key, digest);
                    const auto proof = scenario == "reflection" ? expectedProof : AccessProof::client(key, digest);
                    AuthenticationRequest auth;
                    auth.passwordHash = QString::fromLatin1(proof.toHex());
                    client.write(Protocol::createMessage(MessageType::AUTHENTICATION_REQUEST, auth));
                } else if (header.type == MessageType::AUTHENTICATION_RESPONSE) {
                    AuthenticationResponse result;
                    QVERIFY(result.decode(payload));
                    QVERIFY(version && !incompatible);
                    const auto expected = pending ? AuthResult::ACCESS_DENIED
                        : wrong ? AuthResult::INVALID_CREDENTIALS : AuthResult::SUCCESS;
                    QCOMPARE(result.result, expected);
                    QCOMPARE(result.serverProof, pending || wrong ? QByteArray{} : expectedProof);
                    response = true;
                } else if (header.type == MessageType::LOGIN_CHALLENGE) {
                    QVERIFY(response && (preview || noNative) && !gotChallenge);
                    QCOMPARE(payload, challenge);
                    gotChallenge = true;
                } else if (header.type == MessageType::SCREEN_DATA) {
                    QVERIFY(preview && gotChallenge && !gotFrame);
                    QCOMPARE(payload, frame);
                    gotFrame = true;
                } else if (header.type == MessageType::DESKTOP_STATE) {
                    QCOMPARE(payload.size(), 2);
                    QCOMPARE(payload[1] != 0, viewOnly || restricted);
                    MouseEvent move;
                    move.eventType = MouseEventType::MOVE;
                    move.x = move.y = move.wheelDelta = 0;
                    BaseMessage cancel;
                    cancel.data = challenge;
                    if (payload.at(0) == static_cast<char>(DesktopState::NativeSignIn)) {
                        QVERIFY(preview && gotFrame);
                        // 即便本次连接允许控制普通桌面，在登录画面也不能转发输入、订阅或传输。
                        client.write(Protocol::createMessage(MessageType::MOUSE_EVENT, move));
                        KeyboardEvent key{};
                        key.eventType = KeyboardEventType::KEY_PRESS;
                        key.keyCode = Qt::Key_Escape;
                        client.write(Protocol::createMessage(MessageType::KEYBOARD_EVENT, key));
                        BaseMessage subscribe;
                        subscribe.data = QByteArray(1, char(1));
                        client.write(Protocol::createMessage(MessageType::CLIPBOARD_SUBSCRIBE, subscribe));
                        client.write(Protocol::createMessage(MessageType::CLIPBOARD_DATA,
                                                             ClipboardMessage(QStringLiteral("test"))));
                        client.write(Protocol::createMessage(MessageType::FILE_TRANSFER_INIT, FileTransferInit{}));
                        BaseMessage malformed;
                        malformed.data = challenge.left(31);
                        client.write(Protocol::createMessage(MessageType::LOGIN_CANCEL, malformed));
                        // 最后发送合法取消，收到回调时前面的数据包必须都已被处理。
                        client.write(Protocol::createMessage(MessageType::LOGIN_CANCEL, cancel));
                        client.write(Protocol::createMessage(MessageType::LOGIN_REQUEST, malformed));
                        client.write(Protocol::createMessage(MessageType::LOGIN_REQUEST, cancel));
                        continue;
                    }
                    QCOMPARE(payload.at(0), static_cast<char>(DesktopState::Ready));
                    QCOMPARE(gotChallenge, preview || noNative);
                    // 故意请求未协商的功能，必须忽略，后续正常输入仍可用。
                    if (!expectNative) {
                        client.write(Protocol::createMessage(MessageType::LOGIN_CANCEL, cancel));
                        client.write(Protocol::createMessage(MessageType::LOGIN_REQUEST, cancel));
                    }
                    if (noLogin) client.write(Protocol::createMessage(MessageType::LOGIN_ENVELOPE, BaseMessage{}));
                    if (noSharing) {
                        BaseMessage subscribe;
                        subscribe.data = QByteArray(1, char(1));
                        client.write(Protocol::createMessage(MessageType::CLIPBOARD_SUBSCRIBE, subscribe));
                    }
                    client.write(Protocol::createMessage(MessageType::MOUSE_EVENT, move));
                    completed = true;
                } else {
                    QFAIL("Unexpected message from unattended service");
                }
            }
        });
        client.connectToHostEncrypted("127.0.0.1", server.serverPort());
        if (claimSelf || incompatible || cancelBeforeAuth) {
            QTRY_VERIFY_WITH_TIMEOUT(client.state() == QAbstractSocket::UnconnectedState, 5000);
            QVERIFY(!accepted && !response);
            QCOMPARE(version, incompatible || cancelBeforeAuth);
        } else {
            QTRY_VERIFY_WITH_TIMEOUT(response, 5000);
            QCOMPARE(accepted, !wrong && !pending);
            if (accepted) {
                if (preview) {
                    QTRY_COMPARE_WITH_TIMEOUT(manualRequests, 1, 3000);
                    QCOMPARE(cancellations, 1);
                    QCOMPARE(inputs, 0);
                    QVERIFY(!completed);
                    peer.report(DesktopState::Ready);
                }
                QTRY_VERIFY_WITH_TIMEOUT(completed, 5000);
                const Target desktop{3, L"test", Console::Unlocked, 123};
                LocalFrontend frontend;
                QVERIFY(!peer.desktopAllowed(frontend, desktop, false));
                QVERIFY(peer.desktopAllowed(frontend, desktop, true));
                if (viewOnly || restricted) {
                    QTest::qWait(80);
                    QCOMPARE(inputs, 0);
                } else QTRY_COMPARE_WITH_TIMEOUT(inputs, 1, 3000);
            }
        }
        QCOMPARE(cancellations, preview ? 1 : 0);
        client.abort();
        peer.abort();
        server.stopServer(true);
    }
};

QTEST_GUILESS_MAIN(UnattendedTest)
#include "test_unattended.moc"
