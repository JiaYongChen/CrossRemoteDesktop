#include "TcpClient.h"

#include <QtCore/QDataStream>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QStringList>
#include <QtCore/QTimer>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QNetworkProxy>
#include <QtNetwork/QSslConfiguration>
#include <QtNetwork/QSslSocket>

#include "common/config/NetworkConstants.h"
#include "common/error/RdError.h"
#include "common/logging/LoggingCategories.h"
#ifdef Q_OS_WIN
#include "common/platform/DeviceIdentity.h"
#include "common/platform/LoopbackIdentity.h"
#include "LocalServiceClient.h"
#endif

TcpClient::TcpClient(QObject* parent)
    : QObject(parent)
    , m_socket(new QSslSocket(this))
    , m_heartbeatCheckTimer(new QTimer(this))
    , m_disconnectTimeoutTimer(new QTimer(this)) {

    m_socket->setProxy(QNetworkProxy::NoProxy);

    // 配置TLS
    configureSsl();

    // 连接 socket 信号到本类槽函数
    connect(m_socket, &QSslSocket::disconnected, this, &TcpClient::onDisconnected);
    connect(m_socket, &QSslSocket::readyRead, this, &TcpClient::onReadyRead);
    connect(m_socket, QOverload<QAbstractSocket::SocketError>::of(&QSslSocket::errorOccurred),
        this, &TcpClient::onError);
    connect(m_socket, &QSslSocket::encrypted, this, &TcpClient::onEncrypted);
    connect(m_socket, QOverload<const QList<QSslError>&>::of(&QSslSocket::sslErrors),
        this, &TcpClient::onSslErrors);

    // 心跳超时检查定时器设置 - 用于检测服务端心跳超时
    m_heartbeatCheckTimer->setInterval(NetworkConstants::HeartbeatTimeout);
    connect(m_heartbeatCheckTimer, &QTimer::timeout, this, &TcpClient::checkHeartbeat);

    // Disconnect timeout timer: fallback abort if graceful disconnect takes too long.
    // Using a named QTimer instead of QTimer::singleShot ensures the timer
    // moves with the object during moveToThread() and is safely destroyed with it.
    m_disconnectTimeoutTimer->setSingleShot(true);
    m_disconnectTimeoutTimer->setInterval(1000);
    connect(m_disconnectTimeoutTimer, &QTimer::timeout, this, [this]() {
        if ( m_socket && m_socket->state() != QAbstractSocket::UnconnectedState ) {
            m_socket->abort();
        }
    });
}

TcpClient::~TcpClient() {
    m_destroying = true;

    // Stop all timers first to prevent any callbacks during destruction
    m_disconnectTimeoutTimer->stop();
    m_heartbeatCheckTimer->stop();

    // Disconnect ALL socket signals BEFORE abort() to prevent signal cascade
    // during destruction (abort triggers disconnected/error signals which chain
    // back to partially-destroyed parent objects → abort() crash)
    if ( m_socket ) {
        m_socket->disconnect();
    }

    // Force-close the socket synchronously (no event loop dependency)
    if ( m_socket && m_socket->state() != QAbstractSocket::UnconnectedState ) {
        m_socket->abort();
    }
}

void TcpClient::connectToHost(const QString& hostName, quint16 port) {
    if ( m_socket->state() != QAbstractSocket::UnconnectedState ) {
        qCDebug(lcClient) << "Already connected or connecting";
        return;
    }

    m_isConnected.store(false, std::memory_order_release);

#ifdef Q_OS_WIN
    m_localPeer.clear();
    m_serverPin = Unattended::serverPin(hostName, port);
    if (!m_serverPin.isEmpty() && (m_serverPin.size() != 32
        || (m_savedCert && m_savedCert->digest(QCryptographicHash::Sha256) != m_serverPin))) {
        emit errorOccurred(RdError(ErrorCode::NetworkTlsError,
            tr("无法核验已保存的服务端身份。"), "TcpClient"));
        return;
    }
#endif
    // 远程连接不携带本机设备私钥。首连在识别码双向证明成功后才记录证书。
    auto config = QSslConfiguration::defaultConfiguration();
    config.setProtocol(QSsl::TlsV1_2OrLater);
    config.setSslOption(QSsl::SslOptionDisableSessionSharing, true);
    if (m_savedCert) config.addCaCertificate(*m_savedCert);
    config.setPeerVerifyMode(m_savedCert || !m_serverPin.isEmpty()
                             ? QSslSocket::VerifyPeer : QSslSocket::VerifyNone);
    m_socket->setSslConfiguration(config);

    // 使用TLS加密连接
    m_socket->connectToHostEncrypted(hostName, port);
}

#ifdef Q_OS_WIN
void TcpClient::connectToLocalHost(const QString& host, quint16 port, const QSslCertificate& certificate) {
    const auto pin = Unattended::serverPin(host, port);
    if (m_socket->state() != QAbstractSocket::UnconnectedState || !LocalDesktop::isSelfHost(host)
        || !port || certificate.isNull()
        || (!pin.isEmpty() && pin != certificate.digest(QCryptographicHash::Sha256))) {
        emit errorOccurred(RdError(ErrorCode::NetworkTlsError,
            tr("本机服务证书不可用或与已保存的身份不符。"), "TcpClient"));
        return;
    }

    auto config = QSslConfiguration::defaultConfiguration();
    config.setProtocol(QSsl::TlsV1_2OrLater);
    config.setCaCertificates({certificate});
    config.setPeerVerifyMode(QSslSocket::VerifyPeer);
    config.setSslOption(QSsl::SslOptionDisableSessionSharing, true);
    QSslCertificate device;
    QSslKey key;
    if (!Unattended::loadIdentity(device, key)) {
        emit errorOccurred(RdError(ErrorCode::NetworkTlsError,
            tr("无法读取 UltraDesktop 设备身份。"), "TcpClient"));
        return;
    }
    config.setLocalCertificate(device);
    config.setPrivateKey(key);
    m_serverPin.clear();
    m_savedCert.reset();
    m_localPeer = certificate;
    m_socket->setSslConfiguration(config);
    // 不依赖 localhost 的名字解析结果，TLS 仍按用户输入的名称校验 SAN。
    m_socket->connectToHostEncrypted(host == QStringLiteral("::1") ? host : QStringLiteral("127.0.0.1"),
                                     port, host);
}
#endif

void TcpClient::setTrustedCertificate(const QSslCertificate& cert) {
    m_savedCert = cert;
}

void TcpClient::clearTrustedCertificate() {
    m_savedCert.reset();
}

void TcpClient::disconnectFromHost() {
    if ( m_socket->state() == QAbstractSocket::UnconnectedState ) {
        return;
    }

    m_heartbeatCheckTimer->stop();

    // 清理接收缓冲区
    m_receiveBuffer.clear();

    // 如果仍处于连接状态，优雅断开连接
    if ( m_socket->state() == QAbstractSocket::ConnectedState ) {
        // 可能同步发出 disconnected，先启动超时保护以便在信号中取消。
        if (!m_destroying) m_disconnectTimeoutTimer->start();
        m_socket->disconnectFromHost();
    } else if ( m_socket->state() != QAbstractSocket::UnconnectedState ) {
        // 非连接状态（例如正在连接/正在关闭），直接强制断开
        m_socket->abort();
    }
}

void TcpClient::abort() {
    m_heartbeatCheckTimer->stop();
    m_disconnectTimeoutTimer->stop();

    // 清理接收缓冲区
    m_receiveBuffer.clear();

    m_socket->abort();
}

bool TcpClient::isConnected() const {
    return m_isConnected.load(std::memory_order_acquire);
}

QSslCertificate TcpClient::peerCertificate() const {
    if ( !m_socket ) return QSslCertificate(QByteArray(), QSsl::Pem);
    return m_socket->peerCertificate();
}

void TcpClient::sendMessage(MessageType type, const IMessageCodec& message) {
    if ( !isConnected() ) {
        qCWarning(lcClient) << "Not connected to server";
        return;
    }

    // 使用编解码器创建帧
    QByteArray messageData = Protocol::createMessage(type, message);

    m_socket->write(messageData);
}

void TcpClient::onEncrypted() {
    const auto peer = m_socket->peerCertificate();
#ifdef Q_OS_WIN
    if (!m_localPeer.isNull()) {
        // peerProcessId 只接受实际环回连接的反向 TCP 四元组。
        const DWORD pid = LocalDesktop::peerProcessId(*m_socket);
        if (peer != m_localPeer || !LocalServiceClient::isService(pid)) {
            emit errorOccurred(RdError(ErrorCode::NetworkTlsError,
                tr("本机连接的服务进程或证书与预期不符。"), "TcpClient"));
            abort();
            return;
        }
    }
#endif
    if (peer.isNull() || (m_savedCert && peer != *m_savedCert)
        || (!m_serverPin.isEmpty() && peer.digest(QCryptographicHash::Sha256) != m_serverPin)
        || peer.expiryDate() < QDateTime::currentDateTimeUtc()
        || peer.effectiveDate() > QDateTime::currentDateTimeUtc()) {
        emit errorOccurred(RdError(ErrorCode::NetworkTlsError,
            tr("服务端证书与已保存的设备不符。"), "TcpClient"));
        m_socket->abort();
        return;
    }
    qCInfo(lcClient) << "TcpClient::onEncrypted - TLS handshake completed successfully";

    m_isConnected.store(true, std::memory_order_release);

    // 设置TCP优化选项
    m_socket->setSocketOption(QAbstractSocket::KeepAliveOption, NetworkConstants::KeepAliveEnabled);
    m_socket->setSocketOption(QAbstractSocket::LowDelayOption, NetworkConstants::TcpNoDelayEnabled);
    m_socket->setSocketOption(QAbstractSocket::SendBufferSizeSocketOption, NetworkConstants::SocketSendBufferSize);
    m_socket->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, NetworkConstants::SocketReceiveBufferSize);

    // 启动心跳超时检查定时器（用于检测服务端心跳）
    m_lastHeartbeat = QDateTime::currentDateTime();
    m_heartbeatCheckTimer->start();

    qCDebug(lcClient) << "TcpClient::onEncrypted - Emitting connected signal";
    emit connected();
}

void TcpClient::configureSsl() {
    QSslConfiguration sslConfig = QSslConfiguration::defaultConfiguration();
    sslConfig.setProtocol(QSsl::TlsV1_2OrLater);
    // 对端验证模式在 connectToHost() 中按是否已注入受信证书动态设置
    m_socket->setSslConfiguration(sslConfig);
}

void TcpClient::onSslErrors(const QList<QSslError>& errors) {
    if (!m_serverPin.isEmpty() || m_savedCert) {
        const auto cert = m_socket->peerCertificate();
        if ((m_savedCert && cert != *m_savedCert)
            || (!m_serverPin.isEmpty() && cert.digest(QCryptographicHash::Sha256) != m_serverPin)) {
            emit errorOccurred(RdError(ErrorCode::NetworkTlsError,
                tr("服务端证书与已保存的设备不符。"), "TcpClient"));
            return;
        }
        for (const auto& error : errors)
            if (error.error() != QSslError::HostNameMismatch
                && error.error() != QSslError::CertificateUntrusted
                && error.error() != QSslError::SelfSignedCertificate
                && error.error() != QSslError::SelfSignedCertificateInChain) return;
        m_socket->ignoreSslErrors(errors);
        return;
    }
    // 证书链验证失败一律视为致命错误（防 MITM 攻击）。
    QStringList errorStrings;
    for ( const QSslError& error : errors ) {
        errorStrings.append(error.errorString());
    }
    const auto peer = m_socket->peerCertificate();
    const bool changed = m_savedCert && !peer.isNull() && peer != *m_savedCert;
    const QString errorMsg = changed
        ? tr("服务端证书与上次保存的证书不一致。请先核实设备身份。%1").arg(errorStrings.join("; "))
        : tr("SSL 证书验证失败: %1").arg(errorStrings.join("; "));
    qCWarning(lcClient) << "TcpClient::onSslErrors - 致命 SSL 错误:" << errorStrings.join("; ");
    emit errorOccurred(RdError(ErrorCode::NetworkTlsError, errorMsg, "TcpClient"));
}

void TcpClient::onDisconnected() {
    qCInfo(lcClient) << "TcpClient::onDisconnected - TCP connection closed";

    m_disconnectTimeoutTimer->stop();
    m_heartbeatCheckTimer->stop();

    m_isConnected.store(false, std::memory_order_release);

    // 清理接收缓冲区
    m_receiveBuffer.clear();

    // Guard: do not emit signals during destruction — parent objects may
    // already be partially destroyed, causing use-after-free / abort()
    if ( m_destroying ) {
        qCDebug(lcClient) << "TcpClient::onDisconnected - Skipping signal emission (destroying)";
        return;
    }

    // 发出断开连接信号，通知上层应用
    qCDebug(lcClient) << "TcpClient::onDisconnected - Emitting disconnected signal";
    emit disconnected();
}

void TcpClient::onError(QAbstractSocket::SocketError error) {

    // Guard: do not emit signals during destruction
    if ( m_destroying ) {
        qCDebug(lcClient) << "TcpClient::onError - Skipping signal emission (destroying)";
        return;
    }

    QString errorMsg;
    QString originalError;
    if ( m_socket ) {
        // 将常见的英文错误信息翻译为中文
        originalError = m_socket->errorString();
        if ( originalError.contains("remote host closed", Qt::CaseInsensitive) ) {
            errorMsg = tr("远程主机关闭了连接");
        } else if ( originalError.contains("connection refused", Qt::CaseInsensitive) ) {
            errorMsg = tr("连接被拒绝");
        } else if ( originalError.contains("host not found", Qt::CaseInsensitive) ) {
            errorMsg = tr("找不到主机");
        } else if ( originalError.contains("network unreachable", Qt::CaseInsensitive) ) {
            errorMsg = tr("网络不可达");
        } else if ( originalError.contains("timeout", Qt::CaseInsensitive) ) {
            errorMsg = tr("连接超时");
        } else {
            errorMsg = originalError;
        }
    } else {
        errorMsg = tr("未知错误");
        originalError = "Socket is null";
    }

    // 详细的错误日志记录
    qCWarning(lcClient)
        << "TcpClient::onError - Socket error occurred:"
        << "Error code:" << static_cast<int>(error)
        << "Original message:" << originalError
        << "Translated message:" << errorMsg;

    const auto code = error == QAbstractSocket::SslHandshakeFailedError
        ? ErrorCode::NetworkTlsError : ErrorCode::NetworkConnectionFailed;
    emit errorOccurred(RdError(code, errorMsg, "TcpClient"));
}

void TcpClient::onReadyRead() {
    if ( !m_socket || m_destroying ) {
        return;
    }

    // 一次性读取所有可用数据
    QByteArray newData = m_socket->readAll();
    if ( newData.isEmpty() ) {
        return;
    }

    // 检查缓冲区大小，防止无限增长
    if ( m_receiveBuffer.size() + newData.size() > NetworkConstants::MaxPacketSize ) {
        qCCritical(lcClient) << "接收缓冲区超过最大限制:" << NetworkConstants::MaxPacketSize
            << "当前大小:" << m_receiveBuffer.size()
            << "新增数据:" << newData.size();
        abort();
        return;
    }

    // 预留空间以减少内存分配次数
    m_receiveBuffer.reserve(m_receiveBuffer.size() + newData.size());
    m_receiveBuffer.append(newData);

    // 更新心跳时间
    m_lastHeartbeat = QDateTime::currentDateTime();

    // 处理缓冲区中的完整消息
    while ( !m_receiveBuffer.isEmpty() ) {
        // 步骤1：先验证数据完整性，同时获取MessageHeader
        MessageHeader header;
        QByteArray payload;
        qsizetype result = Protocol::parseMessage(m_receiveBuffer, header, payload);
        if ( result > 0 ) {
            // 步骤3：移除已处理的数据
            m_receiveBuffer.remove(0, result);

            // 步骤4：同步处理消息。
            // 原先使用 QueuedConnection 是为了"防止递归信号级联"，但消息
            // 处理路径不重新进入 readyRead，同步调用节省一次事件循环延迟。
            processMessage(header, payload);
        } else if ( result == 0 ) {
            // 消息无效，清空缓冲区
            qCWarning(lcClient) << "接收到无效消息，清空缓冲区";
            m_receiveBuffer.clear();
        } else {
            // 数据不完整，等待更多数据
            break;
        }
    }
}

void TcpClient::processMessage(const MessageHeader& header, const QByteArray& payload) {
    // 心跳消息特殊处理（底层网络层直接处理）
    if (header.type == MessageType::HEARTBEAT) {
        handleHeartbeat();
        return;
    }
    
    // 其他所有消息都发送给上层（ConnectionManager）处理
    emit messageReceived(header.type, payload);
}

void TcpClient::handleHeartbeat() {
    // 收到服务端的心跳请求，更新最后心跳时间并发送响应
    m_lastHeartbeat = QDateTime::currentDateTime();

    // 发送心跳响应
    sendMessage(MessageType::HEARTBEAT_RESPONSE, BaseMessage());

    qCDebug(lcClient) << "收到服务端心跳请求，已发送响应";
}

#ifdef Q_OS_WIN
QByteArray TcpClient::deviceDigest() const {
    const auto cert = m_socket->localCertificate();
    return cert.isNull() ? QByteArray{} : cert.digest(QCryptographicHash::Sha256);
}

bool TcpClient::pinPeer(const QString& host, quint16 port, const QByteArray& digest) {
    const auto cert = peerCertificate();
    const auto now = QDateTime::currentDateTimeUtc();
    if (!m_socket->isEncrypted() || digest.size() != 32 || cert.isNull()
        || cert.digest(QCryptographicHash::Sha256) != digest || cert.effectiveDate() > now
        || cert.expiryDate() < now) return false;
    const auto saved = Unattended::serverPin(host, port);
    if (saved.isEmpty()) {
        QSaveFile file(Unattended::pinFile(host, port));
        if (!QDir().mkpath(QFileInfo(file.fileName()).absolutePath())) return false;
        if (!file.open(QIODevice::WriteOnly) || file.write(digest) != 32 || !file.commit()) return false;
    } else if (saved != digest) return false;
    m_serverPin = digest;
    return true;
}
#endif


void TcpClient::checkHeartbeat() {
    if ( m_lastHeartbeat.secsTo(QDateTime::currentDateTime()) > NetworkConstants::HeartbeatTimeout / 1000 ) {
        emit errorOccurred(RdError(ErrorCode::NetworkHeartbeatTimeout, tr("心跳超时"), "TcpClient"));
        disconnectFromHost();
    }
}
