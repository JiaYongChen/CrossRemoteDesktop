#include "AuthHandler.h"

#include <algorithm>
#include <utility>

#include <openssl/crypto.h>
#include <openssl/rand.h>

#include <QtCore/QMutexLocker>

#include "common/config/RemoteAccessSettings.h"
#include "common/config/SecurityConstants.h"
#include "common/crypto/AccessKey.h"
#include "common/network/AccessProof.h"

bool LoginThrottle::allow(bool correct, Clock::time_point now) {
    QMutexLocker locker(&m_mutex);
    if (now < m_blockedUntil) return false;
    if (correct) m_failures = 0;
    else if (++m_failures >= SecurityConstants::MaxAuthFailures) {
        m_failures = 0;
        m_blockedUntil = now + std::chrono::milliseconds(SecurityConstants::AuthMaxDelayMs);
        return false;
    }
    return true;
}

void LoginThrottle::reset() {
    QMutexLocker locker(&m_mutex);
    m_blockedUntil = {};
    m_failures = 0;
}

AuthHandler::~AuthHandler() {
    clearChallenge();
}

void AuthHandler::clearChallenge() {
    m_salt.clear();
    m_clientProof.fill(0);
    m_clientProof.clear();
    m_serverProof.fill(0);
    m_serverProof.clear();
}

bool AuthHandler::configure(const QString& accessCode, const QByteArray& certificateDigest) {
    clearChallenge();
    if (m_failedAuthCount || !RemoteAccessSettings::validCode(accessCode)
        || certificateDigest.size() != AccessProof::Bytes) return false;

    QByteArray salt(AccessProof::Bytes, Qt::Uninitialized);
    if (RAND_bytes(reinterpret_cast<unsigned char*>(salt.data()), AccessProof::Bytes) != 1) return false;
    auto derived = AccessKey::derive(accessCode, salt);
    if (derived.isEmpty()) return false;
    m_clientProof = AccessProof::client(derived, certificateDigest).toHex();
    m_serverProof = AccessProof::server(derived, certificateDigest);
    derived.fill(0);
    if (m_clientProof.size() != 2 * AccessProof::Bytes || m_serverProof.size() != AccessProof::Bytes) {
        clearChallenge();
        return false;
    }
    m_salt = std::move(salt);
    return true;
}

AuthResult AuthHandler::authenticate(const QString& passwordHash, QByteArray& serverProof, LoginThrottle* throttle) {
    serverProof.clear();
    if (!isConfigured() || isRateLimited()) return AuthResult::ACCESS_DENIED;
    const auto received = passwordHash.toLatin1();
    const bool matches = received.size() == m_clientProof.size()
        && !CRYPTO_memcmp(received.constData(), m_clientProof.constData(), static_cast<size_t>(received.size()));
    if (throttle && !throttle->allow(matches)) {
        clearChallenge();
        return AuthResult::ACCESS_DENIED;
    }
    if (matches) {
        serverProof = std::move(m_serverProof);
        clearChallenge();
        return AuthResult::SUCCESS;
    }
    m_lastFailure.start();
    if (++m_failedAuthCount >= SecurityConstants::MaxAuthFailures) {
        clearChallenge();
        return AuthResult::ACCESS_DENIED;
    }
    return AuthResult::INVALID_CREDENTIALS;
}

bool AuthHandler::isRateLimited() const {
    return m_lastFailure.isValid() && m_lastFailure.elapsed() < backoffDelayMs(m_failedAuthCount);
}

int AuthHandler::backoffDelayMs(int failCount) {
    if (failCount <= 0) return SecurityConstants::AuthBaseDelayMs;
    const int exponent = std::min(failCount - 1, 5);
    return std::min(SecurityConstants::AuthBaseDelayMs * (1 << exponent),
                    SecurityConstants::AuthMaxDelayMs);
}
