// MainWindowLayout.cpp — UI 构建方法实现
// 从 MainWindow.cpp 分离，保持文件聚焦于业务逻辑

#include "MainWindow.h"
#include "ui_MainWindow.h"

#include <QtGui/QClipboard>
#include <QtGui/QGuiApplication>
#include <QtNetwork/QHostInfo>
#include <QtNetwork/QNetworkInterface>

#include <QtWidgets/QStatusBar>
#include <QtWidgets/QSystemTrayIcon>

#include "AccessCodeClipboard.h"
#include "SettingsDialog.h"
#include "common/clipboard/PrivateClipboard.h"
#include "common/config/NetworkConstants.h"
#include "common/config/RemoteAccessSettings.h"
#include "common/config/SettingsManager.h"
#include "common/theme/IconThemeProvider.h"

void MainWindow::setupLocalAccess()
{
    new AccessCodeClipboard(ui->localAccessCodeEdit);
    m_toggleLocalCode = ui->localAccessCodeEdit->addAction(
        IconThemeProvider::icon("eye-off"), QLineEdit::TrailingPosition);
    connect(m_toggleLocalCode, &QAction::triggered, this, [this] {
        const bool reveal = ui->localAccessCodeEdit->echoMode() == QLineEdit::Password;
        ui->localAccessCodeEdit->setEchoMode(reveal ? QLineEdit::Normal : QLineEdit::Password);
        m_toggleLocalCode->setIcon(IconThemeProvider::icon(reveal ? "eye" : "eye-off"));
    });
    connect(ui->copyLocalAccessCodeBtn, &QPushButton::clicked, this, [this] {
        PrivateClipboard::copy(ui->localAccessCodeEdit->text());
    });
    connect(ui->copyAddressBtn, &QPushButton::clicked, this, [this] {
        QGuiApplication::clipboard()->setText(ui->localAddressComboBox->currentText());
    });
    connect(m_settingsDialog, &SettingsDialog::accessCodeChanged, this, &MainWindow::refreshLocalAccessCode);
    connect(m_settingsDialog, &SettingsDialog::serverSettingsSaved, this, &MainWindow::refreshLocalAddresses);

    ui->newCodeLabel->setVisible(m_settings->accessCodeGenerated());
    if (m_settings->accessCodeGenerated() && m_trayIcon && m_settings->getBool("General/startWithSystem", false))
        m_trayIcon->showMessage(windowTitle(), ui->newCodeLabel->text(), QSystemTrayIcon::Information);
}

void MainWindow::refreshLocalAccessCode()
{
    const auto code = RemoteAccessSettings::load(*m_settings);
    ui->localAccessCodeEdit->setEchoMode(QLineEdit::Password);
    ui->localAccessCodeEdit->setPlaceholderText(tr("无法读取，请在通信设置中重新设置"));
    ui->localAccessCodeEdit->setText(code.value_or(QString{}));
    ui->copyLocalAccessCodeBtn->setEnabled(code.has_value());
    m_toggleLocalCode->setEnabled(code.has_value());
    m_toggleLocalCode->setIcon(IconThemeProvider::icon("eye-off"));
    if (!m_settings->accessCodeGenerated()) ui->newCodeLabel->hide();
}

void MainWindow::refreshLocalAddresses()
{
    const int port = m_localServicePort ? m_localServicePort
        : m_settings->getInt("Server/listenPort", NetworkConstants::DefaultServerPort);
    QStringList addresses, ipv6;
    for (const auto& ip : QNetworkInterface::allAddresses()) {
        if (ip.isLoopback() || ip.isLinkLocal() || ip.isNull()) continue;
        if (ip.protocol() == QAbstractSocket::IPv4Protocol) addresses.append(ip.toString());
        else if (ip.protocol() == QAbstractSocket::IPv6Protocol) ipv6.append(ip.toString());
    }
    addresses.append(ipv6);
    const QString hostName = QHostInfo::localHostName();
    if (!hostName.isEmpty()) addresses.append(hostName);
    if (addresses.isEmpty()) addresses.append(QStringLiteral("127.0.0.1"));
    addresses.removeDuplicates();

    auto* combo = ui->localAddressComboBox;
    const auto previous = combo->currentData();
    combo->clear();
    for (const auto& host : addresses) {
        const auto format = host.contains(':') ? QStringLiteral("[%1]:%2") : QStringLiteral("%1:%2");
        combo->addItem(format.arg(host).arg(port), host);
    }
    const int index = combo->findData(previous);
    if (index >= 0) combo->setCurrentIndex(index);
}

// ============================================================
// 创建 Actions（托盘菜单所需的全局 Action）
// ============================================================

void MainWindow::createActions()
{
    // 使用 IconThemeProvider 设置所有工具栏/菜单图标（替代 .ui 中的硬编码路径）
    // 全局 Actions

    m_exitAction = new QAction(tr("退出"), this);
    m_exitAction->setToolTip(tr("退出"));
    m_exitAction->setIcon(IconThemeProvider::icon("exit"));
    addAction(m_exitAction);

    // 托盘 Actions
    m_restoreAction  = new QAction(tr("恢复(&R)"), this);
}

// ============================================================
// 状态栏（保留当前逻辑，移除硬编码 QSS——由主题 QSS 统一控制）
// ============================================================

void MainWindow::createStatusBar()
{
    m_connectionStatusLabel = new QLabel(tr("连接：未连接"));
    m_connectionStatusLabel->setMinimumWidth(120);
    
    m_serverStatusLabel = new QLabel();
    m_serverStatusLabel->setMinimumWidth(120);
    
    m_performanceLabel = new QLabel(tr("CPU: 0% | 内存: 0MB"));
    m_performanceLabel->setMinimumWidth(150);
    
    statusBar()->addPermanentWidget(m_connectionStatusLabel);
    statusBar()->addPermanentWidget(m_serverStatusLabel);
    statusBar()->addPermanentWidget(m_performanceLabel);
    
    statusBar()->showMessage(tr("就绪"));
    statusBar()->setSizeGripEnabled(false);
}

// ============================================================
// 系统托盘（不变）
// ============================================================

void MainWindow::createSystemTrayIcon()
{
    if (!QSystemTrayIcon::isSystemTrayAvailable())
        return;

    m_trayIcon = new QSystemTrayIcon(this);
    m_trayIconMenu = new QMenu(this);

    m_trayIconMenu->addAction(m_restoreAction);
    m_trayIconMenu->addSeparator();
    m_trayIconMenu->addAction(m_exitAction);

    m_trayIcon->setContextMenu(m_trayIconMenu);
    m_trayIcon->setIcon(IconThemeProvider::icon("app"));
    m_trayIcon->setToolTip(tr("极域桌面"));
    m_trayIcon->show();
}
