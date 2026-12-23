#pragma once

#include <memory>

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QScopeGuard>
#include <QtCore/QStringList>
#include <QtCore/QTemporaryFile>
#include <QtNetwork/QSslCertificate>
#include <QtNetwork/QSslKey>

#include <windows.h>
#include <aclapi.h>

#include "DeviceIdentity.h"
#include "common/config/AppPaths.h"

namespace Unattended::ServiceIdentity {

enum class State {
    Ready, Missing, Required, Conflict, SourceMissing,
    SourceAccess, SourceInvalid, TargetAccess, TargetInvalid, PublishFailed
};

inline QString directory(const QString& programData, bool development)
{
    if (programData.isEmpty() || !QDir::isAbsolutePath(programData)) return {};
    return QDir(programData).filePath(development ? QStringLiteral("UltraDesktop-Development-Service")
                                                  : QStringLiteral("UltraDesktop-Service"));
}

// Every machine store, including old migration sources, must still belong
// to the system or administrators. Windows enforces actual read/write access.
[[nodiscard]] inline bool isServiceOwner(PSID owner)
{
    return owner && IsValidSid(owner) && (IsWellKnownSid(owner, WinLocalSystemSid)
        || IsWellKnownSid(owner, WinBuiltinAdministratorsSid));
}

struct CloseItem {
    void operator()(HANDLE item) const noexcept { CloseHandle(item); }
};
using Item = std::unique_ptr<void, CloseItem>;

// Keep the checked directory fixed while selecting the identity. For files
// deny concurrent writes and renames until the DPAPI envelope has been read.
[[nodiscard]] inline Item pinItem(const QString& path, bool folder)
{
    if (!AppPaths::safeChain(path)) return {};
    const auto native = QDir::toNativeSeparators(path).toStdWString();
    const auto raw = CreateFileW(native.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL
        | (folder ? FILE_LIST_DIRECTORY : FILE_READ_DATA), FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (raw == INVALID_HANDLE_VALUE) return {};
    Item item(raw);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(raw, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        || folder != bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        || (!folder && info.nNumberOfLinks != 1)) return {};
    PSID owner{};
    PSECURITY_DESCRIPTOR descriptor{};
    if (GetSecurityInfo(raw, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
            &owner, nullptr, nullptr, nullptr, &descriptor) != ERROR_SUCCESS) return {};
    const auto release = qScopeGuard([descriptor] { LocalFree(descriptor); });
    if (!isServiceOwner(owner)) return {};
    return item;
}

// Publish the DPAPI envelope without replacing another install's identity.
inline bool publish(const QString& file, const QSslCertificate& certificate, const QSslKey& key)
{
    QTemporaryFile staged(file + ".XXXXXX");
    const auto bytes = protectIdentity(certificate, key);
    if (bytes.isEmpty() || !staged.open() || staged.write(bytes) != bytes.size() || !staged.flush()) return false;
    staged.close();
    if (!staged.rename(file)) return false;
    staged.setAutoRemove(false);
    return true;
}

// Only approved paths are supplied. Two DPAPI envelopes for the same key
// can differ, so compare their decrypted objects, never log their contents.
template<class PinFile>
inline State restore(const QString& target, const QStringList& sources, bool required,
                     QSslCertificate& certificate, QSslKey& key, PinFile pinFile)
{
    certificate.clear();
    key.clear();
    bool present = false;
    for (const auto& path : QStringList{target} + sources) {
        const bool current = path == target;
        const auto accessError = current ? State::TargetAccess : State::SourceAccess;
        if (!AppPaths::safeChain(path)) return accessError;
        if (!QFileInfo::exists(path)) {
            if (current) continue;
            return State::SourceMissing;
        }
        if (current) present = true;
        const auto item = pinFile(path);
        if (!item) return accessError;
        QSslCertificate candidate;
        QSslKey secret;
        if (!loadIdentity(candidate, secret, path))
            return current ? State::TargetInvalid : State::SourceInvalid;
        if (!certificate.isNull() && (candidate != certificate || secret != key))
            return State::Conflict;
        certificate = candidate;
        key = secret;
    }
    if (certificate.isNull()) return required ? State::Required : State::Missing;
    if (present) return State::Ready;
    if (!publish(target, certificate, key)) return State::PublishFailed;
    const auto item = pinFile(target);
    QSslCertificate copy;
    QSslKey secret;
    return item && loadIdentity(copy, secret, target) && copy == certificate && secret == key
        ? State::Ready : State::PublishFailed;
}

} // namespace Unattended::ServiceIdentity
