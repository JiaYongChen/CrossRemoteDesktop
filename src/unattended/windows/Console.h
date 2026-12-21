#pragma once

#include "AccessPolicy.h"
#include "LocalProtocol.h"
#include <wtsapi32.h>

namespace Unattended {

namespace ConsoleDetail {

// 一次快照只描述此刻实际附着的控制台。切换期间不推测身份，也不沿用上次的会话。
[[nodiscard]] inline Target snapshot(DWORD session, DWORD attached, const WTSINFOEX_LEVEL1_W& info,
                                     DWORD tokenSession, const std::wstring& sid) {
    if (!session || session == MAXDWORD || session != attached || session != info.SessionId
        || (info.SessionState != WTSActive && info.SessionState != WTSConnected)
        || info.LogonTime.QuadPart < 0) return {};
    const auto since = static_cast<std::uint64_t>(info.LogonTime.QuadPart);
    if (!tokenSession && sid.empty() && !info.UserName[0])
        return {session, {}, Console::SignedOut, since};
    if (tokenSession != session || sid.empty() || !since) return {};
    if (info.SessionFlags == WTS_SESSIONSTATE_LOCK) return {session, sid, Console::Locked, since};
    if (info.SessionFlags == WTS_SESSIONSTATE_UNLOCK && info.SessionState == WTSActive)
        return {session, sid, Console::Unlocked, since};
    return {};
}

[[nodiscard]] inline bool ownsSession(HANDLE token, DWORD session) {
    DWORD actual{}, size{};
    return GetTokenInformation(token, TokenSessionId, &actual, sizeof(actual), &size)
        && size == sizeof(actual) && actual == session;
}

} // namespace ConsoleDetail

[[nodiscard]] inline Target consoleTarget() {
    const DWORD session = WTSGetActiveConsoleSessionId();
    if (!session || session == MAXDWORD) return {};
    LPWSTR raw{};
    DWORD bytes{};
    if (!WTSQuerySessionInformationW(nullptr, session, WTSSessionInfoEx, &raw, &bytes) || !raw) return {};
    const auto* data = reinterpret_cast<const WTSINFOEXW*>(raw);
    WTSINFOEX_LEVEL1_W info{};
    if (bytes >= sizeof(WTSINFOEXW) && data->Level == 1)
        info = data->Data.WTSInfoExLevel1;
    WTSFreeMemory(raw);
    Handle token;
    if (WTSQueryUserToken(session, &token.value)) {
        if (!ConsoleDetail::ownsSession(token.value, session)) return {};
        const auto sid = tokenSid(token.value);
        return ConsoleDetail::snapshot(session, WTSGetActiveConsoleSessionId(), info, session, sid);
    }
    if (GetLastError() != ERROR_NO_TOKEN) return {};
    return ConsoleDetail::snapshot(session, WTSGetActiveConsoleSessionId(), info, 0, {});
}

// 管理操作只允许未锁定的物理控制台用户，远程命名管道与其他会话均被拒绝。
inline bool localConsoleCaller(HANDLE pipe) {
    ULONG session{};
    if (!GetNamedPipeClientSessionId(pipe, &session)) return false;
    const auto current = consoleTarget();
    if (current.state != Console::Unlocked || current.session != session) return false;
    if (!ImpersonateNamedPipeClient(pipe)) return false;
    Handle token;
    const BOOL opened = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token.value);
    if (!RevertToSelf()) TerminateProcess(GetCurrentProcess(), ERROR_ACCESS_DENIED);
    return opened && tokenSid(token.value) == current.sid;
}

inline bool verifiedLogonUI(HANDLE pipe, DWORD session) {
    ULONG pid{}, actual{};
    if (!GetNamedPipeClientProcessId(pipe, &pid)
        || !ProcessIdToSessionId(pid, &actual) || session != actual || !session) return false;
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    Handle token;
    wchar_t executable[MAX_PATH]{}, directory[MAX_PATH]{};
    DWORD length = MAX_PATH;
    auto chars = GetSystemDirectoryW(directory, MAX_PATH);
    if (!process || !chars || chars >= MAX_PATH ||
        !QueryFullProcessImageNameW(process.value, 0, executable, &length)
        || _wcsicmp((std::wstring(directory) + L"\\LogonUI.exe").c_str(), executable)
        || !OpenProcessToken(process.value, TOKEN_QUERY, &token.value)) return false;
    return tokenSid(token.value) == L"S-1-5-18";
}

// 连接使用随机管道名，首实例防止本机端点被替换。
struct Pipe {
    Handle handle;
    Handle event;
    OVERLAPPED pending{};
    bool connected = false;
    bool listening = false;

    ~Pipe() { close(); }
    void close() {
        if (listening && handle) {
            CancelIoEx(handle.value, &pending);
            DWORD count{};
            GetOverlappedResult(handle.value, &pending, &count, TRUE);
        }
        if (handle) DisconnectNamedPipe(handle.value);
        handle.reset();
        event.reset();
        connected = listening = false;
    }

    [[nodiscard]] bool open(const wchar_t* name, const std::wstring& acl, DWORD capacity) {
        close();
        PSECURITY_DESCRIPTOR descriptor{};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl.c_str(), SDDL_REVISION_1,
                                                                &descriptor, nullptr)) return false;
        SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
        handle.reset(CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE
            | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1,
            32768, capacity, 0, &security));
        LocalFree(descriptor);
        if (!handle) return false;
        event.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        pending = {};
        pending.hEvent = event.value;
        return event && accept();
    }

    [[nodiscard]] bool accept() {
        ResetEvent(event.value);
        pending = {};
        pending.hEvent = event.value;
        listening = false;
        connected = ConnectNamedPipe(handle.value, &pending) != FALSE;
        if (!connected) {
            const auto error = GetLastError();
            connected = error == ERROR_PIPE_CONNECTED;
            listening = error == ERROR_IO_PENDING;
        }
        return connected || listening;
    }

    bool ready() {
        if (listening && WaitForSingleObject(event.value, 0) == WAIT_OBJECT_0) {
            DWORD bytes{};
            listening = false;
            connected = GetOverlappedResult(handle.value, &pending, &bytes, FALSE) != FALSE;
        }
        return connected;
    }
};

}
