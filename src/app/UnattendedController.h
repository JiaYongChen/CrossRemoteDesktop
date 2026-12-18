#pragma once

#include <memory>

#include <QtCore/QByteArray>
#include <QtCore/QObject>
#include <QtCore/QTimer>

#ifdef Q_OS_WIN
#include "ServiceUpdateDiagnostics.h"
#include "common/network/ServerState.h"

class SettingsDialog;
class SettingsManager;
class QWidget;
namespace Unattended { struct Reply; }

class UnattendedController final : public QObject {
    Q_OBJECT
public:
    UnattendedController(QWidget* window, SettingsManager* settings, SettingsDialog* dialog);
    void start();

signals:
    void listenerStatusChanged(ServerState state, quint16 port, const QByteArray& digest);
    void providerUpdateScheduled();

private:
    using Operation = ServiceUpdateDiagnostics::Operation;
    void inspect(bool verifySchedule);
    void runManagement(Operation operation);
    void failManagement(const QString& stage, const QString& reason, unsigned long code, const QString& file = {});
    void finishManagement(unsigned long code, bool scriptResult = true);
    void syncSettings(bool portChanged);
    void pollStatus();
    void handlePoll(const Unattended::Reply& reply);
    void reportListener(const Unattended::Reply& reply);
    QWidget* m_window;
    SettingsManager* m_settings;
    SettingsDialog* m_dialog;
    std::unique_ptr<ServiceUpdateDiagnostics> m_diagnostics;
    QTimer m_poll;
    quint64 m_generation = 0;
    bool m_portChanged = false;
    QByteArray m_device;
    bool m_pollPending = false;
    bool m_busy = false;
    bool m_active = false;
    bool m_sync = false;
};
#endif
