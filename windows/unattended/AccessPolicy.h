#pragma once

#include <cstdint>
#include <string>

namespace Unattended {

enum class Authentication { Refused, CodeVerified, LocalConsole };
enum class Console { Unavailable, SignedOut, Locked, Unlocked, OtherUser };

struct Access {
    Authentication authentication = Authentication::Refused;
    bool allowControl = false;
    bool viewOnly = true;
    bool userInitiated = false;

    [[nodiscard]] bool mayView() const {
        return authentication == Authentication::CodeVerified || authentication == Authentication::LocalConsole;
    }
    [[nodiscard]] bool mayControl() const { return mayView() && allowControl && !viewOnly; }
    [[nodiscard]] bool mayPreview() const {
        return authentication == Authentication::CodeVerified && userInitiated;
    }
};

struct Target {
    std::uint32_t session = 0;
    std::wstring sid;
    Console state = Console::Unavailable;
    std::uint64_t logonTime = 0;
    bool operator==(const Target&) const = default;

    [[nodiscard]] bool isUnlockedConsole() const {
        return state == Console::Unlocked && session && session != UINT32_MAX && !sid.empty() && logonTime;
    }
};

// 签入画面只发给本次主动连接的授权方。不能沿用上一用户、后台重连或自连的授权。
[[nodiscard]] inline bool signInTarget(const Target& current, bool sameUser) {
    if (!current.session || current.session == UINT32_MAX) return false;
    if (current.state == Console::SignedOut) return current.sid.empty();
    return current.state == Console::Locked && sameUser && current.logonTime && !current.sid.empty();
}

}
