#pragma once

#include <deque>

#include <windows.h>
#include <shlobj.h>

#include <QtCore/QDir>
#include <QtCore/QScopeGuard>
#include <QtCore/QString>

#include "Console.h"
#include "ServiceStatus.h"
#include "Vault.h"
#include "common/config/LocalAccessCode.h"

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
    if (local.state != State::Available || (!local.record.startsWith('A') && !local.record.startsWith('P'))
        || local.record.size() < 2 || local.record.size() > 257) return Sync::InvalidRecord;
    Request candidate;
    candidate.mode = Mode::AccessCode;
    const auto code = QStringView(local.record).sliced(1);
    if (code.trimmed().isEmpty() || code.contains(QChar()) || !code.isValidUtf16()) return Sync::InvalidRecord;
    if (code.toWCharArray(candidate.appSecret.password) != code.size()) return Sync::InvalidRecord;
    switch (compareAccess(current, candidate)) {
    case ERROR_SUCCESS: return Sync::Match;
    case ERROR_REVISION_MISMATCH: return Sync::Different;
    default: return Sync::InvalidRecord;
    }
}

} // namespace Unattended
