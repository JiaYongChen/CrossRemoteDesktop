#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QString>

/**
 * @brief 密码加解密工具类
 *
 * 识别码按用途及目标隔离。Windows 使用当前用户 DPAPI，其他平台使用带认证的 AES-GCM。
 */
class PasswordCrypto {
public:
    static QString seal(const QByteArray& purpose, const QString& plainText);
    static QString unseal(const QByteArray& purpose, const QString& cipherText);

    // 仅用于迁移兼容旧版本基于用户名的 AES-CBC 密文。
    static QString encrypt(const QString& username, const QString& plainText);
    static QString decrypt(const QString& username, const QString& cipherText);

private:
    static QByteArray deriveKey(const QString& username);
    static QByteArray generateIV();
};
