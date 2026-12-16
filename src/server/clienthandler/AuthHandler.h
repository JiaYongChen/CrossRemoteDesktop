#pragma once

#include <chrono>

#include <QtCore/QByteArray>
#include <QtCore/QElapsedTimer>
#include <QtCore/QMutex>
#include <QtCore/QString>

#include "common/network/Protocol.h"

/// 每个监听服务独立拥有，所有连接共享失败计数。重连不清除冷却时间。
class LoginThrottle {
    using Clock = std::chrono::steady_clock;
public:
    [[nodiscard]] bool allow(bool correct, Clock::time_point now = Clock::now());
    void reset();

private:
    QMutex m_mutex;
    Clock::time_point m_blockedUntil{};
    int m_failures = 0;
};

/// 每个连接单独持有，仅由其套接字所属线程使用。只有验证成功才返回服务端证明。
class AuthHandler {
public:
    ~AuthHandler();
    [[nodiscard]] bool configure(const QString& accessCode, const QByteArray& certificateDigest);
    [[nodiscard]] bool isConfigured() const { return !m_salt.isEmpty(); }
    [[nodiscard]] QByteArray salt() const { return m_salt; }
    [[nodiscard]] AuthResult authenticate(const QString& passwordHash, QByteArray& serverProof,
                                          LoginThrottle* throttle = nullptr);
    [[nodiscard]] bool isRateLimited() const;
    [[nodiscard]] int failedAuthCount() const { return m_failedAuthCount; }
    [[nodiscard]] static int backoffDelayMs(int failCount);

private:
    void clearChallenge();
    QByteArray m_salt;
    QByteArray m_clientProof;
    QByteArray m_serverProof;
    int m_failedAuthCount = 0;
    QElapsedTimer m_lastFailure;
};
