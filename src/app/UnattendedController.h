#pragma once

#include <QtCore/QObject>
#include <QtCore/QTimer>

#ifdef Q_OS_WIN
class ServerService;
class SettingsDialog;
class SettingsManager;
class QWidget;

class UnattendedController final : public QObject {
    Q_OBJECT
public:
    UnattendedController(QWidget* window, SettingsManager* settings, SettingsDialog* dialog, ServerService* server);
    void start();

signals:
    void ordinaryServerRequested();

private:
    void apply(bool enabled);
    void complete(bool ok);
    void syncSettings();
    void pollApproval();
    QWidget* m_window;
    SettingsManager* m_settings;
    SettingsDialog* m_dialog;
    ServerService* m_server;
    QTimer m_poll;
    bool m_busy = false;
    bool m_active = false;
    bool m_sync = false;
    bool m_prompt = false;
};
#endif
