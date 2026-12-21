#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "server/clienthandler/ClientHandlerWorker.h"

// 取消Windows SDK定义的事件宏,避免与MessageType冲突
#ifdef MOUSE_EVENT
#undef MOUSE_EVENT
#endif
#ifdef KEYBOARD_EVENT
#undef KEYBOARD_EVENT
#endif

#include <cstring>
#include <utility>

#include <QtConcurrent/QtConcurrent>
#include <QtCore/QBuffer>
#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDataStream>
#include <QtCore/QDateTime>
#include <QtCore/QMutex>
#include <QtCore/QMutexLocker>
#include <QtCore/QRandomGenerator>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtNetwork/QSslConfiguration>
#include <QtNetwork/QSslSocket>
#include <QtNetwork/QTcpSocket>

#include "common/config/NetworkConstants.h"
#include "common/config/ProcessingConstants.h"
#include "common/config/ProtocolConstants.h"
#include "common/config/RuntimeProfile.h"
#include "common/error/ErrorCode.h"
#include "common/error/RdError.h"
#include "common/logging/LoggingCategories.h"
#include "common/network/AccessProof.h"
#include "common/network/Protocol.h"
#include "common/platform/LoopbackIdentity.h"
#include "common/threading/ThreadSafeQueue.h"
#include "server/clienthandler/AuthHandler.h"
#include "server/dataflow/DataFlowStructures.h"
#include "server/simulator/InputSimulator.h"


namespace {
// 主线程定期核对 WTS 会话和账户。每次收发再确认输入桌面，阻止切入
// 锁屏或 UAC 后已排队的键鼠、画面和剪贴板消息继续传递。
bool desktopAvailable() {
#if defined(Q_OS_WIN) && defined(UD_TEST_TEMPORARY_DESKTOP)
    return LocalDesktop::temporaryDesktopAvailable();
#elif defined(Q_OS_WIN)
    return !RuntimeProfile::temporary() || LocalDesktop::onInputDesktop();
#else
    return true;
#endif
}
}

ClientHandlerWorker::ClientHandlerWorker(qintptr socketDescriptor,
                                         ThreadSafeQueue<ProcessedData>* processedQueue,
                                         const QString& accessCode,
                                         const std::shared_ptr<LoginThrottle>& throttle,
                                         const QSslCertificate& certificate,
                                         const QSslKey& privateKey,
                                         QObject* parent)
    : Worker(parent)
    , m_socketDescriptor(socketDescriptor)
    , m_socket(nullptr)
    , m_sslCertificate(certificate)
    , m_sslPrivateKey(privateKey)
    , m_clientPort(0)
    , m_isAuthenticated(false)
    , m_accessCode(accessCode)
    , m_throttle(throttle)
    , m_connectionTime(QDateTime::currentDateTime())
    , m_lastHeartbeat(QDateTime::currentDateTime())
    , m_heartbeatSendTimer(nullptr)
    , m_heartbeatCheckTimer(nullptr)
    , m_bytesReceived(0)
    , m_bytesSent(0)
    , m_inputSimulator(nullptr)
    , m_processedQueue(processedQueue) {
    qCDebug(lcServerClientHandler) << "ClientHandlerWorker 构造函数调用，套接字描述符:" << socketDescriptor;
    setName("ClientHandlerWorker");
}

ClientHandlerWorker::~ClientHandlerWorker() {
    qCDebug(lcServerClientHandler) << "ClientHandlerWorker 析构函数";

    if (m_socketDescriptor != -1) {
        QTcpSocket pending;
        if (pending.setSocketDescriptor(m_socketDescriptor)) pending.abort();
    }

    qCDebug(lcServerClientHandler) << "ClientHandlerWorker 析构完成";
}

bool ClientHandlerWorker::initialize() {
    qCDebug(lcServerClientHandler) << "初始化 ClientHandlerWorker";

    // 在Worker线程中创建SSL socket
    m_socket = new QSslSocket(this);

    // 使用套接字描述符初始化socket
    if ( !m_socket->setSocketDescriptor(std::exchange(m_socketDescriptor, -1)) ) {
        qCCritical(lcServerClientHandler) << "无法设置套接字描述符:" << m_socket->errorString();
        delete m_socket;
        m_socket = nullptr;
        return false;
    }

    // 普通服务只接受经 TLS 连接和识别码证明验证的客户端。
    if (m_sslCertificate.isNull() || m_sslPrivateKey.isNull() || !m_throttle) {
        m_socket->abort();
        delete m_socket;
        m_socket = nullptr;
        return false;
    }
    auto sslConfig = m_socket->sslConfiguration();
    sslConfig.setLocalCertificate(m_sslCertificate);
    sslConfig.setPrivateKey(m_sslPrivateKey);
    sslConfig.setProtocol(QSsl::TlsV1_2OrLater);
    sslConfig.setPeerVerifyMode(QSslSocket::VerifyNone);
    sslConfig.setSslOption(QSsl::SslOptionDisableSessionSharing, true);
    m_socket->setSslConfiguration(sslConfig);

    // 设置TCP优化选项
    m_socket->setSocketOption(QAbstractSocket::KeepAliveOption, NetworkConstants::KeepAliveEnabled);
    m_socket->setSocketOption(QAbstractSocket::LowDelayOption, NetworkConstants::TcpNoDelayEnabled);
    m_socket->setSocketOption(QAbstractSocket::SendBufferSizeSocketOption, NetworkConstants::SocketSendBufferSize);
    m_socket->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, NetworkConstants::SocketReceiveBufferSize);

    // 获取客户端信息
    {
        QMutexLocker locker(&m_clientInfoMutex);
        m_clientAddress = m_socket->peerAddress().toString();
        m_clientPort = m_socket->peerPort();
        m_clientId = QString("%1:%2").arg(m_clientAddress).arg(m_clientPort);
    }

    // Mark connected (atomic flag for thread-safe cross-thread queries)
    m_isConnectedAtomic.store(true, std::memory_order_release);

    // 连接套接字信号
    connect(m_socket, &QSslSocket::readyRead, this, &ClientHandlerWorker::onReadyRead);
    connect(m_socket, &QSslSocket::disconnected, this, &ClientHandlerWorker::onDisconnected);
    connect(m_socket, QOverload<QAbstractSocket::SocketError>::of(&QAbstractSocket::errorOccurred),
        this, &ClientHandlerWorker::onError);
    // 启动服务端TLS握手
    m_socket->startServerEncryption();

    // 创建心跳检查定时器
    m_heartbeatCheckTimer = new QTimer(this);
    m_heartbeatCheckTimer->setInterval(NetworkConstants::HeartbeatTimeout);
    connect(m_heartbeatCheckTimer, &QTimer::timeout, this, &ClientHandlerWorker::checkHeartbeat);

    // 创建心跳发送定时器
    m_heartbeatSendTimer = new QTimer(this);
    m_heartbeatSendTimer->setInterval(NetworkConstants::HeartbeatInterval);
    connect(m_heartbeatSendTimer, &QTimer::timeout, this, &ClientHandlerWorker::sendHeartbeat);

    // 创建输入模拟器
    m_inputSimulator = new InputSimulator(this);
    if ( !m_inputSimulator->initialize() ) {
        qCWarning(lcServerClientHandler) << "输入模拟器初始化失败，客户端:" << clientId();
    }

    if ( !m_processedQueue ) {
        qCWarning(lcServerClientHandler) << "未设置处理队列指针";
    }

    // 启动心跳检查定时器
    m_heartbeatCheckTimer->start();

    // 启动心跳发送定时器
    m_heartbeatSendTimer->start();

    qCInfo(lcServerClientHandler) << "ClientHandlerWorker 初始化成功，客户端:" << clientId();

    return true;
}

void ClientHandlerWorker::cleanup() {
    qCDebug(lcServerClientHandler) << "清理 ClientHandlerWorker 资源";

    // 在工作线程中停止并显式删除定时器子对象。
    // 根本原因修复：这些子 QObject 是在工作线程的 initialize() 中以 this 为 parent 创建的，
    // 其线程亲缘性属于工作线程。若只停止不删除，Worker 析构时 QObject::~QObject() 会从
    // 主线程调用 deleteChildren()，触发跨线程的 QSocketNotifier/QTimer 清理，
    // 进而导致 QCoreApplication::sendEvent 的跨线程致命断言。
    // 在此（doStop() 调用链，仍在工作线程内）显式删除，确保主线程析构 Worker 时
    // children 列表已为空，彻底消除跨线程删除子 QObject 的问题。
    if ( m_heartbeatCheckTimer ) {
        m_heartbeatCheckTimer->stop();
        delete m_heartbeatCheckTimer;
        m_heartbeatCheckTimer = nullptr;
    }

    if ( m_heartbeatSendTimer ) {
        m_heartbeatSendTimer->stop();
        delete m_heartbeatSendTimer;
        m_heartbeatSendTimer = nullptr;
    }

    // 在工作线程中显式删除输入模拟器
    if ( m_inputSimulator ) {
        delete m_inputSimulator;
        m_inputSimulator = nullptr;
    }

    // 在工作线程中断开并显式删除套接字。
    // QSslSocket 内部的 QSocketNotifier 清理（unregisterSocketNotifier）在错误线程中
    // 会调用 sendEvent，必须在工作线程内完成删除。
    if ( m_socket ) {
        if (RuntimeProfile::temporary()) {
            // 锁屏和退出时立即丢弃排队的画面，不等待未完成握手的对端响应。
            m_socket->abort();
        } else {
            m_socket->disconnectFromHost();
            if (m_socket->state() != QAbstractSocket::UnconnectedState)
                m_socket->waitForDisconnected(3000);
        }
        delete m_socket;
        m_socket = nullptr;
    }

    qCInfo(lcServerClientHandler) << "ClientHandlerWorker 资源清理完成";
}

void ClientHandlerWorker::processTask() {
    // 在Worker线程中，主要的处理逻辑通过信号槽机制触发
    // 这里处理周期性任务：连接状态检查、数据接收、屏幕数据发送

    // 检查连接状态
    if ( m_socket && m_socket->state() != QAbstractSocket::ConnectedState ) {
        // 不要直接调用stop(),而是通过disconnected信号让ClientHandler来停止
        // 使用成员变量确保只触发一次
        if ( !m_disconnectSignalSent.exchange(true) ) {
            qCDebug(lcServerClientHandler) << "检测到连接断开(processTask)，触发disconnected信号";
            emit disconnected();
        }
        return;
    }

    // 认证成功后，异步从处理队列获取并发送屏幕数据
    // Guard flag prevents event queue accumulation: only post if no pending invocation
    if ( isAuthenticated() && m_processedQueue && !m_sendScreenDataPending.exchange(true) ) {
        QMetaObject::invokeMethod(this, "sendScreenDataFromQueue", Qt::QueuedConnection);
    }

    // Hint to workLoop: if we posted a send, there's likely work to do — skip idle sleep.
    setDidWork(isAuthenticated() && m_processedQueue != nullptr);
}

void ClientHandlerWorker::sendScreenDataFromQueue() {
    // Reset the guard flag so processTask can post the next invocation
    m_sendScreenDataPending.store(false);

    // 在出队之前先检查 socket 连接状态和认证状态。
    // 若 socket 已断开，tryDequeue() 会静默消耗队列数据却无法发送，
    // 造成数据丢失并给调用方留下"仍在传输"的假象。
    if ( !m_socket || m_socket->state() != QAbstractSocket::ConnectedState ) {
        return;
    }

    if ( !m_processedQueue || !isAuthenticated() ) {
        return;
    }

    // Batch send: dequeue and send up to ProcessingConstants::MaxSendBatch frames per invocation.
    // 批量为 6：小队列（容量 2）下多数触发时为 1-2 帧，批量开销可忽略。
    int sent = 0;

    while ( sent < ProcessingConstants::MaxSendBatch ) {
        // Re-check connection before each send in the batch
        if ( !m_socket || m_socket->state() != QAbstractSocket::ConnectedState ) {
            break;
        }

        ProcessedData processedData;
        if ( !m_processedQueue->tryDequeue(processedData) ) {
            break; // Queue empty
        }

        // 验证数据有效性
        if ( !processedData.isValid() ) {
            qCWarning(lcServerClientHandler) << "ProcessedData无效，跳过发送，帧ID:" << processedData.originalFrameId;
            continue;
        }

        // 创建ScreenData消息
        ScreenData screenData;
        screenData.x = 0;
        screenData.y = 0;
        screenData.imageData = processedData.compressedData;
        screenData.width = processedData.imageSize.width();
        screenData.height = processedData.imageSize.height();
        screenData.originalWidth = processedData.originalImageSize.width();
        screenData.originalHeight = processedData.originalImageSize.height();
        screenData.dataSize = processedData.compressedData.size();

        // 设置压缩标志位
        quint8 flags = static_cast<quint8>(ScreenDataFlags::NONE);
        if ( processedData.isScaled ) {
            flags |= static_cast<quint8>(ScreenDataFlags::SCALED);
        }
        screenData.flags = flags;
        screenData.captureTimestamp = processedData.captureTimestamp;

        // 预先编码消息,然后发送
        QByteArray messageData = Protocol::createMessage(MessageType::SCREEN_DATA, screenData);

        if ( messageData.isEmpty() ) {
            qCWarning(lcServerClientHandler) << "消息编码失败，messageData为空";
            continue;
        }

        sendEncodedMessage(messageData);
        ++sent;
    }
}

QString ClientHandlerWorker::clientAddress() const {
    QMutexLocker locker(&m_clientInfoMutex);
    return m_clientAddress;
}

quint16 ClientHandlerWorker::clientPort() const {
    QMutexLocker locker(&m_clientInfoMutex);
    return m_clientPort;
}

QString ClientHandlerWorker::clientId() const {
    QMutexLocker locker(&m_clientInfoMutex);
    return m_clientId;
}

bool ClientHandlerWorker::isConnected() const {
    // Use atomic flag for thread safety — QSslSocket::state() is not thread-safe
    return m_isConnectedAtomic.load(std::memory_order_acquire);
}

bool ClientHandlerWorker::isAuthenticated() const {
    QMutexLocker locker(&m_clientInfoMutex);
    return m_isAuthenticated;
}

quint64 ClientHandlerWorker::bytesReceived() const {
    QMutexLocker locker(&m_statsMutex);
    return m_bytesReceived;
}

quint64 ClientHandlerWorker::bytesSent() const {
    QMutexLocker locker(&m_statsMutex);
    return m_bytesSent;
}

QDateTime ClientHandlerWorker::connectionTime() const {
    return m_connectionTime;
}

void ClientHandlerWorker::sendMessage(MessageType type, const IMessageCodec& message) {
    try {
        // 使用Protocol::createMessage来创建加密的消息
        QByteArray messageData = Protocol::createMessage(type, message);

        if ( messageData.isEmpty() ) {
            qCWarning(lcServerClientHandler) << "消息数据为空，跳过发送";
            return;
        }

        // 调用统一的发送实现
        sendEncodedMessage(messageData);

        // 只在非屏幕数据消息时记录详细日志，避免高频日志输出
        if ( type != MessageType::SCREEN_DATA ) {
            qCDebug(lcServerClientHandler) << "消息发送完成: 类型=" << static_cast<int>(type)
                << ", 大小=" << messageData.size() << "bytes";
        }

    } catch ( const std::exception& e ) {
        qCCritical(lcServerClientHandler) << "发送消息时发生异常:" << e.what();
    } catch ( ... ) {
        qCCritical(lcServerClientHandler) << "发送消息时发生未知异常";
    }
}

void ClientHandlerWorker::sendEncodedMessage(const QByteArray& messageData) {
    if (!desktopAvailable()) {
        forceDisconnect();
        return;
    }
    if (!m_socket || !m_socket->isEncrypted() || m_socket->state() != QAbstractSocket::ConnectedState) {
        qCWarning(lcServerClientHandler) << "套接字未连接，无法发送消息";
        return;
    }

    // ServerSession 直接投递预编码的剪贴板和文件消息，所有发送路径统一在此检查协商结果。
    MessageHeader header{};
    if (!header.decode(messageData) || header.magic != ProtocolConstants::ProtocolMagic
        || messageData.size() != qsizetype(ProtocolConstants::SerializedHeaderSize) + header.length
        || !Rdcp::allows(m_negotiated, header.type)) return;
    if (!m_isAuthenticated && header.type != MessageType::VERSION_EXCHANGE_RESPONSE
        && header.type != MessageType::AUTHENTICATION_RESPONSE) return;

    try {
        // 直接发送完整消息，让TCP层处理分段
        // 注意：协议层的加密消息是一个完整单元，不能在应用层分块
        // TCP会自动处理大消息的分段和重组
        qint64 totalSize = messageData.size();
        qint64 bytesWritten = m_socket->write(messageData);

        if ( bytesWritten == -1 ) {
            qCWarning(lcServerClientHandler) << "发送消息失败:" << m_socket->errorString();
            return;
        }

        if ( bytesWritten != totalSize ) {
            qCWarning(lcServerClientHandler) << "消息部分发送: 期望" << totalSize << "bytes，实际" << bytesWritten << "bytes";
        }

        // 更新统计信息（按写入的字节数，不是消息大小）
        if ( bytesWritten > 0 ) {
            QMutexLocker locker(&m_statsMutex);
            m_bytesSent += bytesWritten;
        }

        // 数据大小和发送数据大小日志
        // qCDebug(lcServerClientHandler) << "数据大小:" << totalSize << "bytes" << "发送数据大小:" << bytesWritten << "bytes";

    } catch ( const std::exception& e ) {
        qCCritical(lcServerClientHandler) << "发送消息时发生异常:" << e.what();
    } catch ( ... ) {
        qCCritical(lcServerClientHandler) << "发送消息时发生未知异常";
    }
}

void ClientHandlerWorker::disconnectClient() {
    qCInfo(lcServerClientHandler) << "断开客户端连接:" << clientId();

    if ( m_socket ) {
        qCDebug(lcServerClientHandler) << "Socket state before disconnect:" << m_socket->state();
        m_socket->close();
        qCDebug(lcServerClientHandler) << "Socket state after close:" << m_socket->state();

        if ( m_socket->state() != QAbstractSocket::UnconnectedState ) {
            qCDebug(lcServerClientHandler) << "Waiting for disconnection...";
            if ( !m_socket->waitForDisconnected(5000) ) {
                qCWarning(lcServerClientHandler) << "等待断开连接超时，强制关闭";
                m_socket->abort();
            }
        }
        qCDebug(lcServerClientHandler) << "Socket state final:" << m_socket->state();
    } else {
        qCWarning(lcServerClientHandler) << "Socket is null in disconnectClient()";
    }
}

void ClientHandlerWorker::forceDisconnect() {
    m_isConnectedAtomic.store(false, std::memory_order_release);
    qCWarning(lcServerClientHandler) << "强制断开客户端连接:" << clientId();

    m_receiveBuffer.clear();

    if ( m_socket ) {
        if (RuntimeProfile::temporary() && !desktopAvailable()) m_socket->abort();
        else m_socket->disconnectFromHost();
        qCDebug(lcServerClientHandler) << "Socket已断开,等待disconnected信号触发清理";
    } else {
        // 如果socket为空,直接发送disconnected信号（使用标志避免重复）
        if ( !m_disconnectSignalSent.exchange(true) ) {
            qCWarning(lcServerClientHandler) << "Socket为空,直接发送disconnected信号";
            emit disconnected();
        } else {
            qCDebug(lcServerClientHandler) << "Socket为空且disconnected信号已发送";
        }
    }
}

void ClientHandlerWorker::onReadyRead() {
    if ( !m_socket ) {
        return;
    }

    // 一次性读取所有可用数据
    QByteArray newData = m_socket->readAll();
    if ( newData.isEmpty() ) {
        return;
    }

    // 检查缓冲区大小，防止无限增长
    if ( m_receiveBuffer.size() + newData.size() > NetworkConstants::MaxPacketSize ) {
        qCCritical(lcServerClientHandler) << "接收缓冲区超过最大限制:" << NetworkConstants::MaxPacketSize
            << "当前大小:" << m_receiveBuffer.size()
            << "新增数据:" << newData.size();
        forceDisconnect();
        return;
    }

    // 预留空间以减少内存分配次数
    m_receiveBuffer.reserve(m_receiveBuffer.size() + newData.size());
    m_receiveBuffer.append(newData);

    // 更新心跳时间
    m_lastHeartbeat = QDateTime::currentDateTime();

    {
        QMutexLocker locker(&m_statsMutex);
        m_bytesReceived += newData.size();
    }

    // 处理缓冲区中的完整消息
    while ( !m_receiveBuffer.isEmpty() ) {
        // 步骤1：先验证数据完整性，同时获取MessageHeader
        MessageHeader header;
        QByteArray payload;
        qsizetype result = Protocol::parseMessage(m_receiveBuffer, header, payload);
        if ( result > 0 ) {
            // 步骤3：移除已处理的数据
            m_receiveBuffer.remove(0, result);

            // 步骤4：异步处理消息，使用 QMetaObject::invokeMethod 调度到主线程
            // 这样可以避免跨线程访问 QTcpSocket 的问题
            QMetaObject::invokeMethod(this, [this, header, payload]() {
                processMessage(header, payload);
            }, Qt::QueuedConnection);
        } else if ( result == 0 ) {
            // 消息无效，清空缓冲区
            qCWarning(lcServerClientHandler) << "接收到无效消息，清空缓冲区";
            m_receiveBuffer.clear();
        } else {
            // 数据不完整，等待更多数据
            break;
        }
    }
}

void ClientHandlerWorker::onDisconnected() {
    m_isConnectedAtomic.store(false, std::memory_order_release);
    qCInfo(lcServerClientHandler) << "客户端断开连接:" << clientId()
        << "(连接时长:" << m_connectionTime.secsTo(QDateTime::currentDateTime()) << "秒)";

    // 停止定时器
    if ( m_heartbeatCheckTimer ) {
        m_heartbeatCheckTimer->stop();
        qCDebug(lcServerClientHandler) << "心跳检查定时器已停止";
    }

    if ( m_heartbeatSendTimer ) {
        m_heartbeatSendTimer->stop();
        qCDebug(lcServerClientHandler) << "心跳发送定时器已停止";
    }

    // 记录连接统计信息
    qCDebug(lcServerClientHandler) << "连接统计 - 接收字节数:" << m_bytesReceived << "发送字节数:" << m_bytesSent;

    // 发送 disconnected 信号,让 ClientHandler 处理后续的停止逻辑
    // 注意:不要在这里调用 stop(),因为会导致信号还未处理完Worker就停止了
    // 使用成员变量确保只发送一次
    if ( !m_disconnectSignalSent.exchange(true) ) {
        qCDebug(lcServerClientHandler) << "发送 disconnected 信号, Worker:" << this
                                       << "发送线程:" << QThread::currentThread()
                                       << "Worker线程:" << thread();
        emit disconnected();
        qCDebug(lcServerClientHandler) << "disconnected 信号已发出";
    } else {
        qCDebug(lcServerClientHandler) << "disconnected 信号已发送过,跳过重复发送";
    }
}

void ClientHandlerWorker::onError(QAbstractSocket::SocketError error) {
    QString errorString = m_socket ? m_socket->errorString() : "未知错误";

    // 详细的错误日志记录
    qCWarning(lcServerClientHandler) << "套接字错误 [" << static_cast<int>(error) << "]:"
        << errorString << "(客户端:" << clientId() << ")";

    // 根据错误类型进行分类处理
    bool shouldForceDisconnect = false;
    QString errorCategory;

    switch ( error ) {
        case QAbstractSocket::RemoteHostClosedError:
            errorCategory = "远程主机关闭连接";
            shouldForceDisconnect = true;
            break;
        case QAbstractSocket::NetworkError:
            errorCategory = "网络错误";
            shouldForceDisconnect = true;
            break;
        case QAbstractSocket::ConnectionRefusedError:
            errorCategory = "连接被拒绝";
            shouldForceDisconnect = true;
            break;
        case QAbstractSocket::HostNotFoundError:
            errorCategory = "主机未找到";
            shouldForceDisconnect = true;
            break;
        case QAbstractSocket::SocketTimeoutError:
            errorCategory = "套接字超时";
            shouldForceDisconnect = false; // 超时可能是临时的，不立即断开
            break;
        default:
            errorCategory = QString("其他错误 (%1)").arg(static_cast<int>(error));
            shouldForceDisconnect = false;
            break;
    }

    qCDebug(lcServerClientHandler) << "错误分类:" << errorCategory
        << ", 是否强制断开:" << (shouldForceDisconnect ? "是" : "否");

    // 客户端主动断开（RemoteHostClosedError）是正常关闭流程，不视为服务端错误。
    // 其余错误才向上通知，避免 MainWindow 对正常断连弹窗警告。
    if ( error != QAbstractSocket::RemoteHostClosedError ) {
        emit errorOccurred(RdError(ErrorCode::NetworkDisconnected, errorString, "ClientHandlerWorker"));
    }

    // 对于严重错误，强制断开连接
    if ( shouldForceDisconnect ) {
        qCWarning(lcServerClientHandler) << "严重错误，强制断开客户端连接:" << clientId();
        forceDisconnect();
    }
}

void ClientHandlerWorker::checkHeartbeat() {
    // 未认证客户端不回应心跳。超时后释放未完成握手的连接和认证状态。
    if ( !isAuthenticated() ) {
        if (m_connectionTime.msecsTo(QDateTime::currentDateTime()) >= NetworkConstants::HeartbeatTimeout)
            forceDisconnect();
        return;
    }
    QDateTime now = QDateTime::currentDateTime();
    if ( m_lastHeartbeat.msecsTo(now) > NetworkConstants::HeartbeatTimeout ) {
        qCWarning(lcServerClientHandler) << "客户端心跳超时:" << clientId();
        forceDisconnect();
    }
}

void ClientHandlerWorker::processMessage(const MessageHeader& header, const QByteArray& payload) {
    if (!isConnected() || !m_socket || !m_socket->isEncrypted()) return;
    if (!desktopAvailable()) {
        forceDisconnect();
        return;
    }
    if (!m_isAuthenticated && header.type != MessageType::VERSION_EXCHANGE
        && header.type != MessageType::AUTHENTICATION_REQUEST) {
        forceDisconnect();
        return;
    }
    if (!Rdcp::allows(m_negotiated, header.type)) return;
    if (isViewOnly() && header.type != MessageType::VERSION_EXCHANGE
        && header.type != MessageType::AUTHENTICATION_REQUEST
        && header.type != MessageType::HEARTBEAT_RESPONSE
        && header.type != MessageType::ENCODE_PREFS) return;
    switch ( header.type ) {
        case MessageType::VERSION_EXCHANGE:
            handleVersionExchange(payload);
            break;
        case MessageType::AUTHENTICATION_REQUEST:
            handleAuthenticationRequest(payload);
            break;
        case MessageType::ENCODE_PREFS:
            handleEncodePrefs(payload);
            break;
        case MessageType::HEARTBEAT_RESPONSE:
            handleHeartbeat();
            break;
        case MessageType::MOUSE_EVENT:
            handleMouseEvent(payload);
            break;
        case MessageType::KEYBOARD_EVENT:
            handleKeyboardEvent(payload);
            break;
        case MessageType::CLIPBOARD_DATA:
            handleClipboardData(payload);
            break;
        case MessageType::CLIPBOARD_FILE_REQUEST:
            handleClipboardFileRequest(payload);
            break;
        case MessageType::CLIPBOARD_FILE_CHUNK:
            handleClipboardFileChunk(payload);
            break;
        case MessageType::FILE_TRANSFER_INIT:
            handleFileTransferInit(payload);
            break;
        case MessageType::FILE_TRANSFER_CHUNK:
            handleFileTransferChunk(payload);
            break;
        case MessageType::FILE_TRANSFER_ACK:
            handleFileTransferAck(payload);
            break;
        case MessageType::FILE_TRANSFER_CANCEL:
            handleFileTransferCancel(payload);
            break;
        default:
            qCWarning(lcServerClientHandler) << "未知消息类型:" << static_cast<int>(header.type);
            break;
    }
}

void ClientHandlerWorker::handleVersionExchange(const QByteArray& data) {
    qCDebug(lcServerClientHandler) << "处理版本交换请求";

    if (m_versionExchangeProcessed || !m_socket || !m_socket->isEncrypted()) {
        forceDisconnect();
        return;
    }
    m_versionExchangeProcessed = true;

    VersionExchangeResponse response;
    response.appVersion = QCoreApplication::applicationVersion();
    response.serverName = QStringLiteral("UltraDesktop Server");
#ifdef Q_OS_WIN
    response.serverOS = QStringLiteral("Windows");
#elif defined(Q_OS_MACOS)
    response.serverOS = QStringLiteral("macOS");
#else
    response.serverOS = QStringLiteral("Linux");
#endif

    VersionExchange request;
    const bool decoded = request.decode(data);
    response.status = decoded
        ? Rdcp::negotiate(request.appVersion, request.rdcp, response.appVersion, response.rdcp, m_negotiated)
        : Rdcp::Status::Malformed;
    if (response.status != Rdcp::Status::Ok) {
        // 拒绝响应不含盐值和认证参数，旧握手不能触发任何降级路径。
        sendMessage(MessageType::VERSION_EXCHANGE_RESPONSE, response);
        qCWarning(lcServerClientHandler) << "RDCP 握手被拒绝:" << static_cast<int>(response.status);
        if (!decoded) {
            emit errorOccurred(RdError(ErrorCode::DecodeFailed,
                                       QStringLiteral("版本交换请求解码失败"), "ClientHandlerWorker"));
        }
        forceDisconnect();
        return;
    }

    qCDebug(lcServerClientHandler) << "客户端:" << request.clientName
                                   << "OS:" << request.clientOS
                                   << "应用版本:" << request.appVersion;

    // Windows 自连只能通过系统服务的独立身份核验，普通服务一律拒绝自连声明。
    if (request.clientName == QString::fromLatin1(ProtocolConstants::SelfClientName)) {
        forceDisconnect();
        return;
    }
    m_viewOnly = request.viewOnly;
    const auto digest = m_socket->localCertificate().digest(QCryptographicHash::Sha256);
    const bool configured = m_authHandler.configure(m_accessCode, digest);
    m_accessCode.fill(QChar());
    m_accessCode.clear();
    if (!configured) {
        qCWarning(lcServerClientHandler) << "识别码认证初始化失败，拒绝连接";
        forceDisconnect();
        return;
    }
    response.iterations = AccessProof::Iterations;
    response.keyLength = AccessProof::Bytes;
    response.saltHex = QString::fromLatin1(m_authHandler.salt().toHex());
    sendMessage(MessageType::VERSION_EXCHANGE_RESPONSE, response);
}

void ClientHandlerWorker::handleEncodePrefs(const QByteArray& data) {
    // 边界守卫：未认证客户端不得影响编码器状态
    if (!m_isAuthenticated) {
        qCDebug(lcServerClientHandler) << "忽略未认证客户端的编码偏好消息:" << clientId();
        return;
    }

    EncodePrefs caps;
    if (!caps.decode(data)) {
        qCWarning(lcServerClientHandler) << "编码偏好消息解析失败:" << clientId();
        return;   // 非致命：编码器沿用当前/默认参数
    }

    qCDebug(lcServerClientHandler) << "收到编码偏好: 图像质量" << caps.imageQuality
                                   << "色深" << caps.colorDepth << "客户端:" << clientId();
    emit qualitySettingsReceived(caps.imageQuality);
    emit colorDepthReceived(caps.colorDepth);
}

void ClientHandlerWorker::handleAuthenticationRequest(const QByteArray& data) {
    qCDebug(lcServerClientHandler) << "处理认证请求";

    if (m_isAuthenticated) return;
    if (!m_authHandler.isConfigured() || !m_socket || !m_socket->isEncrypted()) {
        forceDisconnect();
        return;
    }
    if (m_authHandler.isRateLimited()) return;
    AuthenticationRequest authRequest;
    QByteArray proof;
    const auto result = m_authHandler.authenticate(authRequest.decode(data) ? authRequest.passwordHash : QString{},
                                                   proof, m_throttle.get());
    if (result == AuthResult::SUCCESS) {
        if (proof.size() != AccessProof::Bytes || !isConnected()) {
            forceDisconnect();
            return;
        }
        {
            QMutexLocker locker(&m_clientInfoMutex);
            m_isAuthenticated = true;
        }
        m_lastHeartbeat = QDateTime::currentDateTime();
        sendAuthenticationResponse(result, proof);
        emit authenticated();
        qCInfo(lcServerClientHandler) << "客户端识别码验证成功" << clientId();
        return;
    }
    if (result == AuthResult::ACCESS_DENIED) {
        sendAuthenticationResponse(result);
        forceDisconnect();
        return;
    }

    // 连接内采用指数退避，跨连接的失败次数由监听服务共享。
    const int delayMs = AuthHandler::backoffDelayMs(m_authHandler.failedAuthCount());
    qCDebug(lcServerClientHandler) << "认证失败: 延迟" << delayMs << "ms 后发送通用失败响应";
    QTimer::singleShot(delayMs, this, [this]() {
        // 状态复检：延迟期间若客户端已成功认证，挂起的失败响应不得再发射
        // （否则会补发矛盾报文并掐断已建立的会话）
        if (m_isAuthenticated) {
            return;
        }
        sendAuthenticationResponse(AuthResult::INVALID_CREDENTIALS);
    });
}

void ClientHandlerWorker::handleHeartbeat() {
    // 收到客户端的心跳响应，更新最后心跳时间
    m_lastHeartbeat = QDateTime::currentDateTime();
    qCDebug(lcServerClientHandler) << "收到客户端心跳响应:" << clientId();
}

void ClientHandlerWorker::sendHeartbeat() {
    if ( !m_socket || !m_socket->isOpen() ) {
        qCDebug(lcServerClientHandler) << "套接字未连接，无法发送心跳请求";
        return;
    }

    if ( !isAuthenticated() ) {
        qCDebug(lcServerClientHandler) << "客户端未认证，跳过心跳发送";
        return;
    }

    sendMessage(MessageType::HEARTBEAT, BaseMessage());

    qCDebug(lcServerClientHandler) << "发送心跳请求到客户端:" << clientId();
}

void ClientHandlerWorker::handleMouseEvent(const QByteArray& data) {
    if ( !isAuthenticated() ) {
        qCWarning(lcServerClientHandler) << "未认证客户端尝试发送鼠标事件";
        return;
    }

    if ( !m_inputSimulator ) {
        qCWarning(lcServerClientHandler) << "输入模拟器未初始化";
        return;
    }

    // MouseEvent结构: eventType(1) + x(2) + y(2) + wheelDelta(2) = 7字节
    if ( data.size() < 7 ) {
        qCWarning(lcServerClientHandler) << "鼠标事件数据不完整，期望至少7字节，实际: " << data.size();
        return;
    }

    QDataStream stream(data);
    stream.setByteOrder(QDataStream::LittleEndian);

    quint8 eventType;
    qint16 x, y;
    qint16 wheelDelta;

    stream >> eventType >> x >> y >> wheelDelta;

    // 检查数据流状态
    if ( stream.status() != QDataStream::Ok ) {
        qCWarning(lcServerClientHandler) << "鼠标事件数据解析失败";
        return;
    }

    // 根据 eventType 处理不同的鼠标事件
    MouseEventType mouseEventType = static_cast<MouseEventType>(eventType);

    switch ( mouseEventType ) {
        case MouseEventType::MOVE:
            // 处理鼠标移动
            m_inputSimulator->simulateMouseMove(x, y);
            break;
        case MouseEventType::LEFT_PRESS:
            m_inputSimulator->simulateMousePress(x, y, Qt::LeftButton);
            break;
        case MouseEventType::LEFT_RELEASE:
            m_inputSimulator->simulateMouseRelease(x, y, Qt::LeftButton);
            break;
        case MouseEventType::RIGHT_PRESS:
            m_inputSimulator->simulateMousePress(x, y, Qt::RightButton);
            break;
        case MouseEventType::RIGHT_RELEASE:
            m_inputSimulator->simulateMouseRelease(x, y, Qt::RightButton);
            break;
        case MouseEventType::MIDDLE_PRESS:
            m_inputSimulator->simulateMousePress(x, y, Qt::MiddleButton);
            break;
        case MouseEventType::MIDDLE_RELEASE:
            m_inputSimulator->simulateMouseRelease(x, y, Qt::MiddleButton);
            break;
        case MouseEventType::LEFT_DOUBLE_CLICK:
            m_inputSimulator->simulateMouseDoubleClick(x, y, Qt::LeftButton);
            break;
        case MouseEventType::RIGHT_DOUBLE_CLICK:
            m_inputSimulator->simulateMouseDoubleClick(x, y, Qt::RightButton);
            break;
        case MouseEventType::MIDDLE_DOUBLE_CLICK:
            m_inputSimulator->simulateMouseDoubleClick(x, y, Qt::MiddleButton);
            break;
        case MouseEventType::WHEEL_UP:
        case MouseEventType::WHEEL_DOWN:
            // 处理滚轮事件
            if ( wheelDelta != 0 ) {
                m_inputSimulator->simulateMouseWheel(x, y, wheelDelta);
            }
            break;
        default:
            qCWarning(lcServerClientHandler) << "未知的鼠标事件类型: " << static_cast<int>(eventType);
            break;
    }
}

void ClientHandlerWorker::handleKeyboardEvent(const QByteArray& data) {
    if ( !isAuthenticated() ) {
        qCWarning(lcServerClientHandler) << "未认证客户端尝试发送键盘事件";
        return;
    }

    if ( !m_inputSimulator ) {
        qCWarning(lcServerClientHandler) << "输入模拟器未初始化";
        return;
    }

    // 文本采用长度前缀，功能键可无文本，单字母也不足 17 字节。由协议解码器检查完整性。
    KeyboardEvent keyEvent;
    if ( !keyEvent.decode(data) ) {
        qCWarning(lcServerClientHandler) << "键盘事件数据解析失败";
        return;
    }

    // Qt 键盘事件的 key() 和 modifiers() 是分离的
    // key() 返回纯键码（不包含 KeypadModifier）
    // modifiers() 返回修饰符标志（包含 KeypadModifier: 0x20000000）
    // 我们需要组合它们以便正确识别小键盘按键

    int qtKey = static_cast<int>(keyEvent.keyCode);
    Qt::KeyboardModifiers qtModifiers = static_cast<Qt::KeyboardModifiers>(keyEvent.modifiers);

    // 如果 modifiers 包含 KeypadModifier，将其添加到 key 值中
    if ( qtModifiers & Qt::KeypadModifier ) {
        qtKey |= 0x20000000;  // 添加 KeypadModifier 标志
        qCDebug(lcServerClientHandler) << "Keypad modifier detected, combined key:" << Qt::hex << qtKey;
    }

    if ( keyEvent.eventType == KeyboardEventType::KEY_PRESS ) {
        m_inputSimulator->simulateKeyPress(qtKey, qtModifiers);
    } else if ( keyEvent.eventType == KeyboardEventType::KEY_RELEASE ) {
        m_inputSimulator->simulateKeyRelease(qtKey, qtModifiers);
    } else {
        qCWarning(lcServerClientHandler) << "未知的键盘事件类型: " << static_cast<int>(keyEvent.eventType);
    }
}

void ClientHandlerWorker::sendAuthenticationResponse(AuthResult result, const QByteArray& proof) {
    AuthenticationResponse response;
    response.result = result;
    if (result == AuthResult::SUCCESS) {
        response.sessionId = generateSessionId();
        response.serverProof = proof;
    }
    sendMessage(MessageType::AUTHENTICATION_RESPONSE, response);
    qCDebug(lcServerClientHandler) << "发送认证响应，结果:" << static_cast<int>(result);
}

QString ClientHandlerWorker::generateSessionId() const {
    QByteArray data = QString("%1_%2_%3")
        .arg(clientId())
        .arg(QDateTime::currentMSecsSinceEpoch())
        .arg(QRandomGenerator::global()->generate())
        .toUtf8();

    return QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
}

// ==================== 剪贴板消息处理 ====================

void ClientHandlerWorker::handleClipboardData(const QByteArray& data) {
    if (!isAuthenticated()) {
        qCWarning(lcServerClientHandler) << "未认证客户端尝试发送剪贴板数据";
        return;
    }

    // 载荷大小守卫：拒绝超大剪贴板数据，避免下游内存浪费（与客户端共用 ProtocolConstants::MaxClipboardPayloadSize）
    if (data.size() > static_cast<qsizetype>(ProtocolConstants::MaxClipboardPayloadSize)) {
        qCWarning(lcServerClientHandler) << "剪贴板消息载荷过大，已拒绝，大小:" << data.size();
        return;
    }

    ClipboardMessage message;
    if (!message.decode(data)) {
        qCWarning(lcServerClientHandler) << "剪贴板消息解析失败";
        return;
    }

    if (message.isText()) {
        qCDebug(lcServerClientHandler) << "接收到剪贴板文本，长度:" << message.text().length();
    } else if (message.isImage()) {
        qCDebug(lcServerClientHandler) << "接收到剪贴板图片，尺寸:" << message.width << "x" << message.height
                 << ", 数据大小:" << message.imageData().size();
    } else if (message.isFileList()) {
        qCDebug(lcServerClientHandler) << "接收到剪贴板文件列表，文件数:"
                                       << message.fileList().files.size();
    }

    emit clipboardDataReceived(message);
}

// ==================== 文件传输消息处理 ====================

void ClientHandlerWorker::handleClipboardFileRequest(const QByteArray& data) {
    if (!isAuthenticated()) {
        qCWarning(lcServerClientHandler) << "未认证客户端尝试请求剪贴板文件";
        return;
    }

    ClipboardFileRequest request;
    if (!request.decode(data)) {
        qCWarning(lcServerClientHandler) << "剪贴板文件请求解析失败";
        return;
    }

    qCDebug(lcServerClientHandler) << "客户端请求剪贴板文件，索引:" << request.fileIndex;
    emit fileContentRequestReceived(request.fileIndex);
}

void ClientHandlerWorker::handleClipboardFileChunk(const QByteArray& data) {
    if (!isAuthenticated()) {
        qCWarning(lcServerClientHandler) << "未认证客户端尝试发送剪贴板文件数据块";
        return;
    }

    ClipboardFileChunk chunk;
    if (!chunk.decode(data)) {
        qCWarning(lcServerClientHandler) << "剪贴板文件数据块解析失败";
        return;
    }

    qCDebug(lcServerClientHandler) << "客户端剪贴板文件数据块，索引:" << chunk.fileIndex
                                   << "大小:" << chunk.data.size();
    emit clipboardFileChunkReceived(chunk.fileIndex, chunk.data, chunk.flags);
}

void ClientHandlerWorker::handleFileTransferInit(const QByteArray& data) {
    if (!isAuthenticated()) {
        qCWarning(lcServerClientHandler) << "未认证客户端尝试发起大文件传输";
        return;
    }

    FileTransferInit init;
    if (!init.decode(data)) {
        qCWarning(lcServerClientHandler) << "大文件传输发起请求解析失败";
        return;
    }

    qCDebug(lcServerClientHandler) << "客户端发起大文件传输，索引:" << init.fileIndex;
    emit fileTransferInitReceived(init.fileIndex);
}

void ClientHandlerWorker::handleFileTransferChunk(const QByteArray& data) {
    if (!isAuthenticated()) {
        qCWarning(lcServerClientHandler) << "未认证客户端尝试发送大文件数据块";
        return;
    }

    FileTransferChunk chunk;
    if (!chunk.decode(data)) {
        qCWarning(lcServerClientHandler) << "大文件数据块解析失败";
        return;
    }

    qCDebug(lcServerClientHandler) << "客户端大文件数据块，索引:" << chunk.fileIndex
                                   << "SEQ:" << chunk.seq << "大小:" << chunk.data.size();
    emit fileTransferChunkReceived(chunk.fileIndex, chunk.seq, chunk.data);
}

void ClientHandlerWorker::handleFileTransferAck(const QByteArray& data) {
    if (!isAuthenticated()) {
        qCWarning(lcServerClientHandler) << "未认证客户端尝试发送大文件确认";
        return;
    }

    FileTransferAck ack;
    if (!ack.decode(data)) {
        qCWarning(lcServerClientHandler) << "大文件确认解析失败";
        return;
    }

    qCDebug(lcServerClientHandler) << "客户端大文件确认，索引:" << ack.fileIndex
                                   << "ACK SEQ:" << ack.ackSeq;
    emit fileChunkAckReceived(ack.fileIndex, ack.ackSeq);
}

void ClientHandlerWorker::handleFileTransferCancel(const QByteArray& data) {
    if (!isAuthenticated()) {
        qCWarning(lcServerClientHandler) << "未认证客户端尝试取消大文件传输";
        return;
    }

    FileTransferCancel cancel;
    if (!cancel.decode(data)) {
        qCWarning(lcServerClientHandler) << "大文件取消解析失败";
        return;
    }

    qCInfo(lcServerClientHandler) << "客户端取消文件传输，索引:" << cancel.fileIndex;
    emit fileTransferCancelled(cancel.fileIndex);
}
