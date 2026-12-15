#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

namespace Unattended {

enum class Authentication { Refused, ExplicitPasswordless, PasswordVerified };
enum class Console { Unavailable, SignedOut, Locked, Unlocked, OtherUser };

struct Access {
    Authentication authentication = Authentication::Refused;
    bool paired = false;
    bool allowLogin = false;
    bool allowControl = false;
    bool viewOnly = true;
    bool userInitiated = false;

    [[nodiscard]] bool mayView() const {
        return paired && (authentication == Authentication::ExplicitPasswordless
                          || authentication == Authentication::PasswordVerified);
    }
    [[nodiscard]] bool mayControl() const { return mayView() && allowControl && !viewOnly; }
    [[nodiscard]] bool maySignIn() const { return mayView() && allowLogin && userInitiated; }
};

struct Target {
    std::uint32_t session = 0;
    std::wstring sid;
    Console state = Console::Unavailable;
    std::uint64_t logonTime = 0;
    bool operator==(const Target&) const = default;
};

// 一个服务实例仅有一个当前绑定。每次更新或停用都会销毁所有连接和待处理操作。
class AutoLoginCoordinator {
public:
    using Clock = std::chrono::steady_clock;
    using Id = std::uint64_t;
    enum class Phase { Idle, Pending, Submitted, Suspended };

    [[nodiscard]] bool begin(const Access& access, Id connection, const Target& target,
                             Id nonce, Clock::time_point now) {
        if (!access.maySignIn() || !connection || !nonce || phase_ != Phase::Idle
            || target.session == 0 || target.session == UINT32_MAX || target.sid.empty()
            || (target.state != Console::SignedOut && target.state != Console::Locked)) return false;
        target_ = target;
        owner_ = connection;
        nonce_ = nonce;
        expires_ = now + std::chrono::seconds(60);
        phase_ = Phase::Pending;
        return true;
    }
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
            else if (confirmed == target_.session && current.session == confirmed && current.sid == target_.sid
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
    Id owner_ = 0;
    Id nonce_ = 0;
    Clock::time_point expires_{};
};

}
