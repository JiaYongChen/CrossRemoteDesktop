#include "Vault.h"

#include <algorithm>
#include <cstring>
#include <iterator>

#include <QtCore/QCryptographicHash>
#include <QtCore/QString>
#include <QtCore/QStringView>

#include <openssl/crypto.h>

#include <lm.h>
#include <wincrypt.h>

#include "common/config/RemoteAccessSettings.h"

namespace Unattended {
namespace {
constexpr wchar_t Record[] = L"Access2";
template<size_t N>
bool validField(const wchar_t (&field)[N], bool allowEmpty = false) {
    const auto end = std::find(std::begin(field), std::end(field), wchar_t{});
    return end != std::end(field) && (allowEmpty || field[0])
        && std::all_of(end, std::end(field), [](wchar_t ch) { return ch == 0; })
        && QStringView(field, end - field).isValidUtf16();
}

// v2 的 Debug 版可能将 wcscpy_s 写入的整段 CRT 填充一并加密保存。
// 仅接受完全一致的旧填充值，复制时去掉填充，不放宽 v3 或 IPC 的校验。
template<size_t N>
bool legacyField(const wchar_t (&field)[N]) {
    if (validField(field, true)) return true;
    const auto end = std::find(std::begin(field), std::end(field), wchar_t{});
    return end != std::end(field) && QStringView(field, end - field).isValidUtf16()
        && std::all_of(end + 1, std::end(field), [](wchar_t ch) { return ch == wchar_t(0xfefe); });
}

bool validPolicy(const AccessSettings& value) {
    if (value.version != AccessSettings::Version || !value.port || value.port > 65535 || value.viewOnly > 1)
        return false;
    const auto& code = value.appSecret.password;
    if (value.mode == Mode::AccessCode) return validField(code);
    // 旧版未设置密码只允许等待本机初始化，不能作为可写配置或外部授权。
    return value.mode == Mode::Pending && !code[0] && validField(code, true);
}

}

bool validSettings(const AccessSettings& value) {
    if (!validPolicy(value)) return false;
    if (value.mode == Mode::Pending) return true;
    auto code = QString::fromWCharArray(value.appSecret.password);
    const bool valid = RemoteAccessSettings::validCode(code);
    code.fill(QChar());
    return valid;
}

bool needsAccessMigration(const AccessSettings& value) {
    if (value.mode != Mode::AccessCode || !validPolicy(value)) return false;
    auto code = QString::fromWCharArray(value.appSecret.password);
    const bool migrate = RemoteAccessSettings::validLegacyCode(code) && !RemoteAccessSettings::validCode(code);
    code.fill(QChar());
    return migrate;
}

bool LegacyDesktopGrant::permits(const std::wstring& sid, bool verifiedFrontend) const {
    if (!pending || sid.empty()) return false;
    const QByteArray fingerprint(reinterpret_cast<const char*>(device), sizeof(device));
    const QByteArray previous(reinterpret_cast<const char*>(desktopGrant), sizeof(desktopGrant));
    const QByteArray blank(32, 0);
    // 旧安装从未授权桌面时，须先由匹配识别码的本机前端完成初始化。
    if (fingerprint == blank || previous == blank)
        return verifiedFrontend && fingerprint == blank && previous == blank;
    return previous == QCryptographicHash::hash(fingerprint + QString::fromStdWString(sid).toUtf8(),
                                                QCryptographicHash::Sha256);
}

bool migrateAccess(const LegacyAccessSettings& legacy, AccessSettings& next, LegacyDesktopGrant* grant) {
    if (legacy.version != 2 || legacy.mode < 1 || legacy.mode > 2) return false;
    AccessSettings candidate;
    candidate.mode = legacy.mode == 2 ? Mode::AccessCode : Mode::Pending;
    candidate.port = legacy.port;
    candidate.viewOnly = legacy.viewOnly;
    if (!legacyField(legacy.appUser) || !legacyField(legacy.appSecret.password)) return false;
    std::copy_n(legacy.appSecret.password, wcslen(legacy.appSecret.password), candidate.appSecret.password);
    if (!validSettings(candidate) && !needsAccessMigration(candidate)) return false;
    const auto username = QString::fromWCharArray(legacy.appUser);
    if ((candidate.mode == Mode::Pending) != username.isEmpty()
        || username != username.trimmed() || username.toUtf8().size() > 256) return false;
    if (grant) {
        *grant = {};
        if (candidate.mode == Mode::AccessCode) {
            grant->pending = true;
            std::memcpy(grant->device, legacy.device, sizeof(grant->device));
            std::memcpy(grant->desktopGrant, legacy.desktopGrant, sizeof(grant->desktopGrant));
        }
    }
    next = candidate;
    return true;
}

DWORD compareAccess(const AccessSettings& current, const Request& request) {
    if (current.mode == Mode::None) return ERROR_NOT_FOUND;
    if (!validSettings(current))
        return needsAccessMigration(current) ? ERROR_REVISION_MISMATCH : ERROR_INVALID_DATA;
    if (current.mode == Mode::Pending) return ERROR_NOT_FOUND;
    return current.mode == request.mode
        && !CRYPTO_memcmp(current.appSecret.password, request.appSecret.password, sizeof(request.appSecret.password))
        ? ERROR_SUCCESS : ERROR_REVISION_MISMATCH;
}

DWORD prepareAccess(const AccessSettings& current, const Request& request, AccessSettings& next) {
    if (request.command != Command::SyncAccess || request.mode != Mode::AccessCode || request.nonce > 1)
        return ERROR_INVALID_PARAMETER;
    if (request.nonce && current.mode == Mode::AccessCode) return ERROR_REVISION_MISMATCH;
    AccessSettings candidate = current;
    candidate.mode = request.mode;
    candidate.port = request.port;
    candidate.appSecret = request.appSecret;
    if (!validSettings(candidate)) return ERROR_INVALID_PARAMETER;
    // 即使旧版前端直接请求同步，也只允许首次初始化或使用相同识别码更新端口。
    const auto match = compareAccess(current, request);
    if (match != ERROR_SUCCESS && match != ERROR_NOT_FOUND) return match;
    next = candidate;
    return ERROR_SUCCESS;
}

std::wstring localSid(const wchar_t* account, DWORD* error) {
    if (error) *error = ERROR_INVALID_DATA;
    if (!account || !*account || wcspbrk(account, L"\\/@")) return {};
    USER_INFO_4* info{};
    const DWORD status = NetUserGetInfo(nullptr, account, 4, reinterpret_cast<LPBYTE*>(&info));
    if (status != NERR_Success) {
        if (error && status == NERR_UserNotFound) *error = ERROR_NO_SUCH_USER;
        return {};
    }
    LPWSTR text{};
    std::wstring sid;
    if (info->usri4_flags & UF_LOCKOUT) {
        if (error) *error = ERROR_ACCOUNT_LOCKED_OUT;
    } else if (info->usri4_flags & UF_ACCOUNTDISABLE) {
        if (error) *error = ERROR_ACCOUNT_DISABLED;
    } else if ((info->usri4_flags & UF_NORMAL_ACCOUNT) && !info->usri4_password_expired
        && ConvertSidToStringSidW(info->usri4_user_sid, &text)) {
        sid = text;
        if (error) *error = ERROR_SUCCESS;
        LocalFree(text);
    }
    NetApiBufferFree(info);
    return sid;
}

DWORD saveSettings(const AccessSettings& value) {
    if (!validSettings(value) || value.mode != Mode::AccessCode) return ERROR_INVALID_PARAMETER;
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

DWORD readSettings(AccessSettings& value, LegacyDesktopGrant& grant) {
    grant = {};
    BYTE buffer[16384]{};
    DWORD count = sizeof(buffer);
    DWORD result = RegGetValueW(HKEY_LOCAL_MACHINE, Registry, Record, RRF_RT_REG_BINARY,
                                nullptr, buffer, &count);
    if (result != ERROR_SUCCESS) return result;
    DATA_BLOB encrypted{count, buffer}, plain{};
    if (!CryptUnprotectData(&encrypted, nullptr, nullptr, nullptr, nullptr,
                            CRYPTPROTECT_UI_FORBIDDEN, &plain)) return ERROR_INVALID_DATA;
    if (plain.cbData == sizeof(AccessSettings)) {
        // 只接受同一服务保护的固定版本记录。
        CopyMemory(&value, plain.pbData, sizeof(value));
        if (value.mode != Mode::AccessCode || (!validSettings(value) && !needsAccessMigration(value)))
            result = ERROR_INVALID_DATA;
    } else if (plain.cbData == sizeof(LegacyAccessSettings)) {
        LegacyAccessSettings legacy;
        CopyMemory(&legacy, plain.pbData, sizeof(legacy));
        if (!migrateAccess(legacy, value, &grant)) result = ERROR_INVALID_DATA;
    } else result = ERROR_REVISION_MISMATCH;
    SecureZeroMemory(plain.pbData, plain.cbData);
    LocalFree(plain.pbData);
    return result;
}

}
