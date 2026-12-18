#pragma once

#include <cstddef>

#include <windows.h>

#include <QtCore/QByteArray>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QString>
#include <QtCore/QVersionNumber>

namespace Unattended::UpdatePolicy {

enum class Decision {
    Unchanged, Install, Start, Update, PendingReboot, InvalidPending, InvalidPackage, InvalidInstallation, NewerInstalled
};
enum class Registration { Missing, Stopped, Running, Invalid };

// 由管理员批准的安装/更新写入服务项。校验目标进程的实际映像，不能信任管道请求自报的摘要。
inline QByteArray registeredFrontend() {
    constexpr auto serviceKey = LR"(SYSTEM\CurrentControlSet\Services\UltraDesktopService)";
    wchar_t text[65]{};
    DWORD length = sizeof(text);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, serviceKey, L"FrontendSHA256", RRF_RT_REG_SZ,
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
