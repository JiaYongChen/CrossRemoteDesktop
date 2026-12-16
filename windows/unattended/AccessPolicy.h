#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

namespace Unattended {

enum class Authentication { Refused, CodeVerified, LocalConsole };
enum class Console { Unavailable, SignedOut, Locked, Unlocked, OtherUser };

struct Access {
    Authentication authentication = Authentication::Refused;
    bool allowLogin = false;
    bool allowControl = false;
    bool viewOnly = true;
    bool userInitiated = false;

    [[nodiscard]] bool mayView() const {
        return authentication == Authentication::CodeVerified || authentication == Authentication::LocalConsole;
    }
    [[nodiscard]] bool mayControl() const { return mayView() && allowControl && !viewOnly; }
    [[nodiscard]] bool maySignIn() const {
        return authentication == Authentication::CodeVerified && allowLogin && userInitiated;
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

// 一次请求只允许一个已认证连接向目标会话提交一次。
class AutoLoginCoordinator {
public:
    using Clock = std::chrono::steady_clock;
    using Id = std::uint64_t;
    enum class Phase { Idle, Pending, Submitted, Suspended };

    [[nodiscard]] bool begin(const Access& access, Id connection, const Target& target,
                             Id nonce, Clock::time_point now) {
        if (!access.maySignIn() || !connection || !nonce || phase_ != Phase::Idle
            || target.session == 0 || target.session == UINT32_MAX || (target.state == Console::Locked && target.sid.empty())
            || (target.state != Console::SignedOut && target.state != Console::Locked)) return false;
        target_ = target;
        requestedSid_ = target.sid;
        owner_ = connection;
        nonce_ = nonce;
        expires_ = now + std::chrono::seconds(60);
        phase_ = Phase::Pending;
        return true;
    }
    [[nodiscard]] bool selectAccount(const std::wstring& sid) {
        if (phase_ != Phase::Pending || sid.empty()
            || (!target_.sid.empty() && sid != target_.sid)) return false;
        requestedSid_ = sid;
        return true;
    }
    [[nodiscard]] Id owner() const { return owner_; }
    [[nodiscard]] Id available(const Target& current, Clock::time_point now) const {
        return phase_ == Phase::Pending && now < expires_ && current == target_ ? nonce_ : 0;
    }
    [[nodiscard]] bool consume(Id nonce, const Target& current, Clock::time_point now) {
        if (!nonce || nonce != available(current, now)) return false;
        phase_ = Phase::Submitted;
        return true;
    }
    void disconnect(Id connection) {
        if (phase_ == Phase::Pending && owner_ == connection) phase_ = Phase::Idle;
    }
    void reconcile(const Target& current, Clock::time_point now, std::uint32_t confirmed = UINT32_MAX) {
        if (phase_ == Phase::Pending && (current != target_ || now >= expires_))
            phase_ = Phase::Idle;
        if (phase_ == Phase::Submitted) {
            if (now >= expires_) phase_ = Phase::Suspended;
            else if (confirmed == target_.session && current.session == confirmed && !requestedSid_.empty() && current.sid == requestedSid_
                && current.state == Console::Unlocked) phase_ = Phase::Idle;
        }
    }
    void fail(Id nonce) {
        if (phase_ == Phase::Submitted && nonce == nonce_) phase_ = Phase::Suspended;
    }
    [[nodiscard]] Phase phase() const { return phase_; }

private:
    Phase phase_ = Phase::Idle;
    Target target_;
    std::wstring requestedSid_;
    Id owner_ = 0;
    Id nonce_ = 0;
    Clock::time_point expires_{};
};

}
