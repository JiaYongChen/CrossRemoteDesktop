#pragma once

#include <functional>

#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QElapsedTimer>
#include <QtCore/QRandomGenerator>
#include <QtCore/QUuid>
#include <QtNetwork/QPasswordDigestor>
#include <QtNetwork/QSslConfiguration>
#include <QtNetwork/QSslSocket>

#include <openssl/crypto.h>
#include <openssl/rand.h>

#include "common/config/NetworkConstants.h"
#include "common/config/SecurityConstants.h"
#include "common/network/AppVersion.h"
#include "common/network/Protocol.h"
#include "AccessPolicy.h"
#include "Vault.h"

namespace Unattended {

// 所有连接共享同一组 UltraDesktop 认证失败计数。
class LoginThrottle {
    using Clock = std::chrono::steady_clock;
    Clock::time_point blockedUntil{};
    int failures = 0;
public:
    bool allow(bool correct, Clock::time_point now = Clock::now()) {
        if (now < blockedUntil) return false;
        if (correct) failures = 0;
        else if (++failures >= SecurityConstants::MaxAuthFailures) {
            failures = 0;
            blockedUntil = now + std::chrono::milliseconds(SecurityConstants::AuthMaxDelayMs);
            return false;
        }
        return true;
    }
};

// 独立的服务端协议子集。未配对的 TLS 客户端永远不会收到认证参数或画面。
class Peer final : public QSslSocket {
    QByteArray buffer;
    QByteArray expected;
    LoginThrottle* throttle{};
    QString username;
    Mode mode = Mode::None;
    bool exchanged = false;
    bool waitingForAck = false;
    QByteArray pendingHello;
    QElapsedTimer active;
    QElapsedTimer heartbeat;
    DesktopState lastState = DesktopState::Waiting;
    bool announced = false;

    void send(MessageType type, const IMessageCodec& message) {
        if (isEncrypted()) write(Protocol::createMessage(type, message));
    }
    void authenticate(Authentication result) {
        access.authentication = result;
        AuthenticationResponse response;
        response.result = access.mayView() ? AuthResult::SUCCESS : AuthResult::INVALID_CREDENTIALS;
        if (mode == Mode::Password && throttle && !throttle->allow(access.mayView())) {
            access.authentication = Authentication::Refused;
            response.result = AuthResult::ACCESS_DENIED;
        }
        if (access.mayView()) response.sessionId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        send(MessageType::AUTHENTICATION_RESPONSE, response);
        if (!access.mayView()) { disconnectFromHost(); return; }
        active.start();
        heartbeat.start();
        onAuthorized();
    }
    void drain() {
        if (!access.paired) return;
        while (!buffer.isEmpty() && state() == ConnectedState) {
            MessageHeader header;
            QByteArray payload;
            const auto size = Protocol::parseMessage(buffer, header, payload);
            if (size < 0) break;
            if (!size || size > 8192) { abort(); return; }
            buffer.remove(0, size);
            process(header.type, payload);
        }
    }
    void process(MessageType type, const QByteArray& payload) {
        if (!isEncrypted() || !access.paired) { abort(); return; }
        if (waitingForAck) {
            if (type == MessageType::VERSION_EXCHANGE && pendingHello.isEmpty() && !payload.isEmpty()) {
                pendingHello = payload;
                return;
            }
            if (type != MessageType::DEVICE_APPROVAL || payload != QByteArray(1, char(2))) {
                abort();
                return;
            }
            waitingForAck = false;
            active.restart();
            if (!pendingHello.isEmpty()) {
                const auto hello = pendingHello;
                pendingHello.clear();
                process(MessageType::VERSION_EXCHANGE, hello);
            }
            return;
        }
        if (!exchanged) {
            VersionExchange hello;
            if (type != MessageType::VERSION_EXCHANGE || !hello.decode(payload)
                || !appVersionMatches(hello.appVersion)) { abort(); return; }
            exchanged = true;
            access.viewOnly = hello.viewOnly || !access.allowControl;
            access.userInitiated = hello.userInitiated;
            VersionExchangeResponse reply;
            reply.appVersion = QCoreApplication::applicationVersion();
            reply.serverName = QStringLiteral("UltraDesktop");
            reply.serverOS = QStringLiteral("Windows");
            if (mode == Mode::Password) {
                reply.iterations = 100000;
                reply.keyLength = 32;
                reply.saltHex = QString::fromLatin1(salt.toHex());
            } else if (mode != Mode::Passwordless) { abort(); return; }
            send(MessageType::VERSION_EXCHANGE_RESPONSE, reply);
            if (mode == Mode::Passwordless) authenticate(Authentication::ExplicitPasswordless);
            return;
        }
        if (!access.mayView()) {
            AuthenticationRequest request;
            if (mode != Mode::Password || type != MessageType::AUTHENTICATION_REQUEST
                || !request.decode(payload) || expected.size() != 32) { abort(); return; }
            const auto hash = QByteArray::fromHex(request.passwordHash.toLatin1());
            const bool allowed = request.username.trimmed() == username && hash.size() == expected.size()
                && request.passwordHash.size() == 64 && hash.toHex() == request.passwordHash.toLatin1()
                && !CRYPTO_memcmp(hash.constData(), expected.constData(), 32);
            expected.fill(0);
            authenticate(allowed ? Authentication::PasswordVerified : Authentication::Refused);
            return;
        }
        if (type == MessageType::LOGIN_ENVELOPE && onEnvelope) {
            onEnvelope(payload);
            return;
        }
        if (type == MessageType::HEARTBEAT_RESPONSE) { active.restart(); return; }
        if (access.mayControl() && lastState == DesktopState::Ready
            && (type == MessageType::KEYBOARD_EVENT || type == MessageType::MOUSE_EVENT)) {
            BaseMessage input;
            input.data = payload;
            onInput(Protocol::createMessage(type, input));
        }
    }
    bool prepare(const AccessSettings& config) {
        if (!validSettings(config)) return false;
        mode = config.mode;
        access.allowLogin = true;
        access.allowControl = !config.viewOnly;
        if (mode == Mode::Passwordless) return true;
        if (mode != Mode::Password) return false;
        username = QString::fromWCharArray(config.appUser).trimmed();
        if (username.isEmpty() || !config.appSecret.password[0]) return false;
        salt.resize(32);
        if (RAND_bytes(reinterpret_cast<unsigned char*>(salt.data()), 32) != 1) return false;
        auto secret = QString::fromWCharArray(config.appSecret.password);
        auto input = secret.toUtf8();
        input.append(username.toUtf8());
        secret.fill(QChar());
        expected = QPasswordDigestor::deriveKeyPbkdf2(QCryptographicHash::Sha256, input, salt, 100000, 32);
        input.fill(0);
        return expected.size() == 32;
    }
    QByteArray salt;

public:
    Access access;
    const quint64 id = QRandomGenerator::system()->generate64();
    std::function<void()> onAuthorized;
    std::function<void(const QByteArray&)> onInput;
    std::function<void(const QByteArray&)> onEnvelope;
    std::function<bool(const QByteArray&)> onPair;
    bool pendingApproval = false;
    void notify(MessageType type, const QByteArray& data) {
        BaseMessage message;
        message.data = data;
        send(type, message);
    }
    bool authorize(const AccessSettings& record) {
        if (!isEncrypted() || !prepare(record)
            || peerCertificate().digest(QCryptographicHash::Sha256)
                != QByteArray(reinterpret_cast<const char*>(record.device), 32)) return false;
        pendingApproval = false;
        access.paired = true;
        waitingForAck = true;
        active.restart();
        notify(MessageType::DEVICE_APPROVAL, QByteArray(1, char(1)));
        drain();
        return true;
    }
    explicit Peer(QObject* parent, LoginThrottle* guard = nullptr) : QSslSocket(parent), throttle(guard) {}
    ~Peer() override { expected.fill(0); }

    bool start(qintptr descriptor, const QSslCertificate& certificate, const QSslKey& key,
               const QByteArray& pin, std::function<bool(AccessSettings&)> loadConfig) {
        if (!setSocketDescriptor(descriptor)) return false;
        active.start();
        setReadBufferSize(32768);
        if (pin.size() != 32) return false;
        auto config = sslConfiguration();
        config.setLocalCertificate(certificate);
        config.setPrivateKey(key);
        config.setProtocol(QSsl::TlsV1_2OrLater);
        config.setPeerVerifyMode(QSslSocket::VerifyPeer);
        config.setCaCertificates({});
        config.setSslOption(QSsl::SslOptionDisableSessionSharing, true);
        setSslConfiguration(config);
        connect(this, &QSslSocket::sslErrors, this, [this, pin](const QList<QSslError>& errors) {
            if (!onPair && peerCertificate().digest(QCryptographicHash::Sha256) != pin) return;
            for (const auto& error : errors)
                if (error.error() != QSslError::SelfSignedCertificate
                    && error.error() != QSslError::SelfSignedCertificateInChain
                    && error.error() != QSslError::CertificateUntrusted) return;
            ignoreSslErrors(errors);
        });
        connect(this, &QSslSocket::encrypted, this, [this, pin, loadConfig] {
            const auto peer = peerCertificate();
            if (peer.isNull()
                || peer.expiryDate() < QDateTime::currentDateTimeUtc()
                || peer.effectiveDate() > QDateTime::currentDateTimeUtc()) { abort(); return; }
            const auto device = peer.digest(QCryptographicHash::Sha256);
            if (device != pin) {
                if (device.size() != 32 || !onPair || !onPair(device)) { abort(); return; }
                pendingApproval = true;
                notify(MessageType::DEVICE_APPROVAL, QByteArray(1, char(0)));
                return;
            }
            AccessSettings record;
            if (!loadConfig(record) || !authorize(record)) abort();
        });
        connect(this, &QSslSocket::readyRead, this, [this] {
            buffer += readAll();
            if (buffer.size() > 65536) { abort(); return; }
            drain();
        });
        startServerEncryption();
        return true;
    }

    void tick() {
        if (active.hasExpired((pendingApproval || waitingForAck) ? 90000 : NetworkConstants::HeartbeatTimeout)) { abort(); return; }
        if (access.mayView() && heartbeat.hasExpired(NetworkConstants::HeartbeatInterval)) {
            send(MessageType::HEARTBEAT, BaseMessage{});
            heartbeat.restart();
        }
    }
    void report(DesktopState state) {
        if (!access.mayView() || (announced && lastState == state)) return;
        announced = true;
        lastState = state;
        BaseMessage message;
        message.data.append(static_cast<char>(state));
        message.data.append(static_cast<char>(!access.mayControl()));
        send(MessageType::DESKTOP_STATE, message);
    }
    void present(const QByteArray& frame) {
        if (!access.mayView() || bytesToWrite() + encryptedBytesToWrite() > 256 * 1024) return;
        write(frame);
        report(DesktopState::Ready);
    }
};
}
