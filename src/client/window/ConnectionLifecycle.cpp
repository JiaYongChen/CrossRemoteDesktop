#include "ConnectionLifecycle.h"

#include <QtCore/QTimer>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QDialog>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QVBoxLayout>

#include "common/logging/LoggingCategories.h"

namespace {
/// 将 hex 指纹格式化为 SSH 风格冒号分隔大写对（AB:CD:…），便于人工核对
QString formatFingerprint(const QString& hex) {
    const QString upper = hex.toUpper();
    QString out;
    for (int i = 0; i < upper.size(); i += 2) {
        if (!out.isEmpty()) {
            out += ':';
        }
        out += upper.mid(i, 2);
    }
    return out;
}
} // namespace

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

    // 状态离开 Connecting（信任验证期）时无条件收起信任对话框：无论连接恢复（→ Connected）、
    // 转入重连（→ Reconnecting）还是连接终结（→ Disconnected/Error）——
    // 陈旧 MITM 警告不得滞留于健康会话之上，否则其过期「取消」点击会误关健康窗口
    if (m_displayState != DisplayState::Connecting && m_trustDialog) {
        dismissTrustDialog();
    }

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

void ConnectionLifecycle::dismissTrustDialog() {
    if (!m_trustDialog) return;
    // 先断开决策回环再销毁：任何迟到的 finished 不得补发陈旧决策或触碰新状态
    disconnect(m_trustDialog, &QDialog::finished, this, nullptr);
    m_trustDialog->deleteLater();
    m_trustDialog = nullptr;
}

void ConnectionLifecycle::showTrustWarning(const QString& endpoint,
                                           const QString& oldFingerprint,
                                           const QString& newFingerprint) {
    if (!m_window) return;

    // 重入（挂起决策期间指纹再次变更）：替换对话框，呈现最新指纹
    if (m_trustDialog) {
        dismissTrustDialog();
    }

    qCWarning(lcClientRemoteWindow) << "ConnectionLifecycle: 服务端身份变更，弹出信任警告" << endpoint;

    // 刻意非模态：不用 exec() 嵌套事件循环（模态会让 socket 事件在对话框栈帧"内部"
    // 被投递，窗口可能在对话框返回前被删除 → use-after-free，且重连产生的新指纹无法刷新对话框）。
    // parent 到窗口：窗口销毁时对话框随之删除；finished 以 this 为上下文连接，
    // this 随窗口销毁时连接自动断开——两条路径都不会触及已释放对象
    auto* dialog = new QDialog(m_window);
    m_trustDialog = dialog;
    dialog->setWindowTitle(tr("服务端身份已变更"));
    dialog->setMinimumWidth(420);

    auto* layout = new QVBoxLayout(dialog);

    auto* warnLabel = new QLabel(tr("警告：无法确认服务端身份"));
    warnLabel->setStyleSheet("color: #d32f2f; font-weight: bold;");
    layout->addWidget(warnLabel);

    layout->addWidget(new QLabel(tr(
        "主机 %1 的证书指纹与上次记录不一致。\n"
        "这可能是中间人攻击，也可能是服务端合法重装或更换证书。\n"
        "除非你确认服务端近期重装过，否则不要继续。").arg(endpoint)));

    layout->addWidget(new QLabel(tr("原指纹：\n%1").arg(formatFingerprint(oldFingerprint))));
    layout->addWidget(new QLabel(tr("新指纹：\n%1").arg(formatFingerprint(newFingerprint))));

    auto* buttonLayout = new QHBoxLayout();
    auto* trustBtn = new QPushButton(tr("信任新证书并连接"));
    auto* cancelBtn = new QPushButton(tr("取消"));
    buttonLayout->addStretch();
    buttonLayout->addWidget(trustBtn);
    buttonLayout->addWidget(cancelBtn);
    layout->addLayout(buttonLayout);

    QObject::connect(trustBtn, &QPushButton::clicked, dialog, &QDialog::accept);
    QObject::connect(cancelBtn, &QPushButton::clicked, dialog, &QDialog::reject);

    QObject::connect(dialog, &QDialog::finished, this, [this, dialog](int result) {
        m_trustDialog = nullptr;
        dialog->deleteLater();
        const bool accept = (result == QDialog::Accepted);
        // 决策有效性以发射时刻的状态为准：仅挂起期内的决策有效。
        // 状态已离开挂起态（连接恢复/重连/终结）时，本决策已失效——见 setDisplayState 的收起调用点；
        // 此检查是防御纵深，确保任何迟到的 finished 都不得触碰窗口
        const bool wasPending = (m_displayState == DisplayState::Connecting);
        // 直连：ConnectionManager 同步处置（若已离开挂起态则忽略），
        // 返回后本对象缓存的状态即为最新
        emit trustDecision(accept);
        // 仅当拒绝且决策实际生效（仍在挂起期）时关闭窗口；
        // 迟到的「取消」点击（状态已恢复/终结）不得误关健康或正在收尾的窗口
        if (!accept && wasPending) {
            if (m_window) {
                m_window->close();
            }
        }
    });

    dialog->adjustSize();
    if (m_window->isVisible()) {
        dialog->move(m_window->geometry().center() - dialog->rect().center());
    }
    dialog->show();
    dialog->raise();
    dialog->activateWindow();
}
