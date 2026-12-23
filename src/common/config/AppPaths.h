#pragma once

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QString>
#ifdef Q_OS_WIN
#include <QtCore/QScopeGuard>
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#else
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#include <QtCore/QFile>
#endif

namespace AppPaths {

#if defined(UD_MODE_INSTALLED) || defined(UD_MODE_PORTABLE) || defined(UD_MODE_DEVELOPMENT)
inline constexpr bool isolatedProfile = true;
#else
inline constexpr bool isolatedProfile = false;
#endif

#ifdef Q_OS_WIN
// Never use LocalSystem's own profile when resolving a console user's data.
[[nodiscard]] inline QString knownFolder(REFKNOWNFOLDERID id, HANDLE token = nullptr)
{
    PWSTR raw{};
    const auto status = SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, token, &raw);
    const auto release = qScopeGuard([raw] { CoTaskMemFree(raw); });
    if (FAILED(status) || !raw || !*raw) return {};
    const auto path = QDir::fromNativeSeparators(QString::fromWCharArray(raw));
    if (path.size() < 3 || path.mid(1, 2) != ":/" || QDir::cleanPath(path) != path
        || GetDriveTypeW(path.left(3).toStdWString().c_str()) != DRIVE_FIXED) return {};
    return path;
}

[[nodiscard]] inline QString localProfile(HANDLE token = nullptr)
{
    const auto local = knownFolder(FOLDERID_LocalAppData, token);
    return local.isEmpty() ? QString{} : QDir(local).filePath(QStringLiteral("UltraDesktop"));
}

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

enum class ProfileOwner { CurrentUser, Administrators, Other };

[[nodiscard]] inline ProfileOwner profileOwner(const QString& item)
{
    PSID owner{};
    PSECURITY_DESCRIPTOR descriptor{};
    const auto path = QDir::toNativeSeparators(item).toStdWString();
    if (GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
            &owner, nullptr, nullptr, nullptr, &descriptor) != ERROR_SUCCESS) return ProfileOwner::Other;
    const auto release = qScopeGuard([descriptor] { LocalFree(descriptor); });
    if (owner && IsWellKnownSid(owner, WinBuiltinAdministratorsSid)) return ProfileOwner::Administrators;
    LPWSTR text{};
    if (!owner || !ConvertSidToStringSidW(owner, &text)) return ProfileOwner::Other;
    const auto freeText = qScopeGuard([text] { LocalFree(text); });
    return currentSid() == QString::fromWCharArray(text) ? ProfileOwner::CurrentUser : ProfileOwner::Other;
}

enum class ProfileKind { Missing, Directory, File, Unsafe };

// QFileInfo::exists() also returns false on access errors. Only a genuinely
// missing file may be created. Refuse links, including hard-linked files.
[[nodiscard]] inline ProfileKind profileKind(const QString& path)
{
    const auto name = QDir::toNativeSeparators(path).toStdWString();
    const auto handle = CreateFileW(name.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? ProfileKind::Missing : ProfileKind::Unsafe;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = GetFileType(handle) == FILE_TYPE_DISK && GetFileInformationByHandle(handle, &info);
    CloseHandle(handle);
    if (!ok || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return ProfileKind::Unsafe;
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return ProfileKind::Directory;
    return info.nNumberOfLinks == 1 ? ProfileKind::File : ProfileKind::Unsafe;
}

// Only new profiles get a private DACL. The Windows account, not the set
// of inherited or explicit grants, identifies an existing user's directory.
[[nodiscard]] inline bool profileDirectory(const QString& directory, bool create)
{
    auto kind = profileKind(directory);
    if (kind == ProfileKind::Missing) {
        if (!create) return true;
        const auto sid = currentSid();
        if (sid.isEmpty()) return false;
        const auto acl = QStringLiteral("O:%1D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;%1)")
                             .arg(sid).toStdWString();
        PSECURITY_DESCRIPTOR descriptor{};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                acl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) return false;
        const auto release = qScopeGuard([descriptor] { LocalFree(descriptor); });
        SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
        const auto path = QDir::toNativeSeparators(directory).toStdWString();
        if (!CreateDirectoryW(path.c_str(), &sa) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
        kind = profileKind(directory);
    }
    if (kind != ProfileKind::Directory) return false;
    const auto owner = profileOwner(directory);
#ifdef UD_MODE_INSTALLED
    // LocalAppData is account-specific. An elevated process may have
    // created this user's profile with the Administrators group as owner.
    if (owner == ProfileOwner::Administrators) return true;
#endif
    // A development tree can be shared by multiple Windows accounts.
    return owner == ProfileOwner::CurrentUser;
}
#endif

[[nodiscard]] inline QString dataDirectory()
{
#if defined(Q_OS_WIN) && defined(UD_MODE_INSTALLED)
    return localProfile();
#elif defined(UD_MODE_DEVELOPMENT)
    return QString::fromUtf8(UD_DEVELOPMENT_DATA);
#elif defined(UD_MODE_PORTABLE)
    const auto exe = QCoreApplication::applicationDirPath();
    return exe.isEmpty() ? QString{} : QDir(exe).filePath(QStringLiteral("Data"));
#else
    // Isolated tools and fixtures supply their own paths.
    return QCoreApplication::applicationDirPath();
#endif
}

[[nodiscard]] inline QString dataFile(const QString& name)
{
    const auto dir = dataDirectory();
    return dir.isEmpty() ? QString{} : QDir(dir).filePath(name);
}

[[nodiscard]] inline QString configFile() { return dataFile(QStringLiteral("config.json")); }
[[nodiscard]] inline QString logDirectory() { return dataFile(QStringLiteral("logs")); }
[[nodiscard]] inline QString accessCodeFile() { return dataFile(QStringLiteral("access-code.bin")); }
[[nodiscard]] inline QString identityFile() { return dataFile(QStringLiteral("identity.bin")); }

[[nodiscard]] inline bool linked(const QString& path)
{
#ifdef Q_OS_WIN
    const auto native = QDir::toNativeSeparators(path).toStdWString();
    const auto attributes = GetFileAttributesW(native.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES) return (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    const auto error = GetLastError();
    return error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND;
#else
    return QFileInfo(path).isSymLink();
#endif
}

[[nodiscard]] inline bool safeChain(const QString& path)
{
    if (path.isEmpty() || !QDir::isAbsolutePath(path) || QDir::cleanPath(path) != path) return false;
#ifdef Q_OS_WIN
    if (path.mid(1, 2) != ":/" || path.indexOf(':', 2) >= 0) return false;
#endif
    auto part = path;
    while (!QDir(part).isRoot()) {
        if (linked(part)) return false;
        const auto parent = QFileInfo(part).absolutePath();
        if (parent == part) return false;
        part = parent;
    }
    return true;
}

[[nodiscard]] inline bool checkDataDirectory(bool create, QString* invalidEntry = nullptr)
{
    if (invalidEntry) invalidEntry->clear();
    if (!isolatedProfile) return true;
    const auto path = dataDirectory();
    if (!safeChain(path)) return false;
#ifdef UD_MODE_DEVELOPMENT
    if (create && !QDir().mkpath(QFileInfo(path).absolutePath())) return false;
#endif
#if defined(Q_OS_WIN) && (defined(UD_MODE_INSTALLED) || defined(UD_MODE_DEVELOPMENT))
    if (!profileDirectory(path, create)) return false;
#elif defined(UD_MODE_DEVELOPMENT)
    const auto bytes = QFile::encodeName(path);
    if (create && ::mkdir(bytes.constData(), 0700) != 0 && errno != EEXIST) return false;
    struct stat info{};
    if (::lstat(bytes.constData(), &info) != 0) return !create && errno == ENOENT;
    if (!S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() || (info.st_mode & 0077)) return false;
#else
    if (create && !QDir().mkpath(path)) return false;
#endif
    if ((create || QFileInfo::exists(path)) && (!QFileInfo(path).isDir() || !safeChain(path))) return false;
    const auto logs = logDirectory();
    for (const auto& file : {configFile(), accessCodeFile(), identityFile(), logs}) {
#ifdef Q_OS_WIN
        const auto kind = profileKind(file);
        if (kind == ProfileKind::Missing || kind == (file == logs ? ProfileKind::Directory : ProfileKind::File))
            continue;
#else
        if (!file.isEmpty() && !linked(file)) continue;
#endif
        if (invalidEntry) *invalidEntry = file;
        return false;
    }
    return true;
}

} // namespace AppPaths
