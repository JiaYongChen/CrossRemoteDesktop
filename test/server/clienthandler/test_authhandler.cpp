#include <QtCore/QCryptographicHash>
#include <QtNetwork/QPasswordDigestor>
#include <QtTest/QTest>

#include "common/config/SecurityConstants.h"
#include "common/crypto/AccessKey.h"
#include "common/network/AccessProof.h"
#include "server/clienthandler/AuthHandler.h"

class TestAuthHandler : public QObject {
    Q_OBJECT
    const QString code = QStringLiteral("testcode2345");
    const QByteArray certificate = QByteArray(AccessProof::Bytes, 'a');

    QByteArray derive(const AuthHandler& handler) const {
        return AccessKey::derive(code, handler.salt());
    }
private slots:
    void interoperatesWithQt() {
        const QByteArray salt(AccessProof::Bytes, 's');
        const auto reference = QPasswordDigestor::deriveKeyPbkdf2(
            QCryptographicHash::Sha256, code.toUtf8(), salt, AccessProof::Iterations, AccessProof::Bytes);
        QCOMPARE(reference.size(), AccessProof::Bytes);
        QCOMPARE(AccessKey::derive(code, salt), reference);
        QVERIFY(AccessKey::derive({}, salt).isEmpty());
        QVERIFY(AccessKey::derive(code, {}).isEmpty());
    }

    void unconfiguredOrInvalidCodeRefused() {
        AuthHandler handler;
        QByteArray proof("old");
        QCOMPARE(handler.authenticate({}, proof), AuthResult::ACCESS_DENIED);
        QVERIFY(proof.isEmpty());
        QVERIFY(!handler.configure(code, {}));
        QVERIFY(!handler.configure(code, QByteArray(31, 'x')));
        const QByteArray salt(AccessProof::Bytes, 's');
        for (const auto& invalid : {QString{}, code.chopped(1), code + 'a', code.toUpper(),
                                    QString(12, ' '), QString(12, 'a'), QString(12, '2'),
                                    QStringLiteral("testcode234l"), QStringLiteral("testcode234\0")}) {
            QVERIFY(AccessKey::derive(invalid, salt).isEmpty());
            QVERIFY(!handler.configure(invalid, certificate));
            QVERIFY(!handler.isConfigured());
            QCOMPARE(handler.authenticate(QStringLiteral("deadbeef"), proof), AuthResult::ACCESS_DENIED);
            QVERIFY(proof.isEmpty());
        }
    }

    void proofsArePerConnectionAndSingleUse() {
        AuthHandler first, second;
        QVERIFY(first.configure(code, certificate));
        QVERIFY(second.configure(code, certificate));
        QCOMPARE(first.salt().size(), AccessProof::Bytes);
        QVERIFY(first.salt() != second.salt());
        const auto key = derive(first);
        const auto request = QString::fromLatin1(AccessProof::client(key, certificate).toHex());
        QByteArray proof;
        QCOMPARE(first.authenticate(request, proof), AuthResult::SUCCESS);
        QCOMPARE(proof, AccessProof::server(key, certificate));
        QVERIFY(!first.isConfigured());
        QCOMPARE(first.authenticate(request, proof), AuthResult::ACCESS_DENIED);
        QVERIFY(proof.isEmpty());
        QCOMPARE(second.authenticate(request, proof), AuthResult::INVALID_CREDENTIALS);
        QVERIFY(proof.isEmpty());
        QCOMPARE(second.failedAuthCount(), 1);
        QVERIFY(second.isRateLimited());
        QVERIFY(!second.configure(code, certificate));
    }

    void incorrectOrMalformedProof_data() {
        QTest::addColumn<QString>("scenario");
        for (const auto* invalid : {"empty", "other-certificate", "reflection", "raw-key", "extra-bytes"})
            QTest::newRow(invalid) << QString::fromLatin1(invalid);
    }
    void incorrectOrMalformedProof() {
        QFETCH(QString, scenario);
        AuthHandler handler;
        QVERIFY(handler.configure(code, certificate));
        const auto key = derive(handler);
        QByteArray message;
        if (scenario == "reflection") message = AccessProof::server(key, certificate).toHex();
        if (scenario == "other-certificate") message = AccessProof::client(key, QByteArray(32, 'b')).toHex();
        if (scenario == "raw-key") message = key.toHex();
        if (scenario == "extra-bytes") message = AccessProof::client(key, certificate).toHex() + "!!";
        QByteArray proof;
        QCOMPARE(handler.authenticate(QString::fromLatin1(message), proof), AuthResult::INVALID_CREDENTIALS);
        QCOMPARE(handler.failedAuthCount(), 1);
        QVERIFY(proof.isEmpty());
        QVERIFY(handler.isRateLimited());
    }

    void reconnectDoesNotResetLimit() {
        LoginThrottle throttle;
        QByteArray proof;
        for (int i = 1; i <= SecurityConstants::MaxAuthFailures; ++i) {
            AuthHandler handler;
            QVERIFY(handler.configure(code, certificate));
            const auto expected = i == SecurityConstants::MaxAuthFailures
                ? AuthResult::ACCESS_DENIED : AuthResult::INVALID_CREDENTIALS;
            QCOMPARE(handler.authenticate({}, proof, &throttle), expected);
            QVERIFY(proof.isEmpty());
        }
        AuthHandler valid;
        QVERIFY(valid.configure(code, certificate));
        const auto correct = QString::fromLatin1(AccessProof::client(derive(valid), certificate).toHex());
        QCOMPARE(valid.authenticate(correct, proof, &throttle), AuthResult::ACCESS_DENIED);
        QVERIFY(proof.isEmpty());
        throttle.reset();
        QVERIFY(throttle.allow(true));
    }

    void backoffDelay() {
        QCOMPARE(AuthHandler::backoffDelayMs(0), SecurityConstants::AuthBaseDelayMs);
        QCOMPARE(AuthHandler::backoffDelayMs(1), SecurityConstants::AuthBaseDelayMs);
        QCOMPARE(AuthHandler::backoffDelayMs(2), 2000);
        QCOMPARE(AuthHandler::backoffDelayMs(3), 4000);
        QCOMPARE(AuthHandler::backoffDelayMs(5), 16000);
        QCOMPARE(AuthHandler::backoffDelayMs(6), SecurityConstants::AuthMaxDelayMs);
        QCOMPARE(AuthHandler::backoffDelayMs(100), SecurityConstants::AuthMaxDelayMs);
    }
};

QTEST_GUILESS_MAIN(TestAuthHandler)
#include "test_authhandler.moc"
