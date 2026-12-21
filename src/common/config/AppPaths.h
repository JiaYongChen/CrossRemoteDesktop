#pragma once

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QStandardPaths>
#include <QtCore/QString>
#ifdef Q_OS_WIN
#include <QtCore/QScopeGuard>
#include <windows.h>
#ifdef UD_MODE_INSTALLED
#include <aclapi.h>
#include <sddl.h>
#endif
#endif

namespace AppPaths {

// Paths never depend on the working directory, environment overrides or a
// writable mode marker. A command-line query must not create or migrate data.
#if defined(Q_OS_WIN) && (defined(UD_MODE_INSTALLED) || defined(UD_MODE_PORTABLE) || defined(UD_MODE_DEVELOPMENT))
inline constexpr bool besideExecutable = true;
#else
inline constexpr bool besideExecutable = false;
#endif

[[nodiscard]] inline QString profileDirectory(const QString& executableDir, const QString& userSid,
                                              bool service, bool installed)
{
    if (executableDir.isEmpty()) return {};
    const auto data = QDir(executableDir).filePath(QStringLiteral("Data"));
    if (service) return data + QStringLiteral("/service");
    if (!installed) return data;
    if (!userSid.startsWith(QStringLiteral("S-1-")) || userSid.contains('/') || userSid.contains('\\'))
        return {};
    return data + QStringLiteral("/users/") + userSid;
}

#if defined(Q_OS_WIN) && defined(UD_MODE_INSTALLED)
inline QString currentSid()
{
    HANDLE token{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    const auto close = qScopeGuard([token] { CloseHandle(token); });
    alignas(TOKEN_USER) BYTE bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    DWORD length{};
    if (!GetTokenInformation(token, TokenUser, bytes, sizeof(bytes), &length)) return {};
    LPWSTR text{};
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(bytes)->User.Sid, &text)) return {};
    const auto sid = QString::fromWCharArray(text);
    LocalFree(text);
    return sid;
}

// The installer owns Data/users. Each user may create just their own private
// directory. Never adopt a directory pre-created by an unrelated account.
inline bool privateDirectory(const QString& directory, bool create)
{
    const auto path = QDir::toNativeSeparators(directory).toStdWString();
    const auto sid = currentSid();
    if (sid.isEmpty()) return false;
    if (!QFileInfo::exists(directory)) {
        if (!create) return true;
        const auto acl = QStringLiteral("O:%1D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;%1)")
                             .arg(sid).toStdWString();
        PSECURITY_DESCRIPTOR descriptor{};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                acl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) return false;
        SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
        const bool created = CreateDirectoryW(path.c_str(), &sa) || GetLastError() == ERROR_ALREADY_EXISTS;
        LocalFree(descriptor);
        if (!created) return false;
    }
    PSID owner{};
    PACL acl{};
    PSECURITY_DESCRIPTOR descriptor{};
    if (GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
            &owner, nullptr, &acl, nullptr, &descriptor) != ERROR_SUCCESS) return false;
    const auto release = qScopeGuard([descriptor] { LocalFree(descriptor); });
    PSID user{};
    if (!ConvertStringSidToSidW(sid.toStdWString().c_str(), &user)) return false;
    const auto freeUser = qScopeGuard([user] { LocalFree(user); });
    if (!owner || !EqualSid(owner, user) || !acl) return false;
    for (DWORD i = 0; i < acl->AceCount; ++i) {
        void* raw{};
        if (!GetAce(acl, i, &raw)) return false;
        const auto ace = static_cast<ACCESS_ALLOWED_ACE*>(raw);
        if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE) return false;
        const auto grantee = static_cast<PSID>(&ace->SidStart);
        if (!EqualSid(grantee, user) && !IsWellKnownSid(grantee, WinLocalSystemSid)
            && !IsWellKnownSid(grantee, WinBuiltinAdministratorsSid)) return false;
    }
    return true;
}
#endif

[[nodiscard]] inline QString dataDirectory()
{
    const auto exe = QCoreApplication::applicationDirPath();
#if defined(Q_OS_WIN) && defined(UD_MODE_INSTALLED)
    return profileDirectory(exe, currentSid(), false, true);
#else
    return besideExecutable ? profileDirectory(exe, {}, false, false) : exe;
#endif
}

[[nodiscard]] inline QString dataFile(const QString& name)
{
    const auto dir = dataDirectory();
    return dir.isEmpty() ? QString{} : QDir(dir).filePath(name);
}

[[nodiscard]] inline QString configFile() { return dataFile(QStringLiteral("config.json")); }
[[nodiscard]] inline QString logDirectory()
{
    if (besideExecutable) return dataFile(QStringLiteral("logs"));
    const auto base = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    return base.isEmpty() ? QString{} : base + QStringLiteral("/logs");
}

[[nodiscard]] inline QString legacyDirectory()
{
    const auto base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    return base.isEmpty() ? QString{} : base + QStringLiteral("/UltraDesktop");
}

[[nodiscard]] inline QString privateFile(const QString& name)
{
    if (besideExecutable) return dataFile(name);
    const auto base = legacyDirectory();
    return base.isEmpty() ? QString{} : QDir(base).filePath(name);
}

[[nodiscard]] inline QString accessCodeFile() { return privateFile(QStringLiteral("access-code.bin")); }
[[nodiscard]] inline QString identityFile() { return privateFile(QStringLiteral("identity.bin")); }

[[nodiscard]] inline bool linked(const QString& path)
{
#ifdef Q_OS_WIN
    const auto attributes = GetFileAttributesW(QDir::toNativeSeparators(path).toStdWString().c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES) return (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    const auto error = GetLastError();
    return error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND;
#else
    return QFileInfo(path).isSymLink();
#endif
}

[[nodiscard]] inline bool checkDataDirectory(bool create)
{
    if (!besideExecutable) return true;
    const auto path = dataDirectory();
    const auto base = QCoreApplication::applicationDirPath() + QStringLiteral("/Data");
    if (path.isEmpty() || linked(base) || linked(path)) return false;
#if defined(Q_OS_WIN) && defined(UD_MODE_INSTALLED)
    if (linked(base + QStringLiteral("/users")) || !privateDirectory(path, create)) return false;
#else
    if (create && !QDir().mkpath(path)) return false;
#endif
    if ((create || QFileInfo::exists(path)) && (!QFileInfo(path).isDir() || linked(path))) return false;
    for (const auto& file : {configFile(), accessCodeFile(), identityFile(), logDirectory()}) {
        if (file.isEmpty() || linked(file)) return false;
    }
    return true;
}

} // namespace AppPaths
