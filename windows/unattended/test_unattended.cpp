#include <bit>
#include <functional>

#include <QtCore/QLibrary>

#include <QtCore/QTemporaryDir>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QNetworkProxy>
#include <QtNetwork/QSslSocket>
#include <QtTest/QTest>

#include "client/network/ConnectionManager.h"
#include "common/platform/DeviceIdentity.h"
#include "server/service/TcpServer.h"
#include "Peer.h"
#include "LoginEnvelope.h"
#include "Console.h"

#include <credentialprovider.h>

QString Unattended::identityPath() {
    static QTemporaryDir location;
    if (!location.isValid()) return {};
    return location.filePath("identity.bin");
}

using namespace Unattended;
using Clock = AutoLoginCoordinator::Clock;
using Phase = AutoLoginCoordinator::Phase;

class UnattendedTest : public QObject {
    Q_OBJECT
    TcpServer serverIdentity;
    TcpServer clientIdentity;
private slots:
    void initTestCase() {
        QCoreApplication::setApplicationVersion(QStringLiteral("4.0.0"));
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
        QCOMPARE(receipt.complete(ok, peer), CredentialAction::Keep);
        receipt.begin(token, peer, true, false);
        QCOMPARE(receipt.complete(denied, peer), CredentialAction::Forget);
        receipt.begin(token, peer, false, true);
        QCOMPARE(receipt.complete(denied, peer), CredentialAction::Keep);
    }

    void disposableLoginEnvelope() {
        LoginFields input, output;
        wcscpy_s(input.user, L"test-only");
        wcscpy_s(input.secret.password, L"synthetic");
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
        const Access access{Authentication::ExplicitPasswordless, true, true, false, true, true};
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
        for (int i = 0; i < 3; ++i) {
            Handle client(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
            QVERIFY(client);
            QTRY_VERIFY_WITH_TIMEOUT(server.ready(), 1000);
            Request a, b;
            a.command = Command::Query;
            a.nonce = 100 + i;
            QVERIFY(transfer(client.value, true, &a, sizeof(a), 500));
            QVERIFY(transfer(server.handle.value, false, &b, sizeof(b), 500));
            QCOMPARE(a.command, b.command);
            Reply x, y;
            x.nonce = b.nonce;
            QVERIFY(transfer(server.handle.value, true, &x, sizeof(x), 500));
            QVERIFY(transfer(client.value, false, &y, sizeof(y), 500));
            QCOMPARE(y.nonce, a.nonce);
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
        for (auto usage : {CPUS_LOGON, CPUS_UNLOCK_WORKSTATION}) {
            QCOMPARE(provider->SetUsageScenario(usage, 0), S_OK);
            DWORD count{}, selected{};
            BOOL automatic = TRUE;
            QCOMPARE(provider->GetCredentialCount(&count, &selected, &automatic), S_OK);
            QCOMPARE(count, 0UL);
            QCOMPARE(selected, DWORD(CREDENTIAL_PROVIDER_NO_DEFAULT));
            QVERIFY(!automatic);
        }
        provider->Release();
        QCOMPARE(unload(), S_OK);
        QVERIFY(library.unload());
    }

    void policy() {
        const Target locked{3, L"test", Console::Locked, 99};
        const auto now = Clock::now();
        for (auto auth : {Authentication::ExplicitPasswordless, Authentication::PasswordVerified}) {
            for (bool readOnly : {false, true}) {
                const Access access{auth, true, true, true, readOnly, true};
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

    void abortAndTimeout() {
        const Target locked{3, L"test", Console::Locked, 99};
        const auto now = Clock::now();
        AutoLoginCoordinator login;
        Access access{Authentication::ExplicitPasswordless, true, true, false, true, true};
        for (const auto& bad : {Access{}, Access{Authentication::Refused, true, true, true, false, true},
                 Access{Authentication::ExplicitPasswordless, false, true, true, false, true},
                 Access{Authentication::PasswordVerified, true, false, true, false, true},
                 Access{Authentication::PasswordVerified, true, true, true, false, false}})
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

    void firstConnectionApproval_data() {
        QTest::addColumn<bool>("clientFirst");
        QTest::newRow("controller-first") << true;
        QTest::newRow("host-first") << false;
    }
    void firstConnectionApproval() {
        QFETCH(bool, clientFirst);
        QVERIFY(saveIdentity(clientIdentity.sslCertificate(), clientIdentity.sslPrivateKey()));
        TcpServer server;
        server.setIdentity(serverIdentity.sslCertificate(), serverIdentity.sslPrivateKey());
        QVERIFY(server.startServer(0, QHostAddress::LocalHost));
        const auto host = QStringLiteral("127.0.0.1");
        const auto port = server.serverPort();
        QFile::remove(pinFile(host, port));
        Peer peer(nullptr);
        ConnectionManager client;
        LoginEnvelope envelope;
        AccessSettings record;
        record.port = port;
        record.mode = Mode::Passwordless;
        const auto device = clientIdentity.sslCertificate().digest(QCryptographicHash::Sha256);
        const auto expected = server.sslCertificate().digest(QCryptographicHash::Sha256);
        bool prompted = false, approved = false, verified = false, success = false;
        QByteArray challenge;
        peer.onPair = [&](const QByteArray& digest) {
            prompted = digest == device;
            return prompted;
        };
        peer.onAuthorized = [&] {
            QVERIFY(peer.access.maySignIn());
            QVERIFY(!peer.access.mayControl());
            challenge = envelope.issue();
            peer.notify(MessageType::LOGIN_CHALLENGE, challenge);
        };
        peer.onEnvelope = [&](const QByteArray& data) {
            LoginFields fields;
            QVERIFY(envelope.openOnce(data, fields));
            QVERIFY(!wcscmp(fields.user, L"test-user"));
            QVERIFY(!wcscmp(fields.secret.password, L"dummy"));
            verified = true;
            peer.notify(MessageType::LOGIN_RESULT, challenge + char(1));
        };
        connect(&server, &TcpServer::newClientConnection, &peer, [&](qintptr fd) {
            QVERIFY(peer.start(fd, server.sslCertificate(), server.sslPrivateKey(),
                               QByteArray(32, 0), [](AccessSettings&) { return false; }));
        });
        connect(&client, &ConnectionManager::loginMessage, &peer, [&](MessageType type, const QByteArray& data) {
            if (type == MessageType::DEVICE_APPROVAL && data == QByteArray(1, 0)) {
                QVERIFY(prompted);
                QVERIFY(!client.isAuthenticated());
                QVERIFY(!client.isPaired());
                QCOMPARE(pairingCode(client.deviceDigest(), client.peerDigest()), pairingCode(device, expected));
                QVERIFY(!client.trustPeer(device));
                if (clientFirst) {
                    QVERIFY(client.trustPeer(expected));
                    QCOMPARE(serverPin(host, port), expected);
                }
                memcpy(record.device, device.constData(), 32);
                QVERIFY(peer.authorize(record));
            } else if (type == MessageType::DEVICE_APPROVAL && data == QByteArray(1, 1)) {
                approved = true;
                if (!clientFirst) {
                    QVERIFY(!client.isAuthenticated() && !peer.access.mayView());
                    QVERIFY(client.trustPeer(expected));
                    QCOMPARE(serverPin(host, port), expected);
                }
            } else if (type == MessageType::LOGIN_CHALLENGE) {
                QVERIFY(approved && client.isPaired() && client.isAuthenticated());
                LoginFields fields;
                wcscpy_s(fields.user, L"test-user");
                wcscpy_s(fields.secret.password, L"dummy");
                BaseMessage message;
                message.data = LoginEnvelope::seal(data, fields);
                client.sendMessage(MessageType::LOGIN_ENVELOPE, message);
            } else if (type == MessageType::LOGIN_RESULT) {
                QCOMPARE(data, challenge + char(1));
                success = verified;
            }
        });
        client.setAutoReconnect(false);
        client.setViewOnly(true);
        client.connectToHost(host, port);
        QTRY_VERIFY_WITH_TIMEOUT(success, 5000);
        client.disconnectFromHost();
        peer.abort();
        server.stopServer(true);
    }

    void desktopClient_data() {
        QTest::addColumn<bool>("passwordless");
        QTest::addColumn<bool>("readOnly");
        QTest::addColumn<bool>("badPin");
        QTest::newRow("full") << false << false << false;
        QTest::newRow("view") << false << true << false;
        QTest::newRow("passwordless-full") << true << false << false;
        QTest::newRow("passwordless-view") << true << true << false;
        QTest::newRow("bad-server-pin") << true << false << true;
    }
    void desktopClient() {
        QFETCH(bool, passwordless);
        QFETCH(bool, readOnly);
        QFETCH(bool, badPin);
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
        QCOMPARE(pin.write(badPin ? device : server.sslCertificate().digest(QCryptographicHash::Sha256)), 32);
        pin.close();
        bool received = false, granted = false, failed = false;
        peer.onAuthorized = [&] {
            granted = peer.access.maySignIn();
            peer.report(DesktopState::SigningIn);
        };
        connect(&server, &TcpServer::newClientConnection, &peer, [&](qintptr fd) {
            QVERIFY(peer.start(fd, server.sslCertificate(), server.sslPrivateKey(), device,
                [&](AccessSettings& out) {
                    memcpy(out.device, device.constData(), 32);
                    out.port = 5921;
                    out.mode = passwordless ? Mode::Passwordless : Mode::Password;
                    if (!passwordless) {
                        wcscpy_s(out.appUser, L"alice");
                        wcscpy_s(out.appSecret.password, L"dummy");
                    }
                    return true;
                }));
        });
        connect(&client, &ConnectionManager::messageReceived, &peer,
                [&](MessageType type, const QByteArray& payload) {
            if (type != MessageType::DESKTOP_STATE) return;
            QCOMPARE(payload.size(), 2);
            QCOMPARE(payload.at(0), static_cast<char>(DesktopState::SigningIn));
            QCOMPARE(payload.at(1), static_cast<char>(readOnly));
            received = true;
        });
        connect(&client, &ConnectionManager::errorOccurred, &peer, [&] { failed = true; });
        client.setAutoReconnect(false);
        if (!passwordless) client.setCredentials("alice", "dummy");
        client.setViewOnly(readOnly);
        client.connectToHost(host, server.serverPort());
        QTRY_VERIFY_WITH_TIMEOUT(received || failed, 5000);
        QCOMPARE(received, !badPin);
        QCOMPARE(granted, !badPin);
        QCOMPARE(client.isAuthenticated(), !badPin);
        QCOMPARE(peer.access.mayControl(), !badPin && !readOnly);
        client.disconnectFromHost();
        peer.abort();
        server.stopServer(true);
    }

    void pairedTls_data() {
        QTest::addColumn<bool>("noPassword");
        QTest::addColumn<bool>("viewOnly");
        QTest::addColumn<bool>("paired");
        QTest::addColumn<bool>("wrong");
        QTest::addColumn<bool>("restricted");
        QTest::newRow("password-control") << false << false << true << false << false;
        QTest::newRow("password-view") << false << true << true << false << false;
        QTest::newRow("passwordless-control") << true << false << true << false << false;
        QTest::newRow("passwordless-view") << true << true << true << false << false;
        QTest::newRow("unpaired") << true << false << false << false << false;
        QTest::newRow("wrong-password") << false << false << true << true << false;
        QTest::newRow("forced-view") << true << false << true << false << true;
    }

    void pairedTls() {
        QFETCH(bool, noPassword);
        QFETCH(bool, viewOnly);
        QFETCH(bool, paired);
        QFETCH(bool, wrong);
        QFETCH(bool, restricted);
        AccessSettings record;
        record.port = 5921;
        record.viewOnly = restricted;
        record.mode = noPassword ? Mode::Passwordless : Mode::Password;
        if (!noPassword) {
            wcscpy_s(record.appUser, L"alice");
            wcscpy_s(record.appSecret.password, L"test-only");
        }
        const auto pin = clientIdentity.sslCertificate().digest(QCryptographicHash::Sha256);
        QCOMPARE(pin.size(), 32);
        if (paired) memcpy(record.device, pin.constData(), 32);
        TcpServer server;
        Peer peer(nullptr);
        bool accepted = false, response = false, completed = false;
        int inputs = 0;
        peer.onAuthorized = [&] {
            accepted = peer.access.maySignIn();
            peer.report(DesktopState::Ready);
        };
        peer.onInput = [&](const QByteArray&) { ++inputs; };
        connect(&server, &TcpServer::newClientConnection, &peer, [&](qintptr fd) {
            QVERIFY(peer.start(fd, serverIdentity.sslCertificate(), serverIdentity.sslPrivateKey(),
                QByteArray(reinterpret_cast<const char*>(record.device), 32),
                [&](AccessSettings& out) { out = record; return true; }));
        });
        server.setIdentity(serverIdentity.sslCertificate(), serverIdentity.sslPrivateKey());
        QVERIFY(server.startServer(0, QHostAddress::LocalHost));
        QSslSocket client;
        client.setPeerVerifyMode(QSslSocket::VerifyNone);
        client.setLocalCertificate(clientIdentity.sslCertificate());
        client.setPrivateKey(clientIdentity.sslPrivateKey());
        connect(&client, &QSslSocket::encrypted, &client, [&] {
            VersionExchange hello;
            hello.appVersion = QCoreApplication::applicationVersion();
            hello.userInitiated = true;
            hello.viewOnly = viewOnly;
            client.write(Protocol::createMessage(MessageType::VERSION_EXCHANGE, hello));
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
                if (header.type == MessageType::DEVICE_APPROVAL) {
                    QCOMPARE(payload, QByteArray(1, char(1)));
                    BaseMessage ack;
                    ack.data = QByteArray(1, char(2));
                    client.write(Protocol::createMessage(MessageType::DEVICE_APPROVAL, ack));
                } else if (header.type == MessageType::VERSION_EXCHANGE_RESPONSE && !noPassword) {
                    VersionExchangeResponse hello;
                    QVERIFY(hello.decode(payload));
                    AuthenticationRequest auth;
                    auth.username = QStringLiteral("alice");
                    auth.passwordHash = QString::fromLatin1(QPasswordDigestor::deriveKeyPbkdf2(
                        QCryptographicHash::Sha256, wrong ? "wrong" : "test-onlyalice",
                        QByteArray::fromHex(hello.saltHex.toLatin1()), 100000, 32).toHex());
                    client.write(Protocol::createMessage(MessageType::AUTHENTICATION_REQUEST, auth));
                } else if (header.type == MessageType::AUTHENTICATION_RESPONSE) {
                    AuthenticationResponse result;
                    QVERIFY(result.decode(payload));
                    QCOMPARE(result.result, wrong ? AuthResult::INVALID_CREDENTIALS : AuthResult::SUCCESS);
                    response = true;
                } else if (header.type == MessageType::DESKTOP_STATE) {
                    QCOMPARE(payload.size(), 2);
                    QCOMPARE(payload[1] != 0, viewOnly || restricted);
                    MouseEvent move;
                    move.eventType = MouseEventType::MOVE;
                    move.x = move.y = move.wheelDelta = 0;
                    client.write(Protocol::createMessage(MessageType::MOUSE_EVENT, move));
                    completed = true;
                }
            }
        });
        client.connectToHostEncrypted("127.0.0.1", server.serverPort());
        if (!paired) {
            QTRY_VERIFY_WITH_TIMEOUT(client.state() == QAbstractSocket::UnconnectedState, 5000);
            QVERIFY(!accepted && !response);
        } else {
            QTRY_VERIFY_WITH_TIMEOUT(response, 5000);
            QCOMPARE(accepted, !wrong);
            if (!wrong) {
                QTRY_VERIFY_WITH_TIMEOUT(completed, 5000);
                if (viewOnly || restricted) {
                    QTest::qWait(80);
                    QCOMPARE(inputs, 0);
                } else QTRY_COMPARE_WITH_TIMEOUT(inputs, 1, 3000);
            }
        }
        client.abort();
        peer.abort();
        server.stopServer(true);
    }
};

QTEST_GUILESS_MAIN(UnattendedTest)
#include "test_unattended.moc"
