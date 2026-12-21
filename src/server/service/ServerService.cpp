// src/server/service/ServerService.cpp
#include "server/service/ServerService.h"

#include <QtCore/QStandardPaths>
#include <QtCore/QTimer>
#include <QtNetwork/QTcpSocket>

#include "common/clipboard/ClipboardManager.h"
#include "common/config/RemoteAccessSettings.h"
#include "common/config/RuntimeProfile.h"
#include "common/config/SettingsManager.h"
#include "common/error/ErrorCode.h"
#include "common/error/RdError.h"
#include "common/logging/LoggingCategories.h"
#include "common/network/Protocol.h"
#include "common/platform/LoopbackIdentity.h"
#include "common/threading/ThreadManager.h"
#include "core/transfer/FileTransferManager.h"
#include "server/capture/CapturePipeline.h"
#include "server/clienthandler/AuthHandler.h"
#include "server/dataflow/QueueManager.h"
#include "server/listener/TcpListener.h"
#include "server/session/ServerSession.h"

namespace {
bool desktopAvailable()
{
#ifdef Q_OS_WIN
    if (RuntimeProfile::temporary()) return LocalDesktop::temporaryDesktopAvailable();
#endif
    return true;
}

void rejectConnection(qintptr descriptor)
{
    QTcpSocket rejected;
    if (rejected.setSocketDescriptor(descriptor)) rejected.abort();
}
}

ServerService::ServerService(ThreadManager *threadManager,
                             QueueManager *queueManager,
                             SettingsManager *settingsManager,
                             QObject *parent)
    : QObject(parent)
    , m_threadManager(threadManager)
    , m_queueManager(queueManager)
    , m_settingsManager(settingsManager)
    , m_throttle(std::make_shared<LoginThrottle>())
{
    m_clipboardManager = new ClipboardManager(this);
    if (RuntimeProfile::temporary()) {
        m_desktopMonitor = new QTimer(this);
        m_desktopMonitor->setInterval(500);
        connect(m_desktopMonitor, &QTimer::timeout, this, [this] {
            const bool available = desktopAvailable();
            if (!available && m_state != State::Stopped) {
                // 锁屏、切换用户或 RDP 断开时释放端口和所有连接。恢复后重新认证。
                stop();
                m_desktopMonitor->start();
            } else if (available && m_state == State::Stopped) {
                start(m_port);
            }
        });
    }
    if (m_settingsManager) {
        connect(m_settingsManager, &SettingsManager::remoteAccessChanged, this, [this] {
            m_throttle = std::make_shared<LoginThrottle>();
            // 已接入的连接（含正在握手的连接）持有旧认证策略，走正常断开和回收路径。
            for (auto* session : m_sessions)
                QMetaObject::invokeMethod(session, &ServerSession::shutdown, Qt::QueuedConnection);
        });
    }

    // 服务端本地文本复制 → 广播到所有客户端
    connect(m_clipboardManager, &ClipboardManager::clipboardTextChanged,
            this, [this](const QString& text) {
                ClipboardMessage msg(text);
                broadcastClipboardToAllSessions(msg);
            });

    // 服务端本地图片复制 → 广播到所有客户端
    connect(m_clipboardManager, &ClipboardManager::clipboardImageChanged,
            this, [this](const QByteArray& imageData, quint32 width, quint32 height) {
                ClipboardMessage msg(imageData, width, height);
                broadcastClipboardToAllSessions(msg);
            });

    // 文件传输管理器（接收目录默认下载目录，可在 SettingsManager 配置覆盖）
    const QString downloadDir = m_settingsManager
        ? m_settingsManager->getString(QStringLiteral("fileTransfer.downloadDir"),
              QStandardPaths::writableLocation(QStandardPaths::DownloadLocation))
        : QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    m_fileTransferManager = new FileTransferManager(downloadDir, this);

    // 超时检测定时器：每秒检查一次，自动取消挂死传输
    auto* timeoutTimer = new QTimer(this);
    connect(timeoutTimer, &QTimer::timeout, this, [this]() {
        m_fileTransferManager->checkTimeouts();
    });
    timeoutTimer->start(2000);  // 2s 间隔（>= 超时阈值的粒度够用）

    // 服务端本地文件复制 → 广播 FILE_LIST 到所有客户端
    connect(m_clipboardManager, &ClipboardManager::clipboardFilesChanged,
            this, [this](const ClipboardFileList& files) {
                ClipboardMessage msg(files);
                broadcastClipboardToAllSessions(msg);
            });

    // 文件数据回发：lastChunk=true 走小文件单块通道，lastChunk=false 走大文件分块通道
    connect(m_fileTransferManager, &FileTransferManager::fileChunkReady,
            this, [this](int fileIndex, const QByteArray& chunk, quint32 seq, bool lastChunk) {
                const quint32 index = static_cast<quint32>(fileIndex);
                if (lastChunk) {
                    ClipboardFileChunk msg;
                    msg.fileIndex = index;
                    msg.flags = 0x01;  // lastChunk
                    msg.data = chunk;
                    sendFileMessageToSession(m_fileRequestSessions.value(index),
                                             MessageType::CLIPBOARD_FILE_CHUNK, msg);
                } else {
                    FileTransferChunk msg;
                    msg.fileIndex = index;
                    msg.seq = seq;
                    msg.data = chunk;
                    sendFileMessageToSession(m_fileRequestSessions.value(index),
                                             MessageType::FILE_TRANSFER_CHUNK, msg);
                }
            });
    // 粘贴方接收大文件块 → 回发 ACK 推进复制方滑动窗口
    connect(m_fileTransferManager, &FileTransferManager::fileChunkAckNeeded,
            this, [this](int fileIndex, quint32 seq) {
                FileTransferAck ack;
                ack.fileIndex = static_cast<quint32>(fileIndex);
                ack.ackSeq = seq;
                sendFileMessageToSession(m_fileRequestSessions.value(ack.fileIndex),
                                         MessageType::FILE_TRANSFER_ACK, ack);
            });

    // 传输结束（完成/错误）清理会话映射
    connect(m_fileTransferManager, &FileTransferManager::transferComplete,
            this, [this](int fileIndex, const QString& savedPath) {
                m_fileRequestSessions.remove(fileIndex);
                qCInfo(lcServer) << "文件传输完成:" << fileIndex << savedPath;
            });
    connect(m_fileTransferManager, &FileTransferManager::transferError,
            this, [this](int fileIndex, const QString& errorMessage) {
                // 回发 CANCEL 通知请求方（避免上下文悬挂）
                const QString reqSession = m_fileRequestSessions.value(fileIndex);
                if (!reqSession.isEmpty()) {
                    FileTransferCancel cancel;
                    cancel.fileIndex = static_cast<quint32>(fileIndex);
                    sendFileMessageToSession(reqSession, MessageType::FILE_TRANSFER_CANCEL, cancel);
                }
                m_fileRequestSessions.remove(fileIndex);
                qCWarning(lcServer) << "文件传输错误:" << fileIndex << errorMessage;
            });
}

ServerService::~ServerService()
{
    if (m_clipboardManager) {
        m_clipboardManager->setEnabled(false);
    }
    stop();
}

bool ServerService::start(quint16 port)
{
    if (m_state != State::Stopped) {
        qCWarning(lcServer) << "ServerService: already running";
        return false;
    }

    m_port = port;
    if (m_desktopMonitor && !desktopAvailable()) {
        m_desktopMonitor->start();
        emit listenerStatusChanged(State::Stopped, 0, {});
        return true;
    }
    if (m_desktopMonitor) m_desktopMonitor->stop();
    m_state = State::Starting;
    emit listenerStatusChanged(m_state, 0, {});

    // 不缓存启动时的明文凭据。新连接使用最新一次设置。
    if (!m_settingsManager || !RemoteAccessSettings::load(*m_settingsManager)) {
        qCCritical(lcServer) << "ServerService: 认证配置无效，拒绝启动";
        m_state = State::Stopped;
        emit listenerStatusChanged(State::Failed, 0, {});
        return false;
    }

    auto listener = std::make_unique<TcpListener>(nullptr, m_settingsManager);
    m_tcpListener = listener.get();
    if (!m_threadManager->createThread("TcpListener", std::move(listener))) {
        qCCritical(lcServer) << "ServerService: failed to create TcpListener thread";
        m_tcpListener = nullptr;
        m_state = State::Stopped;
        emit listenerStatusChanged(State::Failed, 0, {});
        return false;
    }

    // 已入队的旧监听器信号不能影响新端口。
    const auto generation = ++m_generation;
    connect(m_tcpListener, &TcpListener::listening, this, [this, generation](quint16 bound) {
        if (m_generation == generation) onTcpListenerListening(bound);
    });
    connect(m_tcpListener, &TcpListener::errorOccurred, this, [this, generation](const RdError& error) {
        if (m_generation == generation) onTcpListenerError(error);
    });
    connect(m_tcpListener, &TcpListener::newConnection, this, [this, generation](qintptr descriptor) {
        if (m_generation != generation || !m_tcpListener->takeConnection(descriptor)) return;
        if (canShare()) onNewConnection(descriptor);
        else rejectConnection(descriptor);
    });
    connect(m_tcpListener, &Worker::started, m_tcpListener, [worker = m_tcpListener, port]() {
        worker->startListening(port);
    }, Qt::SingleShotConnection);

    if (!m_threadManager->startThread("TcpListener")) {
        qCCritical(lcServer) << "ServerService: failed to start TcpListener thread";
        stop();
        emit listenerStatusChanged(State::Failed, 0, {});
        return false;
    }
    if (m_desktopMonitor) m_desktopMonitor->start();
    return true;
}

void ServerService::stop()
{
    if (m_desktopMonitor) m_desktopMonitor->stop();
    if (m_state == State::Stopped || m_state == State::Stopping) return;

    ++m_generation;
    m_state = State::Stopping;
    emit listenerStatusChanged(m_state, 0, {});

    m_clipboardManager->setEnabled(false);
    if (m_tcpListener) {
        // Worker::cleanup 在监听线程同步关 socket，返回后可以立即重新绑定。
        (void)m_threadManager->destroyThread("TcpListener");
        m_tcpListener = nullptr;
    }
    // 先结束帧广播，之后销毁订阅者以及各自的传输和编码线程。
    stopCapturePipeline();
    cleanupSessions();
    m_fileRequestSessions.clear();
    m_fileTransferManager->cancelAllTransfers();
    m_state = State::Stopped;
    emit listenerStatusChanged(m_state, 0, {});
}

bool ServerService::canShare() const
{
    return isRunning() && desktopAvailable();
}

bool ServerService::isRunning() const
{
    return m_state == State::Listening;
}

quint16 ServerService::port() const
{
    return m_port;
}

void ServerService::startCapturePipeline()
{
    if (!m_threadManager->hasThread("CapturePipeline")) {
        auto pipeline = std::make_unique<CapturePipeline>(m_threadManager, m_queueManager);
        m_capturePipeline = pipeline.get();
        if (!m_threadManager->createThread("CapturePipeline", std::move(pipeline))) {
            qCCritical(lcServer) << "ServerService: failed to create CapturePipeline";
            m_capturePipeline = nullptr;
            return;
        }
    }

    // 转发 CapturePipeline 错误信号（先断开避免 stop/start 循环累积）
    disconnect(m_capturePipeline, &Worker::errorOccurred,
               this, &ServerService::errorOccurred);
    connect(m_capturePipeline, &Worker::errorOccurred,
            this, &ServerService::errorOccurred);

    if (!m_threadManager->startThread("CapturePipeline")) {
        qCWarning(lcServer) << "ServerService: failed to start CapturePipeline";
    }
}

void ServerService::stopCapturePipeline()
{
    if (m_capturePipeline) {
        (void)m_threadManager->destroyThread("CapturePipeline");
        m_capturePipeline = nullptr;
    }
}

void ServerService::cleanupSessions()
{
    for (auto *session : m_sessions) {
        // 断开信号避免 shutdown 后 stale 回调
        disconnect(session, nullptr, this, nullptr);
        (void)m_threadManager->destroyThread(QString("ServerSession_%1").arg(session->socketDescriptor()));
    }
    m_sessions.clear();
}

void ServerService::onTcpListenerListening(quint16 port)
{
    if (m_state != State::Starting) return;
    if (!desktopAvailable()) {
        stop();
        if (m_desktopMonitor) m_desktopMonitor->start();
        return;
    }
    m_port = port;
    m_state = State::Listening;
    startCapturePipeline();
    m_clipboardManager->setEnabled(true);
    const auto cert = m_tcpListener->sslCertificate();
    if (cert.isNull()) {
        // 普通监听器必须提供实际使用的公开证书。
        emit listenerStatusChanged(State::Unknown, 0, {});
        return;
    }
    emit listenerStatusChanged(m_state, m_port, cert.toDer());
}

void ServerService::onTcpListenerError(const RdError &error)
{
    if (m_state == State::Starting) {
        stop();
        emit listenerStatusChanged(State::Failed, 0, {});
    }
    emit errorOccurred(error);
}

void ServerService::onNewConnection(qintptr socketDescriptor)
{
    qCInfo(lcServer) << "ServerService: new connection, descriptor:" << socketDescriptor;

    auto cert = m_tcpListener->sslCertificate();
    auto key = m_tcpListener->sslPrivateKey();

    // 每次新连接时读取最新识别码。读取失败或识别码为空时拒绝接入。
    const auto code = RemoteAccessSettings::load(*m_settingsManager);
    if (!code || !RemoteAccessSettings::validCode(*code)) {
        rejectConnection(socketDescriptor);
        qCWarning(lcServer) << "认证配置无效，拒绝连接";
        return;
    }

    auto session = std::make_unique<ServerSession>(socketDescriptor, cert, key,
                                                   m_threadManager, *code, m_throttle);
    auto *sessionPtr = session.get();

    QString threadName = QString("ServerSession_%1").arg(socketDescriptor);
    if (!m_threadManager->createThread(threadName, std::move(session))) {
        qCCritical(lcServer) << "ServerService: failed to create ServerSession thread";
        return;
    }

    connect(sessionPtr, &ServerSession::authenticated,
            this, &ServerService::onSessionAuthenticated);
    connect(sessionPtr, &ServerSession::disconnected,
            this, &ServerService::onSessionDisconnected);
    connect(sessionPtr, &ServerSession::errorOccurred,
            this, [this](const RdError &err) {
                qCWarning(lcServer) << "ServerSession error:" << err.logLabel();
            });
    connect(sessionPtr, &ServerSession::clipboardDataReceived,
            this, &ServerService::onSessionClipboardData);

    // ── 文件传输信号接线 ──
    connect(sessionPtr, &ServerSession::clipboardFileListReceived,
            this, [this](const ClipboardFileList& files, const QString& sessionId) {
                onSessionFileList(files, sessionId);
            });
    connect(sessionPtr, &ServerSession::fileContentRequestReceived,
            this, &ServerService::onFileContentRequest);
    connect(sessionPtr, &ServerSession::fileTransferInitReceived,
            this, &ServerService::onFileTransferInit);
    connect(sessionPtr, &ServerSession::clipboardFileChunkReceived,
            this, [this](quint32 fileIndex, const QByteArray& data, quint8 flags, const QString& sessionId) {
                Q_UNUSED(sessionId);
                if (!canShareFromSession()) return;
                m_fileTransferManager->handleIncomingChunk(fileIndex, data, (flags & 0x01) != 0);
            });
    connect(sessionPtr, &ServerSession::fileTransferChunkReceived,
            this, [this](quint32 fileIndex, quint32 seq, const QByteArray& data, const QString& sessionId) {
                if (!canShareFromSession()) return;
                if (!m_fileRequestSessions.contains(fileIndex))
                    m_fileRequestSessions.insert(fileIndex, sessionId);
                m_fileTransferManager->handleIncomingChunk(fileIndex, data, false, seq);
            });
    connect(sessionPtr, &ServerSession::fileChunkAckReceived,
            this, &ServerService::onFileChunkAck);
    connect(sessionPtr, &ServerSession::fileTransferCancelled,
            this, &ServerService::onFileTransferCancelled);

    m_sessions.append(sessionPtr);
    if (!m_threadManager->startThread(threadName)) {
        m_sessions.removeOne(sessionPtr);
        (void)m_threadManager->destroyThread(threadName);
        return;
    }

    emit clientConnected(QString::number(socketDescriptor));
}

void ServerService::onSessionAuthenticated(const QString &sessionId)
{
    if (!canShareFromSession()) return;
    qCInfo(lcServer) << "ServerService: session authenticated:" << sessionId;

    // 认证完成后才订阅，避免缓存首帧在编码线程启动前被清空。
    if (m_capturePipeline) {
        for (auto* session : m_sessions) {
            if (session->sessionId() == sessionId) {
                QMetaObject::invokeMethod(m_capturePipeline, "subscribe", Qt::QueuedConnection,
                                          Q_ARG(ServerSession*, session));
                break;
            }
        }
#ifndef UD_TEST_TEMPORARY_DESKTOP
        QMetaObject::invokeMethod(m_capturePipeline, "startCapture", Qt::QueuedConnection);
#endif
    }

    emit clientAuthenticated(sessionId);
}

void ServerService::onSessionDisconnected(const QString &sessionId)
{
    if (!m_sessions.contains(qobject_cast<ServerSession*>(sender()))) return;
    qCInfo(lcServer) << "ServerService: session disconnected:" << sessionId;

    // 清理该会话关联的文件传输映射
    for (auto it = m_fileRequestSessions.begin(); it != m_fileRequestSessions.end();) {
        if (it.value() == sessionId) {
            it = m_fileRequestSessions.erase(it);
        } else {
            ++it;
        }
    }

    for (int i = 0; i < m_sessions.size(); ++i) {
        if (m_sessions[i]->sessionId() == sessionId) {
            auto *session = m_sessions[i];
            if (m_capturePipeline && m_threadManager->isThreadRunning("CapturePipeline")) {
                QMetaObject::invokeMethod(m_capturePipeline, "unsubscribe",
                                          Qt::BlockingQueuedConnection,
                                          Q_ARG(ServerSession *, session));
            }

            // 销毁会话线程——shutdown() 已在本线程完成子线程清理，此处回收 ServerSession
            // 线程自身。否则线程泄漏累积，且 socket 描述符被 OS 复用后新连接会因线程名
            // "ServerSession_<描述符>" 撞名导致 createThread 失败、连接无法建立。
            const QString threadName = QString("ServerSession_%1").arg(session->socketDescriptor());
            if (m_threadManager && m_threadManager->hasThread(threadName)) {
                (void)m_threadManager->stopThread(threadName, true);
                (void)m_threadManager->destroyThread(threadName);
            }

            m_sessions.removeAt(i);
            break;
        }
    }

    if (m_sessions.isEmpty() && m_capturePipeline) {
        QMetaObject::invokeMethod(m_capturePipeline, "stopCapture", Qt::QueuedConnection);
    }

    emit clientDisconnected(sessionId);
}

bool ServerService::canShareFromSession() const {
    // 锁屏或切换端口前已排队的消息，恢复共享后也不能再生效。
    auto* session = qobject_cast<ServerSession*>(sender());
    return session && m_sessions.contains(session) && session->isAuthenticated() && canShare();
}

void ServerService::onSessionClipboardData(const ClipboardMessage& message) {
    if (!canShareFromSession()) return;
    // 客户端→服务端：仅写入服务端系统剪贴板，不广播给其他客户端
    if (message.isText()) {
        m_clipboardManager->applyRemoteText(message.text());
    } else if (message.isImage()) {
        m_clipboardManager->applyRemoteImage(message.imageData());
    } else if (message.isFileList()) {
        qCDebug(lcServer) << "onSessionClipboardData - 收到 FILE_LIST（走 clipboardFileListReceived）";
    }
}

void ServerService::onSessionFileList(const ClipboardFileList& files, const QString& sessionId) {
    if (!canShareFromSession()) return;
    Q_UNUSED(sessionId);
    // 客户端→服务端：仅存储文件元数据，不广播给其他客户端。
    // 服务端本地文件复制由 ClipboardManager::clipboardFilesChanged 信号独立广播。
    m_clipboardManager->applyRemoteFiles(files);
}

void ServerService::onFileContentRequest(quint32 fileIndex, const QString& sessionId) {
    if (!prepareFileSend(fileIndex, sessionId, false)) {
        // 请求被拒：回发 CANCEL 通知客户端（避免上下文悬挂）
        FileTransferCancel cancel;
        cancel.fileIndex = fileIndex;
        sendFileMessageToSession(sessionId, MessageType::FILE_TRANSFER_CANCEL, cancel);
    }
}

void ServerService::onFileTransferInit(quint32 fileIndex, const QString& sessionId) {
    if (!prepareFileSend(fileIndex, sessionId, true)) {
        FileTransferCancel cancel;
        cancel.fileIndex = fileIndex;
        sendFileMessageToSession(sessionId, MessageType::FILE_TRANSFER_CANCEL, cancel);
    }
}

bool ServerService::prepareFileSend(quint32 fileIndex, const QString& sessionId, bool requireLarge) {
    if (!canShareFromSession()) return false;
    // 仅服务端本地剪贴板作为应答数据源（客户端↔服务端直连架构）
    const ClipboardFileList list = m_clipboardManager->lastFileList();
    if (fileIndex >= static_cast<quint32>(list.files.size())) {
        qCWarning(lcServer) << "文件请求索引越界:" << fileIndex;
        return false;
    }

    const quint64 fileSize = list.files.at(fileIndex).fileSize;
    const bool isLarge = fileSize > FileTransferManager::kSmallFileThreshold;
    if (isLarge != requireLarge) {
        qCWarning(lcServer) << (isLarge ? "大文件应走 FILE_TRANSFER_INIT"
                                        : "小文件应走 CLIPBOARD_FILE_REQUEST")
                            << "，忽略请求:" << fileIndex;
        return false;
    }

    const QString sourcePath = m_clipboardManager->lastFilePath(fileIndex);
    if (sourcePath.isEmpty()) {
        qCWarning(lcServer) << "无法定位源文件路径:" << list.files.at(fileIndex).fileName;
        return false;
    }

    if (m_fileRequestSessions.contains(fileIndex)) {
        qCWarning(lcServer) << "该文件索引已有传输，拒绝重复请求:" << fileIndex;
        return false;
    }
    m_fileRequestSessions.insert(fileIndex, sessionId);
    m_fileTransferManager->handleFileRequest(fileIndex, list, sourcePath);
    return true;
}

void ServerService::onFileChunkAck(quint32 fileIndex, quint32 ackSeq, const QString& sessionId) {
    if (!canShareFromSession()) return;
    if (m_fileRequestSessions.value(fileIndex) != sessionId) {
        qCWarning(lcServer) << "拒绝非归属会话的 ACK:" << sessionId << "fileIndex:" << fileIndex;
        return;
    }
    m_fileTransferManager->handleAck(fileIndex, ackSeq);
}

void ServerService::onFileTransferCancelled(quint32 fileIndex, const QString& sessionId) {
    if (!canShareFromSession()) return;
    if (m_fileRequestSessions.value(fileIndex) != sessionId) {
        qCWarning(lcServer) << "拒绝非归属会话的取消:" << sessionId << "fileIndex:" << fileIndex;
        return;
    }
    m_fileRequestSessions.remove(fileIndex);
    m_fileTransferManager->cancelTransfer(fileIndex);
    qCInfo(lcServer) << "文件传输已取消: fileIndex=" << fileIndex;
}

void ServerService::sendFileMessageToSession(const QString& sessionId, MessageType type, const IMessageCodec& message) {
    if (!canShare()) return;
    if (sessionId.isEmpty()) {
        qCWarning(lcServer) << "文件消息回发失败：无目标会话";
        return;
    }

    ServerSession* target = nullptr;
    for (auto* session : m_sessions) {
        if (session->sessionId() == sessionId) {
            target = session;
            break;
        }
    }
    if (!target || !target->isAuthenticated()) {
        qCWarning(lcServer) << "文件消息回发失败：会话不存在或未认证";
        return;
    }

    const QByteArray encoded = Protocol::createMessage(type, message);
    if (encoded.isEmpty()) return;

    // lambda 上下文绑定 target：会话销毁时待处理调用自动取消，避免悬垂指针
    QMetaObject::invokeMethod(target,
                              [target, type, encoded]() {
                                  target->sendEncodedFileMessage(type, encoded);
                              },
                              Qt::QueuedConnection);
}

void ServerService::broadcastClipboardToAllSessions(const ClipboardMessage& message) {
    if (!canShare()) return;
    // 预编码消息包（一次性，所有 session 复用相同字节）
    QByteArray encoded = Protocol::createMessage(MessageType::CLIPBOARD_DATA, message);
    if (encoded.isEmpty()) return;

    for (auto* session : m_sessions) {
        if (session->isAuthenticated()) {
            QMetaObject::invokeMethod(session,
                                      &ServerSession::sendClipboardData,
                                      Qt::QueuedConnection,
                                      encoded);
        }
    }
}
