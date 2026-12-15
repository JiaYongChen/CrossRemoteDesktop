#pragma once

#include <QtCore/QObject>
#include <QtCore/QString>

#ifdef Q_OS_WIN
class ConnectionManager;
class QWidget;

class WindowsLogin final : public QObject {
    Q_OBJECT
public:
    WindowsLogin(ConnectionManager* connection, QWidget* window, const QString& host, quint16 port);
    static void forget(const QString& host, quint16 port);
};
#endif
