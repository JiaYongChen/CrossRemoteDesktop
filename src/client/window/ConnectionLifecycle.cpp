#include "ConnectionLifecycle.h"

#include <QtCore/QTimer>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QMessageBox>

ConnectionLifecycle::ConnectionLifecycle(QObject* parent)
    : QObject(parent) {
    m_terminalTimer = new QTimer(this);
    m_terminalTimer->setSingleShot(true);
    connect(m_terminalTimer, &QTimer::timeout, this, &ConnectionLifecycle::showDisconnectionDialog);
}

void ConnectionLifecycle::manage(QWidget* window) {
    m_window = window;
}

void ConnectionLifecycle::setEndpoint(const QString& host, quint16 port) {
    // 不回显误填到地址中的用户名或密码。
    const auto address = host.section('@', -1);
    m_endpoint = (address.contains(':') && !address.startsWith('[')
        ? QStringLiteral("[%1]").arg(address) : address) + ':' + QString::number(port);
}

void ConnectionLifecycle::onConnecting() {
    m_userDisconnect = false;
    m_wasAuthenticated = false;
    setDisplayState(DisplayState::Connecting);
}

void ConnectionLifecycle::onConnected()     { setDisplayState(DisplayState::Connected); }
void ConnectionLifecycle::onAuthenticated() { m_wasAuthenticated = true; }
void ConnectionLifecycle::onDisconnected()  { setDisplayState(DisplayState::Disconnected); }
void ConnectionLifecycle::onReconnecting()  { setDisplayState(DisplayState::Reconnecting); }

void ConnectionLifecycle::onUserDisconnect() {
    m_userDisconnect = true;
    cancelTerminalHandling();
}

void ConnectionLifecycle::onErrorOccurred(const RdError& error) {
    if (m_userDisconnect || m_authRetryPending || m_errorDialog) return;
    // 后续 socket 关闭事件不应覆盖更具体的握手失败原因。
    if (!m_lastError || error.code == ErrorCode::NetworkTlsError) m_lastError = error;
    setDisplayState(DisplayState::Error);
}

void ConnectionLifecycle::setDisplayState(DisplayState state) {
    if (m_displayState == state) return;

    m_displayState = state;
    updateWindowTitle();

    if (state != DisplayState::Disconnected && state != DisplayState::Error) {
        cancelTerminalHandling();
    } else if (!m_userDisconnect && !m_authRetryPending && !m_errorDialog) {
        // 同一次失败可能先报错再断开，待本轮重连决策结束后统一提示。
        m_terminalTimer->start(100);
    }
}

void ConnectionLifecycle::cancelTerminalHandling() {
    m_terminalTimer->stop();
    m_lastError.reset();
    if (m_errorDialog) {
        // 先断开 finished，避免取消过期弹窗时一起关闭已恢复的窗口。
        m_errorDialog->disconnect(this);
        m_errorDialog->close();
        m_errorDialog.clear();
    }
}

void ConnectionLifecycle::setAuthRetryPending(bool pending) {
    m_authRetryPending = pending;
    if (pending) cancelTerminalHandling();
}

void ConnectionLifecycle::setHostName(const QString& name) {
    if (!name.isEmpty()) {
        m_hostName = name;
        if (m_window) {
            m_window->setWindowTitle(name);
        }
    }
}

void ConnectionLifecycle::updateWindowTitle() {
    if (m_hostName.isEmpty() || !m_window) return;

    QString title;
    switch (m_displayState) {
        case DisplayState::Connecting:
            title = tr("%1 - %2").arg(m_hostName, tr("正在连接..."));
            break;
        case DisplayState::Connected:
            title = tr("%1 - %2").arg(m_hostName, tr("已连接"));
            break;
        case DisplayState::Reconnecting:
            title = tr("%1 - %2").arg(m_hostName, tr("正在重连..."));
            break;
        case DisplayState::Disconnected:
            title = tr("%1 - %2").arg(m_hostName, tr("未连接"));
            break;
        case DisplayState::Error:
            title = tr("%1 - %2").arg(m_hostName, tr("连接错误"));
            break;
        default:
            title = m_hostName;
            break;
    }
    if (m_viewOnly) {
        title = tr("%1 [仅查看]").arg(title);
    }
    m_window->setWindowTitle(title);
}

void ConnectionLifecycle::showDisconnectionDialog() {
    if (!m_window || m_userDisconnect || m_authRetryPending || m_errorDialog) return;

    const auto target = m_endpoint.isEmpty() ? m_hostName : m_endpoint;
    const auto code = m_lastError ? m_lastError->code : ErrorCode::NetworkDisconnected;
    const bool retryable = code == ErrorCode::NetworkConnectionFailed
        || code == ErrorCode::NetworkDisconnected || code == ErrorCode::NetworkHeartbeatTimeout;
    const auto reason = m_lastError && !m_lastError->message.isEmpty()
        ? m_lastError->message : tr("远程主机已断开连接。");
    QString advice;
    if (code == ErrorCode::NetworkTlsError) {
        advice = tr("请核实目标设备的身份，并检查服务端证书和版本。");
    } else if (retryable) {
        advice = tr("请检查目标地址、端口、网络连接和远程服务是否正常。");
    } else {
        advice = tr("请检查两端的应用版本和连接设置。");
    }

    auto* box = new QMessageBox(m_window);
    m_errorDialog = box;
    box->setOption(QMessageBox::Option::DontUseNativeDialog);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setTextFormat(Qt::PlainText);
    box->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    box->setIcon(QMessageBox::Warning);
    box->setWindowTitle(m_wasAuthenticated ? tr("连接已断开") : tr("远程连接失败"));
    box->setText(m_wasAuthenticated ? tr("与远程主机 %1 的连接已断开。").arg(target)
                                    : tr("无法连接到远程主机 %1。").arg(target));
    box->setInformativeText(QStringLiteral("%1\n\n%2").arg(reason, advice));
    box->setDetailedText(QStringLiteral("%1\n%2").arg(target, m_lastError ? m_lastError->logLabel() : reason));
    if (retryable) {
        box->setStandardButtons(QMessageBox::Retry | QMessageBox::Close);
        box->button(QMessageBox::Retry)->setText(tr("重试"));
        box->button(QMessageBox::Close)->setText(tr("关闭"));
        box->setDefaultButton(QMessageBox::Close);
        box->setEscapeButton(QMessageBox::Close);
    } else {
        box->setStandardButtons(QMessageBox::Ok);
        box->button(QMessageBox::Ok)->setText(tr("确定"));
        box->setEscapeButton(QMessageBox::Ok);
    }
    connect(box, &QMessageBox::finished, this, [this, retryable](int result) {
        m_errorDialog.clear();
        if (retryable && result == QMessageBox::Retry) {
            emit retryRequested();
        } else if (m_window) {
            m_window->close();
        }
    });
    box->open();
}
