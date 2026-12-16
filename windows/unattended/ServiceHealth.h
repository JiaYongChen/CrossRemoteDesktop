#pragma once

#include <algorithm>
#include <cstring>
#include <iterator>

#include <QtCore/QByteArray>
#include <QtCore/QString>

#include "common/network/AppVersion.h"
#include "LocalProtocol.h"

namespace Unattended {
namespace ServiceHealth {

// 复用 v2 的固定长度 Reply。仅 Health 使用 UDH1 能力标识和 ASCII 版本号，
// 不返回监听端口、证书、配对信息或任何账户字段。
inline constexpr std::uint64_t Signature = 0x5544483100000000ULL | ProtocolVersion;

[[nodiscard]] inline Reply describe(const QString& version, DWORD configuredPort, quint16 listeningPort) {
    Reply reply;
    if (!AppVersion::parse(version)) return reply;
    const auto text = version.toLatin1();
    if (text.size() >= static_cast<qsizetype>(sizeof(reply.server))) return reply;
    std::memcpy(reply.server, text.constData(), static_cast<size_t>(text.size()));
    reply.nonce = Signature;
    // 初装尚未配置时两者均为零。已有配置时实际监听端口必须匹配。
    reply.error = configuredPort == listeningPort ? ERROR_SUCCESS : ERROR_NOT_READY;
    return reply;
}

[[nodiscard]] inline QString parseVersionField(const Reply& reply) {
    const auto begin = std::begin(reply.server);
    const auto end = std::end(reply.server);
    const auto nul = std::find(begin, end, BYTE{});
    if (nul == end || !std::all_of(nul, end, [](BYTE byte) { return byte == 0; })) return {};
    const auto text = QString::fromLatin1(reinterpret_cast<const char*>(begin), nul - begin);
    return AppVersion::parse(text) ? text : QString{};
}

[[nodiscard]] inline QString version(const Reply& reply) {
    // 端口暂不可用时仍应识别较新的服务版本，避免误判为旧版并降级。
    if (reply.nonce != Signature || (reply.error != ERROR_SUCCESS && reply.error != ERROR_NOT_READY))
        return {};
    return parseVersionField(reply);
}

[[nodiscard]] inline Reply query() {
    Request request;
    request.command = Command::Health;
    Reply reply;
    if (!exchange(request, reply)) return {};
    return reply;
}

[[nodiscard]] inline bool matchesUpdate(const Reply& reply, const QString& embedded, const QString& expected) {
    return reply.error == ERROR_SUCCESS && !embedded.isEmpty() && embedded == expected
        && version(reply) == embedded;
}

} // namespace ServiceHealth

[[nodiscard]] inline QString runningServiceVersion() {
    return ServiceHealth::version(ServiceHealth::query());
}

} // namespace Unattended
