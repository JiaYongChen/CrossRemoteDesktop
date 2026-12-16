#pragma once

#include <windows.h>
#include <winsvc.h>
#include <sddl.h>

#ifdef MOUSE_EVENT
#undef MOUSE_EVENT
#endif
#ifdef KEYBOARD_EVENT
#undef KEYBOARD_EVENT
#endif

#include <cstdint>
#include <cwchar>
#include <string>
#include <type_traits>

namespace Unattended {
inline constexpr wchar_t ServiceName[] = L"UltraDesktopService";
inline constexpr wchar_t Channel[] = LR"(\\.\pipe\UltraDesktop.Logon.v2)";
inline constexpr wchar_t Registry[] = LR"(SOFTWARE\UltraDesktop\Unattended)";
inline constexpr wchar_t ProviderGuid[] = L"{E2B0B0F2-B052-47F9-B038-F46FB063A1B9}";
inline constexpr DWORD ProtocolVersion = 2;
// 保持既有管道编号。废弃的配置和设备审批指令不再接受。
enum class Command : DWORD {
    Poll = 2, Query = 5, Redeem, Failed, Succeeded, LocalSession, LocalCertificate,
    SyncAccess = 11, Health = 13, Attach, InvalidCredentials, AccountLocked, AccountDisabled,
    Inspect = 18 // 只读，不建立或替换前端绑定
};
enum class Mode : DWORD { None, AccessCode = 3, Pending };

// ReportResult 的主状态可能只是通用登录失败，优先使用 Windows 给出的具体子状态。
// 非凭据错误（包括系统错误、超时及策略限制）禁止触发重新提交。
[[nodiscard]] inline Command loginFailure(DWORD status, DWORD substatus) {
    constexpr DWORD Locked = 0xc0000234;
    constexpr DWORD Disabled = 0xc0000072;
    constexpr DWORD NoSuchUser = 0xc0000064;
    constexpr DWORD WrongPassword = 0xc000006a;
    constexpr DWORD LogonFailure = 0xc000006d;
    if (status == Locked || substatus == Locked) return Command::AccountLocked;
    if (status == Disabled || substatus == Disabled) return Command::AccountDisabled;
    const auto specific = substatus ? substatus : status;
    if (specific == WrongPassword || specific == NoSuchUser || specific == LogonFailure)
        return Command::InvalidCredentials;
    return Command::Failed;
}

struct Secret {
    wchar_t password[257]{};
    ~Secret() { SecureZeroMemory(password, sizeof(password)); }
};

struct Request {
    DWORD version = ProtocolVersion;
    Command command{};
    // LocalSession 用 nonce 传客户端 TCP 端口。SyncAccess 的 nonce=1 只允许首次初始化。
    // device 为本次 TLS 客户端证书摘要。
    std::uint64_t nonce{};
    Mode mode{};
    wchar_t reserved[129]{};
    Secret appSecret;
    DWORD port{};
    BYTE device[32]{};
};

struct Reply {
    DWORD error = ERROR_ACCESS_DENIED;
    // 前端同步只返回监听端口和服务端指纹。登录组件另用 nonce 绑定一次请求。
    std::uint64_t nonce{};
    wchar_t sid[192]{};
    wchar_t account[257]{};
    Secret secret;
    BYTE device[32]{};
    BYTE server[32]{};
};

// 仅 LocalCertificate 使用。保留其他指令的线格式和早期登录组件的固定缓冲区。
struct CertificateReply {
    DWORD error = ERROR_ACCESS_DENIED;
    DWORD size{};
    BYTE der[8192]{};
};

struct Handle {
    HANDLE value = nullptr;
    Handle() = default;
    explicit Handle(HANDLE h) : value(h) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { reset(); }
    void reset(HANDLE h = nullptr) {
        if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
        value = h;
    }
    explicit operator bool() const { return value && value != INVALID_HANDLE_VALUE; }
};

inline bool isService(DWORD pid) {
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!manager) return false;
    SC_HANDLE service = OpenServiceW(manager, ServiceName, SERVICE_QUERY_STATUS);
    CloseServiceHandle(manager);
    if (!service) return false;
    SERVICE_STATUS_PROCESS state{};
    DWORD size{};
    const bool ok = QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
        reinterpret_cast<BYTE*>(&state), sizeof(state), &size) && state.dwProcessId == pid
        && pid && state.dwCurrentState == SERVICE_RUNNING;
    CloseServiceHandle(service);
    return ok;
}

// 带截止时间，LogonUI 不等待服务恢复。取消后等待操作真正结束再释放缓冲。
inline bool transfer(HANDLE h, bool write, void* buffer, DWORD size, DWORD timeout) {
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event) return false;
    OVERLAPPED operation{};
    operation.hEvent = event.value;
    DWORD actual{};
    if (!(write ? WriteFile(h, buffer, size, &actual, &operation)
                : ReadFile(h, buffer, size, &actual, &operation))) {
        if (GetLastError() != ERROR_IO_PENDING) return false;
        if (WaitForSingleObject(event.value, timeout) != WAIT_OBJECT_0) {
            CancelIoEx(h, &operation);
            GetOverlappedResult(h, &operation, &actual, TRUE);
            return false;
        }
        if (!GetOverlappedResult(h, &operation, &actual, FALSE)) return false;
    }
    return actual == size;
}

template<typename Response>
inline bool exchange(Request& request, Response& reply, DWORD timeout = 500, DWORD expectedPid = 0,
                     bool* accessDenied = nullptr) {
    static_assert(std::is_same_v<Response, Reply> || std::is_same_v<Response, CertificateReply>);
    if ((request.command == Command::LocalCertificate) != std::is_same_v<Response, CertificateReply>)
        return false;
    auto connect = [] {
        return CreateFileW(Channel, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    };
    Handle pipe(connect());
    if (!pipe && GetLastError() == ERROR_PIPE_BUSY && WaitNamedPipeW(Channel, 100))
        pipe.reset(connect());
    DWORD pid{};
    if (!pipe) {
        if (accessDenied) *accessDenied = GetLastError() == ERROR_ACCESS_DENIED;
        return false;
    }
    if (!GetNamedPipeServerProcessId(pipe.value, &pid)
        || (expectedPid && pid != expectedPid) || !isService(pid)) return false;
    return transfer(pipe.value, true, &request, sizeof(request), timeout)
        && transfer(pipe.value, false, &reply, sizeof(reply), timeout)
        && (!expectedPid || isService(expectedPid));
}

inline std::wstring tokenSid(HANDLE token) {
    alignas(TOKEN_USER) BYTE bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    DWORD size{};
    LPWSTR text = nullptr;
    if (!GetTokenInformation(token, TokenUser, bytes, sizeof(bytes), &size)
        || !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(bytes)->User.Sid, &text)) return {};
    std::wstring sid(text);
    LocalFree(text);
    return sid;
}
}
