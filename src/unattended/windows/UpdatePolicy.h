#pragma once

#include <cstddef>
#include <string>

#include <windows.h>

#include <QtCore/QByteArray>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QString>
#include <QtCore/QVersionNumber>

namespace Unattended::UpdatePolicy {

inline constexpr auto ServiceKey = LR"(SYSTEM\CurrentControlSet\Services\UltraDesktopService)";

struct Deployment {
    QString kind;
    QString frontend;
    QString service;
    bool migrateLegacy = false;

    [[nodiscard]] bool development() const { return kind == QStringLiteral("Development"); }
    [[nodiscard]] bool valid() const {
        if ((!development() && kind != QStringLiteral("Installed")) || (development() && migrateLegacy))
            return false;
        const auto validFile = [](const QString& path, const QString& name) {
            return path.size() > 3 && path[0].isLetter() && path.mid(1, 2) == ":/"
                && !path.contains(QChar::Null) && path.indexOf(':', 2) < 0
                && QDir::cleanPath(path) == path
                && QFileInfo(path).fileName().compare(name, Qt::CaseInsensitive) == 0;
        };
        return validFile(frontend, QStringLiteral("UltraDesktop.exe"))
            && validFile(service, QStringLiteral("UltraDesktopService.exe"))
            && (development() || QFileInfo(frontend).absolutePath().compare(
                QFileInfo(service).absolutePath(), Qt::CaseInsensitive) == 0);
    }

    [[nodiscard]] bool matchesFrontend(const QString& path) const {
        return valid() && frontend.compare(QDir::fromNativeSeparators(path), Qt::CaseInsensitive) == 0;
    }
    [[nodiscard]] QString userData(const std::wstring& sid) const {
        if (!valid() || sid.empty()) return {};
        const auto base = QFileInfo(frontend).absolutePath() + QStringLiteral("/Data");
        return development() ? base : base + QStringLiteral("/users/") + QString::fromStdWString(sid);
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
            QDir::fromNativeSeparators(image.mid(1, image.size() - 2)), legacy == 1};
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

inline QByteArray frontendDigest(const QString& path) {
    const QFileInfo info(path);
    if (!info.isFile() || info.isSymLink() || info.isJunction()) return {};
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
