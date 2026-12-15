#include "Vault.h"

#include <algorithm>
#include <iterator>

#include <QtCore/QString>

#include "common/config/ProtocolConstants.h"

#include <lm.h>
#include <wincrypt.h>

namespace Unattended {
namespace {
constexpr wchar_t Record[] = L"Access2";
template<size_t N>
bool present(const wchar_t (&field)[N]) {
    return field[0] && wmemchr(field, 0, N);
}

}

bool validSettings(const AccessSettings& value) {
    if (value.version != ProtocolVersion || !value.port || value.port > 65535) return false;
    if (value.mode == Mode::Passwordless)
        return !value.appUser[0] && !value.appSecret.password[0];
    if (value.mode != Mode::Password || !present(value.appUser) || !present(value.appSecret.password))
        return false;
    const auto username = QString::fromWCharArray(value.appUser);
    return username == username.trimmed()
        && username.toUtf8().size() <= ProtocolConstants::MaxUsernameLength;
}

std::wstring localSid(const wchar_t* account) {
    if (!account || !*account || wcspbrk(account, L"\\/@")) return {};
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

DWORD saveSettings(const AccessSettings& value) {
    if (!validSettings(value)) return ERROR_INVALID_PARAMETER;
    DATA_BLOB plain{sizeof(value), reinterpret_cast<BYTE*>(const_cast<AccessSettings*>(&value))};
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

DWORD readSettings(AccessSettings& value) {
    BYTE buffer[16384]{};
    DWORD count = sizeof(buffer);
    DWORD result = RegGetValueW(HKEY_LOCAL_MACHINE, Registry, Record, RRF_RT_REG_BINARY,
                                nullptr, buffer, &count);
    if (result != ERROR_SUCCESS) return result;
    DATA_BLOB encrypted{count, buffer}, plain{};
    if (!CryptUnprotectData(&encrypted, nullptr, nullptr, nullptr, nullptr,
                            CRYPTPROTECT_UI_FORBIDDEN, &plain)) return GetLastError();
    if (plain.cbData == sizeof(AccessSettings)) {
        // 只接受同一服务保护的固定版本记录。
        CopyMemory(&value, plain.pbData, sizeof(value));
        if (!validSettings(value)) result = ERROR_INVALID_DATA;
    } else result = ERROR_REVISION_MISMATCH;
    SecureZeroMemory(plain.pbData, plain.cbData);
    LocalFree(plain.pbData);
    return result;
}

}
