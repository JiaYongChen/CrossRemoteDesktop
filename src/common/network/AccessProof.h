#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QCryptographicHash>
#include <QtCore/QMessageAuthenticationCode>

namespace AccessProof {
inline constexpr int Bytes = 32;
inline constexpr int Iterations = 100000;

// 双向证明使用不同的标签，绑定本次随机盐派生的密钥和实际 TLS 服务端证书。
inline QByteArray make(const QByteArray& key, const QByteArray& certificateDigest, const QByteArray& label) {
    if (key.size() != Bytes || certificateDigest.size() != Bytes) return {};
    return QMessageAuthenticationCode::hash(label + certificateDigest, key, QCryptographicHash::Sha256);
}
inline QByteArray client(const QByteArray& key, const QByteArray& digest) {
    return make(key, digest, QByteArrayLiteral("UltraDesktop v5 client"));
}
inline QByteArray server(const QByteArray& key, const QByteArray& digest) {
    return make(key, digest, QByteArrayLiteral("UltraDesktop v5 server"));
}
} // namespace AccessProof
