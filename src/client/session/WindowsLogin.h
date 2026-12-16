#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QObject>
#include <QtCore/QString>

#ifdef Q_OS_WIN
#include "common/error/RdError.h"

class ConnectionManager;
class QWidget;

class WindowsLogin final : public QObject {
    Q_OBJECT
public:
    WindowsLogin(ConnectionManager* connection, QWidget* window, const QString& host, quint16 port);
    [[nodiscard]] static bool forget(const QString& host, quint16 port, const QByteArray& trustedDigest);

signals:
    void failed(const RdError& error);
};
#endif
