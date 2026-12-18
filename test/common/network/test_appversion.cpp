#include <QtTest/QTest>

#include "common/network/AppVersion.h"
#include "common/network/Protocol.h"

class TestAppVersion : public QObject {
    Q_OBJECT
private slots:
    // ── parse：合法输入 ──
    void parse_validThreeSegments() {
        const std::optional<AppVersion> v = AppVersion::parse(QStringLiteral("1.2.3"));
        QVERIFY(v.has_value());
        QCOMPARE(v->major, 1);
        QCOMPARE(v->minor, 2);
        QCOMPARE(v->patch, 3);
    }

    void parse_allZeros() {
        const std::optional<AppVersion> v = AppVersion::parse(QStringLiteral("0.0.0"));
        QVERIFY(v.has_value());
        QCOMPARE(v->major, 0);
        QCOMPARE(v->minor, 0);
        QCOMPARE(v->patch, 0);
    }

    void parse_maxSegmentValue999() {
        const std::optional<AppVersion> v = AppVersion::parse(QStringLiteral("999.999.999"));
        QVERIFY(v.has_value());
        QCOMPARE(v->major, 999);
        QCOMPARE(v->minor, 999);
        QCOMPARE(v->patch, 999);
    }

    // ── parse：非法输入一律 nullopt（fail-closed）──
    void parse_invalidInputs_data() {
        QTest::addColumn<QString>("text");
        QTest::newRow("空串")       << QString();
        QTest::newRow("单段")       << QStringLiteral("1");
        QTest::newRow("两段")       << QStringLiteral("1.0");
        QTest::newRow("四段")       << QStringLiteral("1.0.0.0");
        QTest::newRow("空段")       << QStringLiteral("1..0");
        QTest::newRow("非数字")     << QStringLiteral("1.0.x");
        QTest::newRow("正号")       << QStringLiteral("+1.0.0");
        QTest::newRow("负号")       << QStringLiteral("-1.0.0");
        QTest::newRow("前导空白")   << QStringLiteral(" 1.0.0");
        QTest::newRow("尾部空白")   << QStringLiteral("1.0.0 ");
        QTest::newRow("四位数段")   << QStringLiteral("1000.0.0");
        QTest::newRow("尾随连字符") << QStringLiteral("1.0.0-x");
        QTest::newRow("前导零 major") << QStringLiteral("01.0.0");
        QTest::newRow("前导零 minor") << QStringLiteral("1.00.0");
    }

    void parse_invalidInputs() {
        QFETCH(QString, text);
        QVERIFY(!AppVersion::parse(text).has_value());
    }

    // ── 版本值比较 ──
    void equality_identicalVersionsAreEqual() {
        QCOMPARE(*AppVersion::parse(QStringLiteral("1.2.3")),
                 *AppVersion::parse(QStringLiteral("1.2.3")));
    }

    void equality_anySegmentDiffersNotEqual() {
        const AppVersion base = *AppVersion::parse(QStringLiteral("1.2.3"));
        QVERIFY(base != *AppVersion::parse(QStringLiteral("1.2.4")));   // patch 不同
        QVERIFY(base != *AppVersion::parse(QStringLiteral("1.3.3")));   // minor 不同
        QVERIFY(base != *AppVersion::parse(QStringLiteral("2.2.3")));   // major 不同
    }

    void compatibleBuildsNegotiateIntersection() {
        const auto app = QStringLiteral("5.0.0");
        quint32 common = 0;
        auto offer = Rdcp::serverOffer();
        offer.supported |= 1u << 31; // 后续版本的未知可选能力可以忽略
        offer.supported &= ~Rdcp::Clipboard;
        for (const auto& peer : {QStringLiteral("5.0.1"), QStringLiteral("5.10.0")}) {
            QCOMPARE(Rdcp::negotiate(peer, offer, app, {}, common), Rdcp::Status::Ok);
            QCOMPARE(common, Rdcp::Required | Rdcp::EncodePrefs);
            QVERIFY(Rdcp::allows(common, MessageType::ENCODE_PREFS));
            QVERIFY(!Rdcp::allows(common, MessageType::CLIPBOARD_DATA));
            QVERIFY(!Rdcp::allows(common, MessageType::FILE_TRANSFER_INIT));
            QVERIFY(!Rdcp::allows(common, MessageType::LOGIN_ENVELOPE));
            QCOMPARE(Rdcp::negotiate(app, {}, peer, offer, common), Rdcp::Status::Ok);
            QCOMPARE(common, Rdcp::Required | Rdcp::EncodePrefs);
        }
    }

    void nativeSignInRequiresLoginAndDesktopState() {
        const auto app = QStringLiteral("5.0.0");
        // 显式声明可选能力，测试不依赖运行测试的操作系统。
        auto full = Rdcp::serviceOffer();
        full.required = Rdcp::Required;
        quint32 common = 0;
        QCOMPARE(Rdcp::negotiate(app, full, app, Rdcp::serviceOffer(), common), Rdcp::Status::Ok);
        QVERIFY(common & Rdcp::NativeSignIn);
        QVERIFY(Rdcp::allows(common, MessageType::LOGIN_CANCEL));
        for (auto missing : {Rdcp::NativeSignIn, Rdcp::WindowsLogin, Rdcp::DesktopState}) {
            auto limited = full;
            limited.supported &= ~missing;
            QVERIFY(!Rdcp::allows(limited.supported, MessageType::LOGIN_CANCEL));
            for (bool swap : {false, true}) {
                auto peer = swap ? full : limited;
                auto local = swap ? limited : full;
                QCOMPARE(Rdcp::negotiate(app, peer, app, local, common), Rdcp::Status::Ok);
                QCOMPARE(common, limited.supported & ~(Rdcp::NativeSignIn | Rdcp::RdpRecovery));
                QVERIFY(!Rdcp::allows(common, MessageType::LOGIN_CANCEL));
                QCOMPARE(Rdcp::allows(common, MessageType::LOGIN_CHALLENGE), missing != Rdcp::WindowsLogin);
                // 若任一方强制要求原生登录能力，则不能静默降级。
                (swap ? peer : local).required |= Rdcp::NativeSignIn;
                QCOMPARE(Rdcp::negotiate(app, peer, app, local, common), Rdcp::Status::MissingCapability);
                QCOMPARE(common, 0u);
            }
        }
    }

    void rdpRecoveryRequiresCompleteNativeSignIn() {
        const auto app = QStringLiteral("5.0.0");
        const auto service = Rdcp::serviceOffer();
        QVERIFY(service.supported & Rdcp::RdpRecovery);
        QVERIFY(!(service.required & Rdcp::RdpRecovery));
        QVERIFY(!(Rdcp::serverOffer().supported & Rdcp::RdpRecovery));
        quint32 common{};
        QCOMPARE(Rdcp::negotiate(app, service, app, {}, common), Rdcp::Status::Ok);
#ifdef Q_OS_WIN
        QVERIFY(common & Rdcp::RdpRecovery);
#else
        QVERIFY(!(common & Rdcp::RdpRecovery));
#endif
        auto full = service;
        full.required = Rdcp::Required;
        for (auto missing : {Rdcp::RdpRecovery, Rdcp::NativeSignIn, Rdcp::WindowsLogin, Rdcp::DesktopState}) {
            auto limited = full;
            limited.supported &= ~missing;
            for (bool swap : {false, true}) {
                auto peer = swap ? full : limited;
                auto local = swap ? limited : full;
                QCOMPARE(Rdcp::negotiate(app, peer, app, local, common), Rdcp::Status::Ok);
                QVERIFY(!(common & Rdcp::RdpRecovery));
                QCOMPARE(bool(common & Rdcp::NativeSignIn), missing == Rdcp::RdpRecovery);
                (swap ? peer : local).required |= Rdcp::RdpRecovery;
                QCOMPARE(Rdcp::negotiate(app, peer, app, local, common), Rdcp::Status::MissingCapability);
                QCOMPARE(common, 0u);
            }
        }
    }

    void refusesDowngrade() {
        const auto app = QStringLiteral("5.0.0");
        const auto base = Rdcp::serverOffer();
        quint32 common = 0xffffffffu;
        for (const auto& text : {QStringLiteral("5.0"), QStringLiteral("5.0.0-beta"), QString{}}) {
            QCOMPARE(Rdcp::negotiate(text, base, app, {}, common), Rdcp::Status::Malformed);
            QCOMPARE(common, 0u);
            QCOMPARE(Rdcp::negotiate(app, base, text, {}, common), Rdcp::Status::Malformed);
        }
        QCOMPARE(Rdcp::negotiate("4.99.9", base, app, {}, common), Rdcp::Status::UnsafeVersion);
        QCOMPARE(Rdcp::negotiate(app, base, "4.9.9", {}, common), Rdcp::Status::UnsafeVersion);
        auto offer = base;
        --offer.version;
        QCOMPARE(Rdcp::negotiate(app, offer, app, {}, common), Rdcp::Status::Incompatible);
        offer = base;
        offer.required &= ~Rdcp::MutualProof;
        QCOMPARE(Rdcp::negotiate(app, offer, app, {}, common), Rdcp::Status::MissingCapability);
        offer = base;
        offer.supported &= ~Rdcp::AccessIntent;
        QCOMPARE(Rdcp::negotiate(app, offer, app, {}, common), Rdcp::Status::MissingCapability);
        offer = base;
        offer.supported |= 1u << 31;
        offer.required |= 1u << 31;
        QCOMPARE(Rdcp::negotiate(app, offer, app, {}, common), Rdcp::Status::MissingCapability);
        QCOMPARE(Rdcp::negotiate(app, {}, app, offer, common), Rdcp::Status::MissingCapability);
        QCOMPARE(common, 0u);
    }
};

QTEST_MAIN(TestAppVersion)
#include "test_appversion.moc"
