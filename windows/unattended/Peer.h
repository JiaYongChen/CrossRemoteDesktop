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

// 每台受控电脑仅绑定一个设备，所有连接共享失败计数。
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
    void process(MessageType type, const QByteArray& payload) {
        if (!isEncrypted() || !access.paired) { abort(); return; }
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
        if (type == MessageType::HEARTBEAT_RESPONSE) { active.restart(); return; }
        if (access.mayControl() && lastState == DesktopState::Ready
            && (type == MessageType::KEYBOARD_EVENT || type == MessageType::MOUSE_EVENT)) {
            BaseMessage input;
            input.data = payload;
            onInput(Protocol::createMessage(type, input));
        }
    }
    bool prepare(const Binding& binding) {
        if (!binding.enabled) return false;
        mode = binding.data.mode;
        access.allowLogin = !binding.suspended;
        access.allowControl = !binding.data.viewOnly;
        if (mode == Mode::Passwordless) return true;
        if (mode != Mode::Password) return false;
        username = QString::fromWCharArray(binding.data.appUser).trimmed();
        if (username.isEmpty() || !binding.data.appSecret.password[0]) return false;
        salt.resize(32);
        if (RAND_bytes(reinterpret_cast<unsigned char*>(salt.data()), 32) != 1) return false;
        auto secret = QString::fromWCharArray(binding.data.appSecret.password);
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
    explicit Peer(QObject* parent, LoginThrottle* guard = nullptr) : QSslSocket(parent), throttle(guard) {}
    ~Peer() override { expected.fill(0); }

    bool start(qintptr descriptor, const QSslCertificate& certificate, const QSslKey& key,
               const QByteArray& pin, std::function<bool(Binding&)> loadBinding) {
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
            if (peerCertificate().digest(QCryptographicHash::Sha256) != pin) return;
            for (const auto& error : errors)
                if (error.error() != QSslError::SelfSignedCertificate
                    && error.error() != QSslError::SelfSignedCertificateInChain
                    && error.error() != QSslError::CertificateUntrusted) return;
            ignoreSslErrors(errors);
        });
        connect(this, &QSslSocket::encrypted, this, [this, pin, loadBinding] {
            const auto peer = peerCertificate();
            if (peer.isNull() || peer.digest(QCryptographicHash::Sha256) != pin
                || peer.expiryDate() < QDateTime::currentDateTimeUtc()
                || peer.effectiveDate() > QDateTime::currentDateTimeUtc()) { abort(); return; }
            Binding record;
            if (!loadBinding(record) || memcmp(record.data.device, pin.constData(), 32)
                || !prepare(record)) { abort(); return; }
            access.paired = true;
        });
        connect(this, &QSslSocket::readyRead, this, [this] {
            buffer += readAll();
            if (buffer.size() > 65536) { abort(); return; }
            while (!buffer.isEmpty() && state() == ConnectedState) {
                MessageHeader header;
                QByteArray payload;
                const auto size = Protocol::parseMessage(buffer, header, payload);
                if (size < 0) break;
                if (!size || size > 8192) { abort(); return; }
                buffer.remove(0, size);
                process(header.type, payload);
            }
        });
        startServerEncryption();
        return true;
    }

    void tick() {
        if (active.hasExpired(NetworkConstants::HeartbeatTimeout)) { abort(); return; }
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
