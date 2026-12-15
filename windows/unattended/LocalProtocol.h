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

namespace Unattended {
inline constexpr wchar_t ServiceName[] = L"UltraDesktopService";
inline constexpr wchar_t Channel[] = LR"(\\.\pipe\UltraDesktop.Logon.v1)";
inline constexpr wchar_t Registry[] = LR"(SOFTWARE\UltraDesktop\Unattended)";
inline constexpr wchar_t ProviderGuid[] = L"{E2B0B0F2-B052-47F9-B038-F46FB063A1B9}";
inline constexpr DWORD ProtocolVersion = 1;
enum class Command : DWORD { Bind = 1, Disable, Unbind, Status, Query, Redeem, Failed, Enable };
enum class Mode : DWORD { None, Passwordless, Password };

struct Secret {
    wchar_t password[257]{};
    ~Secret() { SecureZeroMemory(password, sizeof(password)); }
};

struct Request {
    DWORD version = ProtocolVersion;
    Command command{};
    std::uint64_t nonce{};
    wchar_t account[257]{};
    Secret secret;
    Mode mode{};
    wchar_t appUser[129]{};
    Secret appSecret;
    BYTE device[32]{};
    DWORD viewOnly{};
};

struct Reply {
    DWORD error = ERROR_ACCESS_DENIED;
    std::uint64_t nonce{};
    wchar_t sid[192]{};
    wchar_t account[257]{};
    Secret secret;
    DWORD enabled{};
    DWORD suspended{};
    Mode mode{};
    DWORD viewOnly{};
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

inline bool exchange(Request& request, Reply& reply, DWORD timeout = 500) {
    auto connect = [] {
        return CreateFileW(Channel, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    };
    Handle pipe(connect());
    if (!pipe && GetLastError() == ERROR_PIPE_BUSY && WaitNamedPipeW(Channel, 100))
        pipe.reset(connect());
    DWORD pid{};
    if (!pipe || !GetNamedPipeServerProcessId(pipe.value, &pid) || !isService(pid)) return false;
    return transfer(pipe.value, true, &request, sizeof(request), timeout)
        && transfer(pipe.value, false, &reply, sizeof(reply), timeout);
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
