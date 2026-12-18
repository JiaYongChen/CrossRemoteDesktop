#include <optional>

#include <QtTest>
#include <QtCore/QCryptographicHash>
#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QLockFile>
#include <QtCore/QScopeGuard>
#include <QtCore/QTemporaryDir>
#include <QtCore/QTimer>
#include <QtNetwork/QSslCertificate>
#include <QtNetwork/QSslSocket>
#include <QtNetwork/QTcpServer>
#include <QSignalSpy>

#include <openssl/evp.h>
#include <openssl/x509.h>

#include "client/network/ConnectionManager.h"
#include "client/network/ServerTrustStore.h"
#include "common/config/ProtocolConstants.h"
#include "common/config/SettingsManager.h"
#include "common/crypto/AccessKey.h"
#include "common/error/RdError.h"
#include "common/network/AccessProof.h"
#include "common/network/Protocol.h"
#include "server/service/TcpServer.h"
#if defined(Q_OS_WIN) && defined(UD_TEST_IDENTITY)
#include "common/platform/DeviceIdentity.h"
#include "client/network/LocalServiceClient.h"

// 管道替身只替代 Windows SCM 和命名管道。TLS、环回四元组、证书和协议均走生产实现。
namespace LocalServiceClient {
// Qt 的 TLS 后端必须在 QCoreApplication 创建之后初始化。
static QByteArray expectedDer;
static quint16 expectedPort = 0;
static bool sessionAllowed = false;
static bool knownProcess = false;

bool isService(DWORD pid) {
    return knownProcess && pid == GetCurrentProcessId();
}

QSslCertificate certificate(quint16 port, const QByteArray& expectedDigest) {
    if (port != expectedPort || expectedDigest != QCryptographicHash::hash(expectedDer, QCryptographicHash::Sha256))
        return QSslCertificate();
    return QSslCertificate(expectedDer, QSsl::Der);
}

bool authorize(quint16 port, quint16 clientPort, const QByteArray& device, const QByteArray& server) {
    return sessionAllowed && port == expectedPort && clientPort != 0 && device.size() == 32
        && server == QCryptographicHash::hash(expectedDer, QCryptographicHash::Sha256);
}
}


QString Unattended::identityPath() {
    static QTemporaryDir location;
    return location.isValid() ? location.filePath("identity.bin") : QString{};
}
#endif

namespace {
/// 预置空 JSON，覆盖已有配置文件的解析路径。
void seedEmptyConfig(const QString& path) {
    QFile f(path);
    f.open(QIODevice::WriteOnly);
    f.write("{}");
}
} // namespace

// 真实环回 TLS 与 RDCP 消息，验证首连、已保存证书、换证时的双向证明与失败处理。
class TofuHandshakeTest : public QObject {
    Q_OBJECT
private slots:
    void initTestCase();
    void tlsAloneCannotEstablishTrust();
    void changedCertificateWithoutCode();
    void certificateRotation_data();
    void certificateRotation();
    void versionMismatchResponseEmitsSignal_data();
    void versionMismatchResponseEmitsSignal();
    void compatibleVersion_data();
    void compatibleVersion();
    void authenticationRejectedEmitsSignal_data();
    void authenticationRejectedEmitsSignal();
    void missingServerProofRefused();
#if defined(Q_OS_WIN) && defined(UD_TEST_IDENTITY)
    void consolePreviewStates_data();
    void consolePreviewStates();
    void localServiceIdentity_data();
    void localServiceIdentity();
#endif
private:
    QList<QSslSocket*> m_serverSockets;   // 保活已握手的服务端 socket

    /// 服务端脚手架：TLS 服务器端握手（VerifyNone + 注入持久证书）。
    /// replyFrame 非空时，TLS 完成后延迟 200ms 回送该帧（模拟服务端协议响应）
    void startTlsServer(TcpServer& server, quint16 port, const QByteArray& replyFrame = {});
};

void TofuHandshakeTest::initTestCase() {
#if defined(Q_OS_WIN) && defined(UD_TEST_IDENTITY)
    QVERIFY(!Unattended::identityPath().isEmpty());
    // 每个测试进程只初始化一次隔离身份，所有自连场景使用同一设备证书。
    TcpServer device;
    QVERIFY(device.generateSelfSignedCertificate());
    QVERIFY(Unattended::saveIdentity(device.sslCertificate(), device.sslPrivateKey()));
#endif
    QCoreApplication::setApplicationVersion(QStringLiteral("5.0.0"));
    qRegisterMetaType<RdError>("RdError");
    qRegisterMetaType<MessageType>("MessageType");
    qRegisterMetaType<AuthResult>("AuthResult");
}

void TofuHandshakeTest::startTlsServer(TcpServer& server, quint16 port, const QByteArray& replyFrame) {
    connect(&server, &TcpServer::newClientConnection, this, [this, &server, replyFrame](qintptr desc) {
        auto* sock = new QSslSocket(this);
        m_serverSockets.append(sock);
        sock->setSocketDescriptor(desc);
        sock->setLocalCertificate(server.sslCertificate());
        sock->setPrivateKey(server.sslPrivateKey());
        sock->setPeerVerifyMode(QSslSocket::VerifyNone);
        connect(sock, QOverload<const QList<QSslError>&>::of(&QSslSocket::sslErrors),
                sock, [sock](const QList<QSslError>&) { sock->ignoreSslErrors(); });
        if ( !replyFrame.isEmpty() ) {
            // 加密完成后延迟回送伪造响应（客户端 onTcpConnected 即发版本交换请求，
            // 单向帧无需请求-响应配对，延迟保证帧落在 TLS 完成后）
            connect(sock, &QSslSocket::encrypted, sock, [sock, replyFrame]() {
                QTimer::singleShot(200, sock, [sock, replyFrame]() {
                    if ( sock->isEncrypted() ) {
                        sock->write(replyFrame);
                    }
                });
            });
        }
        sock->startServerEncryption();
    });
    QVERIFY(server.startServer(port, QHostAddress::LocalHost));
}

void TofuHandshakeTest::tlsAloneCannotEstablishTrust() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // ── 服务端：持久证书 + 监听 ──
    seedEmptyConfig(dir.filePath("server.json"));
    SettingsManager serverCfg(dir.filePath("server.json"));
    serverCfg.load();
    TcpServer server(nullptr, &serverCfg);
    startTlsServer(server, 0);
    const quint16 port = server.serverPort();
    const QSslCertificate serverCert = server.sslCertificate();
    QVERIFY(!serverCert.isNull());

    // ── 客户端：独立信任库 ──
    seedEmptyConfig(dir.filePath("client.json"));
    SettingsManager clientCfg(dir.filePath("client.json"));
    clientCfg.load();
    const QString endpoint = ServerTrustStore::endpointFor("127.0.0.1", port);

    // 首连：TLS 管道就绪并不代表认证成功。
    {
        ConnectionManager cm(nullptr, &clientCfg);
        QSignalSpy connectedSpy(&cm, &ConnectionManager::connected);
        cm.connectToHost("127.0.0.1", port);
        QTRY_VERIFY_WITH_TIMEOUT(connectedSpy.count() > 0, 5000);

        // TLS 握手完成还不足以记录身份，必须先有识别码双向证明。
        ServerTrustStore store(clientCfg);
        QVERIFY(!store.storedCertificate(endpoint).has_value());
        QVERIFY(!cm.isAuthenticated());
        cm.disconnectFromHost();
        QTest::qWait(200);
    }

    // 有受信记录的重连也需要重新完成双向证明。
    {
        ServerTrustStore store(clientCfg);
        QVERIFY(store.replaceVerified(endpoint, std::nullopt, serverCert));
        ConnectionManager cm(nullptr, &clientCfg);
        QSignalSpy connectedSpy(&cm, &ConnectionManager::connected);
        cm.connectToHost("127.0.0.1", port);
        QTRY_VERIFY_WITH_TIMEOUT(connectedSpy.count() > 0, 5000);
        QVERIFY(!cm.isAuthenticated());
        QCOMPARE(clientCfg.value("trusted_certs").toJsonObject().size(), 1);   // 未新增条目
        cm.disconnectFromHost();
        QTest::qWait(200);
    }

    server.stopServer(true);
    qDeleteAll(m_serverSockets);
    m_serverSockets.clear();
}

void TofuHandshakeTest::changedCertificateWithoutCode() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // 探测空闲端口：信任记录以 endpoint（含端口）为键，变更检测必须同端口换证书
    QTcpServer probe;
    QVERIFY(probe.listen(QHostAddress::LocalHost, 0));
    const quint16 port = probe.serverPort();
    probe.close();

    // ── 服务端 A：客户端信任其证书 ──
    seedEmptyConfig(dir.filePath("serverA.json"));
    SettingsManager serverACfg(dir.filePath("serverA.json"));
    serverACfg.load();
    TcpServer serverA(nullptr, &serverACfg);
    startTlsServer(serverA, port);
    const QSslCertificate certA = serverA.sslCertificate();

    seedEmptyConfig(dir.filePath("client.json"));
    SettingsManager clientCfg(dir.filePath("client.json"));
    clientCfg.load();
    const QString endpoint = ServerTrustStore::endpointFor("127.0.0.1", port);
    ServerTrustStore store(clientCfg);
    QVERIFY(store.replaceVerified(endpoint, std::nullopt, certA));

    serverA.stopServer(true);

    // ── 服务端 B：新配置 → 新证书（MITM / 服务端重装场景）──
    seedEmptyConfig(dir.filePath("serverB.json"));
    SettingsManager serverBCfg(dir.filePath("serverB.json"));
    serverBCfg.load();
    TcpServer serverB(nullptr, &serverBCfg);
    VersionExchangeResponse version;
    version.appVersion = QCoreApplication::applicationVersion();
    version.saltHex = QString(64, 'a');
    version.iterations = AccessProof::Iterations;
    version.keyLength = AccessProof::Bytes;
    startTlsServer(serverB, port, Protocol::createMessage(MessageType::VERSION_EXCHANGE_RESPONSE, version));
    QVERIFY(serverB.sslCertificate().digest(QCryptographicHash::Sha256)
            != certA.digest(QCryptographicHash::Sha256));

    // 新证书本身合法，先建立加密通道。缺少识别码时在应用认证阶段停止。
    ConnectionManager cm(nullptr, &clientCfg);
    QSignalSpy errors(&cm, &ConnectionManager::errorOccurred);
    QSignalSpy connected(&cm, &ConnectionManager::connected);
    QSignalSpy rejected(&cm, &ConnectionManager::authenticationFailed);
    cm.connectToHost("127.0.0.1", port);
    QTRY_COMPARE_WITH_TIMEOUT(rejected.size(), 1, 5000);
    QCOMPARE(connected.size(), 1);
    QVERIFY(errors.isEmpty());
    QCOMPARE(rejected.first().first().value<AuthResult>(), AuthResult::INVALID_CREDENTIALS);
    QVERIFY(!cm.isAuthenticated());
    QTRY_VERIFY_WITH_TIMEOUT(!cm.isConnected(), 3000);

    // 拒绝不得覆盖信任：信任库仍保留旧证书
    const auto stored = store.storedCertificate(endpoint);
    QVERIFY(stored.has_value());
    QCOMPARE(QString::fromLatin1(stored->toPem()), QString::fromLatin1(certA.toPem()));

    cm.disconnectFromHost();
    QTest::qWait(200);
    serverB.stopServer(true);
    qDeleteAll(m_serverSockets);
    m_serverSockets.clear();
}

void TofuHandshakeTest::certificateRotation_data() {
    QTest::addColumn<QString>("scenario");
    QTest::addColumn<bool>("success");
    QTest::addColumn<QSslCertificate>("oldCert");
    TcpServer previous;
    QVERIFY(previous.generateSelfSignedCertificate());
    const auto add = [&](const char* scenario, bool success) {
        QTest::newRow(scenario) << QString::fromLatin1(scenario) << success << previous.sslCertificate();
    };
    add("desktop", true);
    add("desktop-to-service", true);
    add("service", true);
    add("wrong-code", false);
    add("missing-proof", false);
    add("wrong-proof", false);
    add("old-certificate-proof", false);
    add("trust-removed", false);
    add("settings-write-failure", false);
    add("expired", false);
    add("not-yet-valid", false);
#if defined(Q_OS_WIN) && defined(UD_TEST_IDENTITY)
    add("pin-only", true);
    add("service-to-desktop", true);
    add("pin-removed", false);
    add("pin-conflict", false);
    add("pin-damaged", false);
    add("pin-write-failure", false);
#endif
}

void TofuHandshakeTest::certificateRotation() {
    QFETCH(QString, scenario);
    QFETCH(bool, success);
    QFETCH(QSslCertificate, oldCert);
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const auto path = dir.filePath("client.json");
    seedEmptyConfig(path);
    SettingsManager settings(path);
    QVERIFY(settings.load());
    TcpServer server;
    const bool expired = scenario == "expired";
    const bool invalidDates = expired || scenario == "not-yet-valid";
    if (invalidDates) {
        // 保留测试证书的密钥和 SAN，仅修改有效期并重新签名，不依赖系统时间设置。
        QVERIFY(server.generateSelfSignedCertificate());
        const auto certDer = server.sslCertificate().toDer();
        const auto keyDer = server.sslPrivateKey().toDer();
        const auto* certBytes = reinterpret_cast<const unsigned char*>(certDer.constData());
        const auto* keyBytes = reinterpret_cast<const unsigned char*>(keyDer.constData());
        auto* cert = d2i_X509(nullptr, &certBytes, static_cast<long>(certDer.size()));
        auto* key = d2i_AutoPrivateKey(nullptr, &keyBytes, static_cast<long>(keyDer.size()));
        unsigned char* der = nullptr;
        const auto freeObjects = qScopeGuard([&] {
            OPENSSL_free(der);
            EVP_PKEY_free(key);
            X509_free(cert);
        });
        QVERIFY(cert && key);
        QVERIFY(X509_gmtime_adj(X509_getm_notBefore(cert), expired ? -7200 : 3600));
        QVERIFY(X509_gmtime_adj(X509_getm_notAfter(cert), expired ? -3600 : 7200));
        QVERIFY(X509_sign(cert, key, EVP_sha256()) > 0);
        const int size = i2d_X509(cert, &der);
        QVERIFY(size > 0);
        const QSslCertificate invalid(QByteArray(reinterpret_cast<const char*>(der), size), QSsl::Der);
        QVERIFY(!invalid.isNull());
        const auto now = QDateTime::currentDateTimeUtc();
        QVERIFY(expired ? invalid.expiryDate() < now : invalid.effectiveDate() > now);
        server.setIdentity(invalid, server.sslPrivateKey());
    }
    startTlsServer(server, 0);
    const auto host = QStringLiteral("127.0.0.1");
    const auto port = server.serverPort();
    const auto endpoint = ServerTrustStore::endpointFor(host, port);
    const auto oldDigest = oldCert.digest(QCryptographicHash::Sha256);
    const auto digest = server.sslCertificate().digest(QCryptographicHash::Sha256);
    QVERIFY(oldDigest != digest);
    const bool service = scenario != "desktop" && scenario != "service-to-desktop";
    ServerTrustStore trust(settings);
    QVERIFY(trust.replaceVerified("other:1", std::nullopt, oldCert));
    if (scenario != "pin-only") QVERIFY(trust.replaceVerified(endpoint, std::nullopt, oldCert));
    auto expected = settings.value("trusted_certs").toJsonObject();
#if defined(Q_OS_WIN) && defined(UD_TEST_IDENTITY)
    const auto pinPath = Unattended::pinFile(host, port);
    const auto clearPin = qScopeGuard([&] { QFile::remove(pinPath); });
    QByteArray expectedPin;
    if (scenario != "desktop" && scenario != "desktop-to-service" && scenario != "trust-removed") {
        expectedPin = oldDigest;
        if (scenario == "pin-conflict") expectedPin = digest;
        if (scenario == "pin-damaged") expectedPin.chop(1);
        QFile file(pinPath);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        QCOMPARE(file.write(expectedPin), expectedPin.size());
    }
#endif
    const auto verifyRecords = [&] {
        QCOMPARE(settings.value("trusted_certs").toJsonObject(), expected);
        SettingsManager disk(path);
        QVERIFY(disk.load());
        QCOMPARE(disk.value("trusted_certs").toJsonObject(), expected);
#if defined(Q_OS_WIN) && defined(UD_TEST_IDENTITY)
        QFile pin(pinPath);
        QCOMPARE(pin.exists(), !expectedPin.isEmpty());
        if (pin.exists()) {
            QVERIFY(pin.open(QIODevice::ReadOnly));
            QCOMPARE(pin.readAll(), expectedPin);
        }
#endif
    };
    const auto cleanup = qScopeGuard([&] {
        server.stopServer(true);
        qDeleteAll(m_serverSockets);
        m_serverSockets.clear();
    });
    ConnectionManager client(nullptr, &settings);
    const auto code = QStringLiteral("testcode2345");
    // 保持格式合法，让错误码走完双向证明流程，而非在 TLS 握手前被拒绝。
    client.setAccessCode(scenario == "wrong-code" ? QStringLiteral("testcode2346") : code);
    client.setAutoReconnect(true);
    QSignalSpy authenticated(&client, &ConnectionManager::authenticated);
    QSignalSpy failed(&client, &ConnectionManager::authenticationFailed);
    QSignalSpy errors(&client, &ConnectionManager::errorOccurred);
    QSignalSpy retry(&client, &ConnectionManager::reconnecting);
    const auto exchange = [&](ConnectionManager& connection, const QSignalSpy& verified, qsizetype attempt) {
        // 未设置本机监听器身份，环回测试连接走普通远程认证路径。
        QTRY_COMPARE_WITH_TIMEOUT(m_serverSockets.size(), attempt, 3000);
        auto* socket = m_serverSockets.last();
        MessageHeader header{};
        QByteArray payload;
        const auto next = [&] {
            return Protocol::parseMessage(socket->peek(socket->bytesAvailable()), header, payload);
        };
        QTRY_VERIFY_WITH_TIMEOUT(next() > 0, 5000);
        socket->read(next());
        QCOMPARE(header.type, MessageType::VERSION_EXCHANGE);
        QVERIFY(socket->isEncrypted());
        const QByteArray salt(AccessProof::Bytes, attempt == 1 ? 'x' : 'y');
        VersionExchangeResponse version;
        version.appVersion = QCoreApplication::applicationVersion();
        version.unattended = service;
        version.rdcp = service ? Rdcp::serviceOffer() : Rdcp::serverOffer();
        version.saltHex = QString::fromLatin1(salt.toHex());
        version.iterations = AccessProof::Iterations;
        version.keyLength = AccessProof::Bytes;
        socket->write(Protocol::createMessage(MessageType::VERSION_EXCHANGE_RESPONSE, version));
        QTRY_VERIFY_WITH_TIMEOUT(next() > 0, 5000);
        QCOMPARE(next(), socket->bytesAvailable());
        QCOMPARE(header.type, MessageType::AUTHENTICATION_REQUEST);
        AuthenticationRequest request;
        QVERIFY(request.decode(payload));
        const auto key = AccessKey::derive(code, salt);
        const bool codeMatches = request.passwordHash == QString::fromLatin1(AccessProof::client(key, digest).toHex());
        QCOMPARE(codeMatches, scenario != "wrong-code");
        QVERIFY(!connection.isAuthenticated());
        QVERIFY(verified.isEmpty());
        verifyRecords(); // TLS 与客户端证明均不能单独授权更新。

        if (scenario == "trust-removed") {
            trust.forget(endpoint);
            expected.remove(endpoint);
        }
#if defined(Q_OS_WIN) && defined(UD_TEST_IDENTITY)
        if (scenario == "pin-removed") {
            QVERIFY(QFile::remove(pinPath));
            expectedPin.clear();
        }
        // 允许读取原记录，阻止原子替换，覆盖两份记录中任一提交失败时的回滚。
        HANDLE locked = INVALID_HANDLE_VALUE;
        if (scenario == "settings-write-failure" || scenario == "pin-write-failure" || attempt == 2) {
            const auto target = scenario == "settings-write-failure" ? path : pinPath;
            locked = CreateFileW(QDir::toNativeSeparators(target).toStdWString().c_str(), GENERIC_READ,
                                 FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            QVERIFY(locked != INVALID_HANDLE_VALUE);
        }
        const auto unlock = qScopeGuard([&] { if (locked != INVALID_HANDLE_VALUE) CloseHandle(locked); });
#else
        if (scenario == "settings-write-failure") {
            QVERIFY(QFile::rename(path, path + ".saved"));
            QVERIFY(QDir().mkdir(path));
        }
#endif
        AuthenticationResponse answer;
        answer.result = codeMatches ? AuthResult::SUCCESS : AuthResult::INVALID_CREDENTIALS;
        if (answer.result == AuthResult::SUCCESS && scenario != "missing-proof") {
            answer.serverProof = AccessProof::server(key, scenario == "old-certificate-proof" ? oldDigest : digest);
            if (scenario == "wrong-proof") answer.serverProof[0] ^= 1;
        }
        socket->write(Protocol::createMessage(MessageType::AUTHENTICATION_RESPONSE, answer));
        QTRY_VERIFY_WITH_TIMEOUT(!verified.isEmpty() || !connection.isConnected(), 5000);
#if !defined(Q_OS_WIN) || !defined(UD_TEST_IDENTITY)
        if (scenario == "settings-write-failure") {
            QVERIFY(QDir().rmdir(path));
            QVERIFY(QFile::rename(path + ".saved", path));
        }
#endif
    };
    client.connectToHost(host, port);
    if (scenario == "pin-conflict" || scenario == "pin-damaged") {
        QTRY_COMPARE_WITH_TIMEOUT(errors.size(), 1, 3000);
        QVERIFY(m_serverSockets.isEmpty());
    } else if (invalidDates) {
        QTRY_COMPARE_WITH_TIMEOUT(errors.size(), 1, 5000);
        QCOMPARE(m_serverSockets.size(), 1);
        auto* socket = m_serverSockets.first();
        QTRY_COMPARE_WITH_TIMEOUT(socket->state(), QAbstractSocket::UnconnectedState, 3000);
        QCOMPARE(socket->bytesAvailable(), 0); // 即使有合法识别码，也不能进入版本交换或发送证明。
    } else {
        exchange(client, authenticated, 1);
    }
    QCOMPARE(client.isAuthenticated(), success);
    QCOMPARE(authenticated.size(), success ? 1 : 0);
    QVERIFY(retry.isEmpty());
    if (success) {
        QVERIFY(failed.isEmpty() && errors.isEmpty());
        expected.insert(endpoint, QString::fromLatin1(server.sslCertificate().toPem()));
#if defined(Q_OS_WIN) && defined(UD_TEST_IDENTITY)
        if (service || !expectedPin.isEmpty()) expectedPin = digest;
#endif
    } else if (scenario == "wrong-code") {
        QCOMPARE(failed.size(), 1);
        QCOMPARE(failed.first().first().value<AuthResult>(), AuthResult::INVALID_CREDENTIALS);
    } else {
        QCOMPARE(errors.size(), 1);
        QCOMPARE(errors.first().first().value<RdError>().code, ErrorCode::NetworkTlsError);
    }
    verifyRecords();
    if (scenario == "service") {
        client.disconnectFromHost();
        QTRY_COMPARE_WITH_TIMEOUT(m_serverSockets.first()->state(), QAbstractSocket::UnconnectedState, 3000);
        SettingsManager reloaded(path);
        QVERIFY(reloaded.load());
        QCOMPARE(reloaded.value("trusted_certs").toJsonObject(), expected);
        // 新客户端使用不同的盐重新验证。持有配置写锁和指纹只读句柄，确保相同身份不需要重复落盘。
        QLockFile lock(path + ".lock");
        QVERIFY(lock.tryLock());
        ConnectionManager again(nullptr, &reloaded);
        again.setAccessCode(code);
        QSignalSpy connectedAgain(&again, &ConnectionManager::authenticated);
        again.connectToHost(host, port);
        exchange(again, connectedAgain, 2);
        QVERIFY(again.isAuthenticated());
        QCOMPARE(connectedAgain.size(), 1);
        QCOMPARE(again.peerDigest(), digest);
        verifyRecords();
    }
}

void TofuHandshakeTest::versionMismatchResponseEmitsSignal_data() {
    QTest::addColumn<QString>("scenario");
    QTest::addColumn<QString>("reason");
    for (const auto* name : {"legacy", "invalid", "truncated", "unknown-status", "out-of-order"})
        QTest::newRow(name) << QString::fromLatin1(name) << QStringLiteral("无法识别");
    QTest::newRow("unsafe") << QStringLiteral("unsafe") << QStringLiteral("安全要求");
    QTest::newRow("protocol") << QStringLiteral("protocol") << QStringLiteral("协议版本");
    QTest::newRow("required") << QStringLiteral("required") << QStringLiteral("必需");
    QTest::newRow("no-desktop") << QStringLiteral("no-desktop") << QStringLiteral("必需");
    QTest::newRow("refused") << QStringLiteral("refused") << QStringLiteral("安全要求");
}

void TofuHandshakeTest::versionMismatchResponseEmitsSignal() {
    QFETCH(QString, scenario);
    QFETCH(QString, reason);
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    seedEmptyConfig(dir.filePath("client.json"));
    SettingsManager settings(dir.filePath("client.json"));
    QVERIFY(settings.load());
    TcpServer server;
    VersionExchangeResponse resp;
    resp.appVersion = QStringLiteral("5.0.1");
    resp.iterations = AccessProof::Iterations;
    resp.keyLength = AccessProof::Bytes;
    resp.saltHex = QString(64, 'a');
    if (scenario == "invalid") resp.appVersion = QStringLiteral("5.x.1");
    if (scenario == "unsafe" || scenario == "legacy") resp.appVersion = QStringLiteral("4.9.0");
    if (scenario == "protocol") --resp.rdcp.version;
    if (scenario == "required") resp.rdcp.supported &= ~Rdcp::MutualProof;
    if (scenario == "no-desktop") resp.unattended = true;
    if (scenario == "refused") resp.status = Rdcp::Status::UnsafeVersion;
    BaseMessage raw;
    raw.data = resp.encode();
    if (scenario == "legacy") raw.data.chop(16);
    if (scenario == "truncated") raw.data.chop(1);
    if (scenario == "unknown-status") raw.data[raw.data.size() - 2] = '\xff';
    const auto type = scenario == "out-of-order" ? MessageType::AUTHENTICATION_RESPONSE
                                                 : MessageType::VERSION_EXCHANGE_RESPONSE;
    startTlsServer(server, 0, Protocol::createMessage(type, raw));

    ConnectionManager cm(nullptr, &settings);
    cm.setAccessCode(QStringLiteral("testcode2345"));
    cm.setAutoReconnect(true);
    QSignalSpy rejected(&cm, &ConnectionManager::versionMismatched);
    QSignalSpy disconnected(&cm, &ConnectionManager::disconnected);
    QSignalSpy retry(&cm, &ConnectionManager::reconnecting);
    cm.connectToHost("127.0.0.1", server.serverPort());
    QTRY_COMPARE_WITH_TIMEOUT(rejected.size(), 1, 5000);
    QVERIFY(rejected.first().first().toString().contains(reason));
    QVERIFY(rejected.first().at(1).toString().contains(QStringLiteral("RDCP 4")));
    QTRY_COMPARE_WITH_TIMEOUT(disconnected.size(), 1, 5000);
    QVERIFY(!cm.isAuthenticated());
    QVERIFY(retry.isEmpty());
    QVERIFY(settings.value("trusted_certs").toJsonObject().isEmpty());
    QCOMPARE(m_serverSockets.size(), 1);
    auto* socket = m_serverSockets.first();
    QTRY_COMPARE_WITH_TIMEOUT(socket->state(), QAbstractSocket::UnconnectedState, 3000);
    const auto received = socket->readAll();
    MessageHeader header{};
    QByteArray payload;
    QCOMPARE(Protocol::parseMessage(received, header, payload), received.size());
    QCOMPARE(header.type, MessageType::VERSION_EXCHANGE); // 只有版本请求，没有认证证明
    server.stopServer(true);
    qDeleteAll(m_serverSockets);
    m_serverSockets.clear();
}

void TofuHandshakeTest::compatibleVersion_data() {
    QTest::addColumn<QString>("version");
    QTest::addColumn<bool>("options");
    QTest::newRow("patch") << QStringLiteral("5.0.8") << true;
    QTest::newRow("minor-without-options") << QStringLiteral("5.2.1") << false;
}

void TofuHandshakeTest::compatibleVersion() {
    QFETCH(QString, version);
    QFETCH(bool, options);
    TcpServer server;
    startTlsServer(server, 0);
    ConnectionManager cm;
    const auto code = QStringLiteral("testcode2345");
    cm.setAccessCode(code);
    cm.setClipboardEnabled(true);
    QSignalSpy sharing(&cm, &ConnectionManager::clipboardActiveChanged);
    cm.connectToHost("127.0.0.1", server.serverPort());
    QTRY_COMPARE_WITH_TIMEOUT(m_serverSockets.size(), 1, 3000);
    auto* socket = m_serverSockets.first();
    MessageHeader header{};
    QByteArray payload;
    auto next = [&] {
        return Protocol::parseMessage(socket->peek(socket->bytesAvailable()), header, payload);
    };
    QTRY_VERIFY_WITH_TIMEOUT(next() > 0, 5000);
    socket->read(next());
    QCOMPARE(header.type, MessageType::VERSION_EXCHANGE);
    VersionExchange hello;
    QVERIFY(hello.decode(payload));
    QCOMPARE(hello.rdcp.version, Rdcp::Version);
    QCOMPARE(hello.appVersion, QCoreApplication::applicationVersion());
    VersionExchangeResponse reply;
    reply.appVersion = version;
    if (!options) reply.rdcp.supported = Rdcp::Required;
    const QByteArray salt(AccessProof::Bytes, 'x');
    reply.saltHex = QString::fromLatin1(salt.toHex());
    reply.iterations = AccessProof::Iterations;
    reply.keyLength = AccessProof::Bytes;
    socket->write(Protocol::createMessage(MessageType::VERSION_EXCHANGE_RESPONSE, reply));
    QTRY_VERIFY_WITH_TIMEOUT(next() > 0, 5000);
    socket->read(next());
    QCOMPARE(header.type, MessageType::AUTHENTICATION_REQUEST);
    AuthenticationRequest auth;
    QVERIFY(auth.decode(payload));
    const auto key = AccessKey::derive(code, salt);
    QCOMPARE(key.size(), AccessProof::Bytes);
    const auto cert = server.sslCertificate().digest(QCryptographicHash::Sha256);
    QCOMPARE(auth.passwordHash, QString::fromLatin1(AccessProof::client(key, cert).toHex()));
    AuthenticationResponse ok;
    ok.result = AuthResult::SUCCESS;
    ok.sessionId = QStringLiteral("test");
    ok.serverProof = AccessProof::server(key, cert);
    socket->write(Protocol::createMessage(MessageType::AUTHENTICATION_RESPONSE, ok));
    QTRY_VERIFY_WITH_TIMEOUT(cm.isAuthenticated(), 5000);
    QCOMPARE(sharing.count(), options ? 1 : 0);
    if (options) {
        QTRY_VERIFY_WITH_TIMEOUT(next() > 0, 3000);
        QCOMPARE(header.type, MessageType::ENCODE_PREFS);
    } else {
        cm.sendMessage(MessageType::CLIPBOARD_DATA, BaseMessage{});
        cm.sendMessage(MessageType::FILE_TRANSFER_INIT, BaseMessage{});
        cm.sendMessage(MessageType::ENCODE_PREFS, BaseMessage{});
        cm.disconnectFromHost();
        QTRY_COMPARE_WITH_TIMEOUT(socket->state(), QAbstractSocket::UnconnectedState, 3000);
        QCOMPARE(socket->bytesAvailable(), 0);
    }
    cm.disconnectFromHost();
    server.stopServer(true);
    qDeleteAll(m_serverSockets);
    m_serverSockets.clear();
}

void TofuHandshakeTest::missingServerProofRefused() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    seedEmptyConfig(dir.filePath("settings.json"));
    SettingsManager cfg(dir.filePath("settings.json"));
    QVERIFY(cfg.load());
    TcpServer server(nullptr, &cfg);
    VersionExchangeResponse version{};
    version.appVersion = QCoreApplication::applicationVersion();
    version.iterations = 100000;
    version.keyLength = 32;
    version.saltHex = QString(64, 'a');
    AuthenticationResponse response{};
    response.result = AuthResult::SUCCESS;
    startTlsServer(server, 0, Protocol::createMessage(MessageType::VERSION_EXCHANGE_RESPONSE, version)
        + Protocol::createMessage(MessageType::AUTHENTICATION_RESPONSE, response));
    ConnectionManager client(nullptr, &cfg);
    client.setAccessCode(QStringLiteral("testcode2345"));
    client.setAutoReconnect(true);
    QSignalSpy failed(&client, &ConnectionManager::errorOccurred);
    QSignalSpy authenticated(&client, &ConnectionManager::authenticated);
    QSignalSpy retry(&client, &ConnectionManager::reconnecting);
    client.connectToHost("127.0.0.1", server.serverPort());
    QTRY_COMPARE_WITH_TIMEOUT(failed.size(), 1, 5000);
    QCOMPARE(failed.first().first().value<RdError>().code, ErrorCode::NetworkTlsError);
    QVERIFY(authenticated.isEmpty());
    QVERIFY(retry.isEmpty());
    QVERIFY(cfg.value("trusted_certs").toJsonObject().isEmpty());
    server.stopServer(true);
    qDeleteAll(m_serverSockets);
    m_serverSockets.clear();
}

void TofuHandshakeTest::authenticationRejectedEmitsSignal_data() {
    QTest::addColumn<QString>("code");
    QTest::addColumn<bool>("serverRejects");
    QTest::newRow("server-refused") << QStringLiteral("testcode2345") << true;
    QTest::newRow("short") << QStringLiteral("testcode234") << false;
    QTest::newRow("long") << QStringLiteral("testcode23456") << false;
    QTest::newRow("uppercase") << QStringLiteral("Testcode2345") << false;
}

void TofuHandshakeTest::authenticationRejectedEmitsSignal() {
    QFETCH(QString, code);
    QFETCH(bool, serverRejects);
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // 只有合法格式的识别码才由服务端拒绝。格式不符时，客户端应在收到挑战后自行停止。
    seedEmptyConfig(dir.filePath("server.json"));
    SettingsManager serverCfg(dir.filePath("server.json"));
    serverCfg.load();
    TcpServer server(nullptr, &serverCfg);
    AuthenticationResponse denied;
    denied.result = AuthResult::INVALID_CREDENTIALS;
    denied.sessionId = QStringLiteral("denied");
    VersionExchangeResponse version;
    version.appVersion = QCoreApplication::applicationVersion();
    version.saltHex = QString(64, 'a');
    version.iterations = AccessProof::Iterations;
    version.keyLength = AccessProof::Bytes;
    auto frame = Protocol::createMessage(MessageType::VERSION_EXCHANGE_RESPONSE, version);
    if (serverRejects) frame += Protocol::createMessage(MessageType::AUTHENTICATION_RESPONSE, denied);
    startTlsServer(server, 0, frame);
    const quint16 port = server.serverPort();

    seedEmptyConfig(dir.filePath("client.json"));
    SettingsManager clientCfg(dir.filePath("client.json"));
    clientCfg.load();

    ConnectionManager cm(nullptr, &clientCfg);
    cm.setAccessCode(code);
    QSignalSpy authFailed(&cm, &ConnectionManager::authenticationFailed);
    QSignalSpy disconnected(&cm, &ConnectionManager::disconnected);
    cm.connectToHost("127.0.0.1", port);
    QTRY_VERIFY_WITH_TIMEOUT(authFailed.count() > 0, 5000);
    QCOMPARE(authFailed.at(0).at(0).value<AuthResult>(), AuthResult::INVALID_CREDENTIALS);
    if (serverRejects)
        QVERIFY(authFailed.at(0).at(1).toString().contains(QStringLiteral("认证失败")));
    QVERIFY(!cm.isAuthenticated());
    // 认证被拒是预期结果：以信号承载并断连（同连接重试由上层驱动）
    QTRY_VERIFY_WITH_TIMEOUT(disconnected.count() > 0, 5000);
    if (!serverRejects) {
        QCOMPARE(m_serverSockets.size(), 1);
        auto* socket = m_serverSockets.first();
        QTRY_COMPARE_WITH_TIMEOUT(socket->state(), QAbstractSocket::UnconnectedState, 3000);
        const auto bytes = socket->readAll();
        MessageHeader header{};
        QByteArray payload;
        QCOMPARE(Protocol::parseMessage(bytes, header, payload), bytes.size());
        QCOMPARE(header.type, MessageType::VERSION_EXCHANGE);
    }

    cm.disconnectFromHost();
    QTest::qWait(200);
    server.stopServer(true);
    qDeleteAll(m_serverSockets);
    m_serverSockets.clear();
}

#if defined(Q_OS_WIN) && defined(UD_TEST_IDENTITY)
void TofuHandshakeTest::consolePreviewStates_data() {
    QTest::addColumn<bool>("supported");
    QTest::addColumn<bool>("requestedViewOnly");
    QTest::addColumn<bool>("forcedViewOnly");
    QTest::newRow("preview-and-background-reconnect") << true << false << false;
    QTest::newRow("requested-view-only") << true << true << false;
    QTest::newRow("forced-view-only") << true << false << true;
    QTest::newRow("legacy-service") << false << false << false;
}

void TofuHandshakeTest::consolePreviewStates() {
    QFETCH(bool, supported);
    QFETCH(bool, requestedViewOnly);
    QFETCH(bool, forcedViewOnly);
    const bool readOnly = requestedViewOnly || forcedViewOnly;
    const bool reconnect = supported && !readOnly;
    const auto retired = Rdcp::WindowsLogin | Rdcp::NativeSignIn | Rdcp::RdpRecovery;
    TcpServer server;
    startTlsServer(server, 0);
    const auto host = QStringLiteral("127.0.0.1");
    const auto port = server.serverPort();
    const auto cleanup = qScopeGuard([&] {
        server.stopServer(true);
        qDeleteAll(m_serverSockets);
        m_serverSockets.clear();
        QFile::remove(Unattended::pinFile(host, port));
    });
    const auto code = QStringLiteral("testcode2345");
    const auto digest = server.sslCertificate().digest(QCryptographicHash::Sha256);
    ConnectionManager client;
    client.setAccessCode(code);
    client.setViewOnly(requestedViewOnly);
    client.setClipboardEnabled(true);
    client.setAutoReconnect(reconnect);
    client.setReconnectInterval(1000);
    client.connectToHost(host, port);
    for (int attempt = 1; attempt <= (reconnect ? 2 : 1); ++attempt) {
        QTRY_COMPARE_WITH_TIMEOUT(m_serverSockets.size(), attempt, 5000);
        auto* socket = m_serverSockets.last();
        MessageHeader header{};
        QByteArray payload;
        const auto receive = [&](MessageType type) {
            const auto next = [&] {
                return Protocol::parseMessage(socket->peek(socket->bytesAvailable()), header, payload);
            };
            QTRY_VERIFY_WITH_TIMEOUT(next() > 0, 3000);
            socket->read(next());
            QCOMPARE(header.type, type);
        };
        receive(MessageType::VERSION_EXCHANGE);
        VersionExchange hello;
        QVERIFY(hello.decode(payload));
        QVERIFY(hello.rdcp.supported & Rdcp::ConsolePreview);
        QVERIFY(!(hello.rdcp.supported & retired));
        QCOMPARE(hello.viewOnly, requestedViewOnly);
        QCOMPARE(hello.userInitiated, attempt == 1);
        const QByteArray salt(AccessProof::Bytes, attempt == 1 ? 'a' : 'b');
        VersionExchangeResponse version;
        version.appVersion = QCoreApplication::applicationVersion();
        version.unattended = true;
        version.rdcp = Rdcp::serviceOffer();
        if (!supported)
            version.rdcp.supported = (version.rdcp.supported & ~Rdcp::ConsolePreview) | retired;
        version.saltHex = QString::fromLatin1(salt.toHex());
        version.iterations = AccessProof::Iterations;
        version.keyLength = AccessProof::Bytes;
        socket->write(Protocol::createMessage(MessageType::VERSION_EXCHANGE_RESPONSE, version));
        receive(MessageType::AUTHENTICATION_REQUEST);
        const auto key = AccessKey::derive(code, salt);
        AuthenticationRequest request;
        QVERIFY(request.decode(payload));
        QCOMPARE(request.passwordHash, QString::fromLatin1(AccessProof::client(key, digest).toHex()));
        QVERIFY(!client.consolePreview());
        AuthenticationResponse ok;
        ok.result = AuthResult::SUCCESS;
        ok.serverProof = AccessProof::server(key, digest);
        socket->write(Protocol::createMessage(MessageType::AUTHENTICATION_RESPONSE, ok));
        QTRY_VERIFY_WITH_TIMEOUT(client.isAuthenticated(), 3000);
        const bool preview = supported && attempt == 1;
        QCOMPARE(client.consolePreview(), preview);

        QSignalSpy states(&client, &ConnectionManager::messageReceived);
        QSignalSpy sharing(&client, &ConnectionManager::clipboardActiveChanged);
        const auto report = [&](DesktopState state, bool restricted) {
            BaseMessage message;
            message.data = QByteArray(1, static_cast<char>(state)) + static_cast<char>(restricted);
            socket->write(Protocol::createMessage(MessageType::DESKTOP_STATE, message));
        };
        BaseMessage sample;
        sample.data = QByteArray(32, 'x');
        const auto tryBlockedMessages = [&] {
            for (auto type : {MessageType::MOUSE_EVENT, MessageType::KEYBOARD_EVENT,
                              MessageType::CLIPBOARD_SUBSCRIBE, MessageType::CLIPBOARD_DATA,
                              MessageType::CLIPBOARD_FILE_REQUEST, MessageType::FILE_TRANSFER_INIT})
                client.sendMessage(type, sample);
            socket->write(Protocol::createMessage(MessageType::CLIPBOARD_DATA, sample));
        };

        // 对端误发的旧挑战不能上送 UI，客户端也不能向旧服务回传任何登录消息。
        for (auto type : {MessageType::LOGIN_CHALLENGE, MessageType::LOGIN_RESULT, MessageType::LOGIN_REQUEST,
                          MessageType::LOGIN_CANCEL, MessageType::LOGIN_ENVELOPE}) {
            socket->write(Protocol::createMessage(type, sample));
            client.sendMessage(type, sample);
        }
        tryBlockedMessages();
        report(DesktopState::SessionUnavailable, forcedViewOnly);
        QTRY_COMPARE_WITH_TIMEOUT(states.size(), 1, 3000);
        QCOMPARE(states.first().first().value<MessageType>(), MessageType::DESKTOP_STATE);
        QVERIFY(sharing.isEmpty());

        QList<DesktopState> blocked{DesktopState::Waiting, DesktopState::CaptureStarting};
        if (preview) blocked << DesktopState::NativeSignIn << DesktopState::NativeUnavailable;
        for (const auto state : blocked) {
            states.clear();
            sharing.clear();
            tryBlockedMessages();
            // 即使后续 Ready 没有重申限制，主动仅查看与被控端强制只读都不能升级权限。
            report(DesktopState::Ready, false);
            QTRY_COMPARE_WITH_TIMEOUT(states.size(), 1, 3000);
            if (readOnly) {
                tryBlockedMessages();
            } else {
                // 上一轮受限时的输入和共享请求不能排在订阅之前。
                receive(MessageType::CLIPBOARD_SUBSCRIBE);
                QCOMPARE(payload, QByteArray(1, char(1)));
                client.sendMessage(MessageType::MOUSE_EVENT, sample);
                receive(MessageType::MOUSE_EVENT);
                QCOMPARE(payload, sample.data);
            }
            report(state, forcedViewOnly);
            QTRY_COMPARE_WITH_TIMEOUT(states.size(), 2, 3000);
            QCOMPARE(states.last().at(1).toByteArray().at(0), static_cast<char>(state));
            if (readOnly) {
                QVERIFY(sharing.isEmpty());
            } else {
                QCOMPARE(sharing.size(), 2);
                QVERIFY(sharing.first().first().toBool());
                QVERIFY(!sharing.last().first().toBool());
            }
        }
        tryBlockedMessages();
        if (reconnect && attempt == 1) {
            socket->disconnectFromHost();
        } else {
            // 旧服务和后台重连禁止扩展预览。即使已协商预览，也禁止旧 RDP 恢复状态。
            report(preview ? DesktopState::RdpRecovering : DesktopState::NativeSignIn, false);
            QTRY_VERIFY_WITH_TIMEOUT(!client.isAuthenticated(), 3000);
            QCOMPARE(states.size(), 2);
        }
        QTRY_COMPARE_WITH_TIMEOUT(socket->state(), QAbstractSocket::UnconnectedState, 3000);
        QCOMPARE(socket->bytesAvailable(), 0);
    }
}

void TofuHandshakeTest::localServiceIdentity_data() {
    QTest::addColumn<QString>("host");
    QTest::addColumn<QString>("scenario");
    QTest::newRow("fresh") << QStringLiteral("127.0.0.1") << QStringLiteral("fresh");
    QTest::newRow("old-tofu") << QStringLiteral("127.0.0.1") << QStringLiteral("old-tofu");
    QTest::newRow("localhost") << QStringLiteral("localhost") << QStringLiteral("old-tofu");
    QTest::newRow("ipv6") << QStringLiteral("::1") << QStringLiteral("old-tofu");
    QTest::newRow("wrong-certificate") << QStringLiteral("127.0.0.1") << QStringLiteral("wrong-certificate");
    QTest::newRow("wrong-port") << QStringLiteral("127.0.0.1") << QStringLiteral("wrong-port");
    QTest::newRow("password-challenge") << QStringLiteral("127.0.0.1") << QStringLiteral("password-challenge");
    QTest::newRow("unexpected-login") << QStringLiteral("127.0.0.1") << QStringLiteral("unexpected-login");
    QTest::newRow("wrong-process") << QStringLiteral("127.0.0.1") << QStringLiteral("wrong-process");
    QTest::newRow("session-denied") << QStringLiteral("127.0.0.1") << QStringLiteral("session-denied");
    QTest::newRow("legacy-service") << QStringLiteral("127.0.0.1") << QStringLiteral("legacy-service");
    QTest::newRow("switch-fresh") << QStringLiteral("127.0.0.1") << QStringLiteral("switch-fresh");
    QTest::newRow("switch-records") << QStringLiteral("127.0.0.1") << QStringLiteral("switch-records");
    QTest::newRow("pair-pin-conflict") << QStringLiteral("127.0.0.1") << QStringLiteral("pair-pin-conflict");
}

void TofuHandshakeTest::localServiceIdentity() {
    QFETCH(QString, host);
    QFETCH(QString, scenario);
    const bool switchService = scenario == "switch-fresh" || scenario == "switch-records";
    const bool fresh = scenario == "fresh" || scenario == "switch-fresh";
    const bool stale = scenario == "old-tofu" || scenario == "switch-records";
    const bool challenge = scenario == "password-challenge";
    const bool approval = scenario == "unexpected-login";
    const bool legacy = scenario == "legacy-service";
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    seedEmptyConfig(dir.filePath("self-client.json"));
    SettingsManager settings(dir.filePath("self-client.json"));
    QVERIFY(settings.load());

    // 只绑定环回地址。在同一进程内完成 TLS 握手，记录客户端实际发送的消息。
    TcpServer server;
    const bool ipv6 = host == "::1";
    if (ipv6) {
        QTcpServer probe;
        if (!probe.listen(QHostAddress::LocalHostIPv6, 0)) QSKIP("IPv6 loopback unavailable");
    }
    QVERIFY(server.startServer(0, ipv6 ? QHostAddress::LocalHostIPv6 : QHostAddress::LocalHost));
    const quint16 port = server.serverPort();
    const auto endpoint = ServerTrustStore::endpointFor(host, port);
    ServerTrustStore trust(settings);
    TcpServer other;
    if (stale || scenario == "wrong-certificate") QVERIFY(other.generateSelfSignedCertificate());
    // 失败用例故意让 TOFU 信任真实对端，确保本机核验失败不会回退到普通认证。
    if (!fresh) {
        const auto trusted = stale ? other.sslCertificate() : server.sslCertificate();
        QVERIFY(trust.replaceVerified(endpoint, std::nullopt, trusted));
    }
    const auto initialTrust = settings.value("trusted_certs").toJsonObject();
    QCOMPARE(initialTrust.contains(endpoint), !fresh);
    QByteArray initialPin;
    if (scenario == "pair-pin-conflict" || scenario == "switch-records") {
        initialPin = scenario == "switch-records" ? server.sslCertificate().digest(QCryptographicHash::Sha256)
                                                  : QByteArray(32, 'x');
        QFile pin(Unattended::pinFile(host, port));
        QVERIFY(pin.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        QCOMPARE(pin.write(initialPin), initialPin.size());
    }
    QByteArray incoming;
    QList<MessageType> sent;
    VersionExchange hello;
    int accepted = 0;
    QSslSocket* peer = nullptr;
    const auto receive = [&] {
        incoming += peer->readAll();
        while (!incoming.isEmpty()) {
            MessageHeader header{};
            QByteArray payload;
            const auto size = Protocol::parseMessage(incoming, header, payload);
            if (size < 0) break;
            QVERIFY(size > 0);
            incoming.remove(0, size);
            sent.append(header.type);
            if (header.type != MessageType::VERSION_EXCHANGE) continue;
            QVERIFY(hello.decode(payload));
            if (approval) {
                BaseMessage request;
                request.data = QByteArray(1, char(0));
                const auto frame = Protocol::createMessage(MessageType::LOGIN_CHALLENGE, request);
                QCOMPARE(peer->write(frame), frame.size());
                continue;
            }
            VersionExchangeResponse version;
            version.appVersion = QCoreApplication::applicationVersion();
            version.serverName = QStringLiteral("UltraDesktop Server");
            version.unattended = true;
            version.rdcp = Rdcp::serviceOffer();
            version.serverOS = QStringLiteral("Windows");
            if (challenge) {
                version.saltHex = QStringLiteral("0123456789abcdef");
                version.iterations = 100000;
                version.keyLength = 32;
            }
            auto reply = Protocol::createMessage(MessageType::VERSION_EXCHANGE_RESPONSE, version);
            if (!challenge) {
                AuthenticationResponse ok;
                ok.result = AuthResult::SUCCESS;
                ok.sessionId = QStringLiteral("self");
                reply += Protocol::createMessage(MessageType::AUTHENTICATION_RESPONSE, ok);
            }
            QCOMPARE(peer->write(reply), reply.size());
        }
    };
    connect(&server, &TcpServer::newClientConnection, &server, [&](qintptr descriptor) {
        ++accepted;
        incoming.clear();
        peer = new QSslSocket(&server);
        QVERIFY(peer->setSocketDescriptor(descriptor));
        peer->setLocalCertificate(server.sslCertificate());
        peer->setPrivateKey(server.sslPrivateKey());
        peer->setPeerVerifyMode(QSslSocket::VerifyNone);
        connect(peer, &QSslSocket::readyRead, peer, receive);
        peer->startServerEncryption();
    });

    ConnectionManager client(nullptr, &settings);
    const auto identity = scenario == "wrong-certificate" ? other.sslCertificate() : server.sslCertificate();
    const quint16 localPort = scenario == "wrong-port" ? static_cast<quint16>(port == 65535 ? 1 : port + 1) : port;
    LocalServiceClient::expectedPort = port;
    LocalServiceClient::expectedDer = identity.toDer();
    LocalServiceClient::knownProcess = scenario != "wrong-process";
    LocalServiceClient::sessionAllowed = scenario != "session-denied";
    client.setLocalServiceIdentity(localPort, legacy ? QByteArray{} : identity.digest(QCryptographicHash::Sha256));
    client.setAutoReconnect(true);
    client.setAccessCode(QStringLiteral("testcode2345"));
    QSignalSpy authenticated(&client, &ConnectionManager::authenticated);
    QSignalSpy errors(&client, &ConnectionManager::errorOccurred);
    QSignalSpy retry(&client, &ConnectionManager::reconnecting);
    QSignalSpy messages(&client, &ConnectionManager::messageReceived);
    QSignalSpy prompt(&client, &ConnectionManager::authenticationFailed);
    client.connectToHost(host, port);
    QTRY_VERIFY_WITH_TIMEOUT(!authenticated.isEmpty() || !errors.isEmpty(), 5000);
    if (fresh || stale) {
        QCOMPARE(authenticated.count(), 1);
        QVERIFY(client.isSelfConnection());
        QVERIFY(client.isAuthenticated());
        QVERIFY(!client.consolePreview());
        QVERIFY(errors.isEmpty());
        QVERIFY(!sent.contains(MessageType::ENCODE_PREFS));
    } else {
        QTRY_VERIFY_WITH_TIMEOUT(!client.isConnected(), 2000);
        QTest::qWait(100); // 允许 socket 断开及挂起错误送达，验证只报告一次
        QCOMPARE(errors.count(), 1);
        QCOMPARE(errors.first().first().value<RdError>().code, ErrorCode::NetworkTlsError);
        QVERIFY(authenticated.isEmpty());
        QVERIFY(!client.isAuthenticated());
    }
    if (fresh || stale || challenge || approval) {
        QCOMPARE(sent.count(MessageType::VERSION_EXCHANGE), 1);
        QCOMPARE(hello.clientName, QString::fromLatin1(ProtocolConstants::SelfClientName));
    } else {
        QVERIFY(sent.isEmpty());
    }
    if (switchService) {
        // 同一个客户端切换监听器。旧服务没有提供身份，必须在发起 TLS 前拒绝，
        // 不能沿用上次自连的证书，也不能改用已保存的远程信任或配对记录。
        QSignalSpy disconnected(&client, &ConnectionManager::disconnected);
        client.disconnectFromHost();
        QTRY_COMPARE_WITH_TIMEOUT(disconnected.count(), 1, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(peer->state(), QAbstractSocket::UnconnectedState, 2000);
        QVERIFY(!client.isAuthenticated());
        QCOMPARE(settings.value("trusted_certs").toJsonObject(), initialTrust);
        QCOMPARE(Unattended::serverPin(host, port), initialPin);

        client.setLocalServiceIdentity(port, {});
        client.connectToHost(host, port);
        QCOMPARE(errors.count(), 1);
        const auto error = errors.first().first().value<RdError>();
        QCOMPARE(error.code, ErrorCode::NetworkTlsError);
        QVERIFY(error.message.contains(QStringLiteral("更新服务")));
        QCOMPARE(accepted, 1);
        QCOMPARE(disconnected.count(), 2);
        QCOMPARE(authenticated.count(), 1);
        QVERIFY(!client.isConnected());
        QVERIFY(!client.isAuthenticated());
        QVERIFY(client.isSelfConnection());
        QCOMPARE(settings.value("trusted_certs").toJsonObject(), initialTrust);
        QCOMPARE(Unattended::serverPin(host, port), initialPin);

        client.setLocalServiceIdentity(port, server.sslCertificate().digest(QCryptographicHash::Sha256));
        client.connectToHost(host, port);
        QTRY_COMPARE_WITH_TIMEOUT(authenticated.count(), 2, 5000);
        QVERIFY(!sent.contains(MessageType::ENCODE_PREFS));
        QCOMPARE(accepted, 2);
        QCOMPARE(sent.count(MessageType::VERSION_EXCHANGE), 2);
        QCOMPARE(hello.clientName, QString::fromLatin1(ProtocolConstants::SelfClientName));
        QCOMPARE(errors.count(), 1);
        QCOMPARE(disconnected.count(), 2);
        QVERIFY(client.isSelfConnection());
        QVERIFY(client.isAuthenticated());
    }
    QVERIFY(!sent.contains(MessageType::AUTHENTICATION_REQUEST));
    QVERIFY(!sent.contains(MessageType::LOGIN_CHALLENGE));
    QVERIFY(client.isSelfConnection());
    QVERIFY(messages.isEmpty());
    QVERIFY(prompt.isEmpty());
    QVERIFY(retry.isEmpty());
    QCOMPARE(settings.value("trusted_certs").toJsonObject(), initialTrust);
    QCOMPARE(Unattended::serverPin(host, port), initialPin);
    client.disconnectFromHost();
}
#endif

QTEST_MAIN(TofuHandshakeTest)
#include "test_tofu_handshake.moc"
