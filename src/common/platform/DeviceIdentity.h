#pragma once

#include <utility>

#include <QtCore/QByteArray>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QLockFile>
#include <QtCore/QRegularExpression>
#include <QtCore/QSaveFile>
#include <QtCore/QStringList>
#include <QtNetwork/QSslCertificate>
#include <QtNetwork/QSslKey>

#ifdef _MSC_VER
#pragma comment(lib, "crypt32.lib")
#endif
#include <windows.h>
#include <wincrypt.h>

#include "common/config/AppPaths.h"
#include "common/config/LocalAccessCode.h"

namespace Unattended {
#ifdef UD_TEST_IDENTITY
QString identityPath();
#else
inline QString identityPath() {
#ifdef UD_SERVICE_PROCESS
    return QDir(AppPaths::profileDirectory(QCoreApplication::applicationDirPath(), {}, true, false))
        .filePath(QStringLiteral("identity.bin"));
#else
    return AppPaths::identityFile();
#endif
}
#endif

inline QString pinFile(const QString& host, quint16 port) {
    const auto name = (host.trimmed().toLower() + ":" + QString::number(port)).toUtf8();
    const auto identity = identityPath();
    if (identity.isEmpty()) return {};
    return QFileInfo(identity).absolutePath() + "/"
        + QString::fromLatin1(QCryptographicHash::hash(name, QCryptographicHash::Sha256).toHex()) + ".pin";
}

inline QByteArray serverPin(const QString& host, quint16 port) {
    QFile file(pinFile(host, port));
    if (file.fileName().isEmpty() || AppPaths::linked(file.fileName())) return QByteArray("invalid");
    if (!file.exists()) return {};
    if (!file.open(QIODevice::ReadOnly) || file.size() != 32) return QByteArray("invalid");
    const auto bytes = file.readAll();
    return bytes.size() == 32 ? bytes : QByteArray("invalid");
}

inline bool saveIdentity(const QSslCertificate& certificate, const QSslKey& key,
                         const QString& path = identityPath()) {
    if (certificate.isNull() || key.isNull() || path.isEmpty() || AppPaths::linked(path)) return false;
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    auto pem = certificate.toPem() + key.toPem();
    DATA_BLOB clear{static_cast<DWORD>(pem.size()), reinterpret_cast<BYTE*>(pem.data())}, encrypted{};
    const bool ok = CryptProtectData(&clear, L"UltraDesktop identity", nullptr, nullptr, nullptr,
                                     CRYPTPROTECT_UI_FORBIDDEN, &encrypted) != FALSE;
    SecureZeroMemory(pem.data(), pem.size());
    if (!ok) return false;
    QSaveFile out(path);
    const bool written = out.open(QIODevice::WriteOnly)
        && out.write(reinterpret_cast<char*>(encrypted.pbData), encrypted.cbData) == encrypted.cbData
        && out.commit();
    LocalFree(encrypted.pbData);
    return written;
}

inline bool loadIdentity(QSslCertificate& certificate, QSslKey& key,
                         const QString& path = identityPath()) {
    certificate.clear();
    key.clear();
    if (path.isEmpty() || AppPaths::linked(path)) return false;
    QFile source(path);
    if (!source.open(QIODevice::ReadOnly) || source.size() > 32768) return false;
    auto data = source.readAll();
    DATA_BLOB encrypted{static_cast<DWORD>(data.size()), reinterpret_cast<BYTE*>(data.data())}, clear{};
    if (!CryptUnprotectData(&encrypted, nullptr, nullptr, nullptr, nullptr,
                            CRYPTPROTECT_UI_FORBIDDEN, &clear)) return false;
    const auto pem = QByteArray::fromRawData(reinterpret_cast<char*>(clear.pbData), clear.cbData);
    const auto start = pem.indexOf("-----BEGIN ", pem.indexOf("-----END CERTIFICATE-----") + 1);
    if (start > 0) {
        certificate = QSslCertificate(QByteArray(pem.constData(), start));
        auto privatePem = QByteArray(pem.constData() + start, pem.size() - start);
        key = QSslKey(privatePem, QSsl::Rsa);
        SecureZeroMemory(privatePem.data(), privatePem.size());
    }
    SecureZeroMemory(clear.pbData, clear.cbData);
    LocalFree(clear.pbData);
    return !certificate.isNull() && !key.isNull();
}

// Called only for a verified upgrade. The old files remain in place. Do not
// copy configuration, service grants or data belonging to a different SID.
inline bool migrateUserData(const QString& legacy, const QString& destination)
{
    if (legacy.isEmpty() || destination.isEmpty() || AppPaths::linked(destination)) return false;
    const QDir source(legacy), target(destination);
    const auto done = target.filePath("user-migration.done");
    if (QFileInfo::exists(done)) return !AppPaths::linked(done) && QFileInfo(done).isFile();
    QLockFile lock(done + ".lock");
    if (!lock.tryLock(2000) || AppPaths::linked(legacy)) return false;
    if (QFileInfo::exists(done)) return !AppPaths::linked(done) && QFileInfo(done).isFile();
    const auto write = [](const QString& path, const QByteArray& bytes) {
        QSaveFile out(path);
        return out.open(QIODevice::WriteOnly) && out.write(bytes) == bytes.size() && out.commit();
    };
    const auto identity = QStringLiteral("identity.bin");
    const auto code = QStringLiteral("access-code.bin");
    QStringList names{identity, code};
    const QRegularExpression pin(QStringLiteral("^[a-f0-9]{64}\\.pin$"));
    for (const auto& name : source.entryList({"*.pin"}, QDir::Files)) {
        if (pin.match(name).hasMatch()) names << name;
    }
    for (const auto& name : std::as_const(names)) {
        const auto from = source.filePath(name);
        const auto to = target.filePath(name);
        if (AppPaths::linked(from) || AppPaths::linked(to)) return false;
        if (!QFileInfo::exists(from) || QFileInfo::exists(to)) continue;
        QFile input(from);
        if (!input.open(QIODevice::ReadOnly) || input.size() > 32768) return false;
        const auto bytes = input.read(32769);
        if (bytes.size() != input.size() || input.error() != QFileDevice::NoError) return false;
        if (name == identity) {
            QSslCertificate certificate;
            QSslKey key;
            if (!loadIdentity(certificate, key, from)) return false;
        } else if (name == code) {
            if (LocalAccessCode::readRecord({}, from).state != LocalAccessCode::State::Available) return false;
        } else if (bytes.size() != 32) return false;
        if (!write(to, bytes)) return false;
    }
    return write(done, QByteArrayLiteral("1\n"));
}
}
