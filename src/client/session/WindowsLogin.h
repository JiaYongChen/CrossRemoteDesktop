#pragma once

#include <memory>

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
    ~WindowsLogin() override;
    [[nodiscard]] static bool forget(const QString& host, quint16 port, const QByteArray& trustedDigest);

signals:
    void failed(const RdError& error);
    void cancelled();

private:
    struct Attempt;
    std::unique_ptr<Attempt> m_attempt;

    [[nodiscard]] bool verifyPeer();
    void showPrompt();
    void showNotice();
    void offerManualLogin(bool interrupted);
    void updateHint();
    void cancel();
    void submit();
    void receiveResult(const QByteArray& data);
    void fail(ErrorCode code, const QString& message);
};
#endif
