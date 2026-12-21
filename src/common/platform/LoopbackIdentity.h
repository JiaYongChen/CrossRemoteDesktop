#pragma once

#include <QtCore/QtGlobal>

#ifdef Q_OS_WIN
#include <string>
#include <type_traits>

#include <QtCore/QByteArray>
#include <QtCore/QString>
#include <QtCore/QtEndian>
#include <QtNetwork/QAbstractSocket>
#include <QtNetwork/QHostAddress>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <wtsapi32.h>

#undef MOUSE_EVENT
#undef KEYBOARD_EVENT

namespace LocalDesktop {

inline bool isSelfHost(const QString& host) {
    return host == QStringLiteral("127.0.0.1") || host == QStringLiteral("::1")
        || host.compare(QStringLiteral("localhost"), Qt::CaseInsensitive) == 0;
}

inline bool isLoopbackPair(const QAbstractSocket& socket) {
    const auto loopback = [](const QHostAddress& address) {
        return address.isEqual(QHostAddress::LocalHost, QHostAddress::ConvertV4MappedToIPv4)
            || address == QHostAddress::LocalHostIPv6;
    };
    return loopback(socket.localAddress()) && loopback(socket.peerAddress())
        && socket.localPort() && socket.peerPort();
}

template<class Table, class Predicate>
inline DWORD tcpOwner(ULONG family, TCP_TABLE_CLASS kind, Predicate match) {
    DWORD size{};
    if (GetExtendedTcpTable(nullptr, &size, FALSE, family, kind, 0) != ERROR_INSUFFICIENT_BUFFER)
        return 0;
    QByteArray storage;
    DWORD result = ERROR_INSUFFICIENT_BUFFER;
    for (int i = 0; i < 3 && result == ERROR_INSUFFICIENT_BUFFER; ++i) {
        storage.resize(size);
        result = GetExtendedTcpTable(storage.data(), &size, FALSE, family, kind, 0);
    }
    if (result != NO_ERROR) return 0;
    const auto* table = reinterpret_cast<const Table*>(storage.constData());
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& row = table->table[i];
        if (match(row)) return row.dwOwningPid;
    }
    return 0;
}

// 仅用于旧服务的状态栏展示。监听端口不能作为连接身份凭据。
inline DWORD listenerProcessId(quint16 port) {
    const auto match = [port](const auto& row) {
        return row.dwState == MIB_TCP_STATE_LISTEN
            && qFromBigEndian(static_cast<quint16>(row.dwLocalPort)) == port;
    };
    const auto pid = tcpOwner<MIB_TCPTABLE_OWNER_PID>(AF_INET, TCP_TABLE_OWNER_PID_LISTENER, match);
    return pid ? pid : tcpOwner<MIB_TCP6TABLE_OWNER_PID>(AF_INET6, TCP_TABLE_OWNER_PID_LISTENER, match);
}

// 只匹配已建立连接的反向四元组。双栈监听器可能使用 IPv4 映射地址。
template<class Table>
inline DWORD findOwner(const QAbstractSocket& socket, ULONG family) {
    return tcpOwner<Table>(family, TCP_TABLE_OWNER_PID_CONNECTIONS, [&socket](const auto& row) {
        if (row.dwState != MIB_TCP_STATE_ESTAB
            || qFromBigEndian(static_cast<quint16>(row.dwLocalPort)) != socket.peerPort()
            || qFromBigEndian(static_cast<quint16>(row.dwRemotePort)) != socket.localPort()) return false;
        QHostAddress local, remote;
        if constexpr (std::is_same_v<Table, MIB_TCPTABLE_OWNER_PID>) {
            local.setAddress(qFromBigEndian(static_cast<quint32>(row.dwLocalAddr)));
            remote.setAddress(qFromBigEndian(static_cast<quint32>(row.dwRemoteAddr)));
        } else {
            local.setAddress(row.ucLocalAddr);
            remote.setAddress(row.ucRemoteAddr);
        }
        return local.isEqual(socket.peerAddress(), QHostAddress::ConvertV4MappedToIPv4)
            && remote.isEqual(socket.localAddress(), QHostAddress::ConvertV4MappedToIPv4);
    });
}

inline DWORD peerProcessId(const QAbstractSocket& socket) {
    if (!isLoopbackPair(socket) || socket.state() != QAbstractSocket::ConnectedState) return 0;
    if (socket.peerAddress().toIPv4Address()) {
        const auto pid = findOwner<MIB_TCPTABLE_OWNER_PID>(socket, AF_INET);
        if (pid) return pid;
    }
    return findOwner<MIB_TCP6TABLE_OWNER_PID>(socket, AF_INET6);
}

inline bool onInputDesktop() {
    HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!input) return false;
    const auto isDefault = [](HDESK desktop) {
        wchar_t name[64]{};
        DWORD size{};
        return desktop && GetUserObjectInformationW(desktop, UOI_NAME, name, sizeof(name), &size)
            && !_wcsicmp(name, L"Default");
    };
    const bool matches = isDefault(input) && isDefault(GetThreadDesktop(GetCurrentThreadId()));
    CloseDesktop(input);
    return matches;
}

inline bool sessionUnlocked(bool requireConsole) {
    DWORD session{};
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || !session
        || (requireConsole && session != WTSGetActiveConsoleSessionId()) || !onInputDesktop()) return false;
    LPWSTR raw{};
    DWORD bytes{};
    if (!WTSQuerySessionInformationW(nullptr, session, WTSSessionInfoEx, &raw, &bytes)) return false;
    const auto* data = reinterpret_cast<const WTSINFOEXW*>(raw);
    WTSINFOEX_LEVEL1_W info{};
    if (bytes >= sizeof(WTSINFOEXW) && data->Level == 1) info = data->Data.WTSInfoExLevel1;
    WTSFreeMemory(raw);
    if (info.SessionId != session || info.SessionState != WTSActive
        || info.SessionFlags != WTS_SESSIONSTATE_UNLOCK || !info.UserName[0] || !info.DomainName[0])
        return false;

    // 普通应用没有 WTSQueryUserToken 权限，比较交互账户与本进程令牌的 SID。
    const auto user = std::wstring(info.DomainName) + L"\\" + info.UserName;
    alignas(TOKEN_USER) BYTE sid[SECURITY_MAX_SID_SIZE]{};
    DWORD sidBytes = sizeof(sid);
    wchar_t domain[256]{};
    DWORD domainChars = 256;
    SID_NAME_USE use{};
    if (!LookupAccountNameW(nullptr, user.c_str(), sid, &sidBytes, domain, &domainChars, &use)
        || use != SidTypeUser) return false;
    HANDLE token{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    alignas(TOKEN_USER) BYTE buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    const bool matches = GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &bytes)
        && EqualSid(reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid, sid);
    CloseHandle(token);
    return matches;
}

inline bool currentDesktopUnlocked() {
    return sessionUnlocked(true);
}

// 临时被控只共享本进程所在的、当前已解锁的桌面，不能借用其他会话。
#ifdef UD_TEST_TEMPORARY_DESKTOP
bool temporaryDesktopAvailable();
#else
inline bool temporaryDesktopAvailable() {
    return sessionUnlocked(false);
}
#endif
} // namespace LocalDesktop
#endif
