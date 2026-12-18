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

    void consolePreviewRequiresDesktopState() {
        const auto app = QStringLiteral("5.0.0");
        const auto service = Rdcp::serviceOffer();
        QCOMPARE(Rdcp::ConsolePreview, 1u << 8);
        QVERIFY(service.supported & Rdcp::ConsolePreview);
        QVERIFY(!(service.required & Rdcp::ConsolePreview));
        QVERIFY(!(Rdcp::serverOffer().supported & Rdcp::ConsolePreview));
        quint32 common{};
        QCOMPARE(Rdcp::negotiate(app, service, app, {}, common), Rdcp::Status::Ok);
#ifdef Q_OS_WIN
        QVERIFY(common & Rdcp::ConsolePreview);
#else
        QVERIFY(!(common & Rdcp::ConsolePreview));
#endif
        // 显式声明能力，跨平台核对依赖和双向协商。
        auto full = service;
        full.required = Rdcp::Required;
        QCOMPARE(Rdcp::negotiate(app, full, app, full, common), Rdcp::Status::Ok);
        QVERIFY(common & Rdcp::ConsolePreview);
        for (auto missing : {Rdcp::ConsolePreview, Rdcp::DesktopState}) {
            auto limited = full;
            limited.supported &= ~missing;
            for (bool swap : {false, true}) {
                auto peer = swap ? full : limited;
                auto local = swap ? limited : full;
                QCOMPARE(Rdcp::negotiate(app, peer, app, local, common), Rdcp::Status::Ok);
                QCOMPARE(common, limited.supported & ~Rdcp::ConsolePreview);
                (swap ? peer : local).required |= Rdcp::ConsolePreview;
                QCOMPARE(Rdcp::negotiate(app, peer, app, local, common), Rdcp::Status::MissingCapability);
                QCOMPARE(common, 0u);
            }
        }
    }

    void retiredLoginCapabilitiesNeverAuthorizeMessages() {
        const auto app = QStringLiteral("5.0.0");
        const auto current = Rdcp::serviceOffer();
        const auto retired = Rdcp::WindowsLogin | Rdcp::NativeSignIn | Rdcp::RdpRecovery;
        QVERIFY(!(current.supported & retired));
        QVERIFY(!(Rdcp::ClientCapabilities & retired));
        auto legacy = current;
        legacy.supported = (legacy.supported & ~Rdcp::ConsolePreview) | retired;
        quint32 common{};
        for (const auto& peer : {current, legacy}) {
            for (bool swap : {false, true}) {
                const auto& first = swap ? peer : legacy;
                const auto& second = swap ? legacy : peer;
                QCOMPARE(Rdcp::negotiate(app, first, app, second, common), Rdcp::Status::Ok);
                QCOMPARE(common, current.supported & ~Rdcp::ConsolePreview);
                QVERIFY(Rdcp::allows(common, MessageType::DESKTOP_STATE));
            }
        }
        for (auto bit : {Rdcp::WindowsLogin, Rdcp::NativeSignIn, Rdcp::RdpRecovery}) {
            auto mandatory = legacy;
            mandatory.required |= bit;
            QCOMPARE(Rdcp::negotiate(app, mandatory, app, legacy, common), Rdcp::Status::MissingCapability);
            QCOMPARE(Rdcp::negotiate(app, legacy, app, mandatory, common), Rdcp::Status::MissingCapability);
            QCOMPARE(common, 0u);
        }
        for (auto type : {MessageType::LOGIN_CHALLENGE, MessageType::LOGIN_ENVELOPE, MessageType::LOGIN_RESULT,
                          MessageType::LOGIN_REQUEST, MessageType::LOGIN_CANCEL})
            QVERIFY(!Rdcp::allows(0xffffffffu, type));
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
