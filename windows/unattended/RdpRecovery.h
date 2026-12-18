#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include <windows.h>
#include <wtsapi32.h>

#include <QtCore/QByteArray>
#include <QtCore/QScopeGuard>

#include "AccessPolicy.h"
#include "ConsoleRecord.h"
#include "LocalProtocol.h"

namespace Unattended::Rdp {

struct Candidate {
    Target console;
    DWORD session{};
    std::wstring sid;
    std::uint64_t logonTime{};
    std::uint64_t disconnectTime{};
    bool active{};
    bool operator==(const Candidate&) const = default;

    [[nodiscard]] bool authorized(const AccessSettings& config, bool legacyPending) const {
        return !legacyPending && !sid.empty() && config.mode == Mode::AccessCode && !config.viewOnly
            && desktopGrantFor(sid) == QByteArray::fromRawData(
                reinterpret_cast<const char*>(config.desktopGrant), sizeof(config.desktopGrant));
    }

    [[nodiscard]] bool invalidatedBy(DWORD event, DWORD id) const {
        return session == id && (event == WTS_REMOTE_CONNECT || event == WTS_SESSION_LOGOFF
            || event == WTS_SESSION_TERMINATE);
    }

    [[nodiscard]] bool accepts(const std::wstring& account) const {
        return !active && !sid.empty() && sid == account;
    }

    [[nodiscard]] bool restored(const Target& current) const {
        return !active && disconnectTime && current.isUnlockedConsole() && session != console.session
            && current.session == session && current.sid == sid && current.logonTime == logonTime;
    }
    [[nodiscard]] bool confirmed(const Target& current, bool reported, DWORD unlocked, DWORD attached) const {
        return reported && (unlocked == session || attached == session) && restored(current);
    }
};

namespace Detail {

struct Session {
    DWORD id{};
    WTS_CONNECTSTATE_CLASS state = WTSDown;
    std::wstring sid;
    std::uint64_t logonTime{};
    std::uint64_t connectTime{};
    std::uint64_t disconnectTime{};
    USHORT protocol{};
};

struct WindowsSessions {
    [[nodiscard]] static DWORD console() { return WTSGetActiveConsoleSessionId(); }

    [[nodiscard]] static bool enumerate(auto visit) {
        PWTS_SESSION_INFOW list{};
        DWORD count{};
        if (!WTSEnumerateSessionsW(nullptr, 0, 1, &list, &count) || !list) return false;
        const auto release = qScopeGuard([list] { WTSFreeMemory(list); });
        for (DWORD i = 0; i < count; ++i)
            if (!visit(list[i].SessionId, list[i].State)) return false;
        return true;
    }

    [[nodiscard]] static std::optional<Session> read(DWORD id) {
        LPWSTR raw{};
        DWORD size{};
        if (!id || id == MAXDWORD
            || !WTSQuerySessionInformationW(nullptr, id, WTSSessionInfoEx, &raw, &size) || !raw) return {};
        const auto release = qScopeGuard([raw] { WTSFreeMemory(raw); });
        const auto* data = reinterpret_cast<const WTSINFOEXW*>(raw);
        if (size < sizeof(WTSINFOEXW) || data->Level != 1) return {};
        const auto& info = data->Data.WTSInfoExLevel1;
        if (info.SessionId != id || info.LogonTime.QuadPart < 0 || info.ConnectTime.QuadPart < 0
            || info.DisconnectTime.QuadPart < 0) return {};
        Session result{id, info.SessionState, {}, static_cast<std::uint64_t>(info.LogonTime.QuadPart),
            static_cast<std::uint64_t>(info.ConnectTime.QuadPart),
            static_cast<std::uint64_t>(info.DisconnectTime.QuadPart)};
        Handle token;
        if (!WTSQueryUserToken(id, &token.value)) {
            if (GetLastError() != ERROR_NO_TOKEN || info.UserName[0]) return {};
            return result;
        }
        DWORD actual{};
        if (!GetTokenInformation(token.value, TokenSessionId, &actual, sizeof(actual), &size)
            || actual != id) return {};
        result.sid = tokenSid(token.value);
        if (result.sid.empty()) return {};

        // 客户端断开后协议字段可能消失或退为 0，二者都必须另有完整的远程断开证据。
        LPWSTR protocol{};
        if (!WTSQuerySessionInformationW(nullptr, id, WTSClientProtocolType, &protocol, &size)) {
            const auto error = GetLastError();
            if (info.SessionState != WTSDisconnected || (error != ERROR_NOT_SUPPORTED
                && error != ERROR_NO_DATA && error != ERROR_NOT_FOUND)) return {};
        } else {
            if (!protocol) return {};
            const auto freeProtocol = qScopeGuard([protocol] { WTSFreeMemory(protocol); });
            if (size != sizeof(USHORT)) return {};
            result.protocol = *reinterpret_cast<const USHORT*>(protocol);
        }
        return result;
    }
};

// 先排除有第二个用户或正处于切换过程的机器，再读取两个会话的令牌。
[[nodiscard]] inline std::optional<Session> uniqueRemote(const auto& source, DWORD console,
                                                       WTS_CONNECTSTATE_CLASS& consoleState) {
    DWORD other{};
    WTS_CONNECTSTATE_CLASS otherState = WTSDown;
    consoleState = WTSDown;
    if (!console || console == MAXDWORD || !source.enumerate([&](DWORD id, WTS_CONNECTSTATE_CLASS state) {
        if (!id || state == WTSListen) return true;
        if (id == console) {
            if (consoleState != WTSDown || (state != WTSConnected && state != WTSActive)) return false;
            consoleState = state;
        } else {
            if (other || id == MAXDWORD || (state != WTSActive && state != WTSDisconnected)) return false;
            other = id;
            otherState = state;
        }
        return true;
    }) || !other || consoleState == WTSDown) return {};
    const auto remote = source.read(other);
    if (!remote || remote->id != other || remote->state != otherState
        || remote->sid.empty() || !remote->logonTime) return {};
    return remote;
}

} // namespace Detail

// 只记住本次服务生命周期内观察到的 RDP 连接。缓存不能替代实时的会话与授权检查。
class Tracker {
    std::optional<Detail::Session> evidence;

    [[nodiscard]] bool sameConnection(const Detail::Session& current) const {
        return evidence && evidence->id == current.id && evidence->sid == current.sid
            && evidence->logonTime == current.logonTime && evidence->connectTime == current.connectTime;
    }

public:
    void observe(DWORD event, DWORD session) { observe(event, session, Detail::WindowsSessions{}); }
    [[nodiscard]] std::optional<Candidate> query() { return query(Detail::WindowsSessions{}); }

    void observe(DWORD event, DWORD session, const auto& source) {
        if (event == WTS_REMOTE_DISCONNECT) {
            if (!evidence || evidence->id != session) return;
            const auto now = source.read(session);
            if (now && sameConnection(*now) && now->state == WTSDisconnected
                && evidence->state == WTSActive && now->disconnectTime > evidence->disconnectTime
                && now->disconnectTime >= now->connectTime && source.console() != session
                && (now->protocol == WTS_PROTOCOL_TYPE_CONSOLE || now->protocol == WTS_PROTOCOL_TYPE_RDP))
                evidence = now;
            else evidence.reset();
            return;
        }
        if (event == WTS_CONSOLE_CONNECT || event == WTS_CONSOLE_DISCONNECT
            || event == WTS_SESSION_LOGOFF || event == WTS_SESSION_TERMINATE) {
            if (evidence && evidence->id == session) evidence.reset();
            return;
        }
        if (event && event != WTS_REMOTE_CONNECT && event != WTS_SESSION_LOGON
            && event != WTS_SESSION_UNLOCK && event != WTS_SESSION_DESKTOP_READY) return;
        if (event && evidence && evidence->id != session && event != WTS_REMOTE_CONNECT) return;
        evidence.reset();
        const auto physical = source.console();
        WTS_CONNECTSTATE_CLASS state{};
        const auto now = event ? source.read(session) : Detail::uniqueRemote(source, physical, state);
        if (now && now->state == WTSActive && now->id && now->id != MAXDWORD && now->id != physical
            && !now->sid.empty() && now->logonTime && now->protocol == WTS_PROTOCOL_TYPE_RDP)
            evidence = now;
    }

    [[nodiscard]] std::optional<Candidate> query(const auto& source) {
        const auto physical = source.console();
        WTS_CONNECTSTATE_CLASS state{};
        const auto remote = Detail::uniqueRemote(source, physical, state);
        if (!remote) return {};
        const bool active = remote->state == WTSActive;
        if (!active && (!remote->disconnectTime || remote->disconnectTime < remote->logonTime
            || remote->disconnectTime < remote->connectTime)) return {};
        // WTSDisconnected 也可能来自快速用户切换，不能凭断开状态或用户名猜测来源。
        if (remote->protocol != WTS_PROTOCOL_TYPE_RDP
            && (active || remote->protocol != WTS_PROTOCOL_TYPE_CONSOLE || !sameConnection(*remote)
                || evidence->state != WTSDisconnected || evidence->disconnectTime != remote->disconnectTime))
            return {};
        const auto local = source.read(physical);
        if (!local || local->id != physical || local->state != state || !local->sid.empty()
            || source.console() != physical) return {};
        // REMOTE_CONNECT 通知可能先于用户令牌就绪。实时核实过的 RDP 同样可作为后续断开证据。
        if (active) evidence = remote;
        return Candidate{Target{physical, {}, Console::SignedOut, local->logonTime},
                         remote->id, remote->sid, remote->logonTime, remote->disconnectTime, active};
    }
};

} // namespace Unattended::Rdp
