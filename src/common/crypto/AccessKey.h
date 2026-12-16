#pragma once

#include <openssl/crypto.h>
#include <openssl/evp.h>

#include <QtCore/QByteArray>
#include <QtCore/QString>

#include "common/config/RemoteAccessSettings.h"
#include "common/network/AccessProof.h"

namespace AccessKey {
// 两端使用相同的固定参数。保留独立 Qt 实现作为协议兼容性测试的参照。
[[nodiscard]] inline QByteArray derive(const QString& code, const QByteArray& salt) {
    if (salt.size() != AccessProof::Bytes || !RemoteAccessSettings::validCode(code)) return {};
    auto utf8 = code.toUtf8();
    QByteArray key(AccessProof::Bytes, Qt::Uninitialized);
    const auto ok = PKCS5_PBKDF2_HMAC(utf8.constData(), static_cast<int>(utf8.size()),
        reinterpret_cast<const unsigned char*>(salt.constData()), AccessProof::Bytes,
        AccessProof::Iterations, EVP_sha256(), AccessProof::Bytes, reinterpret_cast<unsigned char*>(key.data()));
    OPENSSL_cleanse(utf8.data(), static_cast<size_t>(utf8.size()));
    if (ok != 1) {
        OPENSSL_cleanse(key.data(), AccessProof::Bytes);
        return {};
    }
    return key;
}
} // namespace AccessKey
