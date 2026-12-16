#pragma once

#include "LocalProtocol.h"

namespace Unattended {

// Access2 注册表值继续使用服务账户 DPAPI 保护，记录仅包含识别码和桌面范围。
struct AccessSettings {
    static constexpr DWORD Version = 3;
    DWORD version = Version;
    Mode mode{};
    DWORD port{};
    Secret appSecret;
    // 已解锁桌面的授权绑定 Windows 用户，不绑定控制端。
    BYTE desktopGrant[32]{};
    DWORD viewOnly{};
};

// 旧版格式仅供读取，设备指纹不参与新协议的认证，也不写回新记录。
struct LegacyAccessSettings {
    DWORD version = 2;
    DWORD mode{};
    DWORD port{};
    wchar_t appUser[129]{};
    Secret appSecret;
    BYTE device[32]{};
    BYTE desktopGrant[32]{};
    BYTE viewOnly{};
};
static_assert(sizeof(LegacyAccessSettings) == 852);

// 服务可能先于 Windows 用户启动。只在内存中保留用于还原原用户授权的摘要。
struct LegacyDesktopGrant {
    bool pending = false;
    BYTE device[32]{};
    BYTE desktopGrant[32]{};
    [[nodiscard]] bool permits(const std::wstring& sid, bool verifiedFrontend = false) const;
};

[[nodiscard]] bool migrateAccess(const LegacyAccessSettings& legacy, AccessSettings& next,
                                 LegacyDesktopGrant* grant = nullptr);
[[nodiscard]] DWORD compareAccess(const AccessSettings& current, const Request& request);
[[nodiscard]] DWORD prepareAccess(const AccessSettings& current, const Request& request, AccessSettings& next);
[[nodiscard]] DWORD saveSettings(const AccessSettings& settings);
[[nodiscard]] DWORD readSettings(AccessSettings& settings, LegacyDesktopGrant& grant);
[[nodiscard]] bool validSettings(const AccessSettings& settings);
// 仅供读取受保护的旧记录和迁移。待迁移的识别码不得用于认证或普通设置同步。
[[nodiscard]] bool needsAccessMigration(const AccessSettings& settings);
[[nodiscard]] std::wstring localSid(const wchar_t* account, DWORD* error = nullptr);

}
