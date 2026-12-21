#include "server/service/TcpServer.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtNetwork/QHostAddress>

#include "common/config/RuntimeProfile.h"
#include "common/config/SettingsManager.h"
#include "common/crypto/PasswordCrypto.h"
#include "common/crypto/SelfSignedCertificate.h"
#include "common/error/RdError.h"
#include "common/logging/LoggingCategories.h"

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

namespace {
const QByteArray TemporaryKeyPurpose = QByteArrayLiteral("UltraDesktop/temporary-tls-key/v1");
}

TcpServer::TcpServer(QObject* parent, SettingsManager* settings)
    : QTcpServer(parent)
    , m_isRunning(false)
    , m_serverPort(0)
    , m_serverAddress(QHostAddress::Any)
    , m_settings(settings) {
    // 基础服务器初始化
}

TcpServer::~TcpServer() {
    qCDebug(lcServer) << "TcpServer destructor called";

    // 析构时使用同步停止，确保资源完全释放
    if ( m_isRunning ) {
        stopServer(true); // 同步停止
    }

    qCDebug(lcServer) << "TcpServer destructor completed";
}

bool TcpServer::startServer(quint16 port, const QHostAddress& address) {
    qCInfo(lcServer) << "TcpServer::startServer() called with port:" << port << "address:" << address.toString();

    if ( m_isRunning ) {
        qCDebug(lcServer) << "Server already running, returning false";
        return false;
    }

    // 获取/生成自签名TLS证书：优先加载持久化证书，缺失或损坏才重新生成并落盘
    if ( m_sslCertificate.isNull() || m_sslPrivateKey.isNull() ) {
        bool ready = false;
        if ( m_settings ) {
            ready = loadPersistedCertificate();
            if ( ready ) {
                qCInfo(lcServer) << "TLS certificate loaded from persistent storage";
            }
        }
        if ( !ready ) {
            if ( !generateSelfSignedCertificate() ) {
                qCCritical(lcServer) << "Failed to generate TLS certificate";
                emit errorOccurred(RdError(ErrorCode::NetworkTlsError, "Failed to generate TLS certificate", "TcpServer"));
                return false;
            }
            qCDebug(lcServer) << "TLS self-signed certificate generated successfully";
            if ( m_settings ) {
                persistCertificate();
            }
        }
    }

    m_serverAddress = address;

    if ( !listen(address, port) ) {
        qCWarning(lcServer) << "Failed to start server:" << errorString();
        const auto reason = serverError() == QAbstractSocket::AddressInUseError
            ? tr("端口 %1 已被占用，请在通信设置中更换端口。").arg(port)
            : tr("无法监听端口 %1（%2）").arg(port).arg(errorString());
        emit errorOccurred(RdError(ErrorCode::TcpListenerError, reason, "TcpServer"));
        return false;
    }

    // 获取实际监听的端口（当传入端口为0时，系统会自动分配）
    m_serverPort = QTcpServer::serverPort();

    qCInfo(lcServer) << "Server successfully started on port:" << m_serverPort
        << "address:" << serverAddress().toString()
        << "listening:" << isListening()
        << "maxPending:" << maxPendingConnections();
    m_isRunning = true;
    return true;
}

void TcpServer::stopServer() {
    stopServer(false); // 默认异步停止
}

void TcpServer::stopServer(bool synchronous) {
    if ( !m_isRunning ) {
        return;
    }

    qCInfo(lcServer) << "Stopping server, synchronous:" << synchronous;

    auto cleanup = [this]() {
        qCDebug(lcServer) << "Starting server cleanup...";

        // 1. 停止接受新连接
        pauseAccepting();

        // 2. 关闭服务器监听
        close();

        // 3. 强制刷新网络缓冲区（Windows特定）
        QCoreApplication::processEvents();

        // 4. 短暂延迟确保系统释放端口（Windows下TIME_WAIT状态）
        QThread::msleep(100);

        m_isRunning = false;
        qCInfo(lcServer) << "Server stopped successfully, port should be released";
        emit serverStopped();
    };

    if ( synchronous ) {
        // 同步执行清理操作，用于应用程序关闭时
        pauseAccepting();
        close();
        m_isRunning = false;
        qCInfo(lcServer) << "Server stopped synchronously, port released";
        emit serverStopped();
    } else {
        // 使用定时器异步执行清理操作，避免阻塞UI线程
        QTimer::singleShot(0, this, cleanup);
    }
}

bool TcpServer::isRunning() const {
    return m_isRunning;
}

quint16 TcpServer::serverPort() const {
    return m_serverPort;
}

QHostAddress TcpServer::serverAddress() const {
    return m_serverAddress;
}

void TcpServer::incomingConnection(qintptr socketDescriptor) {
    qCDebug(lcServerNetwork) << "incomingConnection descriptor:" << socketDescriptor;

    // 发出新连接信号，让 TcpListener 处理
    emit newClientConnection(socketDescriptor);
}

bool TcpServer::generateSelfSignedCertificate() {
    return ::generateSelfSignedCertificate(m_sslCertificate, m_sslPrivateKey);
}

bool TcpServer::loadPersistedCertificate() {
    const QByteArray certPem = m_settings->getString("Server/tlsCertPem").toUtf8();
    const QByteArray keyPem = RuntimeProfile::temporary()
        ? PasswordCrypto::unseal(TemporaryKeyPurpose, m_settings->getString("Server/protectedTlsKey")).toUtf8()
        : m_settings->getString("Server/tlsKeyPem").toUtf8();
    if ( certPem.isEmpty() || keyPem.isEmpty() ) {
        return false;
    }

    QSslCertificate cert(certPem, QSsl::Pem);
    QSslKey key(keyPem, QSsl::Rsa, QSsl::Pem);
    if ( cert.isNull() || key.isNull() ) {
        qCWarning(lcServer) << "Persisted TLS certificate/key unparseable, will regenerate";
        return false;
    }

    // 有效期检查：拒绝加载已过期或 30 天内到期的证书并重新生成。
    // 否则 notAfter 一过，客户端把 CertificateExpired 当致命错误，
    // 全体握手失败且无自愈路径（只能手工删 config.json）
    if ( cert.expiryDate() <= QDateTime::currentDateTime().addDays(30) ) {
        qCInfo(lcServer) << "Persisted TLS certificate expired or expiring within 30 days, will regenerate";
        return false;
    }

    // 生效期检查：拒绝尚未生效的证书（时钟回拨/便携拷贝场景）。
    // 否则客户端把 CertificateNotYetValid 当致命错误，全体握手失败且无自愈
    if ( cert.effectiveDate() > QDateTime::currentDateTime() ) {
        qCInfo(lcServer) << "Persisted TLS certificate not yet valid, will regenerate";
        return false;
    }

    // 证书/私钥配对校验：二者可各自解析却可能来自不同批次（便携拷贝/手工编辑），
    // 错配对被接受后服务端握手必然失败且不会自愈——X509_check_private_key 校验对应关系
    {
        bool pairOk = false;
        BIO* certBio = BIO_new_mem_buf(certPem.constData(), certPem.size());
        BIO* keyBio = BIO_new_mem_buf(keyPem.constData(), keyPem.size());
        X509* x509 = certBio ? PEM_read_bio_X509(certBio, nullptr, nullptr, nullptr) : nullptr;
        EVP_PKEY* pkey = keyBio ? PEM_read_bio_PrivateKey(keyBio, nullptr, nullptr, nullptr) : nullptr;
        if ( x509 && pkey ) {
            pairOk = (X509_check_private_key(x509, pkey) == 1);
        }
        EVP_PKEY_free(pkey);
        X509_free(x509);
        BIO_free(keyBio);
        BIO_free(certBio);
        if ( !pairOk ) {
            qCWarning(lcServer) << "Persisted TLS certificate/key pair mismatch, will regenerate";
            return false;
        }
    }

    // 旧证书缺少 SAN 时重新生成。远程客户端通过识别码双向验证后才会更新信任。
    if ( cert.subjectAlternativeNames().isEmpty() ) {
        qCInfo(lcServer) << "Persisted TLS certificate has no SAN, will regenerate";
        return false;
    }

    m_sslCertificate = cert;
    m_sslPrivateKey = key;
    return true;
}

void TcpServer::persistCertificate() {
    const auto key = QString::fromUtf8(m_sslPrivateKey.toPem());
    if (RuntimeProfile::temporary()) {
        const auto protectedKey = PasswordCrypto::seal(TemporaryKeyPurpose, key);
        if (protectedKey.isEmpty()) {
            qCWarning(lcServer) << "Could not protect the temporary TLS key, using memory only";
            return;
        }
        m_settings->setValue("Server/protectedTlsKey", protectedKey);
    } else {
        m_settings->setValue("Server/tlsKeyPem", key);
    }
    m_settings->setValue("Server/tlsCertPem", QString::fromUtf8(m_sslCertificate.toPem()));
    // 立即持久化，避免应用在去抖定时器触发前退出，导致下次启动时重新生成证书。
    if ( !m_settings->save() ) {
        qCWarning(lcServer) << "TLS certificate write-through failed, kept in memory only"
                               " (debounce/destructor save will retry)";
    }
}
