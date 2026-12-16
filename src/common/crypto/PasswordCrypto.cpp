#include "PasswordCrypto.h"

#include <cerrno>
#include <memory>

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QStandardPaths>

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include "common/config/SecurityConstants.h"

#ifdef Q_OS_WIN
#include <windows.h>
#include <wincrypt.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

constexpr unsigned char FIXED_SALT[32] = {
    0x7a, 0x3b, 0x91, 0xd4, 0x2e, 0x88, 0x5f, 0x13,
    0xc6, 0xaa, 0x4d, 0x71, 0x0f, 0xbe, 0x52, 0x39,
    0x68, 0x1c, 0xfd, 0x97, 0x24, 0x85, 0xeb, 0x46,
    0x30, 0x9a, 0x57, 0xdc, 0x81, 0x6e, 0xa3, 0x05
};

const QByteArray& saltBytes() {
    static const QByteArray s(reinterpret_cast<const char*>(FIXED_SALT), 32);
    return s;
}

#ifdef Q_OS_WIN
QByteArray protect(bool encrypt, QByteArray input, QByteArray purpose) {
    DATA_BLOB data{static_cast<DWORD>(input.size()), reinterpret_cast<BYTE*>(input.data())};
    DATA_BLOB entropy{static_cast<DWORD>(purpose.size()), reinterpret_cast<BYTE*>(purpose.data())};
    DATA_BLOB output{};
    const BOOL ok = encrypt
        ? CryptProtectData(&data, L"UltraDesktop", &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output)
        : CryptUnprotectData(&data, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output);
    if (encrypt) SecureZeroMemory(data.pbData, data.cbData);
    if (!ok) return {};
    const QByteArray bytes(reinterpret_cast<const char*>(output.pbData), output.cbData);
    SecureZeroMemory(output.pbData, output.cbData);
    LocalFree(output.pbData);
    return bytes;
}
#else
// 配置可随程序目录复制。密钥单独保存在本机用户数据目录，丢失、权限过宽或损坏时拒绝解密。
QByteArray userKey(bool create) {
    const auto base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (base.isEmpty()) return {};
    const auto dir = base + QStringLiteral("/UltraDesktop");
    if (create && !QDir().mkpath(dir)) return {};
    const auto path = QFile::encodeName(dir + QStringLiteral("/access-key.bin"));
    constexpr int keySize = 32;
    int fd = ::open(path.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0 && create && errno == ENOENT) {
        QByteArray bytes(keySize, Qt::Uninitialized);
        if (RAND_priv_bytes(reinterpret_cast<unsigned char*>(bytes.data()), keySize) != 1) return {};
        fd = ::open(path.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            const auto written = ::write(fd, bytes.constData(), keySize);
            const bool ok = written == keySize && ::fsync(fd) == 0;
            ::close(fd);
            if (!ok) return {};
            return bytes;
        }
        if (errno != EEXIST) return {};
        fd = ::open(path.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    }
    if (fd < 0) return {};
    struct stat st{};
    QByteArray bytes(keySize, Qt::Uninitialized);
    const bool ok = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == ::geteuid()
        && (st.st_mode & 0077) == 0 && st.st_size == keySize
        && ::read(fd, bytes.data(), keySize) == keySize;
    ::close(fd);
    return ok ? bytes : QByteArray{};
}

QByteArray protect(bool encrypt, QByteArray input, const QByteArray& purpose) {
    constexpr int nonceSize = 12, tagSize = 16;
    if (!encrypt && input.size() <= nonceSize + tagSize) return {};
    const auto key = userKey(encrypt);
    if (key.isEmpty()) return {};
    QByteArray nonce = encrypt ? QByteArray(nonceSize, Qt::Uninitialized) : input.left(nonceSize);
    if (encrypt && RAND_bytes(reinterpret_cast<unsigned char*>(nonce.data()), nonceSize) != 1) return {};
    QByteArray tag = encrypt ? QByteArray(tagSize, Qt::Uninitialized) : input.right(tagSize);
    if (!encrypt) input = input.mid(nonceSize, input.size() - nonceSize - tagSize);
    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    QByteArray output(input.size() + EVP_MAX_BLOCK_LENGTH, Qt::Uninitialized);
    auto* bytes = reinterpret_cast<unsigned char*>(output.data());
    int size = 0, tail = 0;
    if (!ctx || EVP_CipherInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr,
            reinterpret_cast<const unsigned char*>(key.constData()),
            reinterpret_cast<const unsigned char*>(nonce.constData()), encrypt) != 1
        || EVP_CipherUpdate(ctx.get(), nullptr, &size,
            reinterpret_cast<const unsigned char*>(purpose.constData()), static_cast<int>(purpose.size())) != 1
        || EVP_CipherUpdate(ctx.get(), bytes, &size,
            reinterpret_cast<const unsigned char*>(input.constData()), static_cast<int>(input.size())) != 1
        || (!encrypt && EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, tagSize, tag.data()) != 1)
        || EVP_CipherFinal_ex(ctx.get(), bytes + size, &tail) != 1
        || (encrypt && EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, tagSize, tag.data()) != 1))
        return {};
    output.resize(size + tail);
    return encrypt ? nonce + output + tag : output;
}
#endif

} // anonymous namespace

QString PasswordCrypto::seal(const QByteArray& purpose, const QString& plainText)
{
    if (purpose.isEmpty() || plainText.isEmpty() || !plainText.isValidUtf16()) return {};
    return QString::fromLatin1(protect(true, plainText.toUtf8(), purpose).toBase64());
}

QString PasswordCrypto::unseal(const QByteArray& purpose, const QString& cipherText)
{
    if (purpose.isEmpty() || cipherText.isEmpty() || cipherText.size() > 16384) return {};
    const auto raw = QByteArray::fromBase64(cipherText.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    if (raw.isEmpty() || QString::fromLatin1(raw.toBase64()) != cipherText) return {};
    const auto plain = protect(false, raw, purpose);
    return plain.isValidUtf8() ? QString::fromUtf8(plain) : QString{};
}

QByteArray PasswordCrypto::deriveKey(const QString& username)
{
    const QByteArray input = (username.isEmpty()
                              ? QByteArray(SecurityConstants::DefaultCryptoUsername)
                              : username.toUtf8()) + saltBytes();

    QByteArray hash(SHA256_DIGEST_LENGTH, '\0');
    SHA256(reinterpret_cast<const unsigned char*>(input.constData()),
           static_cast<size_t>(input.size()),
           reinterpret_cast<unsigned char*>(hash.data()));
    return hash;
}

QByteArray PasswordCrypto::generateIV()
{
    QByteArray iv(SecurityConstants::IvSize, '\0');
    if (RAND_bytes(reinterpret_cast<unsigned char*>(iv.data()), SecurityConstants::IvSize) != 1) {
        return {};
    }
    return iv;
}

QString PasswordCrypto::encrypt(const QString& username, const QString& plainText)
{
    if (plainText.isEmpty()) {
        return {};
    }

    const QByteArray key = deriveKey(username);
    const QByteArray iv = generateIV();
    if (iv.isEmpty()) {
        return {};
    }

    const QByteArray plainBytes = plainText.toUtf8();

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) {
        return {};
    }

    struct CtxGuard { EVP_CIPHER_CTX* c; ~CtxGuard() { if (c) EVP_CIPHER_CTX_free(c); } } guard{ctx};

    if (EVP_EncryptInit_ex(ctx, EVP_aes_256_cbc(), nullptr,
                           reinterpret_cast<const unsigned char*>(key.constData()),
                           reinterpret_cast<const unsigned char*>(iv.constData())) != 1) {
        return {};
    }

    QByteArray cipherBytes(plainBytes.size() + EVP_CIPHER_CTX_block_size(ctx), '\0');
    int outLen = 0;

    if (EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char*>(cipherBytes.data()), &outLen,
                          reinterpret_cast<const unsigned char*>(plainBytes.constData()),
                          plainBytes.size()) != 1) {
        return {};
    }

    int finalLen = 0;
    if (EVP_EncryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(cipherBytes.data()) + outLen, &finalLen) != 1) {
        return {};
    }

    cipherBytes.resize(outLen + finalLen);

    const QByteArray combined = iv + cipherBytes;
    return QString::fromLatin1(combined.toBase64());
}

QString PasswordCrypto::decrypt(const QString& username, const QString& cipherText)
{
    if (cipherText.isEmpty()) {
        return {};
    }

    const QByteArray key = deriveKey(username);
    const QByteArray combined = QByteArray::fromBase64(cipherText.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);

    if (combined.size() <= SecurityConstants::IvSize || QString::fromLatin1(combined.toBase64()) != cipherText) {
        return {};
    }

    const QByteArray iv = combined.left(SecurityConstants::IvSize);
    const QByteArray encrypted = combined.mid(SecurityConstants::IvSize);

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) {
        return {};
    }

    struct CtxGuard { EVP_CIPHER_CTX* c; ~CtxGuard() { if (c) EVP_CIPHER_CTX_free(c); } } guard{ctx};

    if (EVP_DecryptInit_ex(ctx, EVP_aes_256_cbc(), nullptr,
                           reinterpret_cast<const unsigned char*>(key.constData()),
                           reinterpret_cast<const unsigned char*>(iv.constData())) != 1) {
        return {};
    }

    QByteArray plainBytes(encrypted.size(), '\0');
    int outLen = 0;

    if (EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(plainBytes.data()), &outLen,
                          reinterpret_cast<const unsigned char*>(encrypted.constData()),
                          encrypted.size()) != 1) {
        return {};
    }

    int finalLen = 0;
    if (EVP_DecryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(plainBytes.data()) + outLen, &finalLen) != 1) {
        return {};
    }

    plainBytes.resize(outLen + finalLen);
    return plainBytes.isValidUtf8() ? QString::fromUtf8(plainBytes) : QString{};
}
