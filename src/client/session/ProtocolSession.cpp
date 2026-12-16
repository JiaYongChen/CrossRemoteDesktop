#include "ProtocolSession.h"

#include "client/network/ConnectionManager.h"
#include "client/session/DecodePipeline.h"
#include "common/config/ProtocolConstants.h"
#include "common/logging/LoggingCategories.h"

ProtocolSession::ProtocolSession(ConnectionManager* connectionManager,
                                 DecodePipeline* pipeline,
                                 QObject* parent)
    : QObject(parent)
    , m_connectionManager(connectionManager)
    , m_pipeline(pipeline) {
    if (m_connectionManager) {
        setupConnections();
    }
}

void ProtocolSession::setupConnections() {
    if (m_pipeline) {
        // 自动重连路径只发 reconnecting，手动重试可能不经过 disconnected。
        connect(m_connectionManager, &ConnectionManager::connecting, m_pipeline, &DecodePipeline::invalidateFrames);
        connect(m_connectionManager, &ConnectionManager::reconnecting, m_pipeline, &DecodePipeline::invalidateFrames);
        connect(m_connectionManager, &ConnectionManager::disconnected, m_pipeline, &DecodePipeline::invalidateFrames);
    }
    connect(m_connectionManager, &ConnectionManager::errorOccurred,
        this, &ProtocolSession::sessionError);
    connect(m_connectionManager, &ConnectionManager::messageReceived,
        this, &ProtocolSession::onMessageReceived);
}

void ProtocolSession::startSession() {
    // 仅在认证成功后调用（RemoteDesktopSession 于 Authenticated 状态信号中触发），
    // 无需认证守卫；管线由构造注入，null 属编程错误
    Q_ASSERT_X(m_pipeline, "ProtocolSession::startSession()",
               "decode pipeline 未初始化");
    if ( !m_pipeline ) {
        qCCritical(lcClientSessionProtocol) << "startSession: pipeline 为 null，放弃启动（Release 防护）";
        return;
    }
    m_pipeline->start();
}

bool ProtocolSession::isActive() const {
    // 无独立会话标志：认证态 + 管线运行态即为激活。
    // close() 流程中管线先停 → isActive 立即为 false，输入事件停止序列化
    return m_connectionManager && m_connectionManager->isAuthenticated()
        && m_pipeline && m_pipeline->isRunning();
}

bool ProtocolSession::isConnected() const {
    return m_connectionManager && m_connectionManager->isConnected();
}

// ── 消息路由 ──

void ProtocolSession::onMessageReceived(MessageType type, const QByteArray& data) {
    switch (type) {
        case MessageType::DESKTOP_STATE:
            if (m_connectionManager && m_connectionManager->isAuthenticated() && data.size() == 2
                && quint8(data[0]) <= quint8(m_connectionManager->nativeSignIn()
                    ? DesktopState::NativeUnavailable : DesktopState::CaptureStarting) && quint8(data[1]) <= 1)
                emit desktopStateChanged(static_cast<DesktopState>(quint8(data[0])), data[1] != 0);
            break;
        case MessageType::SCREEN_DATA:
            if (m_connectionManager && m_connectionManager->isConnected()) {
                handleScreenData(data);
            }
            break;
        case MessageType::CURSOR_SHAPE:
            handleCursorPosition(data);
            break;
        case MessageType::CLIPBOARD_DATA:
            handleClipboardData(data);
            break;
        case MessageType::CLIPBOARD_FILE_REQUEST: {
            ClipboardFileRequest req;
            if (req.decode(data)) {
                emit fileContentRequestReceived(req.fileIndex);
            }
            break;
        }
        case MessageType::CLIPBOARD_FILE_CHUNK: {
            ClipboardFileChunk chunk;
            if (chunk.decode(data)) {
                emit clipboardFileChunkReceived(chunk.fileIndex, chunk.data, chunk.flags);
            }
            break;
        }
        case MessageType::FILE_TRANSFER_INIT: {
            FileTransferInit init;
            if (init.decode(data)) {
                emit fileTransferInitReceived(init.fileIndex);
            }
            break;
        }
        case MessageType::FILE_TRANSFER_CHUNK: {
            FileTransferChunk chunk;
            if (chunk.decode(data)) {
                emit fileTransferChunkReceived(chunk.fileIndex, chunk.seq, chunk.data);
            }
            break;
        }
        case MessageType::FILE_TRANSFER_ACK: {
            FileTransferAck ack;
            if (ack.decode(data)) {
                emit fileTransferAckReceived(ack.fileIndex, ack.ackSeq);
            }
            break;
        }
        case MessageType::FILE_TRANSFER_CANCEL: {
            FileTransferCancel cancel;
            if (cancel.decode(data)) {
                emit fileTransferCancelled(cancel.fileIndex);
            }
            break;
        }
        default:
            break;
    }
}

void ProtocolSession::handleScreenData(const QByteArray& data) {
    // 1. 协议级解码 + 校验
    ScreenData screenData{};
    if (!screenData.decode(data)) {
        qCWarning(lcClientSessionProtocol) << "ProtocolSession::handleScreenData() — decode failed";
        return;
    }
    if (screenData.imageData.isEmpty() || screenData.dataSize == 0) {
        return;
    }
    if (static_cast<quint32>(screenData.imageData.size()) != screenData.dataSize) {
        qCWarning(lcClientSessionProtocol) << "ProtocolSession::handleScreenData() — size mismatch";
        return;
    }

    // 2. 更新远程屏幕尺寸
    if (screenData.flags & static_cast<quint8>(ScreenDataFlags::SCALED)) {
        if (screenData.originalWidth > 0 && screenData.originalHeight > 0) {
            QSize newSz(screenData.originalWidth, screenData.originalHeight);
            if (newSz != m_remoteScreenSize) {
                m_remoteScreenSize = newSz;
                emit remoteScreenSizeChanged(m_remoteScreenSize);
            }
        }
    } else if (screenData.width > 0 && screenData.height > 0) {
        // 非缩放帧：直接用帧尺寸（首帧即设置，不等 SCALED 帧）
        QSize newSz(screenData.width, screenData.height);
        if (newSz != m_remoteScreenSize) {
            m_remoteScreenSize = newSz;
            emit remoteScreenSizeChanged(m_remoteScreenSize);
        }
    }

    // 3. 投递到解码管线（同线程直接调用）
    if (m_pipeline && m_pipeline->isRunning()) {
        m_pipeline->enqueueFrame(std::move(screenData), m_remoteScreenSize);
    }
}

void ProtocolSession::handleCursorPosition(const QByteArray& data) {
    CursorMessage message;
    if (message.decode(data)) {
        static int s_cursorRcvCount = 0;
        ++s_cursorRcvCount;
        if (s_cursorRcvCount <= 20 || s_cursorRcvCount % 60 == 0)
            qCDebug(lcClientSessionProtocol) << "[CURSOR-TRACE] CLIENT recv #" << s_cursorRcvCount
                << "pos:" << message.posX << "," << message.posY
                << "size:" << message.width << "x" << message.height;
        emit cursorUpdated(message);
    }
}

void ProtocolSession::handleClipboardData(const QByteArray& data) {
    // 载荷大小守卫：与服务端共用 ProtocolConstants::MaxClipboardPayloadSize，拒绝超大剪贴板避免内存浪费
    if (data.size() > static_cast<qsizetype>(ProtocolConstants::MaxClipboardPayloadSize)) {
        qCWarning(lcClientSessionProtocol) << "剪贴板消息载荷过大，已拒绝，大小:" << data.size();
        return;
    }
    ClipboardMessage message;
    if (!message.decode(data)) {
        qCWarning(lcClientSessionProtocol) << "ProtocolSession::handleClipboardData() — decode failed";
        return;
    }
    if (message.isText()) {
        emit clipboardTextReceived(message.text());
    } else if (message.isImage()) {
        emit clipboardImageReceived(message.imageData());
    } else if (message.isFileList()) {
        emit clipboardFilesReceived(message.fileList());
    }
}

// ── 输入事件序列化 ──

void ProtocolSession::sendMouseEvent(int x, int y, int eventType) {
    if (!isActive()) return;

    MouseEvent mouseEvent;
    mouseEvent.x = x;
    mouseEvent.y = y;
    mouseEvent.eventType = static_cast<MouseEventType>(eventType);
    mouseEvent.wheelDelta = 0;
    m_connectionManager->sendMessage(MessageType::MOUSE_EVENT, mouseEvent);
}

void ProtocolSession::sendKeyboardEvent(int key, int modifiers, bool pressed, const QString& text) {
    if (!isActive()) return;

    KeyboardEvent keyEvent;
    keyEvent.keyCode = key;
    keyEvent.modifiers = modifiers;
    keyEvent.eventType = pressed ? KeyboardEventType::KEY_PRESS : KeyboardEventType::KEY_RELEASE;
    keyEvent.text = text;
    m_connectionManager->sendMessage(MessageType::KEYBOARD_EVENT, keyEvent);
}

void ProtocolSession::sendWheelEvent(int x, int y, int delta, int orientation) {
    Q_UNUSED(orientation);
    if (!isActive()) return;

    MouseEvent wheelEvent;
    wheelEvent.x = x;
    wheelEvent.y = y;
    wheelEvent.eventType = delta > 0 ? MouseEventType::WHEEL_UP : MouseEventType::WHEEL_DOWN;
    wheelEvent.wheelDelta = delta;
    m_connectionManager->sendMessage(MessageType::MOUSE_EVENT, wheelEvent);
}

// ── 剪贴板序列化 ──

void ProtocolSession::sendClipboardText(const QString& text) {
    // 仅认证后发送：认证前（含 VerifyingTrust 挂起、AuthFailed 重输窗口）服务端
    // 未验证或未授权，剪贴板内容不得过线。用 isAuthenticated 而非 isActive：
    // 后者混入管线运行态，GL 上下文重建等 UI 事件会使其抖动为 false 而静默丢数据
    if (!m_connectionManager || !m_connectionManager->isAuthenticated()) return;
    ClipboardMessage message(text);
    m_connectionManager->sendMessage(MessageType::CLIPBOARD_DATA, message);
}

void ProtocolSession::sendClipboardImage(const QByteArray& imageData, quint32 width, quint32 height) {
    if (!m_connectionManager || !m_connectionManager->isAuthenticated()) return;
    ClipboardMessage message(imageData, width, height);
    m_connectionManager->sendMessage(MessageType::CLIPBOARD_DATA, message);
}

void ProtocolSession::sendClipboardFileRequest(quint32 fileIndex) {
    if (!m_connectionManager || !m_connectionManager->isAuthenticated()) return;
    ClipboardFileRequest req;
    req.fileIndex = fileIndex;
    m_connectionManager->sendMessage(MessageType::CLIPBOARD_FILE_REQUEST, req);
}

void ProtocolSession::sendFileTransferInit(quint32 fileIndex) {
    if (!m_connectionManager || !m_connectionManager->isAuthenticated()) return;
    FileTransferInit init;
    init.fileIndex = fileIndex;
    m_connectionManager->sendMessage(MessageType::FILE_TRANSFER_INIT, init);
}

void ProtocolSession::sendClipboardFileChunk(quint32 fileIndex, const QByteArray& data, bool lastChunk) {
    if (!m_connectionManager || !m_connectionManager->isAuthenticated()) return;
    ClipboardFileChunk chunk;
    chunk.fileIndex = fileIndex;
    chunk.flags = lastChunk ? 0x01 : 0x00;
    chunk.data = data;
    m_connectionManager->sendMessage(MessageType::CLIPBOARD_FILE_CHUNK, chunk);
}

void ProtocolSession::sendFileTransferChunk(quint32 fileIndex, quint32 seq, const QByteArray& data) {
    if (!m_connectionManager || !m_connectionManager->isAuthenticated()) return;
    FileTransferChunk chunk;
    chunk.fileIndex = fileIndex;
    chunk.seq = seq;
    chunk.data = data;
    m_connectionManager->sendMessage(MessageType::FILE_TRANSFER_CHUNK, chunk);
}

void ProtocolSession::sendFileTransferAck(quint32 fileIndex, quint32 ackSeq) {
    if (!m_connectionManager || !m_connectionManager->isAuthenticated()) return;
    FileTransferAck ack;
    ack.fileIndex = fileIndex;
    ack.ackSeq = ackSeq;
    m_connectionManager->sendMessage(MessageType::FILE_TRANSFER_ACK, ack);
}

void ProtocolSession::sendFileTransferCancel(quint32 fileIndex) {
    if (!m_connectionManager || !m_connectionManager->isAuthenticated()) return;
    FileTransferCancel cancel;
    cancel.fileIndex = fileIndex;
    m_connectionManager->sendMessage(MessageType::FILE_TRANSFER_CANCEL, cancel);
}

void ProtocolSession::sendClipboardFiles(const ClipboardFileList& files) {
    if (!m_connectionManager || !m_connectionManager->isAuthenticated()) return;
    ClipboardMessage message(files);
    m_connectionManager->sendMessage(MessageType::CLIPBOARD_DATA, message);
}

// ── 连接控制 ──

void ProtocolSession::disconnectFromHost() {
    if (m_connectionManager) {
        m_connectionManager->disconnectFromHost();
    }
}
