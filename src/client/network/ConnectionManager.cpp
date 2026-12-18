#include "ConnectionManager.h"

#include <openssl/crypto.h>

#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#ifdef Q_OS_WIN
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QSaveFile>
#endif
#include <QtCore/QTimer>

#include "client/network/ServerTrustStore.h"
#include "client/network/TcpClient.h"
#include "common/config/NetworkConstants.h"
#include "common/config/ProtocolConstants.h"
#include "common/config/RemoteAccessSettings.h"
#include "common/config/SettingsManager.h"
#include "common/crypto/AccessKey.h"
#include "common/error/RdError.h"
#include "common/logging/LoggingCategories.h"
#include "common/network/AccessProof.h"
#include "common/network/Rdcp.h"
#ifdef Q_OS_WIN
#include <QtConcurrent/QtConcurrentRun>
#include "common/platform/DeviceIdentity.h"
#include "common/platform/LoopbackIdentity.h"
#include "LocalServiceClient.h"
#endif

namespace {
// 服务端只回传在被控端主动复制的文件，不能主动读取控制端文件。
bool serviceClipboardReply(MessageType type) {
    return type == MessageType::CLIPBOARD_DATA || type == MessageType::CLIPBOARD_FILE_CHUNK
        || type == MessageType::FILE_TRANSFER_CHUNK || type == MessageType::FILE_TRANSFER_CANCEL;
}

bool serviceClipboardRequest(MessageType type) {
    return type == MessageType::CLIPBOARD_DATA || type == MessageType::CLIPBOARD_FILE_REQUEST
        || type == MessageType::FILE_TRANSFER_INIT || type == MessageType::FILE_TRANSFER_ACK
        || type == MessageType::FILE_TRANSFER_CANCEL;
}
} // namespace

ConnectionManager::ConnectionManager(QObject* parent, SettingsManager* settings)
    : QObject(parent)
    , m_tcpClient(nullptr)
    , m_currentPort(0)
    , m_connectionTimer(new QTimer(this))
    , m_reconnectTimer(new QTimer(this))
    , m_autoReconnect(false)
    , m_reconnectInterval(NetworkConstants::DefaultReconnectInterval)
    , m_maxReconnectAttempts(NetworkConstants::DefaultMaxReconnectAttempts)
    , m_currentReconnectAttempts(0)
    , m_connectionTimeout(NetworkConstants::DefaultConnectionTimeout) {
    if ( settings ) {
        m_trustStore = std::make_unique<ServerTrustStore>(*settings);
    }
    setupTcpClient();

    m_connectionTimer->setSingleShot(true);
    m_connectionTimer->setInterval(m_connectionTimeout);
    connect(m_connectionTimer, &QTimer::timeout, this, &ConnectionManager::onConnectionTimeout);

    m_reconnectTimer->setSingleShot(true);
    connect(m_reconnectTimer, &QTimer::timeout, this, &ConnectionManager::onReconnectTimer);
}

ConnectionManager::~ConnectionManager() {
    m_connectionTimer->stop();
    m_reconnectTimer->stop();

    if ( m_tcpClient ) {
        m_tcpClient->disconnect();
    }

    cleanupConnection();
}

// ═══════════════════════════════════════════════════════════════════
// 连接控制
// ═══════════════════════════════════════════════════════════════════

void ConnectionManager::connectToHost(const QString& host, int port) {
    // 显式连接请求是新的用户意图：复位残留标记，若存在活动连接则硬断旧连接
    m_userInitiatedDisconnect = false;
    if ( m_tcpClient && (m_tcpClient->isConnected() || m_connectionTimer->isActive()) ) {
        disconnectFromHost();         // 停定时器 + 置用户主动标记
        m_tcpClient->abort();         // abort 仅 Connected 状态同步触发 onTcpDisconnected；
        m_userInitiatedDisconnect = false;  // Connecting 状态下标记未被消费，显式清除
    }

    stopAutoReconnect();
    m_currentReconnectAttempts = 0;
#ifdef Q_OS_WIN
    m_self = m_hasListenerStatus && LocalDesktop::isSelfHost(host);
#endif
    // 新连接开始前复位认证状态（认证参数每连接由服务端重新下发）
    m_authenticated = false;
    m_desktopAllowsClipboard = false;
    updateClipboardState();

    emit connecting();
    m_userInitiated = true;
    startConnection(host, port);
}

void ConnectionManager::disconnectFromHost() {
    ++m_attempt;
    stopAutoReconnect();
    m_reconnectArmed = false;

    // 无活动连接（已断开或从未连接）→ 幂等返回，无 disconnected 信号会来
    if ( !m_tcpClient || (!m_tcpClient->isConnected() && !m_connectionTimer->isActive()) ) {
        return;
    }

    m_currentReconnectAttempts = 0;
    m_connectionTimer->stop();
    m_userInitiatedDisconnect = true;
    updateClipboardState();

    m_tcpClient->disconnectFromHost();
}

void ConnectionManager::startConnection(const QString& host, int port) {
    ++m_attempt;
    m_attemptEnded = false;
    m_selfVerified = false;
    m_desktopAllowsClipboard = false;
    m_versionReceived = false;
    m_negotiated = 0;
    m_unattended = false;
    m_systemSignIn = false;
    m_expectedProof.clear();
    m_proofDigest.clear();
    m_initialCertificate.reset();
    m_currentHost = host;
    m_currentPort = port;

    m_connectionTimer->start(m_connectionTimeout);
#ifdef Q_OS_WIN
    m_initialPin.clear();
    if (m_self) {
        startSelfConnection();
        return;
    }
#endif
    // 只检查本地记录能否读取且内部一致。快照不交给 TLS，防止旧证书参与新握手。
    const auto targetPort = static_cast<quint16>(port);
    if (m_trustStore) {
        const auto endpoint = ServerTrustStore::endpointFor(host, targetPort);
        if (m_trustStore->unreadable(endpoint)) {
            onTcpError(RdError(ErrorCode::NetworkTlsError, tr("无法核验或保存服务端身份。"), "ConnectionManager"));
            return;
        }
        m_initialCertificate = m_trustStore->storedCertificate(endpoint);
    }
#ifdef Q_OS_WIN
    m_initialPin = Unattended::serverPin(host, targetPort);
    if (!m_initialPin.isEmpty() && (m_initialPin.size() != QCryptographicHash::hashLength(QCryptographicHash::Sha256)
        || (m_initialCertificate && m_initialCertificate->digest(QCryptographicHash::Sha256) != m_initialPin))) {
        onTcpError(RdError(ErrorCode::NetworkTlsError, tr("无法核验或保存服务端身份。"), "ConnectionManager"));
        return;
    }
#endif
    m_tcpClient->connectToHost(host, targetPort);
}

void ConnectionManager::setLocalServiceIdentity(quint16 port, const QByteArray& identity) {
    m_hasListenerStatus = true;
    m_listenerPort = port;
    m_listenerIdentity = identity;
}

void ConnectionManager::failSelfConnection(const QString& reason) {
    onTcpError(RdError(ErrorCode::NetworkTlsError, reason, "ConnectionManager"));
}

#ifdef Q_OS_WIN
void ConnectionManager::startSelfConnection() {
    if (!m_listenerPort || m_listenerPort != m_currentPort) {
        failSelfConnection(tr("未确认本机服务正在目标端口监听。请检查服务器状态和端口。"));
        return;
    }
    if (m_listenerIdentity.size() != 32) {
        failSelfConnection(tr("当前无人值守服务不支持本机自连，请更新服务后重试。"));
        return;
    }
    QtConcurrent::run(LocalServiceClient::certificate, m_listenerPort, m_listenerIdentity)
        .then(this, [this, attempt = m_attempt](const QSslCertificate& certificate) {
            if (attempt != m_attempt || m_attemptEnded) return;
            if (certificate.isNull()) {
                failSelfConnection(tr("无法核验本机服务和当前用户。请在本机解锁 Windows 后重试。"));
                return;
            }
            m_tcpClient->connectToLocalHost(m_currentHost, static_cast<quint16>(m_currentPort), certificate);
        });
}

void ConnectionManager::verifyLocalSession() {
    QtConcurrent::run(LocalServiceClient::authorize, static_cast<quint16>(m_currentPort),
                      m_tcpClient->localPort(), deviceDigest(), peerDigest())
        .then(this, [this, attempt = m_attempt](bool authorized) {
            if (attempt != m_attempt || m_attemptEnded || !isConnected()) return;
            if (!authorized) {
                failSelfConnection(tr("本机服务未能确认连接进程或用户身份，请检查 Windows 登录状态。"));
                return;
            }
            m_selfVerified = true;
            emit connected();
            sendVersionExchange();
        });
}
#endif

// ═══════════════════════════════════════════════════════════════════
// 状态查询
// ═══════════════════════════════════════════════════════════════════

bool ConnectionManager::isConnected() const {
    if ( !m_tcpClient ) return false;
    return m_tcpClient->isConnected();
}

bool ConnectionManager::isAuthenticated() const {
    return m_authenticated;
}

bool ConnectionManager::acceptsDesktopState(const QByteArray& payload) const {
    if (!isAuthenticated() || payload.size() != 2 || quint8(payload[1]) > 1) return false;
    const auto state = static_cast<DesktopState>(quint8(payload[0]));
    if (state <= DesktopState::CaptureStarting) return true;
    if (state <= DesktopState::NativeUnavailable) return nativeSignIn();
    return state <= DesktopState::RdpFailed && payload[1] == 0 && rdpRecovery();
}

// ═══════════════════════════════════════════════════════════════════
// 配置
// ═══════════════════════════════════════════════════════════════════

void ConnectionManager::setClipboardEnabled(bool enabled) {
    m_clipboardEnabled = enabled;
    updateClipboardState();
}

void ConnectionManager::updateClipboardState() {
    const bool active = m_clipboardEnabled && (m_negotiated & Rdcp::Clipboard)
        && m_authenticated && !m_userInitiatedDisconnect
        && !m_self && !m_viewOnly && (!isUnattended() || m_desktopAllowsClipboard);
    if (active == m_clipboardActive) return;
    m_clipboardActive = active;
    // 仅用户主动切换时需要退订，锁屏、断线时服务会自行清理。
    if ((m_negotiated & Rdcp::Clipboard) && m_authenticated && isUnattended() && m_desktopAllowsClipboard && isConnected()) {
        BaseMessage request;
        request.data = QByteArray(1, static_cast<char>(active));
        m_tcpClient->sendMessage(MessageType::CLIPBOARD_SUBSCRIBE, request);
    }
    emit clipboardActiveChanged(active);
}

void ConnectionManager::setColorDepth(int depth) {
    m_colorDepth = qBound(16, depth, 32);
}

void ConnectionManager::setImageQuality(int quality) {
    m_imageQuality = qBound(1, quality, 100);
}

void ConnectionManager::setAutoReconnect(bool enable) {
    m_autoReconnect = enable;
    if ( !enable ) {
        stopAutoReconnect();
        m_reconnectArmed = false;
        m_currentReconnectAttempts = 0;
    }
}

void ConnectionManager::setReconnectInterval(int msecs) {
    m_reconnectInterval = qMax(1000, msecs);
}

void ConnectionManager::setConnectionTimeout(int msecs) {
    m_connectionTimeout = qMax(1000, msecs);
    if ( m_connectionTimer ) {
        m_connectionTimer->setInterval(m_connectionTimeout);
    }
}

// ═══════════════════════════════════════════════════════════════════
// 自动重连 — 单一决策点（调用方不预置状态，以返回值驱动）
// ═══════════════════════════════════════════════════════════════════

bool ConnectionManager::startAutoReconnect() {
    if ( !m_autoReconnect || m_currentReconnectAttempts >= m_maxReconnectAttempts ) {
        m_reconnectArmed = false;
        return false;
    }

    // 已有待触发定时器：不重复计数（error+disconnected 双路径去重）
    if ( m_reconnectTimer->isActive() ) {
        return true;
    }

    m_currentReconnectAttempts++;
    m_reconnectTimer->setInterval(m_reconnectInterval);
    m_reconnectTimer->start();
    m_reconnectArmed = true;
    emit reconnecting();
    return true;
}

void ConnectionManager::stopAutoReconnect() {
    m_reconnectTimer->stop();
}

// ═══════════════════════════════════════════════════════════════════
// 事件处理
// ═══════════════════════════════════════════════════════════════════

void ConnectionManager::onTcpConnected() {
    if (m_attemptEnded || m_userInitiatedDisconnect) return;
    stopAutoReconnect();
    m_reconnectArmed = false;
#ifdef Q_OS_WIN
    if (m_self) {
        verifyLocalSession();
        return;
    }
#endif
    emit connected();
    sendVersionExchange();
}

void ConnectionManager::onTcpDisconnected() {
    if (m_attemptEnded) return;
    if (!m_userInitiatedDisconnect && m_self && !m_authenticated) {
        failSelfConnection(tr("本机自连核验未完成。请确认当前用户已在本机解锁 Windows。"));
        return;
    }
    m_attemptEnded = true;
    m_connectionTimer->stop();
    m_authenticated = false;
    m_desktopAllowsClipboard = false;
    updateClipboardState();

    // ── 分支 1：用户主动断开 ──
    if ( m_userInitiatedDisconnect ) {
        m_userInitiatedDisconnect = false;
        m_currentReconnectAttempts = 0;
        cleanupConnection();
        emit disconnected();
        return;
    }

    // ── 分支 2：意外断线 — startAutoReconnect 单一决策点 ──
    // 调用方不预置状态：startAutoReconnect 成功返回则重连定时器已武装（reconnecting 已发射），
    // 失败（!autoReconnect || 预算耗尽）则收敛 disconnected。
    if ( !startAutoReconnect() ) {
        cleanupConnection();
        emit disconnected();
    }
    // 成功路径：重连定时器已武装，等待 onReconnectTimer 发起新连接
}

void ConnectionManager::onTcpError(const RdError& error) {
    if (m_attemptEnded || m_userInitiatedDisconnect) return;
    // abort 可能同步发出 disconnected，Qt 也可能紧接着再报告握手错误。
    m_attemptEnded = true;
    m_connectionTimer->stop();
    RdError failure = error;
    if (m_self && !m_authenticated && error.code == ErrorCode::NetworkConnectionFailed) {
        failure = RdError(ErrorCode::NetworkTlsError,
            tr("本机自连核验未完成，请检查服务状态并解锁 Windows。%1").arg(error.message), "ConnectionManager");
    }
    m_authenticated = false;
    m_desktopAllowsClipboard = false;
    updateClipboardState();
    emit errorOccurred(failure);

    // 确保 socket 回到 UnconnectedState（SocketTimeoutError 等错误不自动转换）
    if ( m_tcpClient ) {
        m_tcpClient->abort();
    }
    if (failure.code == ErrorCode::NetworkTlsError || !startAutoReconnect()) {
        cleanupConnection();
        emit disconnected();
    }
}

void ConnectionManager::onConnectionTimeout() {
    qCWarning(lcClient) << "ConnectionManager: Connection timeout";
    onTcpError(RdError(ErrorCode::NetworkConnectionFailed, tr("连接超时"), "ConnectionManager"));
}

void ConnectionManager::onReconnectTimer() {
    m_userInitiated = false;
    if ( m_currentHost.isEmpty() || m_currentPort <= 0 ) {
        return;
    }
    startConnection(m_currentHost, m_currentPort);
}

// ═══════════════════════════════════════════════════════════════════
// 内部工具
// ═══════════════════════════════════════════════════════════════════

void ConnectionManager::setupTcpClient() {
    m_tcpClient = new TcpClient(this);

    connect(m_tcpClient, &TcpClient::connected, this, &ConnectionManager::onTcpConnected);
    connect(m_tcpClient, &TcpClient::disconnected, this, &ConnectionManager::onTcpDisconnected);
    connect(m_tcpClient, &TcpClient::errorOccurred, this, &ConnectionManager::onTcpError);
    connect(m_tcpClient, &TcpClient::messageReceived, this, &ConnectionManager::onTcpMessageReceived);
}

void ConnectionManager::cleanupConnection() {
    m_connectionTimer->stop();
    stopAutoReconnect();
    m_reconnectArmed = false;
    m_currentReconnectAttempts = 0;
    m_currentHost.clear();
    m_currentPort = 0;
}

// ═══════════════════════════════════════════════════════════════════
// 消息处理
// ═══════════════════════════════════════════════════════════════════

bool ConnectionManager::mayProcessServerMessages() const {
    return !m_attemptEnded && (!m_self || m_selfVerified) && m_tcpClient && m_tcpClient->isConnected();
}

void ConnectionManager::onTcpMessageReceived(MessageType type, const QByteArray& payload) {
    if (!mayProcessServerMessages() || m_userInitiatedDisconnect) return;
    // 旧配对请求、乱序认证、重复握手都不能绕过协商或改写当前连接的能力。
    if (!m_authenticated && type != (m_versionReceived ? MessageType::AUTHENTICATION_RESPONSE
                                                       : MessageType::VERSION_EXCHANGE_RESPONSE)) {
        if (m_self && type == MessageType::LOGIN_CHALLENGE)
            failSelfConnection(tr("本机自连不能代为登录 Windows。"));
        else
            rejectHandshake(Rdcp::Status::Malformed);
        return;
    }
    if (!Rdcp::allows(m_negotiated, type)) return;
    if (type == MessageType::LOGIN_CANCEL || type == MessageType::LOGIN_REQUEST) return;
    if (type == MessageType::LOGIN_CHALLENGE || type == MessageType::LOGIN_RESULT
        || type == MessageType::LOGIN_ENVELOPE) {
        if (m_self) {
            failSelfConnection(tr("本机自连不能代为登录 Windows。"));
            return;
        }
        if (m_authenticated && m_unattended && m_manualConnection && type != MessageType::LOGIN_ENVELOPE)
            emit loginMessage(type, payload);
        return;
    }
    if (type == MessageType::VERSION_EXCHANGE_RESPONSE || type == MessageType::AUTHENTICATION_RESPONSE) {
        if (m_authenticated) return;
    } else {
        if (!m_authenticated) return;
        if ((m_self || m_unattended) && type != MessageType::DESKTOP_STATE && type != MessageType::SCREEN_DATA
            && !(m_clipboardActive && serviceClipboardReply(type))) return;
    }

    // 剪贴板和所有文件相关消息必须共享同一授权状态，包括仅查看和断线重连。
    if (!m_clipboardActive && (serviceClipboardReply(type) || serviceClipboardRequest(type))) return;
    if (type == MessageType::DESKTOP_STATE) {
        if (!isUnattended() || !acceptsDesktopState(payload)) {
            disconnectFromHost();
            return;
        }
        m_systemSignIn = quint8(payload[0]) != quint8(DesktopState::Ready);
        m_desktopAllowsClipboard = !m_systemSignIn && payload[1] == 0;
        updateClipboardState();
    }

    switch ( type ) {
        case MessageType::VERSION_EXCHANGE_RESPONSE:
            handleVersionExchangeResponse(payload);
            break;
        case MessageType::AUTHENTICATION_RESPONSE:
            handleAuthenticationResponse(payload);
            break;
        default:
            emit messageReceived(type, payload);
            break;
    }
}

void ConnectionManager::rejectHandshake(Rdcp::Status status, const VersionExchangeResponse* response) {
    QString reason;
    switch (status) {
    case Rdcp::Status::Incompatible:
        reason = tr("两端的 RDCP 协议版本不兼容，请升级使用较旧协议的一端。");
        break;
    case Rdcp::Status::MissingCapability:
        reason = tr("缺少本次连接必需的协议功能，请更新控制端和被控端。");
        break;
    case Rdcp::Status::UnsafeVersion:
        reason = tr("应用版本低于安全要求，请更新控制端和被控端。");
        break;
    default:
        reason = tr("无法识别握手数据。请检查目标端口并更新旧版应用或服务。");
        break;
    }
    // 只显示严格解析过的版本号，不展示对端提供的任意文本。
    const auto local = tr("本机技术版本 %1，RDCP %2").arg(QCoreApplication::applicationVersion()).arg(Rdcp::Version);
    QString details = local;
    if (response && AppVersion::parse(response->appVersion))
        details += tr("\n远程技术版本 %1，RDCP %2").arg(response->appVersion).arg(response->rdcp.version);
    qCWarning(lcClient) << "RDCP handshake rejected" << static_cast<int>(status) << details;
    emit versionMismatched(reason, details);
    disconnectFromHost();
}

void ConnectionManager::handleVersionExchangeResponse(const QByteArray& data) {
    VersionExchangeResponse response;
    if (!response.decode(data)) {
        rejectHandshake(Rdcp::Status::Malformed);
        return;
    }

    // 必须独立校验对端的能力与最低安全版本。拒绝响应永远不能触发凭据发送。
    auto status = Rdcp::negotiate(response.appVersion, response.rdcp, QCoreApplication::applicationVersion(),
                                  Rdcp::Offer{}, m_negotiated);
    if (status == Rdcp::Status::Ok) status = response.status;
    if (status == Rdcp::Status::Ok && ((m_self && !response.unattended)
        || (response.unattended && !(response.rdcp.required & Rdcp::DesktopState)))) {
        status = Rdcp::Status::MissingCapability;
    }
    if (status != Rdcp::Status::Ok) {
        m_negotiated = 0;
        rejectHandshake(status, &response);
        return;
    }

    m_versionReceived = true;
    m_unattended = response.unattended;
    m_systemSignIn = m_unattended;
    if (m_self) {
        if (!m_selfVerified || !response.saltHex.isEmpty() || response.iterations || response.keyLength)
            failSelfConnection(tr("本机服务未确认自连身份，已停止发送凭据。"));
        return;
    }

    if (m_unattended && response.saltHex.isEmpty()) {
        emit authenticationFailed(AuthResult::ACCESS_DENIED, tr("请先在被控端初始化识别码。"));
        disconnectFromHost();
        return;
    }
    const QByteArray salt = QByteArray::fromHex(response.saltHex.toLatin1());
    if (salt.size() != AccessProof::Bytes || salt.toHex() != response.saltHex.toLower().toLatin1()
        || response.iterations != AccessProof::Iterations || response.keyLength != AccessProof::Bytes) {
        const RdError error(ErrorCode::DecodeFailed,
                            tr("版本交换响应认证参数越界"), "ConnectionManager");
        qCWarning(lcClient) << error.logLabel()
                            << "iterations:" << response.iterations << "keyLength:" << response.keyLength;
        emit errorOccurred(error);
        disconnectFromHost();
        return;
    }

    // 认证参数仅用于本次派生，不缓存（每连接由服务端重新下发）
    if (!RemoteAccessSettings::validCode(m_accessCode)) {
        emit authenticationFailed(AuthResult::INVALID_CREDENTIALS, tr("请输入被控端的 12 位识别码。"));
        disconnectFromHost();
        return;
    }
    sendAuthenticationRequest(salt);
}

// 仅在服务端证明通过后调用。握手期间被删除或替换的记录不能被旧连接覆盖。
bool ConnectionManager::saveVerifiedPeer() {
    if (!m_tcpClient->matchesProofCertificate(m_proofDigest)) return false;
    const auto peer = m_tcpClient->peerCertificate();
    const auto& saved = m_initialCertificate;
    const auto port = static_cast<quint16>(m_currentPort);
    const auto endpoint = ServerTrustStore::endpointFor(m_currentHost, port);
#ifdef Q_OS_WIN
    // 无人值守端始终保存指纹。其他端只同步已有指纹，避免切换服务模式后留下旧值。
    if (Unattended::serverPin(m_currentHost, port) != m_initialPin) return false;
    const bool writePin = (m_unattended || !m_initialPin.isEmpty()) && m_initialPin != m_proofDigest;
    QSaveFile stagedPin(Unattended::pinFile(m_currentHost, port));
    if (writePin && (!QDir().mkpath(QFileInfo(stagedPin.fileName()).absolutePath())
        || !stagedPin.open(QIODevice::WriteOnly) || stagedPin.write(m_proofDigest) != m_proofDigest.size()))
        return false;
#endif
    if (m_trustStore && !m_trustStore->replaceVerified(endpoint, saved, peer)) return false;
#ifdef Q_OS_WIN
    if (writePin && (Unattended::serverPin(m_currentHost, port) != m_initialPin || !stagedPin.commit())) {
        if (m_trustStore && !m_trustStore->restoreVerified(endpoint, peer, saved))
            qCCritical(lcClient) << "Could not restore the previous server certificate after pin update failure";
        return false;
    }
#endif
    if (saved && *saved != peer)
        qCInfo(lcClient) << "Updated server certificate after mutual access code verification" << endpoint;
    return true;
}

void ConnectionManager::handleAuthenticationResponse(const QByteArray& data) {
    AuthenticationResponse response;
    if ( !response.decode(data) ) {
        const RdError error(ErrorCode::DecodeFailed, tr("认证响应解码失败"), "ConnectionManager");
        qCWarning(lcClient) << error.logLabel();
        emit errorOccurred(error);
        disconnectFromHost();
        return;
    }

    if ( response.result == AuthResult::SUCCESS ) {
        const bool verified = m_self
            ? m_selfVerified && response.serverProof.isEmpty()
            : m_expectedProof.size() == AccessProof::Bytes && response.serverProof.size() == AccessProof::Bytes
                && CRYPTO_memcmp(response.serverProof.constData(), m_expectedProof.constData(), AccessProof::Bytes) == 0;
        m_expectedProof.clear();
        if (!m_versionReceived || !verified) {
            onTcpError(RdError(ErrorCode::NetworkTlsError, tr("服务端身份验证失败，已停止连接。"), "ConnectionManager"));
            return;
        }
        if (!m_self && !saveVerifiedPeer()) {
            onTcpError(RdError(ErrorCode::NetworkTlsError, tr("无法核验或保存服务端身份。"), "ConnectionManager"));
            return;
        }
        m_proofDigest.clear();
        qCInfo(lcClient) << "Authentication successful";
        m_connectionTimer->stop();
        stopAutoReconnect();
        m_currentReconnectAttempts = 0;
        m_authenticated = true;
        updateClipboardState();
        emit authenticated();
        if (m_negotiated & Rdcp::EncodePrefs) sendEncodePrefs();
        return;
    }

    if (m_self) {
        failSelfConnection(tr("本机服务拒绝了自连请求，请确认 Windows 已解锁。"));
        return;
    }
    // 认证被拒是预期结果而非系统故障——以独立信号承载，不进入 errorOccurred
    QString reason;
    switch ( response.result ) {
        case AuthResult::INVALID_CREDENTIALS:
            reason = tr("认证失败：识别码错误，请重新输入。");
            break;
        case AuthResult::ACCESS_DENIED:
            reason = tr("尝试次数过多，账户已被暂时锁定，请稍后重试。");
            break;
        default:
            reason = tr("认证失败");
            break;
    }
    qCWarning(lcClient) << "Authentication rejected, result:" << static_cast<int>(response.result);
    emit authenticationFailed(response.result, reason);
    disconnectFromHost();
}

void ConnectionManager::sendAuthenticationRequest(const QByteArray& salt) {
    auto derived = AccessKey::derive(m_accessCode, salt);
    m_proofDigest = peerDigest();
    m_expectedProof = AccessProof::server(derived, m_proofDigest);
    const auto proof = AccessProof::client(derived, m_proofDigest);
    derived.fill(0);
    if (m_expectedProof.isEmpty() || proof.isEmpty()) {
        onTcpError(RdError(ErrorCode::NetworkTlsError, tr("无法核验服务端证书。"), "ConnectionManager"));
        return;
    }
    AuthenticationRequest ar{};
    ar.passwordHash = QString::fromLatin1(proof.toHex());
    m_tcpClient->sendMessage(MessageType::AUTHENTICATION_REQUEST, ar);
}

void ConnectionManager::sendVersionExchange() {
    VersionExchange request{};
    request.appVersion = QCoreApplication::applicationVersion();
    request.clientName = m_self ? QString::fromLatin1(ProtocolConstants::SelfClientName)
                                : QStringLiteral("UltraDesktop Client");
    request.clientOS = getClientOS();
    request.viewOnly = m_viewOnly;
    m_manualConnection = m_userInitiated;
    request.userInitiated = m_manualConnection;
    m_userInitiated = false;
    m_tcpClient->sendMessage(MessageType::VERSION_EXCHANGE, request);
}

void ConnectionManager::sendEncodePrefs() {
    EncodePrefs prefs{};
    prefs.imageQuality = static_cast<quint8>(m_imageQuality);
    prefs.colorDepth = static_cast<quint8>(m_colorDepth);
    m_tcpClient->sendMessage(MessageType::ENCODE_PREFS, prefs);
    qCDebug(lcClient) << "Sent encode prefs: quality" << m_imageQuality
                      << "colorDepth" << m_colorDepth;
}

QString ConnectionManager::getClientOS() {
#ifdef Q_OS_WIN
    return "Windows";
#elif defined(Q_OS_MAC)
    return "macOS";
#elif defined(Q_OS_LINUX)
    return "Linux";
#else
    return "Unknown";
#endif
}

#ifdef Q_OS_WIN
QByteArray ConnectionManager::deviceDigest() const {
    return m_tcpClient->deviceDigest();
}
#endif
QByteArray ConnectionManager::peerDigest() const {
    const auto cert = m_tcpClient->peerCertificate();
    return cert.isNull() ? QByteArray{} : cert.digest(QCryptographicHash::Sha256);
}

void ConnectionManager::sendMessage(MessageType type, const IMessageCodec& message) {
    if (!m_authenticated || m_userInitiatedDisconnect || !Rdcp::allows(m_negotiated, type)) return;
    if ((type == MessageType::MOUSE_EVENT || type == MessageType::KEYBOARD_EVENT)
        && (m_systemSignIn || m_viewOnly)) return;
    if (type == MessageType::LOGIN_ENVELOPE || type == MessageType::LOGIN_CANCEL
        || type == MessageType::LOGIN_REQUEST) {
        if (!m_self && m_manualConnection && m_authenticated && isUnattended() && isConnected())
            m_tcpClient->sendMessage(type, message);
        return;
    }
    if (type == MessageType::CLIPBOARD_SUBSCRIBE) return; // 由 updateClipboardState 统一管理
    if (serviceClipboardRequest(type) || serviceClipboardReply(type)) {
        if (!m_clipboardActive || (isUnattended() && !serviceClipboardRequest(type))) return;
    } else if ((m_self || isUnattended()) && type != MessageType::MOUSE_EVENT && type != MessageType::KEYBOARD_EVENT) {
        return;
    }
    if ( m_tcpClient ) {
        m_tcpClient->sendMessage(type, message);
    }
}
