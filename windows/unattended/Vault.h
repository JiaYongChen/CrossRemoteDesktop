#pragma once

#include "LocalProtocol.h"

namespace Unattended {

// 仅保存 UltraDesktop 的通信配置和授权设备。Windows 登录凭据不属于持久化格式。
struct AccessSettings {
    DWORD version = ProtocolVersion;
    Mode mode{};
    DWORD port{};
    wchar_t appUser[129]{};
    Secret appSecret;
    BYTE device[32]{};
    // 仅限制已解锁桌面的共享范围。登录目标由每次连接提供。
    BYTE desktopGrant[32]{};
    bool viewOnly = false;
};

[[nodiscard]] DWORD saveSettings(const AccessSettings& settings);
[[nodiscard]] DWORD readSettings(AccessSettings& settings);
[[nodiscard]] bool validSettings(const AccessSettings& settings);
[[nodiscard]] std::wstring localSid(const wchar_t* account);

}
