#include "RemoteDesktopSession.h"

#include <QtCore/QFileInfo>
#include <QtCore/QStandardPaths>
#include <QtCore/QTimer>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QApplication>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QVBoxLayout>

#include "client/decode/GpuDecodeTarget.h"
#include "client/network/ConnectionManager.h"
#include "client/session/DecodePipeline.h"
#include "client/session/ProtocolSession.h"
#include "client/window/ClientRemoteWindow.h"
#include "client/window/ConnectionLifecycle.h"
#include "client/window/CursorManager.h"
#include "client/window/DragDropHandler.h"
#include "client/window/GLTextureViewport.h"
#include "client/window/InputForwarder.h"
#include "common/clipboard/ClipboardManager.h"
#include "common/config/RemoteAccessSettings.h"
#include "common/config/SettingsManager.h"
#include "common/logging/LoggingCategories.h"
#include "common/network/Protocol.h"
#include "core/transfer/FileTransferManager.h"
#ifdef Q_OS_WIN
#include "WindowsLogin.h"
#endif

RemoteDesktopSession::RemoteDesktopSession(const ConnectionParams& params,
                                           const QString& connectionId,
                                           SettingsManager& settings,
                                           QObject* parent)
    : QObject(parent)
    , m_connectionId(connectionId)
    , m_params(params)
    , m_settings(&settings) {

    // 所有网络对象在 Main 线程创建并保持——QSslSocket 的平台级回调绑定 Main 线程，
    // Qt 异步 I/O 不阻塞 GUI；只有解码在独立 DecodeThread 进行。

    createDecodePipeline();
    createNetworkComponents();
    createWindow();
    wireSignals();

    // 不需要 Network 线程：TcpClient/ConnectionManager/ProtocolSession/DecodePipeline 全部在 Main 线程
}

RemoteDesktopSession::~RemoteDesktopSession() {
    if (!m_closing) {
        close();
    }
}

void RemoteDesktopSession::setLocalServiceIdentity(quint16 port, const QByteArray& identity) {
    m_connectionManager->setLocalServiceIdentity(port, identity);
}

void RemoteDesktopSession::createNetworkComponents() {
    // ConnectionManager 构造函数内部创建 TcpClient（Qt 父子关系）
    m_connectionManager = new ConnectionManager(this, m_settings);
    m_connectionManager->setViewOnly(m_params.viewOnly);

    // ── 预设认证凭证（在 connectToHost 前，handleHandshakeResponse 会自动使用）──
    m_connectionManager->setAccessCode(m_params.accessCode);

    // ── 网络参数配置 ──
    m_connectionManager->setConnectionTimeout(m_params.connectionTimeout);
    m_connectionManager->setAutoReconnect(m_params.autoReconnect);
    m_connectionManager->setReconnectInterval(m_params.reconnectInterval);

    // ── 显示参数（认证成功后经 SESSION_CAPABILITIES 携带到服务端）──
    m_connectionManager->setColorDepth(m_params.colorDepth);
    m_connectionManager->setImageQuality(m_params.imageQuality);

    // 所有客户端组件驻留 Main 线程（Network 线程已于架构简化中移除），
    // 设 this 为 parent 实现自动析构清理
    m_protocolSession = new ProtocolSession(m_connectionManager, m_decodePipeline, this);

    // 文件传输管理器（接收目录默认下载目录，可在 SettingsManager 配置覆盖）
    const QString downloadDir = m_settings
        ? m_settings->getString(QStringLiteral("fileTransfer.downloadDir"),
              QStandardPaths::writableLocation(QStandardPaths::DownloadLocation))
        : QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    m_fileTransferManager = new FileTransferManager(downloadDir, this);

    // 客户端传输超时检测（与服务端 ServerService 对标）
    auto* timeoutTimer = new QTimer(this);
    connect(timeoutTimer, &QTimer::timeout, this, [this]() {
        if (m_fileTransferManager) m_fileTransferManager->checkTimeouts();
    });
    timeoutTimer->start(2000);
}

void RemoteDesktopSession::createDecodePipeline() {
    m_decodePipeline = new DecodePipeline(m_connectionId, this);
}

void RemoteDesktopSession::createWindow() {
    m_window = new ClientRemoteWindow(m_protocolSession, nullptr);

    // GL 挂载
    GLTextureViewport* gl = m_window->glViewport();
    if (gl) {
        gl->attachFrameBuffer(m_decodePipeline->frameBuffer());

        // GL 视口注入到管线
        m_decodePipeline->setGLViewport(gl);

        // GL 资源销毁前停止管线，避免 DecodeWorker 持有的 GpuDecodeTarget
        // 裸指针在上下文重建时悬空（use-after-free）
        connect(gl, &GLTextureViewport::glResourcesAboutToBeDestroyed,
            m_decodePipeline, &DecodePipeline::stop);

        // GpuDecodeTarget 与 GL 上下文均在首次曝光后的 initializeGL 中创建，
        // 此处（show 之前）唯一有效的注入路径是 glContextReady 信号
        connect(gl, &GLTextureViewport::glContextReady, m_decodePipeline,
            [this, pipeline = m_decodePipeline, gl]() {
                pipeline->notifyGLReady();
                if (gl->decodeTarget()) {
                    pipeline->setDecodeTarget(gl->decodeTarget());
                }
                // GL 上下文重建后重启管线（首次初始化阶段未认证，跳过）。
                // 判据用 isAuthenticated 而非 isActive：后者的「管线运行中」分量与
                // 「停止后重启」的前提自相矛盾（恒假），会使管线在一次上下文重建后永久停转
                if (m_connectionManager->isAuthenticated() && !pipeline->isRunning()) {
                    pipeline->start();
                }
            });
    }

    // InputForwarder → ProtocolSession
    InputForwarder* inputForwarder = m_window->findChild<InputForwarder*>();
    if (inputForwarder) {
        inputForwarder->setProtocolSession(m_protocolSession);
    }

    // ── CursorManager 注入到 InputForwarder 和 GLTextureViewport ──
    CursorManager* cursorMgr = m_window->cursorManager();
    if (cursorMgr) {
        // 设置坐标映射所需的服务端屏幕尺寸
        if (m_protocolSession) {
            cursorMgr->setRemoteScreenSize(m_protocolSession->remoteScreenSize());
        }
        if (inputForwarder) {
            inputForwarder->setCursorManager(cursorMgr);
        }
        if (gl) {
            gl->setCursorManager(cursorMgr);
        }
    }

    // ── 分发 ConnectionParams 配置到窗口组件 ──

    // 主机名 → 窗口标题
    if (!m_params.hostname.isEmpty()) {
        m_window->updateWindowTitle(m_params.hostname);
    }

    // 全屏模式
    m_window->setFullScreen(m_params.fullScreen);

    // 窗口尺寸（仅非全屏时生效）
    if (!m_params.fullScreen) {
        m_window->resize(m_params.windowWidth, m_params.windowHeight);
    }

    // 仅查看模式 → 禁用输入转发
    m_window->setInputEnabled(!m_params.viewOnly);

    // 仅查看模式 → 叠加层角标 + 标题后缀
    m_window->setViewOnly(m_params.viewOnly);
    if (m_params.viewOnly) m_window->restrictToViewing();

    // 剪贴板共享标志（供 toggleViewOnly 恢复时使用）
    m_window->setShareClipboard(m_params.shareClipboard);

    m_connectionManager->setClipboardEnabled(m_params.shareClipboard && !m_params.viewOnly);

    // 远程光标显隐
    if (cursorMgr) {
        cursorMgr->setCursorEnabled(m_params.showCursor);
    }

    m_window->show();
    m_window->raise();
    m_window->activateWindow();
    QApplication::processEvents();
}

void RemoteDesktopSession::wireSignals() {
#ifdef Q_OS_WIN
    auto* login = new WindowsLogin(m_connectionManager, m_window, m_params.host, static_cast<quint16>(m_params.port));
    connect(login, &WindowsLogin::failed, this, &RemoteDesktopSession::onConnectionError);
    connect(login, &WindowsLogin::cancelled, m_window, [this] {
        m_window->setLoginNotice(tr("已取消登录，连接已保留。"));
    });
#endif
    ConnectionLifecycle* lifecycle = m_window->connectionLifecycle();
    lifecycle->setEndpoint(m_params.host, static_cast<quint16>(m_params.port));
    connect(lifecycle, &ConnectionLifecycle::retryRequested, this, &RemoteDesktopSession::start);
    auto* forwarder = m_window->findChild<InputForwarder*>();
    const auto resetDesktop = [this, forwarder] {
        if (forwarder) forwarder->setDesktopBlocked(true);
        m_window->setDesktopStatus({});
        m_window->setLoginNotice({});
    };
    connect(m_connectionManager, &ConnectionManager::connecting, m_window, resetDesktop);
    connect(m_connectionManager, &ConnectionManager::reconnecting, m_window, resetDesktop);
    connect(m_connectionManager, &ConnectionManager::disconnected, m_window, resetDesktop);
    connect(m_connectionManager, &ConnectionManager::authenticated, m_window, [this, forwarder] {
        if (forwarder) forwarder->setDesktopBlocked(m_connectionManager->isUnattended());
    });
    connect(m_protocolSession, &ProtocolSession::desktopStateChanged, m_window,
            [this, forwarder](DesktopState state, bool viewOnly) {
        if (!m_window) return;
        if (viewOnly) m_window->restrictToViewing();
        if (forwarder) forwarder->setDesktopBlocked(state != DesktopState::Ready);
        if (state != DesktopState::NativeSignIn) m_window->setLoginNotice({});
        if (state != DesktopState::Ready && state != DesktopState::NativeSignIn)
            m_decodePipeline->invalidateFrames();
        QString status;
        switch (state) {
        case DesktopState::Waiting:
        case DesktopState::SigningIn:
        case DesktopState::Unlocking:
            status = tr("正在等待 Windows 会话…");
            break;
        case DesktopState::OtherUser: status = tr("其他用户正在使用此电脑，无法接管桌面。"); break;
        case DesktopState::LoginFailed: status = tr("Windows 登录未完成，请检查凭据后重新连接。"); break;
        case DesktopState::Manual: status = tr("正在等待被控机登录。"); break;
        case DesktopState::SessionUnavailable: status = tr("控制台会话不可用，请检查远程桌面连接。"); break;
        case DesktopState::RdpActive:
            status = tr("同一 Windows 用户正在使用 RDP。断开 RDP 后将自动尝试恢复原桌面。");
            break;
        case DesktopState::RdpRecovering:
            status = tr("RDP 已断开，正在等待 Windows 验证以恢复原桌面。恢复后，被控机的显示器可能会显示桌面。");
            break;
        case DesktopState::RdpFailed:
            status = tr("无法恢复原 RDP 会话。请检查 Windows 登录状态后重新连接。");
            break;
        case DesktopState::CaptureStarting: status = tr("Windows 已登录，正在等待画面…"); break;
        case DesktopState::CaptureUnavailable: status = tr("暂时无法获取桌面画面。请检查显示输出、远程桌面会话或系统安全提示。"); break;
        case DesktopState::NativeUnavailable:
            status = tr("Windows 登录画面暂不可用，可能受到系统或显示输出限制。可通过登录框或在被控机上登录。");
            break;
        case DesktopState::NativeSignIn:
        case DesktopState::Ready: break;
        }
        m_window->setDesktopStatus(status);
    });

    // 窗口销毁时置空裸指针：session 存活至 deleteLater 期间若迟到事件，
    // 其 lambda 中 m_window 访问不悬垂
    connect(m_window, &QObject::destroyed, this, [this] { m_window = nullptr; });

    // ── 管道事件 → ConnectionLifecycle（驱动窗口标题与终端处理）──
    connect(m_connectionManager, &ConnectionManager::connecting,
            lifecycle, &ConnectionLifecycle::onConnecting);
    connect(m_connectionManager, &ConnectionManager::connected,
            lifecycle, &ConnectionLifecycle::onConnected);
    connect(m_connectionManager, &ConnectionManager::authenticated,
            lifecycle, &ConnectionLifecycle::onAuthenticated);
    connect(m_connectionManager, &ConnectionManager::disconnected,
            lifecycle, &ConnectionLifecycle::onDisconnected);
    connect(m_connectionManager, &ConnectionManager::reconnecting,
            lifecycle, &ConnectionLifecycle::onReconnecting);

    // ── 认证成功：启动会话 + 补发剪贴板 + 上报实际通过验证的凭据 ──
    connect(m_connectionManager, &ConnectionManager::authenticated,
            this, [this] {
                if (m_closing || !m_window) return;
                m_protocolSession->startSession();
                if (!m_connectionManager->isUnattended()) {
                    auto* clipboard = m_window->findChild<ClipboardManager*>();
                    if (clipboard && clipboard->isEnabled()) clipboard->resync();
                }
                const bool self = m_connectionManager->isSelfConnection();
                emit authenticated(m_connectionId, self ? QString{} : m_connectionManager->accessCode(),
                                   !self && m_params.rememberAccessCode);
            });

    // ── 认证失败（预期结果，非系统故障）──
    connect(m_connectionManager, &ConnectionManager::authenticationFailed,
            this, [this](AuthResult result, const QString& message) {
                if (m_closing || !m_window || m_authDialogPending) return;
                if (result == AuthResult::INVALID_CREDENTIALS) {
                    m_authDialogPending = true;
                    m_window->connectionLifecycle()->setAuthRetryPending(true);
                    showCredentialDialog(message);
                } else {
                    const auto title = result == AuthResult::ACCESS_DENIED ? tr("登录已锁定") : tr("认证失败");
                    showTerminalWarning(title, message);
                }
            });

    // 协商失败单独提示，保留两端应用和协议版本便于排查。
    connect(m_connectionManager, &ConnectionManager::versionMismatched,
            this, [this](const QString& reason, const QString& details) {
                showTerminalWarning(tr("版本不兼容"), reason, details);
            });

    // ProtocolSession 已转发 ConnectionManager 的故障，仅在这里分发给窗口和主界面。
    connect(m_protocolSession, &ProtocolSession::sessionError,
            this, &RemoteDesktopSession::onConnectionError);

    // ── 转发解码错误（DecodeWorker 失败流首帧上报）──
    connect(m_decodePipeline, &DecodePipeline::decodeError,
            this, &RemoteDesktopSession::errorOccurred);

    // ── 光标（cursorChanged→update 确保屏幕静止无帧时光标仍可渲染）
    CursorManager* cursorMgr = m_window->cursorManager();
    if (cursorMgr) {
        connect(m_protocolSession, &ProtocolSession::cursorUpdated,
                cursorMgr, &CursorManager::updateCursor);
        connect(m_protocolSession, &ProtocolSession::remoteScreenSizeChanged,
                cursorMgr, &CursorManager::setRemoteScreenSize);
        GLTextureViewport* glv = m_window->glViewport();
        if (glv) {
            connect(cursorMgr, &CursorManager::cursorChanged,
                    glv, qOverload<>(&QWidget::update));
        }
    }

    // ── 剪贴板 ──
    ClipboardManager* clipboardMgr = m_window->findChild<ClipboardManager*>();
    if (clipboardMgr) {
        connect(m_window, &ClientRemoteWindow::clipboardSharingChanged,
                m_connectionManager, &ConnectionManager::setClipboardEnabled);
        connect(m_connectionManager, &ConnectionManager::clipboardActiveChanged,
                clipboardMgr, [this, clipboardMgr](bool active) {
            clipboardMgr->setEnabled(active);
            if (!active) m_fileTransferManager->cancelAllTransfers();
        });
        connect(clipboardMgr, &ClipboardManager::clipboardTextChanged,
            m_protocolSession, &ProtocolSession::sendClipboardText);
        connect(clipboardMgr, &ClipboardManager::clipboardImageChanged,
            m_protocolSession, &ProtocolSession::sendClipboardImage);
        connect(m_protocolSession, &ProtocolSession::clipboardTextReceived,
            clipboardMgr, &ClipboardManager::setText);
        connect(m_protocolSession, &ProtocolSession::clipboardImageReceived,
            clipboardMgr, &ClipboardManager::setImageFromPng);

        // ── 剪贴板文件 ──
        connect(clipboardMgr, &ClipboardManager::clipboardFilesChanged,
            m_protocolSession, &ProtocolSession::sendClipboardFiles);
        connect(m_protocolSession, &ProtocolSession::clipboardFilesReceived,
            clipboardMgr, &ClipboardManager::applyRemoteFiles);

        // 收到服务端文件列表 → 自动下载文件（服务端复制，客户端粘贴）
        connect(m_protocolSession, &ProtocolSession::clipboardFilesReceived,
                this, [this](const ClipboardFileList& files) {
            FileTransferManager* ftm = m_fileTransferManager;
            if (!ftm) return;
            ftm->releaseCompletedDownloads();
            for (int i = 0; i < files.files.size(); ++i) {
                if (files.files.at(i).isDirectory) continue;
                if (ftm->hasTransfer(i)) continue;  // 保留同一索引上尚未完成的传输
                ftm->requestRemoteFile(i, files);
                if (!ftm->hasTransfer(i)) continue;
                if (files.files.at(i).fileSize <= FileTransferManager::kSmallFileThreshold)
                    m_protocolSession->sendClipboardFileRequest(static_cast<quint32>(i));
                else
                    m_protocolSession->sendFileTransferInit(static_cast<quint32>(i));
            }
        });
    }

    // 注意：dragSource (flags=0x01) 的 FILE_LIST 目前仅作标识用途。
    // 拖出操作（startDragOut）需用户 UI 交互显式触发，不应在收到列表时自动弹出 QDrag。

    // ── 文件传输：数据收发 + ACK 回路 ──
    FileTransferManager* ftm = m_fileTransferManager;
    if (ftm) {
        // 发送方向：大文件块写入后回发 ACK（推进服务端滑动窗口）
        connect(ftm, &FileTransferManager::fileChunkAckNeeded,
                m_protocolSession, &ProtocolSession::sendFileTransferAck);

        // 接收方向：远端回发的文件数据块 → 本地 FileTransferManager 写入
        connect(m_protocolSession, &ProtocolSession::clipboardFileChunkReceived,
                ftm, [ftm](quint32 fileIndex, const QByteArray& data, quint8 flags) {
                    ftm->handleIncomingChunk(static_cast<int>(fileIndex), data,
                                             (flags & 0x01) != 0);
                });
        connect(m_protocolSession, &ProtocolSession::fileTransferChunkReceived,
                ftm, [ftm](quint32 fileIndex, quint32 seq, const QByteArray& data) {
                    ftm->handleIncomingChunk(static_cast<int>(fileIndex), data,
                                             false, seq);
                });
        connect(m_protocolSession, &ProtocolSession::fileTransferAckReceived,
                ftm, [ftm](quint32 fileIndex, quint32 ackSeq) {
                    ftm->handleAck(static_cast<int>(fileIndex), ackSeq);
                });
        connect(m_protocolSession, &ProtocolSession::fileTransferCancelled,
                ftm, [ftm](quint32 fileIndex) {
                    ftm->cancelTransfer(static_cast<int>(fileIndex));
                });

        // 发送方向：FileTransferManager 读出的数据块 → ProtocolSession 发送
        connect(ftm, &FileTransferManager::fileChunkReady,
                m_protocolSession,
                [this](int fileIndex, const QByteArray& data, quint32 seq, bool lastChunk) {
            if (lastChunk) {
                m_protocolSession->sendClipboardFileChunk(
                    static_cast<quint32>(fileIndex), data, true);
            } else {
                m_protocolSession->sendFileTransferChunk(
                    static_cast<quint32>(fileIndex), seq, data);
            }
        });

        // 发送方向：远端请求本机文件 → FileTransferManager 作为复制方读文件回发
        // 以 clipboardMgr 为上下文——窗口销毁时自动断开连接，避免 UAF
        auto handleFileReq = [this, clipboardMgr](quint32 fileIndex) {
            const ClipboardFileList list = clipboardMgr->lastFileList();
            const QString path = clipboardMgr->lastFilePath(static_cast<int>(fileIndex));
            if (!path.isEmpty()) {
                const QFileInfo fi(path);
                m_fileTransferManager->handleFileRequest(
                    static_cast<int>(fileIndex), list, path);
            } else {
                m_protocolSession->sendFileTransferCancel(fileIndex);
            }
        };
        connect(m_protocolSession, &ProtocolSession::fileContentRequestReceived,
                clipboardMgr, handleFileReq);
        connect(m_protocolSession, &ProtocolSession::fileTransferInitReceived,
                clipboardMgr, handleFileReq);
    }

    // ── 拖放（本地文件拖入远程视口 → 标记 dragSource 后走剪贴板文件通道）──
    DragDropHandler* ddh = m_window->dragDropHandler();
    if (ddh) {
        connect(ddh, &DragDropHandler::filesDroppedToRemote,
            clipboardMgr, [clipboardMgr](const ClipboardFileList& files) {
                if (!clipboardMgr->isEnabled()) return;
                ClipboardFileList copy = files;
                copy.flags |= 0x01;
                emit clipboardMgr->clipboardFilesChanged(copy);
            });
    }

    // ── 窗口关闭 ──
    connect(m_window, &ClientRemoteWindow::windowClosed,
        this, &RemoteDesktopSession::close);
}

void RemoteDesktopSession::onConnectionError(const RdError& error) {
    if (m_closing || !m_window || m_authDialogPending) return;
    m_window->connectionLifecycle()->onErrorOccurred(error);
    emit errorOccurred(error);
}

void RemoteDesktopSession::start() {
    if (m_closing || !m_window || m_authDialogPending) return;
    qCInfo(lcClientSession) << "RemoteDesktopSession::start() — connecting to"
                      << m_params.host << ":" << m_params.port
                      << "[" << m_connectionId << "]";
    // 网络对象在 Main 线程，直接调用即可
    m_connectionManager->connectToHost(m_params.host, m_params.port);
}

void RemoteDesktopSession::close() {
    if (m_closing) return;
    m_closing = true;

    qCInfo(lcClientSession) << "RemoteDesktopSession::close() — starting for" << m_connectionId;

    if (m_window) {
        m_window->connectionLifecycle()->onUserDisconnect();
        disconnect(m_window, &ClientRemoteWindow::windowClosed, this, &RemoteDesktopSession::close);
    }

    // 1. 停止解码管线（内部 quit+wait DecodeThread）
    if (m_decodePipeline) {
        m_decodePipeline->stop();
    }

    // 1.5. 终止所有进行中的文件传输（断连即取消，清理半成品文件）
    if (m_fileTransferManager) {
        m_fileTransferManager->cancelAllTransfers();
    }

    // 2. 断开网络连接
    if (m_protocolSession) {
        m_protocolSession->disconnectFromHost();
    }

    // 3. 关闭窗口（由 closeEvent 触发时不重复调用——窗口已在关闭流程中）
    if (m_window && !m_window->isClosing()) {
        m_window->close();
    }

    qCInfo(lcClientSession) << "RemoteDesktopSession::close() — completed for" << m_connectionId;
    emit finished(m_connectionId);
}

void RemoteDesktopSession::showCredentialDialog(const QString& errorMessage) {
    auto* dialog = new QDialog(m_window);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(tr("认证失败"));
    dialog->setMinimumWidth(320);

    auto* layout = new QVBoxLayout(dialog);

    // 错误信息（红色）
    auto* errorLabel = new QLabel(errorMessage);
    errorLabel->setTextFormat(Qt::PlainText);
    errorLabel->setStyleSheet("color: #d32f2f; font-weight: bold;");
    layout->addWidget(errorLabel);

    layout->addWidget(new QLabel(tr("识别码")));
    auto* code = new QLineEdit(dialog);
    code->setObjectName(QStringLiteral("accessCodeEdit"));
    // 保留整段输入供校验，避免超长粘贴被自动截成有效识别码。
    code->setPlaceholderText(tr("12 位小写字母和数字，不含 0、1、l"));
    code->setEchoMode(QLineEdit::Password);
    layout->addWidget(code);
    auto* remember = new QCheckBox(tr("记住识别码"), dialog);
    remember->setChecked(m_params.rememberAccessCode);
    layout->addWidget(remember);

    // 按钮
    auto* buttonLayout = new QHBoxLayout();
    auto* retryBtn = new QPushButton(tr("重试"));
    auto* cancelBtn = new QPushButton(tr("取消"));
    buttonLayout->addStretch();
    buttonLayout->addWidget(retryBtn);
    buttonLayout->addWidget(cancelBtn);
    layout->addLayout(buttonLayout);

    retryBtn->setEnabled(false);
    retryBtn->setDefault(true);
    connect(code, &QLineEdit::textChanged, dialog, [retryBtn](const QString& value) {
        retryBtn->setEnabled(RemoteAccessSettings::validCode(value));
    });
    connect(retryBtn, &QPushButton::clicked, dialog, &QDialog::accept);
    connect(cancelBtn, &QPushButton::clicked, dialog, &QDialog::reject);
    connect(dialog, &QDialog::finished, this, [this, code, remember](int result) {
        if (m_closing || !m_window) return;
        if (result != QDialog::Accepted || !RemoteAccessSettings::validCode(code->text())) {
            close();
            return;
        }
        m_params.accessCode = code->text();
        m_params.rememberAccessCode = remember->isChecked();
        m_connectionManager->setAccessCode(m_params.accessCode);
        // 新连接可能同步报告错误，先解除旧认证对话框对终态提示的抑制。
        m_authDialogPending = false;
        m_window->connectionLifecycle()->setAuthRetryPending(false);
        start();
    });
    dialog->open();
}

void RemoteDesktopSession::showTerminalWarning(const QString& title, const QString& message,
                                               const QString& details) {
    if (m_closing || !m_window || m_authDialogPending) return;
    m_authDialogPending = true;
    m_window->connectionLifecycle()->setAuthRetryPending(true);
    auto* box = new QMessageBox(m_window);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setTextFormat(Qt::PlainText);
    box->setWindowTitle(title);
    box->setText(message);
    box->setInformativeText(details);
    box->setIcon(QMessageBox::Warning);
    box->setStandardButtons(QMessageBox::Ok);
    box->button(QMessageBox::Ok)->setText(tr("确定"));
    connect(box, &QMessageBox::finished, this, &RemoteDesktopSession::close);
    box->open();
}
