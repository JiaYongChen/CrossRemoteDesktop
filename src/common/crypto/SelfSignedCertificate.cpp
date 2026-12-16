#include "SelfSignedCertificate.h"

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <QtCore/QByteArray>
#include <QtCore/QList>
#include <QtCore/QSet>
#include <QtCore/QString>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QHostInfo>
#include <QtNetwork/QNetworkInterface>

#include "common/logging/LoggingCategories.h"

bool generateSelfSignedCertificate(QSslCertificate& certificate, QSslKey& privateKey) {
    // 使用OpenSSL 3.0+ EVP API生成RSA-2048自签名证书
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    if ( !ctx ) return false;

    if ( EVP_PKEY_keygen_init(ctx) <= 0 ) {
        EVP_PKEY_CTX_free(ctx);
        return false;
    }
    if ( EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) <= 0 ) {
        EVP_PKEY_CTX_free(ctx);
        return false;
    }

    EVP_PKEY* pkey = nullptr;
    if ( EVP_PKEY_keygen(ctx, &pkey) <= 0 ) {
        EVP_PKEY_CTX_free(ctx);
        return false;
    }
    EVP_PKEY_CTX_free(ctx);

    // 创建X509证书
    X509* x509 = X509_new();
    if ( !x509 ) {
        EVP_PKEY_free(pkey);
        return false;
    }

    ASN1_INTEGER_set(X509_get_serialNumber(x509), 1);
    X509_gmtime_adj(X509_get_notBefore(x509), 0);
    X509_gmtime_adj(X509_get_notAfter(x509), 365 * 24 * 3600); // 1年有效期

    X509_set_pubkey(x509, pkey);

    X509_NAME* name = X509_get_subject_name(x509);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
        reinterpret_cast<const unsigned char*>("CrossRemoteDesktop"), -1, -1, 0);
    X509_set_issuer_name(x509, name);

    // ── Subject Alternative Name（SAN）──
    // Qt 的 TLS 客户端在 client 模式握手中无条件做主机名校验（Qt 6.9 不受 VerifyNone
    // 影响且无关闭开关）：证书必须含可匹配的 SAN 才能从根源消除 HostNameMismatch。
    // TOFU 身份仍是指纹——SAN 只用于消除校验噪声，不参与信任决策。
    // 构造失败一律中止生成：无 SAN 的证书没有用途，若落盘还会触发每次启动重生成循环。
    {
        bool sanOk = true;
        GENERAL_NAMES* altNames = GENERAL_NAMES_new();
        if ( !altNames ) {
            sanOk = false;
        }
        if ( sanOk ) {
            // 策略：分配/编码失败 → 中止生成（sanOk=false）；个别地址文本不可解析 → 跳过（尽力项）
            const auto addDnsName = [&altNames, &sanOk](const QString& dnsName) {
                if ( !sanOk ) {
                    return;
                }
                const QByteArray utf8 = dnsName.toUtf8();
                if ( utf8.isEmpty() ) {
                    return;
                }
                GENERAL_NAME* entry = GENERAL_NAME_new();
                ASN1_IA5STRING* ia5 = ASN1_IA5STRING_new();
                if ( !entry || !ia5
                     || ASN1_STRING_set(ia5, utf8.constData(), utf8.size()) != 1 ) {
                    ASN1_STRING_free(ia5);
                    GENERAL_NAME_free(entry);
                    sanOk = false;
                    return;
                }
                entry->type = GEN_DNS;
                entry->d.dNSName = ia5;   // entry 接管 ia5 的所有权
                if ( sk_GENERAL_NAME_push(altNames, entry) <= 0 ) {
                    GENERAL_NAME_free(entry);
                    sanOk = false;
                }
            };
            const auto addIpAddress = [&altNames, &sanOk](const QHostAddress& addr) {
                if ( !sanOk ) {
                    return;
                }
                const QByteArray text = addr.toString().toUtf8();
                ASN1_OCTET_STRING* ip = a2i_IPADDRESS(text.constData());
                if ( !ip ) {
                    // 文本不可解析（如带作用域后缀的地址）：跳过该尽力项，不中止整体构造
                    qCDebug(lcServer) << "SAN: skip unparseable address:" << text;
                    return;
                }
                GENERAL_NAME* entry = GENERAL_NAME_new();
                if ( !entry ) {
                    ASN1_OCTET_STRING_free(ip);
                    sanOk = false;
                    return;
                }
                entry->type = GEN_IPADD;
                entry->d.iPAddress = ip;   // entry 接管 ip 的所有权
                if ( sk_GENERAL_NAME_push(altNames, entry) <= 0 ) {
                    GENERAL_NAME_free(entry);
                    sanOk = false;
                }
            };

            // DNS：localhost + 本机名（覆盖按名字连接）
            addDnsName(QStringLiteral("localhost"));
            addDnsName(QHostInfo::localHostName());

            // IP：环回 + 生成时的全部本机地址（覆盖按 IP 连接；IP 变化后回退为忽略预期错误）。
            // 排除 link-local：IPv6 link-local 文本带 %scope 后缀无法进入 SAN，IPv4 169.254/16 亦少有用
            QList<QHostAddress> ips;
            ips << QHostAddress(QHostAddress::LocalHost) << QHostAddress(QHostAddress::LocalHostIPv6);
            const QList<QHostAddress> allAddresses = QNetworkInterface::allAddresses();
            for ( const QHostAddress& addr : allAddresses ) {
                if ( addr.isNull() || addr.isMulticast() || addr.isLinkLocal() ) {
                    continue;
                }
                ips << addr;
            }
            QSet<QString> seen;
            for ( const QHostAddress& addr : ips ) {
                const QString text = addr.toString();
                if ( seen.contains(text) ) {
                    continue;
                }
                seen.insert(text);
                addIpAddress(addr);
            }

            X509_EXTENSION* ext = sanOk ? X509V3_EXT_i2d(NID_subject_alt_name, 0, altNames) : nullptr;
            GENERAL_NAMES_free(altNames);
            if ( !sanOk || !ext || X509_add_ext(x509, ext, -1) != 1 ) {
                X509_EXTENSION_free(ext);
                X509_free(x509);
                EVP_PKEY_free(pkey);
                qCCritical(lcServer) << "Failed to build SAN extension for TLS certificate, aborting generation";
                return false;
            }
            X509_EXTENSION_free(ext);
        } else {
            X509_free(x509);
            EVP_PKEY_free(pkey);
            qCCritical(lcServer) << "Failed to allocate SAN container, aborting certificate generation";
            return false;
        }
    }

    X509_sign(x509, pkey, EVP_sha256());

    // 导出证书为PEM
    BIO* certBio = BIO_new(BIO_s_mem());
    PEM_write_bio_X509(certBio, x509);
    char* certData = nullptr;
    long certLen = BIO_get_mem_data(certBio, &certData);
    QByteArray certPem(certData, static_cast<int>(certLen));
    BIO_free(certBio);

    // 导出私钥为PEM
    BIO* keyBio = BIO_new(BIO_s_mem());
    PEM_write_bio_PrivateKey(keyBio, pkey, nullptr, nullptr, 0, nullptr, nullptr);
    char* keyData = nullptr;
    long keyLen = BIO_get_mem_data(keyBio, &keyData);
    QByteArray keyPem(keyData, static_cast<int>(keyLen));
    BIO_free(keyBio);

    X509_free(x509);
    EVP_PKEY_free(pkey);

    // 转换为Qt类型
    certificate = QSslCertificate(certPem, QSsl::Pem);
    privateKey = QSslKey(keyPem, QSsl::Rsa, QSsl::Pem);

    if ( certificate.isNull() || privateKey.isNull() ) {
        qCCritical(lcServer) << "Failed to parse generated certificate or key";
        return false;
    }

    return true;
}
