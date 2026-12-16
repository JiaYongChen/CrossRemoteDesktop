#pragma once

#include <atomic>

#include <QtCore/QByteArray>
#include <QtCore/QList>
#include <QtCore/QString>
#include <QtGui/QAction>
#include <QtWidgets/QLabel>
#include <QtWidgets/QMainWindow>
#include <QtWidgets/QMenu>
#include <QtWidgets/QSystemTrayIcon>

#include "common/network/ServerState.h"

class QCloseEvent;

QT_BEGIN_NAMESPACE
namespace Ui {
    class MainWindow;
}
QT_END_NAMESPACE

class ConnectionDialog;
class ConnectionPanel;
class NavPanel;
class RemoteDesktopSession;
class SettingsDialog;
class SettingsManager;
#ifndef Q_OS_WIN
class QueueManager;
class ServerService;
class ThreadManager;
#endif
struct ConnectionParams;

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
   explicit MainWindow(SettingsManager *settings, QWidget *parent = nullptr);
    ~MainWindow();
    
    void connectToHostDirectly(const ConnectionParams& params);
    void gracefulShutdown();   // 供 main.cpp 在 std::_Exit 前手动调用

protected:
    void closeEvent(QCloseEvent *event) override;
    void changeEvent(QEvent *event) override;
    void showEvent(QShowEvent *event) override;

private slots:
    // 菜单和工具栏动作
    void newConnection();
    void showSettings();
    void showAbout();
    void exitApplication();
    
    // 连接相关槽函数
    void onAllConnectionsClosed();       // 处理所有客户端连接关闭
    
#ifndef Q_OS_WIN
    void startServer();
    void onClientConnected(const QString &clientId);
    void onClientDisconnected(const QString &clientId);
    void onClientAuthenticated(const QString &clientId);
#endif

    // 系统托盘
    void iconActivated(QSystemTrayIcon::ActivationReason reason);
    
    // 状态更新
    void updateConnectionStatus(const QString &message);
    
private:
    void createActions();
    void createStatusBar();
    void createSystemTrayIcon();
    void setupConnections();

    void applyTheme();
    void toggleTheme();
    void loadSettings();
    void saveSettings();
    void retranslateUi();
    
    void setupLocalAccess();
    void refreshLocalAccessCode();
    void refreshLocalAddresses();
    void showConnectionDialog(const ConnectionParams* preset = nullptr, bool editing = false);
    void startSession(const ConnectionParams& params, const QString& oldHost = {}, int oldPort = 0);
    void updatePerformanceInfo();
    void setServerStatus(ServerState state, quint16 port = 0,
                         const QByteArray &identity = {});
    void updateServerStatus();

#ifdef Q_OS_MACOS
    // macOS 辅助功能权限检查
    bool checkMacOSAccessibilityPermission();
    bool requestMacOSAccessibilityPermission();
#endif
    
    // UI组件 — 便捷指针指向 ui-> 中的同名控件，减少业务代码变更
    Ui::MainWindow *ui;
    NavPanel *m_navPanel = nullptr;
    ConnectionPanel *m_connectionPanel = nullptr;

    // 动作（托盘菜单需要）
    QAction *m_exitAction;
    QAction *m_restoreAction;
    QAction *m_toggleLocalCode = nullptr;

    // 状态栏
    QLabel *m_connectionStatusLabel;
    QLabel *m_serverStatusLabel;
    QLabel *m_performanceLabel;
    ServerState m_serverState = ServerState::Starting;
    quint16 m_localServicePort = 0;
    QByteArray m_localServiceIdentity;

    // 系统托盘
    QSystemTrayIcon *m_trayIcon;
    QMenu *m_trayIconMenu;

    // 对话框
    ConnectionDialog *m_connectionDialog;
    SettingsDialog *m_settingsDialog;

#ifndef Q_OS_WIN
    ThreadManager *m_threadManager;
    ServerService *m_serverService = nullptr;
#endif
    QList<RemoteDesktopSession*> m_clientSessions;

    // 设置
    SettingsManager *m_settings;

    // 主题模式
    QString m_themeMode;

    // 停止状态标志
    bool m_isShuttingDown;
    std::atomic<bool> m_gracefulShutdownDone{false};  // 防止 gracefulShutdown 重入
};

