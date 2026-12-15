#include "Vault.h"

#include <algorithm>
#include <iterator>

#include <QtCore/QString>

#include "common/config/ProtocolConstants.h"

#include <lm.h>
#include <wincrypt.h>

namespace Unattended {
namespace {
constexpr wchar_t Record[] = L"Binding1";
template<size_t N>
bool present(const wchar_t (&field)[N]) {
    return field[0] && wmemchr(field, 0, N);
}

bool validRequest(const Request& request) {
    if (request.version != ProtocolVersion || request.command != Command::Bind
        || !present(request.account) || !present(request.secret.password)
        || wcspbrk(request.account, L"\\/@") || request.viewOnly > 1
        || std::all_of(std::begin(request.device), std::end(request.device),
                       [](BYTE byte) { return byte == 0; })) return false;
    if (request.mode == Mode::Passwordless)
        return !request.appUser[0] && !request.appSecret.password[0];
    if (request.mode != Mode::Password || !present(request.appUser)
        || !present(request.appSecret.password)) return false;
    const auto username = QString::fromWCharArray(request.appUser);
    return !username.isEmpty() && username == username.trimmed()
        && username.toUtf8().size() <= ProtocolConstants::MaxUsernameLength;
}

std::wstring localSid(const wchar_t* account) {
    USER_INFO_4* info{};
    if (NetUserGetInfo(nullptr, account, 4, reinterpret_cast<LPBYTE*>(&info)) != NERR_Success)
        return {};
    LPWSTR text{};
    std::wstring sid;
    if (!(info->usri4_flags & (UF_ACCOUNTDISABLE | UF_LOCKOUT))
        && (info->usri4_flags & UF_NORMAL_ACCOUNT) && !info->usri4_password_expired
        && ConvertSidToStringSidW(info->usri4_user_sid, &text)) {
        sid = text;
        LocalFree(text);
    }
    NetApiBufferFree(info);
    return sid;
}
}

bool accountMatches(const Binding& value) {
    return validRequest(value.data) && present(value.sid)
        && localSid(value.data.account) == value.sid;
}

DWORD verifyAccount(const Request& request, Binding& value) {
    if (!validRequest(request)) return ERROR_INVALID_PARAMETER;
    const auto expected = localSid(request.account);
    if (expected.empty()) return ERROR_NO_SUCH_USER;
    Handle token;
    if (!LogonUserW(request.account, L".", request.secret.password, LOGON32_LOGON_INTERACTIVE,
                    LOGON32_PROVIDER_DEFAULT, &token.value)) return GetLastError();
    if (tokenSid(token.value) != expected) return ERROR_INVALID_ACCOUNT_NAME;
    value.data = request;
    if (wcscpy_s(value.sid, expected.c_str())) return ERROR_INVALID_SID;
    value.enabled = true;
    value.suspended = false;
    return ERROR_SUCCESS;
}

DWORD saveBinding(const Binding& value) {
    DATA_BLOB plain{sizeof(value), reinterpret_cast<BYTE*>(const_cast<Binding*>(&value))};
    DATA_BLOB encrypted{};
    if (!CryptProtectData(&plain, L"UltraDesktop", nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &encrypted)) return GetLastError();
    PSECURITY_DESCRIPTOR descriptor{};
    DWORD error = ERROR_ACCESS_DENIED;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;KA;;;SY)(A;;KA;;;BA)", SDDL_REVISION_1, &descriptor, nullptr)) {
        SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
        HKEY key{};
        error = RegCreateKeyExW(HKEY_LOCAL_MACHINE, Registry, 0, nullptr, 0,
                                KEY_SET_VALUE | KEY_WOW64_64KEY, &security, &key, nullptr);
        if (error == ERROR_SUCCESS) {
            error = RegSetValueExW(key, Record, 0, REG_BINARY, encrypted.pbData, encrypted.cbData);
            RegCloseKey(key);
        }
        LocalFree(descriptor);
    }
    LocalFree(encrypted.pbData);
    return error;
}

DWORD readBinding(Binding& value) {
    BYTE buffer[16384]{};
    DWORD count = sizeof(buffer);
    DWORD result = RegGetValueW(HKEY_LOCAL_MACHINE, Registry, Record, RRF_RT_REG_BINARY,
                                nullptr, buffer, &count);
    if (result != ERROR_SUCCESS) return result;
    DATA_BLOB encrypted{count, buffer}, plain{};
    if (!CryptUnprotectData(&encrypted, nullptr, nullptr, nullptr, nullptr,
                            CRYPTPROTECT_UI_FORBIDDEN, &plain)) return GetLastError();
    if (plain.cbData == sizeof(Binding)) {
        // 只接受同一服务保护的固定版本记录。
        CopyMemory(&value, plain.pbData, sizeof(value));
        if (!validRequest(value.data) || !present(value.sid)) result = ERROR_INVALID_DATA;
    } else result = ERROR_REVISION_MISMATCH;
    SecureZeroMemory(plain.pbData, plain.cbData);
    LocalFree(plain.pbData);
    return result;
}

DWORD deleteBinding() {
    return RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, Registry, Record);
}
}
