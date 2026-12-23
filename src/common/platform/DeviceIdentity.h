#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QSaveFile>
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
    // The elevated service must supply its verified machine path explicitly.
    return {};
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

inline QByteArray protectIdentity(const QSslCertificate& certificate, const QSslKey& key) {
    if (certificate.isNull() || key.isNull()) return {};
    auto pem = certificate.toPem() + key.toPem();
    DATA_BLOB clear{static_cast<DWORD>(pem.size()), reinterpret_cast<BYTE*>(pem.data())}, encrypted{};
    const bool ok = CryptProtectData(&clear, L"UltraDesktop identity", nullptr, nullptr, nullptr,
                                     CRYPTPROTECT_UI_FORBIDDEN, &encrypted) != FALSE;
    SecureZeroMemory(pem.data(), pem.size());
    if (!ok) return {};
    const QByteArray bytes(reinterpret_cast<char*>(encrypted.pbData), encrypted.cbData);
    LocalFree(encrypted.pbData);
    return bytes;
}

inline bool saveIdentity(const QSslCertificate& certificate, const QSslKey& key,
                         const QString& path = identityPath()) {
    if (path.isEmpty() || AppPaths::linked(path)) return false;
    const auto bytes = protectIdentity(certificate, key);
    if (bytes.isEmpty() || !QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QSaveFile out(path);
    return out.open(QIODevice::WriteOnly) && out.write(bytes) == bytes.size() && out.commit();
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

}
