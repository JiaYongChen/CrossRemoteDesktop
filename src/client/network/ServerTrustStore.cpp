#include "client/network/ServerTrustStore.h"

#include <optional>

#include <QtCore/QJsonValue>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QSsl>

#include "common/config/SettingsManager.h"
#include "common/logging/LoggingCategories.h"

namespace {
std::optional<QSslCertificate> parseCertificate(const QJsonValue& entry) {
    if (!entry.isString() || entry.toString().isEmpty()) return std::nullopt;
    const QSslCertificate cert(entry.toString().toUtf8(), QSsl::Pem);
    return cert.isNull() ? std::nullopt : std::optional{cert};
}
} // namespace

ServerTrustStore::ServerTrustStore(SettingsManager& settings)
    : m_settings(settings) {
}

QString ServerTrustStore::endpointFor(const QString& host, quint16 port) {
    const QHostAddress asIp(host);
    const QString normalized = asIp.isNull() ? host.toLower() : asIp.toString();
    return QStringLiteral("%1:%2").arg(normalized).arg(port);
}

std::optional<QSslCertificate> ServerTrustStore::storedCertificate(const QString& endpoint) const {
    return parseCertificate(m_settings.trustedCertificatePem(endpoint));
}

bool ServerTrustStore::unreadable(const QString& endpoint) const {
    const auto entry = m_settings.trustedCertificatePem(endpoint);
    return !entry.isUndefined() && !parseCertificate(entry);
}

bool ServerTrustStore::replaceVerified(const QString& endpoint, const std::optional<QSslCertificate>& expected,
                                       const QSslCertificate& verified) {
    return commit(endpoint, expected, verified);
}

bool ServerTrustStore::restoreVerified(const QString& endpoint, const QSslCertificate& verified,
                                       const std::optional<QSslCertificate>& previous) {
    return commit(endpoint, verified, previous);
}

bool ServerTrustStore::commit(const QString& endpoint, const std::optional<QSslCertificate>& expected,
                              const std::optional<QSslCertificate>& replacement) {
    const auto entry = m_settings.trustedCertificatePem(endpoint);
    // 解析失败与缺失必须区分。比较证书本身，提交时再原子比对原始 PEM（可含不同换行符）。
    if (expected ? parseCertificate(entry) != expected : !entry.isUndefined()) return false;
    QJsonValue next(QJsonValue::Undefined);
    if (replacement) {
        const auto pem = replacement->toPem();
        if (replacement->isNull() || pem.isEmpty()) return false;
        next = QString::fromLatin1(pem);
    }
    return m_settings.replaceTrustedCertificatePem(endpoint, entry, next);
}

void ServerTrustStore::forget(const QString& endpoint) {
    const auto entry = m_settings.trustedCertificatePem(endpoint);
    if (!m_settings.replaceTrustedCertificatePem(endpoint, entry, QJsonValue::Undefined))
        qCWarning(lcClient) << "Unable to persist peer removal";
}

void ServerTrustStore::recordTrust(const QString& endpoint, const QSslCertificate& cert) {
    if (!replaceVerified(endpoint, storedCertificate(endpoint), cert))
        qCWarning(lcClient) << "Unable to persist peer certificate";
}
