#pragma once

#include <optional>

#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QString>
#include <QtCore/QTimer>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QWidget>

#include "common/error/RdError.h"

/// 管理单个远程窗口的标题和连接结果提示，重试由会话层发起。
class ConnectionLifecycle : public QObject {
    Q_OBJECT
public:
    explicit ConnectionLifecycle(QObject* parent = nullptr);

    /// 绑定目标窗口
    void manage(QWidget* window);
    void setEndpoint(const QString& host, quint16 port);

    // ── 事件槽（由 ConnectionManager 语义化事件信号直接驱动）──
    void onConnecting();
    void onConnected();
    void onAuthenticated();
    void onUserDisconnect();
    void onDisconnected();
    void onReconnecting();
    void onErrorOccurred(const RdError& error);

    /// 认证重试挂起标记：凭据/版本对话框展示期间抑制终端处理（关窗/断连框）。
    /// 由 RemoteDesktopSession 在认证失败弹框前设置，对话框关闭后复位
    void setAuthRetryPending(bool pending);

    /// 设置主机名（用于标题显示）
    void setHostName(const QString& name);

    /// 设置仅查看模式（影响窗口标题后缀）
    void setViewOnly(bool viewOnly) { m_viewOnly = viewOnly; updateWindowTitle(); }

signals:
    void retryRequested();

private:
    /// 传输层展示状态（仅驱动窗口标题与终端处理，非协议状态机）
    enum class DisplayState { Disconnected, Connecting, Connected, Reconnecting, Error };

    void setDisplayState(DisplayState state);
    void updateWindowTitle();
    void cancelTerminalHandling();
    void showDisconnectionDialog();

    QPointer<QWidget> m_window;
    DisplayState m_displayState = DisplayState::Disconnected;
    QString m_hostName;
    QString m_endpoint;
    bool m_viewOnly = false;

    /// TLS 连接建立后仍可能在识别码认证阶段失败。
    bool m_wasAuthenticated = false;
    bool m_userDisconnect = false;

    /// 认证重试挂起——凭据/版本对话框展示期间抑制终端处理（关窗/断连框）
    bool m_authRetryPending = false;

    std::optional<RdError> m_lastError;
    QPointer<QMessageBox> m_errorDialog;

    /// 合并同一次连接的错误和断开事件，重连时取消。
    QTimer* m_terminalTimer = nullptr;
};
