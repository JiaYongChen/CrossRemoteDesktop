#pragma once

#include <atomic>
#include <optional>

#include <QtCore/QDateTime>
#include <QtCore/QObject>
#include <QtCore/QTimer>
#include <QtNetwork/QAbstractSocket>
#include <QtNetwork/QSslCertificate>
#include <QtNetwork/QSslError>
#include <QtNetwork/QSslSocket>

#include "common/error/RdError.h"
#include "common/network/Protocol.h"

/**
 * @brief TcpClient 只负责底层网络通信
 *
 * 职责：
 * - 管理 QTcpSocket 连接
 * - 管理接收缓冲区(m_receiveBuffer)
 * - 处理心跳机制
 * - 提供 sendMessage 接口发送消息
 * - 解析消息并发出 messageReceived 信号
 */
class TcpClient : public QObject {
    Q_OBJECT

public:
    explicit TcpClient(QObject* parent = nullptr);
    ~TcpClient();

    // 连接控制
    void connectToHost(const QString& hostName, quint16 port);
    void disconnectFromHost();
    void abort();

    // 注入受信服务端证书：后续连接以其为 CA 执行 VerifyPeer 验证
    void setTrustedCertificate(const QSslCertificate& cert);
    /// 清除受信证书——切换 endpoint 时调用，防止旧证书残留到新连接
    void clearTrustedCertificate();

    // 连接状态
    bool isConnected() const;

    /// 获取对端证书（TLS 握手完成后有效；未加密或握手失败返回 null）
    QSslCertificate peerCertificate() const;
#ifdef Q_OS_WIN
    // 仅用于经验证的本机服务管道提供的证书。
    void connectToLocalHost(const QString& host, quint16 port, const QSslCertificate& certificate);
    [[nodiscard]] quint16 localPort() const { return m_socket->localPort(); }
    [[nodiscard]] QByteArray deviceDigest() const;
    [[nodiscard]] bool pinPeer(const QString& host, quint16 port, const QByteArray& digest);
#endif

    // 消息发送 - 底层接口
    void sendMessage(MessageType type, const IMessageCodec& message);

signals:
    void connected();
    void disconnected();
    void errorOccurred(const RdError& error);

    // 通用消息接收信号 - 由 ConnectionManager 处理具体业务逻辑
    void messageReceived(MessageType type, const QByteArray& payload);

private slots:
    void onDisconnected();
    void onReadyRead();
    void onError(QAbstractSocket::SocketError error);
    void onSslErrors(const QList<QSslError>& errors);
    void onEncrypted();

private:
    void processMessage(const MessageHeader& header, const QByteArray& payload);
    void handleHeartbeat();

    void checkHeartbeat();
    void configureSsl();

    // 网络
    QSslSocket* m_socket;
    QByteArray m_receiveBuffer;
    QByteArray m_serverPin;
#ifdef Q_OS_WIN
    QSslCertificate m_localPeer;
#endif
    std::optional<QSslCertificate> m_savedCert;   ///< 受信服务端证书（注入后以 VerifyPeer 验证）

    // 连接状态（原子变量，跨线程安全读取）
    std::atomic<bool> m_isConnected{false};

    // 心跳相关 - 仅接收服务端心跳请求并响应
    QTimer* m_heartbeatCheckTimer;
    QDateTime m_lastHeartbeat;

    // Disconnect timeout timer (replaces anonymous QTimer::singleShot to ensure
    // safe cleanup during moveToThread and object destruction)
    QTimer* m_disconnectTimeoutTimer;
    bool m_destroying = false;
};

