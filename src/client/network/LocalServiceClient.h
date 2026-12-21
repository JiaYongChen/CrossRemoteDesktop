#pragma once

#include <QtCore/QtGlobal>

#ifdef Q_OS_WIN
#include <cstring>

#include <QtCore/QThread>
#include <QtNetwork/QSslCertificate>
#include <QtNetwork/QSslKey>

#include "common/platform/DeviceIdentity.h"
#include "unattended/windows/LocalProtocol.h"

namespace LocalServiceClient {

#ifdef UD_TEST_SERVICE_PIPE
// 集成测试提供独立的管道替身，禁止访问已安装的系统服务。
bool isService(DWORD pid);
QSslCertificate certificate(quint16 port, const QByteArray& expectedDigest);
bool authorize(quint16 port, quint16 clientPort, const QByteArray& device, const QByteArray& server);
#else
using Unattended::isService;

// 只在工作线程中使用。exchange 会对端管道进程与 SCM 登记的运行中服务做核对。
inline QSslCertificate certificate(quint16 port, const QByteArray& expectedDigest) {
    QSslCertificate device;
    QSslKey key;
    if (expectedDigest.size() != 32 || !Unattended::loadIdentity(device, key)) return QSslCertificate();
    Unattended::Request request;
    request.command = Unattended::Command::LocalCertificate;
    request.port = port;
    const auto digest = device.digest(QCryptographicHash::Sha256);
    if (digest.size() != 32) return QSslCertificate();
    std::memcpy(request.device, digest.constData(), sizeof(request.device));
    Unattended::CertificateReply reply;
    if (!Unattended::exchange(request, reply) || reply.error != ERROR_SUCCESS
        || !reply.size || reply.size > sizeof(reply.der)) return QSslCertificate();
    const QSslCertificate cert(QByteArray(reinterpret_cast<const char*>(reply.der), reply.size), QSsl::Der);
    return cert.digest(QCryptographicHash::Sha256) == expectedDigest ? cert : QSslCertificate();
}

// 本机授权只绑定一次已建立的 TCP/TLS 连接，不能持久化为配对。
inline bool authorize(quint16 port, quint16 clientPort, const QByteArray& device, const QByteArray& server) {
    if (!port || !clientPort || device.size() != 32 || server.size() != 32) return false;
    Unattended::Request request;
    request.command = Unattended::Command::LocalSession;
    request.port = port;
    request.nonce = clientPort;
    std::memcpy(request.device, device.constData(), sizeof(request.device));
    for (int attempt = 0; attempt < 3; ++attempt) {
        Unattended::Reply reply;
        if (!Unattended::exchange(request, reply)) return false;
        if (reply.error != ERROR_RETRY)
            return reply.error == ERROR_SUCCESS && reply.nonce == port
                && std::memcmp(reply.server, server.constData(), sizeof(reply.server)) == 0;
        QThread::msleep(50);
    }
    return false;
}
#endif
} // namespace LocalServiceClient
#endif
