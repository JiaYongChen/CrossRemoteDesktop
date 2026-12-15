#pragma once

#include "AccessPolicy.h"
#include "LocalProtocol.h"
#include <wtsapi32.h>

namespace Unattended {

inline Target consoleTarget() {
    const DWORD session = WTSGetActiveConsoleSessionId();
    if (!session || session == MAXDWORD) return {};
    LPWSTR raw{};
    DWORD bytes{};
    if (!WTSQuerySessionInformationW(nullptr, session, WTSSessionInfoEx, &raw, &bytes))
        return {};
    const auto* data = reinterpret_cast<const WTSINFOEXW*>(raw);
    WTSINFOEX_LEVEL1_W info{};
    if (bytes >= sizeof(WTSINFOEXW) && data->Level == 1)
        info = data->Data.WTSInfoExLevel1;
    WTSFreeMemory(raw);
    if (info.SessionId != session || (info.SessionState != WTSActive
        && info.SessionState != WTSConnected)) return {};
    Target target{session, {}, Console::Unavailable, static_cast<std::uint64_t>(info.LogonTime.QuadPart)};
    Handle token;
    if (WTSQueryUserToken(session, &token.value)) {
        const auto current = tokenSid(token.value);
        if (current.empty()) return {};
        target.sid = current;
        if (info.SessionFlags == WTS_SESSIONSTATE_LOCK) target.state = Console::Locked;
        else if (info.SessionFlags == WTS_SESSIONSTATE_UNLOCK) target.state = Console::Unlocked;
    } else if (GetLastError() == ERROR_NO_TOKEN && !info.UserName[0]) {
        target.state = Console::SignedOut;
    }
    // RDP 或快速用户切换留下的其他会话不可被无人值守登录顶替。
    if (target.state == Console::SignedOut || target.state == Console::Locked) {
        PWTS_SESSION_INFOW list{};
        DWORD count{};
        if (!WTSEnumerateSessionsW(nullptr, 0, 1, &list, &count)) return {};
        for (DWORD i = 0; i < count; ++i) {
            if (!list[i].SessionId || list[i].SessionId == session || list[i].State == WTSListen) continue;
            Handle user;
            if (WTSQueryUserToken(list[i].SessionId, &user.value)
                || GetLastError() != ERROR_NO_TOKEN) {
                target.state = Console::Unavailable;
                break;
            }
        }
        WTSFreeMemory(list);
    }
    return target;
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
