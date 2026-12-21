// src/server/session/ServerSession.cpp
#include "server/session/ServerSession.h"

#include <memory>
#include <utility>

#include <QtCore/QMetaObject>
#include <QtCore/QThread>
#include <QtCore/QUuid>
#include <QtNetwork/QTcpSocket>

#include "common/error/RdError.h"
#include "common/logging/LoggingCategories.h"
#include "common/network/Protocol.h"
#include "common/threading/ThreadManager.h"
#include "server/clienthandler/ClientHandlerWorker.h"
#include "server/dataprocessing/DataProcessingWorker.h"
#include "server/session/SessionQueuePair.h"

ServerSession::ServerSession(qintptr socketDescriptor,
                             const QSslCertificate& cert,
                             const QSslKey& key,
                             ThreadManager* threadMgr,
                             const QString& accessCode,
                             const std::shared_ptr<LoginThrottle>& throttle,
                             QObject* parent)
    : Worker(parent)
    , m_socketDescriptor(socketDescriptor)
    , m_cert(cert)
    , m_key(key)
    , m_threadManager(threadMgr)
    , m_accessCode(accessCode)
    , m_throttle(throttle) {
    m_sessionId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    setName(QString("ServerSession_%1").arg(m_sessionId.left(8)));
}

ServerSession::~ServerSession() {
    // 退出时可能只完成了接入，工作线程尚未来得及将描述符交给 ClientHandler。
    if (!m_queues && m_socketDescriptor != -1) {
        QTcpSocket pending;
        if (pending.setSocketDescriptor(m_socketDescriptor)) pending.abort();
    }
    if (!m_shuttingDown) {
        shutdown();
    }
}

bool ServerSession::initialize() {
    qCDebug(lcServer) << "ServerSession::initialize() —" << m_sessionId;

    // 1. 创建私有队列对
    m_queues = std::make_unique<SessionQueuePair>();
    m_queues->initialize();

    // 2. 创建 ClientHandlerWorker（子线程，暂不启动——启动顺序见步骤 5）
    auto client = std::make_unique<ClientHandlerWorker>(m_socketDescriptor,
                                                        &m_queues->processedQueue,
                                                        m_accessCode, m_throttle,
                                                        m_cert, m_key);
    m_clientHandler = client.get();
    m_accessCode.clear();

    // 3. 创建 DataProcessingWorker（子线程，autoStart=false，认证成功后才启动）
    m_dataWorker = new DataProcessingWorker();
    m_dataWorker->setQueues(&m_queues->captureQueue, &m_queues->processedQueue);
    m_dataWorker->setProcessingTimeout(2000);

    const QString dataThreadName = QString("DataProc_%1").arg(m_sessionId.left(8));

    // 跨线程只传光标值，锁屏退出时不会再解引用已销毁的捕获对象。
    connect(this, &ServerSession::cursorUpdateReady, m_clientHandler,
            [handler = m_clientHandler](const CursorMessage& cursor) {
        handler->sendMessage(MessageType::CURSOR_SHAPE, cursor);
    }, Qt::QueuedConnection);

    // 4. 所有信号连接必须在任何线程启动之前建立：worker 线程启动后随时可能发射
    // authenticated/disconnected，而连接建立前发射的信号会被 Qt 静默丢弃，
    // 造成 ServerSession 与 worker 认证态永久分裂（回归项：信号丢失→状态分裂）
    connect(m_clientHandler, &ClientHandlerWorker::authenticated, this, [this, dataThreadName]() {
        if (m_shuttingDown || !m_clientHandler || !m_clientHandler->isConnected()) return;
        m_authenticated = true;
        // 启动 DataProcessingWorker
        (void)m_threadManager->startThread(dataThreadName);
        emit authenticated(m_sessionId);
        qCInfo(lcServer) << "ServerSession authenticated:" << m_sessionId;
    }, Qt::QueuedConnection);

    connect(m_clientHandler, &ClientHandlerWorker::disconnected, this, [this]() {
        qCInfo(lcServer) << "ServerSession client disconnected:" << m_sessionId;
        shutdown();
    }, Qt::QueuedConnection);

    connect(m_clientHandler, &ClientHandlerWorker::errorOccurred, this, [this](const RdError& err) {
        qCWarning(lcServer) << "ServerSession client error:" << err.logLabel();
        emit errorOccurred(err);
    }, Qt::QueuedConnection);

    // 质量参数闭环：ClientHandlerWorker → DataProcessingWorker
    connect(m_clientHandler, &ClientHandlerWorker::qualitySettingsReceived,
            m_dataWorker, &DataProcessingWorker::setJpegQuality,
            Qt::QueuedConnection);

    // 色深参数闭环：ClientHandlerWorker → DataProcessingWorker
    connect(m_clientHandler, &ClientHandlerWorker::colorDepthReceived,
            m_dataWorker, &DataProcessingWorker::setChromaSubsampling,
            Qt::QueuedConnection);

    // 转发剪贴板数据：FILE_LIST 走独立信号（携带 sessionId），其余走原信号
    connect(m_clientHandler, &ClientHandlerWorker::clipboardDataReceived,
            this, [this](const ClipboardMessage& message) {
                if (message.isFileList()) {
                    emit clipboardFileListReceived(message.fileList(), m_sessionId);
                } else {
                    emit clipboardDataReceived(message);
                }
            }, Qt::QueuedConnection);

    // 转发文件传输消息（补 sessionId）
    connect(m_clientHandler, &ClientHandlerWorker::fileContentRequestReceived,
            this, [this](quint32 fileIndex) {
                emit fileContentRequestReceived(fileIndex, m_sessionId);
            }, Qt::QueuedConnection);
    connect(m_clientHandler, &ClientHandlerWorker::clipboardFileChunkReceived,
            this, [this](quint32 fileIndex, const QByteArray& data, quint8 flags) {
                emit clipboardFileChunkReceived(fileIndex, data, flags, m_sessionId);
            }, Qt::QueuedConnection);
    connect(m_clientHandler, &ClientHandlerWorker::fileTransferInitReceived,
            this, [this](quint32 fileIndex) {
                emit fileTransferInitReceived(fileIndex, m_sessionId);
            }, Qt::QueuedConnection);
    connect(m_clientHandler, &ClientHandlerWorker::fileTransferChunkReceived,
            this, [this](quint32 fileIndex, quint32 seq, const QByteArray& data) {
                emit fileTransferChunkReceived(fileIndex, seq, data, m_sessionId);
            }, Qt::QueuedConnection);
    connect(m_clientHandler, &ClientHandlerWorker::fileChunkAckReceived,
            this, [this](quint32 fileIndex, quint32 ackSeq) {
                emit fileChunkAckReceived(fileIndex, ackSeq, m_sessionId);
            }, Qt::QueuedConnection);
    connect(m_clientHandler, &ClientHandlerWorker::fileTransferCancelled,
            this, [this](quint32 fileIndex) {
                emit fileTransferCancelled(fileIndex, m_sessionId);
            }, Qt::QueuedConnection);

    // 5. 启动线程：先注册 DataProc（autoStart=false），再启动 ClientHandler——
    // 后者的 initialize() 立即启动 TLS 握手，认证成功后触发的 authenticated 回调
    // 需要 data 线程已注册。识别码的 PBKDF2 派生由
    // ClientHandlerWorker 在收到握手请求时于本线程同步完成。
    if (!m_threadManager->createThread(dataThreadName,
                                       std::unique_ptr<Worker>(m_dataWorker), false, true, 3)) {
        m_clientHandler = nullptr;
        m_dataWorker = nullptr;
        qCCritical(lcServer) << "ServerSession: Failed to create DataProcessingWorker thread";
        emit errorOccurred(RdError(ErrorCode::ThreadStartFailed,
                                   QStringLiteral("DataProcessingWorker 线程创建失败"),
                                   "ServerSession"));
        return false;
    }

    m_clientHandlerThreadName = QString("ClientHandler_%1").arg(m_sessionId.left(8));
    if (!m_threadManager->createThread(m_clientHandlerThreadName, std::move(client), true)) {
        m_clientHandlerThreadName.clear();
        m_clientHandler = nullptr;
        qCCritical(lcServer) << "ServerSession: Failed to create ClientHandlerWorker thread";
        emit errorOccurred(RdError(ErrorCode::ThreadStartFailed,
                                   QStringLiteral("ClientHandlerWorker 线程创建失败"),
                                   "ServerSession"));
        return false;
    }

    qCInfo(lcServer) << "ServerSession initialized:" << m_sessionId;
    return true;
}

void ServerSession::cleanup() {
    qCDebug(lcServer) << "ServerSession::cleanup() —" << m_sessionId;

    // 逆序停止子线程
    // DataProc 线程为 autoStart=false，仅在认证成功后启动。认证失败即断开的
    // 会话其线程从未 exec()，此时 BlockingQueuedConnection 因目标线程无事件循环
    // 应答而永久阻塞，导致 cleanup() 卡死、disconnected 信号不发射、会话残留。
    if (m_dataWorker && m_dataWorker->thread()
        && m_dataWorker->thread()->isRunning()) {
        QMetaObject::invokeMethod(m_dataWorker, "stopProcessingAndClearQueues",
                                  Qt::BlockingQueuedConnection);
    }

    if (!m_clientHandlerThreadName.isEmpty() && m_threadManager) {
        (void)m_threadManager->stopThread(m_clientHandlerThreadName, false);
        (void)m_threadManager->destroyThread(m_clientHandlerThreadName);
    }

    // DataProcessingWorker 线程
    const QString dataThreadName = QString("DataProc_%1").arg(m_sessionId.left(8));
    if (m_dataWorker && m_threadManager && m_threadManager->hasThread(dataThreadName)) {
        (void)m_threadManager->stopThread(dataThreadName, false);
        (void)m_threadManager->destroyThread(dataThreadName);
    }

    // 清理队列
    if (m_queues) {
        m_queues->captureQueue.clear();
        m_queues->processedQueue.clear();
    }

    m_dataWorker = nullptr;
    m_clientHandler = nullptr;

    qCInfo(lcServer) << "ServerSession cleaned up:" << m_sessionId;
}

void ServerSession::processTask() {
    QThread::msleep(1);  // 事件循环驱动
}

void ServerSession::enqueueFrame(const CapturedFrame& frame) {
    if (m_shuttingDown || !m_queues) return;
    m_queues->captureQueue.tryEnqueueDrainToLatest(frame);  // Drain-to-Latest
}

void ServerSession::shutdown() {
    if (m_shuttingDown) return;
    m_shuttingDown = true;
    m_authenticated = false;

    qCInfo(lcServer) << "ServerSession::shutdown() —" << m_sessionId;

    cleanup();
    emit disconnected(m_sessionId);
}

QString ServerSession::sessionId() const {
    return m_sessionId;
}

QString ServerSession::clientAddress() const {
    if (m_clientHandler) {
        return m_clientHandler->clientAddress();
    }
    return QString();
}

bool ServerSession::isAuthenticated() const {
    return m_authenticated;
}

void ServerSession::sendClipboardData(const QByteArray& encodedMessage) {
    if (m_shuttingDown || !m_clientHandler || m_clientHandler->isViewOnly()) return;
    QMetaObject::invokeMethod(m_clientHandler,
                              &ClientHandlerWorker::sendEncodedMessage,
                              Qt::QueuedConnection,
                              encodedMessage);
}

void ServerSession::sendEncodedFileMessage(MessageType type, const QByteArray& encoded) {
    Q_UNUSED(type);
    if (m_shuttingDown || !m_clientHandler || m_clientHandler->isViewOnly()) return;
    QMetaObject::invokeMethod(m_clientHandler,
                              &ClientHandlerWorker::sendEncodedMessage,
                              Qt::QueuedConnection,
                              encoded);
}
