#pragma once

#include "ServiceHealth.h"

namespace Unattended::ServiceStatus {

// 本地管道 v2 独立的 UDS1 应答。只使用版本字段和 nonce 低 24 位（结果、实际端口）。
// 零值、旧 Health、拒绝访问和无效包均不能被解释为已同步或不一致。
inline constexpr std::uint64_t Signature = 0x5544533100000000ULL | (std::uint64_t{ProtocolVersion} << 24);
enum class Sync : BYTE {
    Unknown, Match, Different, Denied, Busy, NotConfigured, MissingRecord, InvalidRecord
};

struct Report {
    QString version;
    Sync sync = Sync::Unknown;
    quint16 port{};
};

[[nodiscard]] inline Reply describe(const QString& version, Sync sync, quint16 port = 0) {
    auto reply = ServiceHealth::describe(version, 0, 0);
    if (reply.error != ERROR_SUCCESS) return {};
    reply.nonce = Signature | (static_cast<std::uint64_t>(sync) << 16) | port;
    return reply;
}

[[nodiscard]] inline Report parse(const Reply& reply) {
    if ((reply.nonce & ~0xffffffULL) != Signature || reply.error != ERROR_SUCCESS) return {};
    const auto sync = static_cast<Sync>((reply.nonce >> 16) & 0xff);
    const auto port = static_cast<quint16>(reply.nonce & 0xffff);
    if (sync == Sync::Unknown || sync > Sync::InvalidRecord
        || (port && (sync == Sync::Denied || sync == Sync::Busy))) return {};
    const auto empty = [](const auto& field) {
        return std::all_of(std::begin(field), std::end(field), [](auto ch) { return !ch; });
    };
    if (!empty(reply.sid) || !empty(reply.account) || !empty(reply.secret.password) || !empty(reply.device))
        return {};
    const auto version = ServiceHealth::parseVersionField(reply);
    if (version.isEmpty()) return {};
    return {version, sync, port};
}

} // namespace Unattended::ServiceStatus
