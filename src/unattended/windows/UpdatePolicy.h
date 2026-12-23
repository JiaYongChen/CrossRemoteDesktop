#pragma once

#include <cstddef>
#include <cstring>
#include <deque>
#include <string>

#include <windows.h>

#include <QtCore/QByteArray>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QString>
#include <QtCore/QVersionNumber>

#include "LocalProtocol.h"
#include "common/config/AppPaths.h"

namespace Unattended::UpdatePolicy {

inline constexpr auto ServiceKey = LR"(SYSTEM\CurrentControlSet\Services\UltraDesktopService)";

// The installer stores FILE_ID_INFO as the hex encoding of its raw bytes, not
// decimal file indices. In particular, ReFS uses the full 128-bit file ID.
static_assert(sizeof(FILE_ID_INFO) == 24);
[[nodiscard]] inline QByteArray parseDirectoryId(const QByteArray& text) {
    if (text.size() != 2 * sizeof(FILE_ID_INFO)) return {};
    const auto bytes = QByteArray::fromHex(text);
    if (bytes.size() != sizeof(FILE_ID_INFO) || bytes.toHex() != text.toLower()
        || bytes == QByteArray(sizeof(FILE_ID_INFO), '\0')) return {};
    return bytes;
}

// Hold every directory while opening its child. Do not follow a newly
// substituted parent, even when the replacement contains the correct EXE.
class FrontendHandles {
    std::deque<Handle> held;
public:
    [[nodiscard]] bool pin(const QString& image, const QByteArray& expected) {
        const auto native = QDir::toNativeSeparators(image);
        if (!held.empty() || expected.size() != sizeof(FILE_ID_INFO)
            || GetDriveTypeW(native.left(3).toStdWString().c_str()) != DRIVE_FIXED) return false;
        const auto last = native.lastIndexOf('\\');
        if (last <= 2) return false;
        for (qsizetype offset = 3; ; ) {
            const auto end = native.indexOf('\\', offset);
            const bool directory = end >= 0;
            const auto part = (directory ? native.left(end) : native).toStdWString();
            // Metadata-only handles are exempt from normal sharing checks.
            const auto access = FILE_READ_ATTRIBUTES | (directory ? FILE_LIST_DIRECTORY : FILE_READ_DATA);
            auto& item = held.emplace_back(CreateFileW(part.c_str(), access, FILE_SHARE_READ, nullptr,
                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            BY_HANDLE_FILE_INFORMATION info{};
            if (!item || GetFileType(item.value) != FILE_TYPE_DISK
                || !GetFileInformationByHandle(item.value, &info)
                || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
                || directory != bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
            if (!directory) return info.nNumberOfLinks == 1;
            if (end == last) {
                FILE_ID_INFO id{};
                if (!GetFileInformationByHandleEx(item.value, FileIdInfo, &id, sizeof(id))
                    || std::memcmp(&id, expected.constData(), sizeof(id)) != 0)
                    return false;
            }
            offset = end + 1;
        }
    }
};

enum class Maintenance { Invalid, Regular, Split };

// Only the protected MSI transaction file can authorize reading an old
// machine identity from a formerly combined installation.
[[nodiscard]] inline Maintenance maintenanceKind(const QDir& serviceDir) {
    const auto path = QDir::toNativeSeparators(serviceDir.filePath(".update.lock")).toStdWString();
    Handle lock(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    char data[38]{};
    DWORD count{};
    if (!lock || GetFileType(lock.value) != FILE_TYPE_DISK
        || !GetFileInformationByHandle(lock.value, &info)
        || (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))
        || info.nNumberOfLinks != 1 || info.nFileSizeHigh || info.nFileSizeLow > sizeof(data)
        || !ReadFile(lock.value, data, sizeof(data), &count, nullptr) || count != info.nFileSizeLow)
        return Maintenance::Invalid;
    const QByteArray marker(data, count);
    const bool split = marker.startsWith("split:");
    const auto transaction = split ? marker.mid(6) : marker;
    if (transaction.size() != 32 || QByteArray::fromHex(transaction).toHex() != transaction.toLower())
        return Maintenance::Invalid;
    return split ? Maintenance::Split : Maintenance::Regular;
}

// Resolve the machine's Program Files independently of ImagePath, INSTALLDIR,
// the UI process and its environment. The service never shares a code tree
// with a user-selected frontend or with another deployment.
[[nodiscard]] inline QString serviceDirectory(bool development) {
    const auto base = AppPaths::knownFolder(FOLDERID_ProgramFiles);
    if (base.isEmpty()) return {};
    return base + (development ? QStringLiteral("/UltraDesktop Development")
                               : QStringLiteral("/UltraDesktop-Service"));
}

struct Deployment {
    QString kind;
    QString frontend;
    QString service;
    bool migrateLegacy = false;
    QString developmentData;
    QByteArray frontendDirectoryId;

    [[nodiscard]] bool development() const { return kind == QStringLiteral("Development"); }
    [[nodiscard]] bool valid() const {
        if ((!development() && kind != QStringLiteral("Installed")) || (development() && migrateLegacy))
            return false;
        // Validate the registration without touching the desktop drive.
        if (!development() && frontendDirectoryId.size() != sizeof(FILE_ID_INFO)) return false;
        if (frontend.size() <= 3 || frontend[0].toUpper() < 'A' || frontend[0].toUpper() > 'Z'
            || frontend.mid(1, 2) != ":/" || frontend.contains(QChar::Null)
            || frontend.indexOf(':', 2) >= 0 || frontend.contains('"') || frontend.contains('\\')
            || frontend.contains("./") || frontend.contains(" /") || QDir::cleanPath(frontend) != frontend
            || !frontend.endsWith("/UltraDesktop.exe", Qt::CaseInsensitive)) return false;
        const auto root = serviceDirectory(development());
        if (root.isEmpty() || service.compare(root + "/UltraDesktopService.exe", Qt::CaseInsensitive))
            return false;
        const auto app = frontend.left(frontend.lastIndexOf('/') + 1);
        const auto tree = root + '/';
        return app.size() > 3 && !app.startsWith(tree, Qt::CaseInsensitive)
            && !tree.startsWith(app, Qt::CaseInsensitive);
    }

    [[nodiscard]] bool matchesServiceCommand(const QString& command) const {
        return valid() && command.compare('"' + QDir::toNativeSeparators(service) + '"',
                                          Qt::CaseInsensitive) == 0;
    }

    // Before the MSI split, the service lived next to the frontend. Only a
    // verified maintenance transaction may import from that former location.
    [[nodiscard]] QString legacyStore(Maintenance maintenance) const {
        if (!valid() || (!development() && maintenance != Maintenance::Split)) return {};
        return QFileInfo(development() ? service : frontend).absolutePath() + "/Data/service";
    }

    [[nodiscard]] bool matchesFrontend(const QString& path, FrontendHandles* keep = nullptr) const {
        const auto image = QDir::fromNativeSeparators(path);
        if (!valid() || frontend.compare(image, Qt::CaseInsensitive)) return false;
        if (development()) return true;
        FrontendHandles local;
        return (keep ? *keep : local).pin(image, frontendDirectoryId);
    }
    [[nodiscard]] QString userData(const QString& consoleProfile) const {
        if (!valid()) return {};
        if (!development()) return consoleProfile;
        // -B may place binaries on a different drive. Only use the data root
        // registered by the deployment tool, never a path from the IPC caller.
        const auto& path = developmentData;
        if (path.size() < 4 || !path[0].isLetter() || path.mid(1, 2) != ":/"
            || path.contains(QChar::Null) || path.indexOf(':', 2) >= 0 || QDir::cleanPath(path) != path)
            return {};
        for (const auto& config : {QStringLiteral("debug"), QStringLiteral("release")}) {
            const auto suffix = "/" + config + "/windows";
            if (path.endsWith("/data" + suffix, Qt::CaseInsensitive)
                && QFileInfo(frontend).absolutePath().endsWith("/bin" + suffix, Qt::CaseInsensitive))
                return path;
        }
        return {};
    }
};

// Only the service's administrator-controlled registration binds an executable.
// The UI profile and files beside a portable executable confer no privileges.
inline Deployment registeredDeployment() {
    const auto read = [](const wchar_t* field, DWORD type) {
        wchar_t value[32768]{};
        DWORD bytes = sizeof(value);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, ServiceKey, field, type | RRF_NOEXPAND, nullptr, value, &bytes)
                != ERROR_SUCCESS || bytes < sizeof(wchar_t) || bytes % sizeof(wchar_t)) return QString{};
        return QString::fromWCharArray(value, bytes / sizeof(wchar_t) - 1);
    };
    const auto image = read(L"ImagePath", RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ);
    if (image.size() < 3 || !image.startsWith('"') || !image.endsWith('"')) return {};
    DWORD legacy{}, bytes = sizeof(legacy);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, ServiceKey, L"MigrateLegacyUserData", RRF_RT_REG_DWORD,
                     nullptr, &legacy, &bytes) != ERROR_SUCCESS || legacy > 1) return {};
    return {read(L"DeploymentKind", RRF_RT_REG_SZ),
            QDir::fromNativeSeparators(read(L"FrontendPath", RRF_RT_REG_SZ)),
            QDir::fromNativeSeparators(image.mid(1, image.size() - 2)), legacy == 1,
            QDir::fromNativeSeparators(read(L"DevelopmentDataPath", RRF_RT_REG_SZ)),
            parseDirectoryId(read(L"FrontendDirectoryId", RRF_RT_REG_SZ).toLatin1())};
}

enum class Decision {
    Unchanged, Install, Start, Update, PendingReboot, InvalidPending, InvalidPackage, InvalidInstallation, NewerInstalled
};
enum class Registration { Missing, Stopped, Running, Invalid };

// 由管理员批准的安装/更新写入服务项。校验目标进程的实际映像，不能信任管道请求自报的摘要。
inline QByteArray registeredFrontend() {
    wchar_t text[65]{};
    DWORD length = sizeof(text);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, ServiceKey, L"FrontendSHA256", RRF_RT_REG_SZ,
                     nullptr, text, &length) != ERROR_SUCCESS || length != sizeof(text)) return {};
    const auto digest = QByteArray::fromHex(QString::fromWCharArray(text, 64).toLatin1());
    return digest.size() == 32 ? digest : QByteArray{};
}

inline QByteArray frontendDigest(const QString& image) {
    // QueryFullProcessImageNameW uses native separators. Preserve dot segments
    // so safeChain can still reject non-canonical and redirected paths.
    const auto path = QDir::fromNativeSeparators(image);
    const QFileInfo info(path);
    if (!AppPaths::safeChain(path) || !info.isFile() || info.isSymLink() || info.isJunction()) return {};
    QFile file(path);
    QCryptographicHash digest(QCryptographicHash::Sha256);
    if (!file.open(QIODevice::ReadOnly) || !digest.addData(&file)
        || file.error() != QFileDevice::NoError) return {};
    return digest.result();
}

// 只在服务进程启动时以及升级锁尚未释放时查询。文件属性不可读时也要等候，
// 防止健康检查回滚后旧服务读到已升级的持久记录。
inline bool awaitingUpdate(const QDir& directory) {
    const auto path = QDir::toNativeSeparators(directory.filePath(QStringLiteral(".update.lock"))).toStdWString();
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return true;
    return GetLastError() != ERROR_FILE_NOT_FOUND;
}

template<std::size_t Count>
inline QByteArray digest(const QDir& directory, const char* const (&files)[Count], bool allowNewFiles = false,
                         QString* failedItem = nullptr) {
    const QFileInfo root(directory.absolutePath());
    if (failedItem) *failedItem = directory.absolutePath();
    if (!directory.exists() || root.isSymLink() || root.isJunction()) return {};
    QCryptographicHash package(QCryptographicHash::Sha256);
    for (const char* name : files) {
        const QFileInfo info(directory.filePath(QString::fromLatin1(name)));
        if (failedItem) *failedItem = info.filePath();
        // 早期版本没有平台插件，切换构建配置时 Qt 文件名也可能变化。
        // 仅安装目录允许补齐这些依赖，服务、代理与登录组件本身必须存在。
        if (allowNewFiles && !info.exists() && !info.isSymLink()
            && !info.fileName().startsWith(QStringLiteral("UltraDesktop"))) {
            package.addData(QByteArray(64, '0'));
            continue;
        }
        if (!info.isFile() || info.isSymLink() || info.isJunction()
            || info.canonicalFilePath().compare(directory.canonicalPath() + "/"
                + QString::fromLatin1(name), Qt::CaseInsensitive) != 0) return {};
        QFile input(info.filePath());
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (!input.open(QIODevice::ReadOnly) || !hash.addData(&input)
            || input.error() != QFileDevice::NoError) return {};
        package.addData(hash.result().toHex().toUpper());
    }
    if (failedItem) failedItem->clear();
    return package.result().toHex();
}

inline Decision decide(const QByteArray& expected, const QByteArray& source, const QByteArray& installed,
                       const QString& appVersion, const QString& runningVersion,
                       Registration state = Registration::Running, bool automatic = true) {
    if (expected.size() != 64 || source != expected) return Decision::InvalidPackage;
    if (state == Registration::Missing) return Decision::Install;
    if (state == Registration::Invalid || installed.size() != 64) return Decision::InvalidInstallation;
    if (QVersionNumber::fromString(runningVersion) > QVersionNumber::fromString(appVersion))
        return Decision::NewerInstalled;
    if (installed != expected || (!runningVersion.isEmpty() && runningVersion != appVersion))
        return Decision::Update;
    if (state == Registration::Stopped || !automatic) return Decision::Start;
    return Decision::Unchanged;
}

} // namespace Unattended::UpdatePolicy
