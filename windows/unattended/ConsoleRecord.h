#pragma once

#include <algorithm>
#include <cstring>
#include <deque>
#include <iterator>
#include <utility>

#include <windows.h>
#include <shlobj.h>

#include <openssl/crypto.h>

#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QScopeGuard>
#include <QtCore/QString>

#include "Console.h"
#include "ServiceStatus.h"
#include "Vault.h"
#include "common/config/LocalAccessCode.h"
#include "common/config/RemoteAccessSettings.h"

namespace Unattended {

// baseDir 仅来自已核验用户的 LocalAppData，管道请求不能指定路径。
[[nodiscard]] inline LocalAccessCode::Result readLocalRecord(const QString& baseDir) {
    using LocalAccessCode::State;
    const auto path = QDir::toNativeSeparators(baseDir) + QStringLiteral("\\UltraDesktop\\access-code.bin");
    if (path.size() < 3 || path[0].toUpper() < 'A' || path[0].toUpper() > 'Z'
        || path[1] != ':' || path[2] != '\\' || path.indexOf(':', 2) >= 0 || path.contains(QChar())
        || GetDriveTypeW(path.left(3).toStdWString().c_str()) != DRIVE_FIXED)
        return {State::PermissionDenied, {}};

    // 逐级打开并保留句柄，禁止检查后替换目录或文件。绝不跟随连接点或符号链接。
    std::deque<Handle> guards;
    QString file = QStringLiteral("\\\\?\\") + path.left(2);
    for (qsizetype start = 3; start < path.size();) {
        const auto end = path.indexOf('\\', start);
        const bool directory = end >= 0;
        const auto part = path.mid(start, directory ? end - start : -1);
        if (part.isEmpty() || part.endsWith('.') || part.endsWith(' '))
            return {State::PermissionDenied, {}};
        file += QLatin1Char('\\');
        file += part;
        auto& handle = guards.emplace_back();
        handle.reset(CreateFileW(
            reinterpret_cast<LPCWSTR>(file.utf16()), directory ? FILE_READ_ATTRIBUTES | FILE_TRAVERSE : GENERIC_READ,
            directory ? FILE_SHARE_READ | FILE_SHARE_WRITE : FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
        if (!handle) {
            const auto error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
                return {State::Uninitialized, {}};
            return {error == ERROR_ACCESS_DENIED ? State::PermissionDenied : State::ReadError, {}};
        }
        BY_HANDLE_FILE_INFORMATION info{};
        if (GetFileType(handle.value) != FILE_TYPE_DISK || !GetFileInformationByHandle(handle.value, &info))
            return {State::ReadError, {}};
        if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return {State::PermissionDenied, {}};
        if (directory != static_cast<bool>(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            return {State::ReadError, {}};
        if (!directory) return LocalAccessCode::readRecord({}, file);
        start = end + 1;
    }
    return {State::ReadError, {}};
}

[[nodiscard]] inline LocalAccessCode::Result readConsoleRecord(const Target& caller) {
    using LocalAccessCode::State;
    Handle token;
    DWORD session{}, size{};
    if (!caller.isUnlockedConsole() || !WTSQueryUserToken(caller.session, &token.value)
        || !GetTokenInformation(token.value, TokenSessionId, &session, sizeof(session), &size)
        || session != caller.session || tokenSid(token.value) != caller.sid
        || consoleTarget() != caller || !ImpersonateLoggedOnUser(token.value))
        return {State::PermissionDenied, {}};

    // 仅在用户身份下解析路径、打开文件并解密。失败时禁止退回系统账户重试。
    const auto revert = qScopeGuard([] {
        if (!RevertToSelf()) TerminateProcess(GetCurrentProcess(), ERROR_ACCESS_DENIED);
    });
    PWSTR base{};
    const auto result = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, token.value, &base);
    const auto release = qScopeGuard([base] { CoTaskMemFree(base); });
    if (FAILED(result) || !base)
        return {result == E_ACCESSDENIED ? State::PermissionDenied : State::ReadError, {}};
    return readLocalRecord(QString::fromWCharArray(base));
}

[[nodiscard]] inline QByteArray desktopGrantFor(const std::wstring& sid) {
    return QCryptographicHash::hash(QString::fromStdWString(sid).toUtf8(), QCryptographicHash::Sha256);
}

[[nodiscard]] inline bool matchesGrant(const AccessSettings& config, const std::wstring& sid) {
    return config.mode == Mode::AccessCode && !sid.empty()
        && desktopGrantFor(sid) == QByteArray::fromRawData(
            reinterpret_cast<const char*>(config.desktopGrant), sizeof(config.desktopGrant));
}

// 授权绑定用户，采集和输入绑定本次解锁的完整快照。新会话不会继承旧会话的通道。
[[nodiscard]] inline bool permitsDesktop(const AccessSettings& config, const Target& current) {
    return current.isUnlockedConsole() && matchesGrant(config, current.sid);
}

// 只允许同一授权用户的断开会话留在后台。未知、活动或其他用户的会话不参与预览。
[[nodiscard]] inline bool previewSessionsSafe(const Target& current, const WTS_SESSION_INFOW* list,
                                              DWORD count, const auto& authorizedSession) {
    bool found = false;
    for (DWORD i = 0; i < count; ++i) {
        const auto& item = list[i];
        if (!item.SessionId || item.State == WTSListen) continue;
        if (item.SessionId == current.session) {
            if (found || (item.State != WTSActive && item.State != WTSConnected)) return false;
            found = true;
        } else if (item.State != WTSDisconnected || !authorizedSession(item.SessionId)) return false;
    }
    return found;
}

[[nodiscard]] inline bool previewTarget(const AccessSettings& config, const Target& current) {
    if (config.mode != Mode::AccessCode || std::all_of(std::begin(config.desktopGrant),
        std::end(config.desktopGrant), [](BYTE b) { return !b; })) return false;
    return signInTarget(current, matchesGrant(config, current.sid));
}

[[nodiscard]] inline bool permitsPreview(const AccessSettings& config, const Target& current) {
    if (!previewTarget(config, current)) return false;
    PWTS_SESSION_INFOW list{};
    DWORD count{};
    if (!WTSEnumerateSessionsW(nullptr, 0, 1, &list, &count) || !list) return false;
    const auto release = qScopeGuard([list] { WTSFreeMemory(list); });
    return previewSessionsSafe(current, list, count, [&config](DWORD other) {
        Handle user;
        return WTSQueryUserToken(other, &user.value) && ConsoleDetail::ownsSession(user.value, other)
            && matchesGrant(config, tokenSid(user.value));
    }) && consoleTarget() == current;
}

// 两个状态前缀只描述前端的同步意图。只根据服务当前实际使用的码给出结论。
// candidate 仅留在服务进程内，不经管道传输，离开作用域时清零。
[[nodiscard]] inline ServiceStatus::Sync compareRecord(const AccessSettings& current,
                                                       LocalAccessCode::Result local) {
    using ServiceStatus::Sync;
    using LocalAccessCode::State;
    const auto wipe = qScopeGuard([&] { local.record.fill(QChar()); });
    if (current.mode != Mode::AccessCode || !validSettings(current)) return Sync::NotConfigured;
    if (local.state == State::Uninitialized) return Sync::MissingRecord;
    if (local.state == State::PermissionDenied) return Sync::Denied;
    if (local.state != State::Available || (!local.record.startsWith('A') && !local.record.startsWith('P')))
        return Sync::InvalidRecord;
    Request candidate;
    candidate.mode = Mode::AccessCode;
    local.record.remove(0, 1);
    if (!RemoteAccessSettings::validCode(local.record)
        || local.record.toWCharArray(candidate.appSecret.password) != local.record.size()) return Sync::InvalidRecord;
    switch (compareAccess(current, candidate)) {
    case ERROR_SUCCESS: return Sync::Match;
    case ERROR_REVISION_MISMATCH: return Sync::Different;
    default: return Sync::InvalidRecord;
    }
}

// 仅接受已经核验的本机前端发起的 Attach。迁移和恢复都不能首次授予桌面权限。
[[nodiscard]] inline DWORD prepareAccessReplacement(const AccessSettings& current,
                                                    const LegacyDesktopGrant& legacy,
                                                    const Target& caller, const Request& request,
                                                    LocalAccessCode::Result local, AccessSettings& next) {
    const auto wipe = qScopeGuard([&] { local.record.fill(QChar()); });
    if (request.version != ProtocolVersion || request.command != Command::Attach || request.nonce != 1
        || request.mode != Mode::AccessCode || !request.port || request.port > 65535)
        return ERROR_INVALID_PARAMETER;
    if (!caller.isUnlockedConsole()) return ERROR_ACCESS_DENIED;
    if (current.mode != Mode::AccessCode || (!validSettings(current) && !needsAccessMigration(current)))
        return ERROR_INVALID_DATA;

    AccessSettings candidate = current;
    const auto desktop = desktopGrantFor(caller.sid);
    if (legacy.pending) {
        if (!legacy.permits(caller.sid)) return ERROR_ACCESS_DENIED;
        std::memcpy(candidate.desktopGrant, desktop.constData(), sizeof(candidate.desktopGrant));
    } else if (std::memcmp(current.desktopGrant, desktop.constData(), sizeof(current.desktopGrant))) {
        return ERROR_ACCESS_DENIED;
    }
    candidate.appSecret = request.appSecret;
    if (!validSettings(candidate)) return ERROR_INVALID_PARAMETER;
    if (local.state != LocalAccessCode::State::Available || !local.record.startsWith('P'))
        return ERROR_REVISION_MISMATCH;

    // 普通待确认记录不允许覆盖服务。迁移必须同时证明旧码、新码，且旧码不符合当前格式。
    // 仅本机记录损坏或丢失后生成的独立恢复记录可以不持有旧码。
    if (local.recovery) {
        if (!local.migrationProof.isEmpty()) return ERROR_REVISION_MISMATCH;
    } else {
        if (local.migrationProof.isEmpty() || !needsAccessMigration(current)) return ERROR_REVISION_MISMATCH;
        auto previous = QString::fromWCharArray(current.appSecret.password);
        auto replacement = QString::fromWCharArray(candidate.appSecret.password);
        const auto expected = LocalAccessCode::migrationProof(previous, replacement);
        previous.fill(QChar());
        replacement.fill(QChar());
        if (expected.size() != local.migrationProof.size()
            || CRYPTO_memcmp(expected.constData(), local.migrationProof.constData(), expected.size()))
            return ERROR_REVISION_MISMATCH;
    }
    if (compareRecord(candidate, std::move(local)) != ServiceStatus::Sync::Match)
        return ERROR_REVISION_MISMATCH;
    next = candidate;
    return ERROR_SUCCESS;
}

} // namespace Unattended
