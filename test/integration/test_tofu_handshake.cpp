#include <QtTest>
#include <QtCore/QCryptographicHash>
#include <QtCore/QCoreApplication>
#include <QtCore/QFile>
#include <QtCore/QTemporaryDir>
#include <QtCore/QTimer>
#include <QtNetwork/QSslCertificate>
#include <QtNetwork/QSslSocket>
#include <QtNetwork/QTcpServer>
#include <QSignalSpy>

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
/// 预置空 JSON，使 load() 走解析路径而非迁移路径（迁移会擦除宿主机真实遗留设置）
void seedEmptyConfig(const QString& path) {
    QFile f(path);
    f.open(QIODevice::WriteOnly);
    f.write("{}");
}
} // namespace

// 真实 TLS：服务端仅完成握手（不处理 RDCP 业务），验证客户端
// PKI 证书信任（VerifyNone 首连 / 证书记录后 VerifyPeer / 证书变更拒绝）
// 与协议事件信号（版本不匹配 / 认证被拒）
class TofuHandshakeTest : public QObject {
    Q_OBJECT
private slots:
    void initTestCase();
    void tlsAloneCannotEstablishTrust();
    void changedCertificateRejected();
    void versionMismatchResponseEmitsSignal_data();
    void versionMismatchResponseEmitsSignal();
    void compatibleVersion_data();
    void compatibleVersion();
    void authenticationRejectedEmitsSignal_data();
    void authenticationRejectedEmitsSignal();
    void missingServerProofRefused();
#if defined(Q_OS_WIN) && defined(UD_TEST_IDENTITY)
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
    QVERIFY(server.startServer(port));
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

    // 首连：无信任记录 → VerifyNone 放行 → connected
    {
        ConnectionManager cm(nullptr, &clientCfg);
        QSignalSpy connectedSpy(&cm, &ConnectionManager::connected);
        cm.connectToHost("127.0.0.1", port);
        QTRY_VERIFY_WITH_TIMEOUT(connectedSpy.count() > 0, 5000);

        // TLS 握手完成还不足以记录身份，必须先有识别码双向证明。
        ServerTrustStore store(clientCfg);
        QVERIFY(!store.storedCertificate(endpoint).has_value());
        QVERIFY(!cm.isAuthenticated());
        store.recordTrust(endpoint, serverCert);
        cm.disconnectFromHost();
        QTest::qWait(200);
    }

    // 模拟已有受信记录 → 重连走 VerifyPeer：证书匹配 → 直接放行
    {
        ConnectionManager cm(nullptr, &clientCfg);
        QSignalSpy connectedSpy(&cm, &ConnectionManager::connected);
        cm.connectToHost("127.0.0.1", port);
        QTRY_VERIFY_WITH_TIMEOUT(connectedSpy.count() > 0, 5000);
        QCOMPARE(clientCfg.value("trusted_certs").toJsonObject().size(), 1);   // 未新增条目
        cm.disconnectFromHost();
        QTest::qWait(200);
    }

    server.stopServer(true);
    qDeleteAll(m_serverSockets);
    m_serverSockets.clear();
}

void TofuHandshakeTest::changedCertificateRejected() {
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
    store.recordTrust(endpoint, certA);

    serverA.stopServer(true);

    // ── 服务端 B：新配置 → 新证书（MITM / 服务端重装场景）──
    seedEmptyConfig(dir.filePath("serverB.json"));
    SettingsManager serverBCfg(dir.filePath("serverB.json"));
    serverBCfg.load();
    TcpServer serverB(nullptr, &serverBCfg);
    startTlsServer(serverB, port);   // 同一端口重绑
    QVERIFY(serverB.sslCertificate().digest(QCryptographicHash::Sha256)
            != certA.digest(QCryptographicHash::Sha256));

    // 客户端仍信任旧证书连接新服务端 → VerifyPeer 失败 → TLS 错误
    ConnectionManager cm(nullptr, &clientCfg);
    QSignalSpy errors(&cm, &ConnectionManager::errorOccurred);
    cm.connectToHost("127.0.0.1", port);
    QTRY_VERIFY_WITH_TIMEOUT(errors.count() > 0, 5000);

    bool sawTlsError = false;
    for ( const QVariantList& call : errors ) {
        if ( call.at(0).value<RdError>().code == ErrorCode::NetworkTlsError ) {
            sawTlsError = true;
        }
    }
    QVERIFY(sawTlsError);   // 变更检测生效（证书验证失败为致命错误）
    QVERIFY(!cm.isConnected());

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
    if (!fresh) trust.recordTrust(endpoint, stale ? other.sslCertificate() : server.sslCertificate());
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
    QSignalSpy pairing(&client, &ConnectionManager::loginMessage);
    QSignalSpy prompt(&client, &ConnectionManager::authenticationFailed);
    client.connectToHost(host, port);
    QTRY_VERIFY_WITH_TIMEOUT(!authenticated.isEmpty() || !errors.isEmpty(), 5000);
    if (fresh || stale) {
        QCOMPARE(authenticated.count(), 1);
        QVERIFY(client.isSelfConnection());
        QVERIFY(client.isAuthenticated());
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
    QVERIFY(pairing.isEmpty());
    QVERIFY(prompt.isEmpty());
    QVERIFY(retry.isEmpty());
    QCOMPARE(settings.value("trusted_certs").toJsonObject(), initialTrust);
    QCOMPARE(Unattended::serverPin(host, port), initialPin);
    client.disconnectFromHost();
}
#endif

QTEST_MAIN(TofuHandshakeTest)
#include "test_tofu_handshake.moc"
