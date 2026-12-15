#pragma once

#include <memory>
#include <utility>

#include <QtCore/QByteArray>
#include <QtCore/QCryptographicHash>
#include <QtCore/QString>

#include <openssl/evp.h>
#include <openssl/hpke.h>

#include "LocalProtocol.h"

namespace Unattended {

// TLS 已验证双方设备身份。每次手动连接仅发出一个临时公钥，禁止跨连接重放。
struct LoginFields {
    wchar_t user[257]{};
    Secret secret;
    bool valid() const {
        return user[0] && wmemchr(user, 0, 257) && !wcspbrk(user, L"\\/@")
            && secret.password[0] && wmemchr(secret.password, 0, 257);
    }
};
static_assert(sizeof(LoginFields) == 1028);

inline QString pairingCode(const QByteArray& device, const QByteArray& server) {
    if (device.size() != 32 || server.size() != 32) return {};
    return QString::fromLatin1(QCryptographicHash::hash(device + server,
        QCryptographicHash::Sha256).toHex().left(16)).toUpper();
}

// 仅拒绝凭据可使已保存的密码失效。链路超时、取消等不确定结果不能改写记录。
enum class LoginOutcome : char { Rejected, Success, Interrupted };
enum class CredentialAction { Ignore, Keep, Save, Forget };

class LoginReceipt {
    QByteArray token;
    QByteArray fingerprint;
    bool saved = false;
    bool requested = false;
public:
    void begin(const QByteArray& challenge, const QByteArray& pin, bool fromStore, bool remember) {
        token = challenge;
        fingerprint = pin;
        saved = fromStore;
        requested = remember;
    }
    void cancel() { token.clear(); fingerprint.clear(); }
    [[nodiscard]] CredentialAction complete(const QByteArray& data, const QByteArray& pin) {
        if (token.size() != 32 || fingerprint.size() != 32 || data.size() != 33
            || data.first(32) != token || pin != fingerprint) return CredentialAction::Ignore;
        const auto result = static_cast<LoginOutcome>(data[32]);
        if (result != LoginOutcome::Success && result != LoginOutcome::Rejected
            && result != LoginOutcome::Interrupted) return CredentialAction::Ignore;
        cancel();
        if (result == LoginOutcome::Success && requested && !saved) return CredentialAction::Save;
        if (result == LoginOutcome::Rejected && saved) return CredentialAction::Forget;
        return CredentialAction::Keep;
    }
};

class LoginEnvelope {
    static constexpr OSSL_HPKE_SUITE Suite{OSSL_HPKE_KEM_ID_X25519,
        OSSL_HPKE_KDF_ID_HKDF_SHA256, OSSL_HPKE_AEAD_ID_AES_GCM_256};
    static constexpr unsigned char Info[] = "UltraDesktop Windows sign-in v1";
    static constexpr int KeySize = 32;
    static constexpr int PayloadSize = sizeof(LoginFields) + 16;
    using Context = std::unique_ptr<OSSL_HPKE_CTX, decltype(&OSSL_HPKE_CTX_free)>;
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{nullptr, EVP_PKEY_free};
    QByteArray handle;
    static const BYTE* bytes(const QByteArray& a) { return reinterpret_cast<const BYTE*>(a.constData()); }
public:
    void clear() { key.reset(); handle.clear(); }
    QByteArray issue() {
        clear();
        EVP_PKEY* priv{};
        BYTE pub[KeySize]{};
        size_t n = sizeof(pub);
        const auto ok = OSSL_HPKE_keygen(Suite, pub, &n, &priv, nullptr, 0, nullptr, nullptr);
        key.reset(priv);
        if (ok != 1 || !key || n != KeySize) { clear(); return {}; }
        handle = QByteArray(reinterpret_cast<char*>(pub), KeySize);
        return handle;
    }
    static QByteArray seal(const QByteArray& challenge, const LoginFields& fields) {
        if (!fields.valid() || challenge.size() != KeySize) return {};
        Context ctx(OSSL_HPKE_CTX_new(OSSL_HPKE_MODE_BASE, Suite, OSSL_HPKE_ROLE_SENDER,
            nullptr, nullptr), OSSL_HPKE_CTX_free);
        QByteArray result(KeySize + PayloadSize, Qt::Uninitialized);
        auto* dest = reinterpret_cast<BYTE*>(result.data());
        size_t n = KeySize, length = PayloadSize;
        if (!ctx || OSSL_HPKE_encap(ctx.get(), dest, &n, bytes(challenge), KeySize, Info, sizeof(Info)) != 1
            || n != KeySize || OSSL_HPKE_seal(ctx.get(), dest + n, &length, bytes(challenge), KeySize,
            reinterpret_cast<const BYTE*>(&fields), sizeof(fields)) != 1 || length != PayloadSize) return {};
        return result;
    }
    bool openOnce(const QByteArray& data, LoginFields& fields) {
        auto priv = std::move(key);
        auto pub = std::exchange(handle, QByteArray{});
        if (!priv || pub.size() != KeySize || data.size() != KeySize + PayloadSize) return false;
        Context ctx(OSSL_HPKE_CTX_new(OSSL_HPKE_MODE_BASE, Suite, OSSL_HPKE_ROLE_RECEIVER,
            nullptr, nullptr), OSSL_HPKE_CTX_free);
        LoginFields temp;
        size_t n = sizeof(temp);
        if (!ctx || OSSL_HPKE_decap(ctx.get(), bytes(data), KeySize, priv.get(), Info, sizeof(Info)) != 1
            || OSSL_HPKE_open(ctx.get(), reinterpret_cast<BYTE*>(&temp), &n, bytes(pub), KeySize,
                              bytes(data) + KeySize, PayloadSize) != 1 || n != sizeof(temp)
            || !temp.valid()) return false;
        fields = temp;
        return true;
    }
};
}
