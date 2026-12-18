#pragma once

#include <functional>
#include <optional>
#include <string>
#include <utility>

#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QElapsedTimer>
#include <QtCore/QRandomGenerator>
#include <QtCore/QUuid>
#include <QtNetwork/QSslConfiguration>
#include <QtNetwork/QSslSocket>

#include "common/config/NetworkConstants.h"
#include "common/config/ProtocolConstants.h"
#include "common/network/AccessProof.h"
#include "common/network/Protocol.h"
#include "common/platform/LoopbackIdentity.h"
#include "server/clienthandler/AuthHandler.h"
#include "AccessPolicy.h"
#include "AgentPacket.h"
#include "UpdatePolicy.h"
#include "Vault.h"

namespace Unattended {

// 仅服务进程内使用。持有进程句柄以便识别退出后的 PID 复用。
// 绑定只来自本机控制台用户的配置或轮询管道，不能由 TCP 请求创建。
class LocalFrontend {
    Handle process;
    Target desktop;
    QByteArray device;
    std::wstring imageName = L"UltraDesktop.exe";
#ifdef UD_TEST_IDENTITY
    QByteArray testDigest;
#endif
public:
    LocalFrontend() = default;
#ifdef UD_TEST_IDENTITY
    LocalFrontend(const wchar_t* name, const QByteArray& digest) : imageName(name), testDigest(digest) {}
#endif

    [[nodiscard]] bool active(const Target& current) const {
        return process && WaitForSingleObject(process.value, 0) == WAIT_TIMEOUT
            && current.isUnlockedConsole() && desktop == current;
    }
    [[nodiscard]] bool owns(DWORD pid, const Target& current) const {
        return pid && active(current) && GetProcessId(process.value) == pid;
    }

    [[nodiscard]] bool bind(DWORD pid, const QByteArray& digest, const Target& current) {
        if (!pid || digest.size() != 32 || digest == QByteArray(32, 0) || !current.isUnlockedConsole())
            return false;
        if (active(current)) return matches(pid, digest, current);

        // 进程句柄、令牌及会话由系统查询。管道模拟令牌或客户端声明不能代替进程身份。
        Handle candidate(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
        Handle token;
        DWORD session{}, size{};
        if (!candidate || !OpenProcessToken(candidate.value, TOKEN_QUERY, &token.value)
            || !GetTokenInformation(token.value, TokenSessionId, &session, sizeof(session), &size)
            || session != current.session || tokenSid(token.value) != current.sid) return false;
        std::wstring path(32768, L'\0');
        DWORD length = static_cast<DWORD>(path.size());
        if (!QueryFullProcessImageNameW(candidate.value, 0, path.data(), &length)) return false;
        path.resize(length);
        const auto separator = path.rfind(L'\\');
        if (separator == std::wstring::npos || _wcsicmp(path.c_str() + separator + 1, imageName.c_str())
            || WaitForSingleObject(candidate.value, 0) != WAIT_TIMEOUT) return false;
        if (path.size() < 3 || path[1] != L':' || path[2] != L'\\'
            || GetDriveTypeW(path.substr(0, 3).c_str()) != DRIVE_FIXED) return false;
#ifdef UD_TEST_IDENTITY
        const auto& approved = testDigest;
#else
        const auto approved = UpdatePolicy::registeredFrontend();
#endif
        if (approved.size() != 32 || UpdatePolicy::frontendDigest(QString::fromStdWString(path)) != approved
            || WaitForSingleObject(candidate.value, 0) != WAIT_TIMEOUT) return false;
        process.reset(std::exchange(candidate.value, nullptr));
        desktop = current;
        device = digest;
        return true;
    }

    [[nodiscard]] bool matches(DWORD pid, const QByteArray& digest, const Target& current) const {
        return owns(pid, current) && digest == device;
    }
};

// 每个远程连接独立验证识别码。本机自连另经控制台管道与 TLS 双重核验。
class Peer final : public QSslSocket {
    QByteArray buffer;
    AuthHandler auth;
    LoginThrottle* throttle{};
    Mode mode = Mode::None;
    bool exchanged = false;
    quint32 negotiated = 0;
    std::optional<Target> localTarget;
    DWORD localProcess{};
    QByteArray localDevice;
    static constexpr int LocalVerificationTimeout = 5000;
    QElapsedTimer active;
    QElapsedTimer heartbeat;
    DesktopState lastState = DesktopState::Waiting;
    bool announced = false;
    quint64 clipboardId = 0;

    void subscribe(bool enabled) {
        if (!onClipboard || (clipboardId != 0) == enabled) return;
        // 每次重新开启分配新的标识，旧会话排队中的文件块不能送到新会话。
        if (enabled) {
            clipboardId = QRandomGenerator::system()->generate64();
            if (!clipboardId) return;
        }
        BaseMessage message;
        message.data = QByteArray(1, static_cast<char>(enabled));
        const auto previous = clipboardId;
        if (!enabled) clipboardId = 0;
        onClipboard(previous, Protocol::createMessage(MessageType::CLIPBOARD_SUBSCRIBE, message));
    }

    void send(MessageType type, const IMessageCodec& message) {
        if (isEncrypted()) write(Protocol::createMessage(type, message));
    }
    void authenticate(Authentication result, AuthResult status, const QByteArray& serverProof = {}) {
        access.authentication = result;
        AuthenticationResponse response;
        response.result = status;
        if (access.mayView()) response.sessionId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        if (access.authentication == Authentication::CodeVerified) response.serverProof = serverProof;
        send(MessageType::AUTHENTICATION_RESPONSE, response);
        if (!access.mayView()) { disconnectFromHost(); return; }
        active.start();
        heartbeat.start();
        onAuthorized();
    }
    void drain() {
        if (isLocal() && !localProcess) return;
        while (!buffer.isEmpty() && state() == ConnectedState) {
            MessageHeader header;
            QByteArray payload;
            const auto size = Protocol::parseMessage(buffer, header, payload);
            if (buffer.size() >= ProtocolConstants::SerializedHeaderSize && size != 0) {
                const auto limit = subscription() && header.type == MessageType::CLIPBOARD_DATA
                    ? AgentPacket::MaxSharedSize : AgentPacket::MaxInputSize;
                if (header.length > limit - ProtocolConstants::SerializedHeaderSize) { abort(); return; }
            }
            if (size < 0) break;
            if (!size) { abort(); return; }
            buffer.remove(0, size);
            process(header.type, payload);
        }
    }
    void process(MessageType type, const QByteArray& payload) {
        if (!isEncrypted() || (isLocal() && !localProcess)) { abort(); return; }
        if (!exchanged) {
            if (type != MessageType::VERSION_EXCHANGE) { abort(); return; }
            VersionExchange hello;
            VersionExchangeResponse reply;
            reply.appVersion = QCoreApplication::applicationVersion();
            reply.serverName = QStringLiteral("UltraDesktop");
            reply.serverOS = QStringLiteral("Windows");
            reply.unattended = true;
            reply.rdcp = Rdcp::serviceOffer();
            reply.status = hello.decode(payload)
                ? Rdcp::negotiate(hello.appVersion, hello.rdcp, reply.appVersion, reply.rdcp, negotiated)
                : Rdcp::Status::Malformed;
            if (reply.status != Rdcp::Status::Ok) {
                send(MessageType::VERSION_EXCHANGE_RESPONSE, reply);
                disconnectFromHost();
                return;
            }
            if ((hello.clientName == QString::fromLatin1(ProtocolConstants::SelfClientName)) != isLocal()
                || (isLocal() && (!matchesDesktop(onLocalConnection()) || active.hasExpired(LocalVerificationTimeout)))) {
                abort();
                return;
            }
            exchanged = true;
            access.viewOnly = hello.viewOnly || !access.allowControl;
            access.userInitiated = hello.userInitiated;
            access.allowLogin = !isLocal() && (negotiated & Rdcp::WindowsLogin);
            if (isLocal()) {
                send(MessageType::VERSION_EXCHANGE_RESPONSE, reply);
                authenticate(Authentication::LocalConsole, AuthResult::SUCCESS);
                return;
            }
            if (mode != Mode::AccessCode) {
                send(MessageType::VERSION_EXCHANGE_RESPONSE, reply);
                authenticate(Authentication::Refused, AuthResult::ACCESS_DENIED);
                return;
            }
            reply.iterations = AccessProof::Iterations;
            reply.keyLength = AccessProof::Bytes;
            reply.saltHex = QString::fromLatin1(auth.salt().toHex());
            send(MessageType::VERSION_EXCHANGE_RESPONSE, reply);
            return;
        }
        if (!access.mayView()) {
            AuthenticationRequest request;
            if (mode != Mode::AccessCode || type != MessageType::AUTHENTICATION_REQUEST
                || !auth.isConfigured()) { abort(); return; }
            QByteArray proof;
            const auto result = auth.authenticate(request.decode(payload) ? request.passwordHash : QString{},
                                                  proof, throttle);
            authenticate(result == AuthResult::SUCCESS ? Authentication::CodeVerified : Authentication::Refused,
                         result, proof);
            return;
        }
        if (type == MessageType::VERSION_EXCHANGE) { abort(); return; }
        if (!Rdcp::allows(negotiated, type)) return;
        if (type == MessageType::LOGIN_CANCEL || type == MessageType::LOGIN_REQUEST) {
            if (!nativeSignIn() || payload.size() != 32) return;
            if (type == MessageType::LOGIN_CANCEL && onCancel) onCancel(payload);
            if (type == MessageType::LOGIN_REQUEST && onRequest) onRequest(payload);
            return;
        }
        if (type == MessageType::LOGIN_ENVELOPE && access.maySignIn() && onEnvelope) {
            onEnvelope(payload);
            return;
        }
        if (type == MessageType::HEARTBEAT_RESPONSE) { active.restart(); return; }
        if (!isLocal() && access.mayControl() && lastState == DesktopState::Ready) {
            if (type == MessageType::CLIPBOARD_SUBSCRIBE) {
                if (payload == QByteArray(1, char(1))) subscribe(true);
                else if (payload == QByteArray(1, char(0))) subscribe(false);
                return;
            }
            if (subscription() && AgentPacket::fromClient(type, payload)) {
                BaseMessage data;
                data.data = payload;
                onClipboard(clipboardId, Protocol::createMessage(type, data));
                return;
            }
        }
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
        access.allowControl = !config.viewOnly;
        if (mode != Mode::AccessCode) return true; // 只允许回复版本与拒绝信息。
        auto secret = QString::fromWCharArray(config.appSecret.password);
        const auto configured = auth.configure(secret, localCertificate().digest(QCryptographicHash::Sha256));
        secret.fill(QChar());
        return configured;
    }

public:
    Access access;
    // 恢复期间若原会话身份发生变化，本连接不能随后看到同账户的新桌面。
    bool recoveryFailed = false;
    const quint64 id = QRandomGenerator::system()->generate64();
    std::function<void()> onAuthorized;
    std::function<void(const QByteArray&)> onInput;
    std::function<void(quint64, const QByteArray&)> onClipboard;
    [[nodiscard]] quint64 subscription() const {
        return (negotiated & Rdcp::Clipboard) && !isLocal() && access.mayControl()
            && lastState == DesktopState::Ready ? clipboardId : 0;
    }
    void unsubscribe() { subscribe(false); }
    std::function<void(const QByteArray&)> onEnvelope;
    std::function<void(const QByteArray&)> onCancel;
    std::function<void(const QByteArray&)> onRequest;
    [[nodiscard]] bool nativeSignIn() const {
        return access.maySignIn() && !isLocal() && (negotiated & Rdcp::NativeSignIn);
    }
    [[nodiscard]] bool mayRecover() const {
        return nativeSignIn() && access.mayControl() && (negotiated & Rdcp::RdpRecovery)
            && !recoveryFailed && state() == ConnectedState && isEncrypted();
    }
    std::function<Target()> onLocalConnection;
    [[nodiscard]] bool isLocal() const { return localTarget.has_value(); }
    [[nodiscard]] bool matchesDesktop(const Target& current) const {
        return localTarget && *localTarget == current && current.isUnlockedConsole();
    }
    [[nodiscard]] bool desktopAllowed(const LocalFrontend& frontend, const Target& current,
                                      bool remoteGrant) const {
        if (state() != ConnectedState || !access.mayView() || recoveryFailed) return false;
        if (!isLocal()) return remoteGrant;
        return matchesDesktop(current) && frontend.matches(localProcess, localDevice, current);
    }
    [[nodiscard]] DWORD authorizeLocal(const LocalFrontend& frontend, DWORD caller,
                                       const Request& request, const Target& current, bool viewOnly) {
        const QByteArray device(reinterpret_cast<const char*>(request.device), 32);
        if (!matchesDesktop(current) || localProcess
            || request.command != Command::LocalSession || request.port != localPort()
            || request.nonce != peerPort() || !LocalDesktop::isLoopbackPair(*this)
            || active.hasExpired(LocalVerificationTimeout)
            || !frontend.matches(caller, device, current)) return ERROR_ACCESS_DENIED;
        if (!isEncrypted()) return ERROR_RETRY;
        if (peerCertificate().digest(QCryptographicHash::Sha256) != device
            || LocalDesktop::peerProcessId(*this) != caller) return ERROR_ACCESS_DENIED;
        access.allowControl = !viewOnly;
        localProcess = caller;
        localDevice = device;
        drain();
        return state() == ConnectedState ? ERROR_SUCCESS : ERROR_ACCESS_DENIED;
    }
    void notify(MessageType type, const QByteArray& data) {
        if (!Rdcp::allows(negotiated, type)) return;
        BaseMessage message;
        message.data = data;
        send(type, message);
    }
    explicit Peer(QObject* parent, LoginThrottle* guard = nullptr) : QSslSocket(parent), throttle(guard) {}

    bool start(qintptr descriptor, const QSslCertificate& certificate, const QSslKey& key,
               std::function<bool(AccessSettings&)> loadConfig) {
        if (!setSocketDescriptor(descriptor)) return false;
        // 先锁定分支，避免环回连接在本机身份验证失败后改用远程认证流程。
        if (onLocalConnection && LocalDesktop::isLoopbackPair(*this)) {
            localTarget = onLocalConnection();
            if (!localTarget->isUnlockedConsole()) return false;
        }
        active.start();
        setReadBufferSize(32768);
        auto config = sslConfiguration();
        config.setLocalCertificate(certificate);
        config.setPrivateKey(key);
        config.setProtocol(QSsl::TlsV1_2OrLater);
        // 仅自连需要终端证书。外部连接由控制端验证服务端身份，服务校验每连接的识别码证明。
        config.setPeerVerifyMode(isLocal() ? QSslSocket::VerifyPeer : QSslSocket::VerifyNone);
        config.setCaCertificates({});
        config.setSslOption(QSsl::SslOptionDisableSessionSharing, true);
        setSslConfiguration(config);
        connect(this, &QSslSocket::sslErrors, this, [this](const QList<QSslError>& errors) {
            if (!isLocal()) return;
            for (const auto& error : errors)
                if (error.error() != QSslError::SelfSignedCertificate
                    && error.error() != QSslError::SelfSignedCertificateInChain
                    && error.error() != QSslError::CertificateUntrusted) return;
            ignoreSslErrors(errors);
        });
        connect(this, &QSslSocket::encrypted, this, [this, loadConfig] {
            if (isLocal()) {
                const auto peer = peerCertificate();
                const auto now = QDateTime::currentDateTimeUtc();
                if (peer.isNull() || peer.expiryDate() < now || peer.effectiveDate() > now) abort();
                return;
            }
            AccessSettings record;
            if (!loadConfig(record) || !prepare(record)) abort();
        });
        connect(this, &QSslSocket::readyRead, this, [this] {
            buffer += readAll();
            if (buffer.size() > (subscription() ? AgentPacket::MaxSharedSize + 65536u : 65536u)) {
                abort();
                return;
            }
            drain();
        });
        startServerEncryption();
        return true;
    }

    void tick() {
        if (isLocal() && !exchanged && active.hasExpired(LocalVerificationTimeout)) { abort(); return; }
        if (active.hasExpired(NetworkConstants::HeartbeatTimeout)) { abort(); return; }
        if (access.mayView() && heartbeat.hasExpired(NetworkConstants::HeartbeatInterval)) {
            send(MessageType::HEARTBEAT, BaseMessage{});
            heartbeat.restart();
        }
    }
    void report(DesktopState state) {
        if (!access.mayView() || (announced && lastState == state)) return;
        announced = true;
        if (state != DesktopState::Ready) unsubscribe();
        lastState = state;
        BaseMessage message;
        message.data.append(static_cast<char>(state));
        message.data.append(static_cast<char>(!access.mayControl()));
        send(MessageType::DESKTOP_STATE, message);
    }
    bool presentSignIn(const QByteArray& frame) {
        if (!nativeSignIn() || frame.isEmpty() || bytesToWrite() + encryptedBytesToWrite() > 256 * 1024) return false;
        if (write(frame) != frame.size()) { abort(); return false; }
        report(DesktopState::NativeSignIn);
        return true;
    }
    void present(const QByteArray& frame) {
        if (!access.mayView() || bytesToWrite() + encryptedBytesToWrite() > 256 * 1024) return;
        write(frame);
        report(DesktopState::Ready);
    }
};
}
