#include <QtCore/QCoreApplication>
#include <QtCore/QFile>
#include <QtCore/QSaveFile>
#include <QtCore/QTextStream>
#include <QtNetwork/QSslKey>

#include "common/platform/DeviceIdentity.h"
#include "server/service/TcpServer.h"
#include "LocalProtocol.h"

using namespace Unattended;

namespace {
bool prompt(const wchar_t* label, wchar_t* buffer, DWORD capacity, bool secret = false) {
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode{}, count{};
    if (!GetConsoleMode(input, &mode)) return false;
    const auto flags = (mode | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT);
    if (!SetConsoleMode(input, secret ? flags & ~ENABLE_ECHO_INPUT : flags | ENABLE_ECHO_INPUT))
        return false;
    const auto output = GetStdHandle(STD_OUTPUT_HANDLE);
    WriteConsoleW(output, label, static_cast<DWORD>(wcslen(label)), &count, nullptr);
    wchar_t line[512]{};
    const bool ok = ReadConsoleW(input, line, 511, &count, nullptr) != FALSE;
    SetConsoleMode(input, mode);
    if (secret) WriteConsoleW(output, L"\r\n", 2, &count, nullptr);
    const auto length = wcscspn(line, L"\r\n");
    const bool valid = ok && length && length < capacity && length < 511;
    if (valid) wmemcpy(buffer, line, length);
    SecureZeroMemory(line, sizeof(line));
    return valid;
}

QByteArray fingerprint(const QString& text) {
    auto normalized = text.trimmed().toLower().toLatin1();
    normalized.replace(":", "");
    const auto bytes = QByteArray::fromHex(normalized);
    return bytes.size() == 32 && bytes.toHex() == normalized ? bytes : QByteArray{};
}

int usage() {
    QTextStream(stderr) << "UltraDesktopAccess device | trust <host> <port> <server-sha256> | untrust <host> <port>\n"
        "UltraDesktopAccess bind <device-sha256> (--passwordless|--password) [--view-only]\n"
        "UltraDesktopAccess status | disable | enable | unbind\n";
    return 2;
}
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    const QString command = args.value(1);
    QTextStream out(stdout);
    if (command == "untrust") {
        const auto port = args.value(3).toUShort();
        if (args.size() != 4 || args[2].trimmed().isEmpty() || !port) return usage();
        QFile pin(pinFile(args[2], port));
        if (pin.exists() && !pin.remove()) return 1;
        out << "Server pin removed for this endpoint.\n";
        return 0;
    }
    if (command == "device" && args.size() != 2) return usage();
    if (command == "device" || command == "trust") {
        QSslCertificate cert;
        QSslKey key;
        if (!loadIdentity(cert, key)) {
            if (QFile::exists(identityPath()) || command != "device") return usage();
            TcpServer identity;
            if (!identity.generateSelfSignedCertificate()
                || !saveIdentity(identity.sslCertificate(), identity.sslPrivateKey())
                || !loadIdentity(cert, key)) return 1;
        }
        if (command == "trust") {
            const auto port = args.value(3).toUShort();
            const auto pin = fingerprint(args.value(4));
            if (args.size() != 5 || args[2].trimmed().isEmpty() || !port || pin.isEmpty()) return usage();
            QSaveFile file(pinFile(args[2], port));
            if (!file.open(QIODevice::WriteOnly) || file.write(pin) != pin.size()
                || !file.commit()) return 1;
        }
        out << "Device SHA-256 " << cert.digest(QCryptographicHash::Sha256).toHex() << Qt::endl;
        return 0;
    }
    Request request;
    if (command == "bind") {
        const auto pin = fingerprint(args.value(2));
        if (pin.isEmpty() || (args.size() != 4 && args.size() != 5)) return usage();
        memcpy(request.device, pin.data(), sizeof(request.device));
        request.command = Command::Bind;
        request.viewOnly = args.value(4) == "--view-only";
        if (args.size() == 5 && !request.viewOnly) return usage();
        if (args[3] == "--passwordless") request.mode = Mode::Passwordless;
        else if (args[3] == "--password") request.mode = Mode::Password;
        else return usage();
        Request check;
        check.command = Command::Status;
        Reply status;
        if (!Unattended::exchange(check, status, 2000)) {
            out << "Run as administrator on the PC with UltraDesktopService installed.\n";
            return 1;
        }
        if (!prompt(L"Windows 本地用户名：", request.account, 257)
            || !prompt(L"Windows 密码：", request.secret.password, 257, true)) return 1;
        if (request.mode == Mode::Password
            && (!prompt(L"UltraDesktop 用户名：", request.appUser, 129)
            || !prompt(L"UltraDesktop 连接密码：", request.appSecret.password, 257, true))) return 1;
    } else if (args.size() != 2) return usage();
    else if (command == "status") request.command = Command::Status;
    else if (command == "unbind") request.command = Command::Unbind;
    else if (command == "disable") request.command = Command::Disable;
    else if (command == "enable") request.command = Command::Enable;
    else return usage();

    Reply reply;
    if (!Unattended::exchange(request, reply, 15000)) {
        out << "Local service unavailable. Check installation and run as administrator.\n";
        return 1;
    }
    if (reply.error != ERROR_SUCCESS) {
        out << "Request rejected. Windows error " << reply.error << Qt::endl;
        return 1;
    }
    out << "Enabled " << reply.enabled << "  Suspended " << reply.suspended << "  Account " << QString::fromWCharArray(reply.account)
        << "  View only " << reply.viewOnly << "  Mode " << (reply.mode == Mode::Password ? "password" :
            reply.mode == Mode::Passwordless ? "passwordless" : "unbound")
        << "\nServer SHA-256 " << QString::fromWCharArray(reply.sid) << Qt::endl;
    return 0;
}
